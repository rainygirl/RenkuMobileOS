/*
 * RenkuMobileOS: Bluetooth audio output node.
 *
 * A physical audio output, so the media server connects the system mixer to
 * it when there is no other output. It takes 44.1 kHz 16 bit stereo. While a
 * sink (headphones, speaker) is streaming, the PCM goes through the SBC
 * encoder to it; otherwise buffers are dropped.
 *
 * A stream thread keeps the link: the device to use comes from
 * ~/config/settings/bt_audio (the btaudio command writes it). Without a
 * baseband connection it asks bluetooth_server for one (which pairs, "just
 * works"), then opens the A2DP stream and sends RTP packets of whole SBC
 * frames as the PCM comes in. Its state is in /tmp/bt_audio.state.
 *
 * The phone speaker is the output whenever no stream runs: while one runs,
 * the system mixer's output is moved to this node, and back to the speaker
 * (the other physical output) when it ends. Which of the two the
 * media_server made the default does not matter.
 *
 * Distributed under the terms of the MIT License.
 */


#include "BtA2dpNode.h"

#include <Autolock.h>
#include <Buffer.h>
#include <MediaRoster.h>
#include <TimeSource.h>

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <unistd.h>

#include "BtAudioDevice.h"


#define TRACE(x...) syslog(LOG_INFO, "bt_a2dp: " x)


static const float kFrameRate = 44100;
static const size_t kBufferFrames = 512;
static const size_t kRingFrames = 44100 / 2;
static const bigtime_t kEventLatency = 20000;
static const size_t kRtpHeader = 12;
// debugging aid: while this file exists, 3 seconds of the mixer's sound are
// SBC encoded to kDumpFile (btaudio dump)
static const char* kDumpRequest = "/tmp/bt_audio.dump";
static const char* kDumpFile = "/tmp/bt_audio.sbc";

int32 BtA2dpNode::sInstances = 0;


BtA2dpNode::BtA2dpNode(BMediaAddOn* addOn)
	:
	BMediaNode("Bluetooth audio"),
	BBufferConsumer(B_MEDIA_RAW_AUDIO),
	BMediaEventLooper(),
	fAddOn(addOn),
	fLock("bt_a2dp ring"),
	fRing(NULL),
	fRingFrames(kRingFrames),
	fRingRead(0),
	fRingFill(0),
	fDataSem(-1),
	fStreaming(false),
	fPeak(0),
	fThread(-1),
	fQuit(false)
{
	atomic_add(&sInstances, 1);
	AddNodeKind(B_PHYSICAL_OUTPUT);
	fRing = (int16*)calloc(fRingFrames * 2, sizeof(int16));
	fDataSem = create_sem(0, "bt_a2dp data");
}


BtA2dpNode::~BtA2dpNode()
{
	fQuit = true;
	delete_sem(fDataSem);
	if (fThread >= 0) {
		status_t result;
		wait_for_thread(fThread, &result);
	}
	Quit();
	free(fRing);
	atomic_add(&sInstances, -1);
}


BMediaAddOn*
BtA2dpNode::AddOn(int32* internalID) const
{
	if (internalID != NULL)
		*internalID = 0;
	return fAddOn;
}


status_t
BtA2dpNode::HandleMessage(int32 message, const void* data, size_t size)
{
	if (BBufferConsumer::HandleMessage(message, data, size) != B_OK
		&& BMediaNode::HandleMessage(message, data, size) != B_OK)
		HandleBadMessage(message, data, size);
	return B_OK;
}


void
BtA2dpNode::_DefaultFormat(media_format& format) const
{
	format.Clear();
	format.type = B_MEDIA_RAW_AUDIO;
	format.u.raw_audio.frame_rate = kFrameRate;
	format.u.raw_audio.channel_count = 2;
	format.u.raw_audio.format = media_raw_audio_format::B_AUDIO_SHORT;
	format.u.raw_audio.byte_order = B_MEDIA_HOST_ENDIAN;
	format.u.raw_audio.buffer_size = kBufferFrames * 2 * sizeof(int16);
}


void
BtA2dpNode::NodeRegistered()
{
	fInput.node = Node();
	fInput.source = media_source::null;
	fInput.destination.port = ControlPort();
	fInput.destination.id = 0;
	_DefaultFormat(fInput.format);
	strlcpy(fInput.name, "Bluetooth audio", sizeof(fInput.name));

	SetEventLatency(kEventLatency);
	SetPriority(B_URGENT_PRIORITY);
	Run();

	_SetState("starting");
	fThread = spawn_thread(_StreamThread, "bt_a2dp stream",
		B_URGENT_DISPLAY_PRIORITY, this);
	resume_thread(fThread);
}


void
BtA2dpNode::HandleEvent(const media_timed_event* event, bigtime_t lateness,
	bool realTimeEvent)
{
	// buffers are taken as they come (BufferReceived), the stream thread
	// paces them out; start, stop and seek need nothing here
}


//	#pragma mark - BBufferConsumer


status_t
BtA2dpNode::AcceptFormat(const media_destination& dest, media_format* format)
{
	if (dest != fInput.destination)
		return B_MEDIA_BAD_DESTINATION;
	if (format->type == B_MEDIA_UNKNOWN_TYPE)
		format->type = B_MEDIA_RAW_AUDIO;
	if (format->type != B_MEDIA_RAW_AUDIO)
		return B_MEDIA_BAD_FORMAT;

	media_format ours;
	_DefaultFormat(ours);
	media_raw_audio_format& raw = format->u.raw_audio;
	const media_raw_audio_format& wild = media_raw_audio_format::wildcard;
	const media_raw_audio_format& want = ours.u.raw_audio;
	if ((raw.frame_rate != wild.frame_rate && raw.frame_rate != want.frame_rate)
		|| (raw.channel_count != wild.channel_count
			&& raw.channel_count != want.channel_count)
		|| (raw.format != wild.format && raw.format != want.format)
		|| (raw.byte_order != wild.byte_order
			&& raw.byte_order != want.byte_order))
		return B_MEDIA_BAD_FORMAT;

	uint32 bufferSize = raw.buffer_size;
	raw = want;
	// any whole number of frames will do
	if (bufferSize != wild.buffer_size && bufferSize >= 4
		&& bufferSize % 4 == 0)
		raw.buffer_size = bufferSize;
	return B_OK;
}


status_t
BtA2dpNode::GetNextInput(int32* cookie, media_input* input)
{
	if (*cookie != 0)
		return B_BAD_INDEX;
	*input = fInput;
	*cookie = 1;
	return B_OK;
}


void
BtA2dpNode::DisposeInputCookie(int32 cookie)
{
}


void
BtA2dpNode::BufferReceived(BBuffer* buffer)
{
	if (fStreaming && fRing != NULL) {
		const int16* pcm = (const int16*)buffer->Data();
		size_t frames = buffer->SizeUsed() / (2 * sizeof(int16));

		fLock.Lock();
		for (size_t i = 0; i < frames; i++) {
			if (fRingFill == fRingFrames) {
				// the link is behind: drop the oldest
				fRingRead = (fRingRead + 1) % fRingFrames;
				fRingFill--;
			}
			size_t write = (fRingRead + fRingFill) % fRingFrames;
			fRing[write * 2] = pcm[i * 2];
			fRing[write * 2 + 1] = pcm[i * 2 + 1];
			int32 level = abs(pcm[i * 2]);
			if (level > fPeak)
				fPeak = level;
			fRingFill++;
		}
		fLock.Unlock();
		release_sem_etc(fDataSem, 1, B_DO_NOT_RESCHEDULE);
	}
	buffer->Recycle();
}


void
BtA2dpNode::ProducerDataStatus(const media_destination& forWhom, int32 status,
	bigtime_t atPerformanceTime)
{
}


status_t
BtA2dpNode::GetLatencyFor(const media_destination& forWhom,
	bigtime_t* latency, media_node_id* timeSource)
{
	if (forWhom != fInput.destination)
		return B_MEDIA_BAD_DESTINATION;
	*latency = EventLatency() + SchedulingLatency();
	*timeSource = TimeSource()->ID();
	return B_OK;
}


status_t
BtA2dpNode::Connected(const media_source& producer,
	const media_destination& where, const media_format& format,
	media_input* input)
{
	if (where != fInput.destination)
		return B_MEDIA_BAD_DESTINATION;
	fInput.source = producer;
	fInput.format = format;
	*input = fInput;
	TRACE("connected to the mixer\n");
	return B_OK;
}


void
BtA2dpNode::Disconnected(const media_source& producer,
	const media_destination& where)
{
	if (where != fInput.destination || producer != fInput.source)
		return;
	fInput.source = media_source::null;
	_DefaultFormat(fInput.format);
}


status_t
BtA2dpNode::FormatChanged(const media_source& producer,
	const media_destination& consumer, int32 changeTag,
	const media_format& format)
{
	media_format proposed = format;
	return AcceptFormat(consumer, &proposed);
}


//	#pragma mark - stream


status_t
BtA2dpNode::_StreamThread(void* self)
{
	((BtA2dpNode*)self)->_Stream();
	return B_OK;
}


void
BtA2dpNode::_SetState(const char* state)
{
	static char last[128];
	if (strcmp(last, state) == 0)
		return;
	strlcpy(last, state, sizeof(last));
	TRACE("%s\n", state);
	FILE* file = fopen("/tmp/bt_audio.state", "w");
	if (file != NULL) {
		fprintf(file, "%s\n", state);
		fclose(file);
	}
}


/*!	Connects the system mixer's output to this node, or to the other
	physical audio output (the phone speaker). Cheap when it already is.
*/
void
BtA2dpNode::_RouteMixer(bool toBluetooth)
{
	BMediaRoster* roster = BMediaRoster::CurrentRoster();
	if (roster == NULL)
		return;
	media_format audio;
	audio.type = B_MEDIA_RAW_AUDIO;
	live_node_info outputs[8];
	int32 count = 8;
	if (roster->GetLiveNodes(outputs, &count, &audio, NULL, NULL,
			B_BUFFER_CONSUMER | B_PHYSICAL_OUTPUT) != B_OK)
		return;
	media_node speaker;
	speaker.node = -1;
	for (int32 i = 0; i < count; i++) {
		if (outputs[i].node.node != ID()) {
			speaker = outputs[i].node;
			break;
		}
	}
	if (speaker.node < 0) {
		// no other output: the mixer is ours anyway
		return;
	}
	media_node mixer;
	if (roster->GetAudioMixer(&mixer) != B_OK)
		return;
	media_node target = toBluetooth ? Node() : speaker;

	media_output output;
	count = 0;
	if (roster->GetConnectedOutputsFor(mixer, &output, 1, &count) == B_OK
		&& count == 1) {
		if (output.node.node == mixer.node
			&& output.destination.port == target.port) {
			roster->ReleaseNode(mixer);
			return;
		}
		media_node_id from = output.destination.port == ControlPort()
			? ID() : speaker.node;
		status_t status = roster->Disconnect(mixer.node, output.source, from,
			output.destination);
		if (status != B_OK)
			TRACE("cannot disconnect the mixer: %s\n", strerror(status));
	}

	media_input input;
	status_t status = roster->GetFreeOutputsFor(mixer, &output, 1, &count,
		B_MEDIA_RAW_AUDIO);
	if (status == B_OK && count == 1) {
		status = roster->GetFreeInputsFor(target, &input, 1, &count,
			B_MEDIA_RAW_AUDIO);
	}
	if (status == B_OK && count == 1) {
		// as the media_server does: the output gets the system time source
		// (the speaker) first, since the mixer takes over the time source of
		// the node it connects to; with another one it drops every input
		// buffer as mistimed and sends silence
		media_node timeSource;
		if (roster->GetTimeSource(&timeSource) == B_OK) {
			roster->SetTimeSourceFor(target.node, timeSource.node);
			roster->ReleaseNode(timeSource);
		}
		media_format format = input.format;
		status = roster->Connect(output.source, input.destination, &format,
			&output, &input);
		if (status == B_OK) {
			// start it as the media_server starts the default output
			if (!toBluetooth)
				roster->SetRunModeNode(target, BMediaNode::B_RECORDING);
			roster->PrerollNode(target);
			BTimeSource* clock = roster->MakeTimeSourceFor(mixer);
			if (clock != NULL) {
				roster->StartNode(target, clock->Now() + 50000);
				// the disconnect stopped the speaker node, but it is the
				// system time source the players run by: keep it running
				// (it plays silence)
				if (toBluetooth)
					roster->StartNode(speaker, clock->Now() + 50000);
				clock->Release();
			}
		}
	} else if (status == B_OK)
		status = B_BUSY;
	TRACE("system sound to %s: %s\n",
		toBluetooth ? "Bluetooth" : "the speaker", strerror(status));

	roster->ReleaseNode(mixer);
	if (status != B_OK && toBluetooth)
		_RouteMixer(false);
}


void
BtA2dpNode::_Stream()
{
	A2dpLink link;
	bigtime_t retry = 0;
	bigtime_t backoff = 5000000;
	// paging an absent device keeps the radio busy: ask less often, but
	// not so rarely that a device that comes back waits long
	bigtime_t pageBackoff = 8000000;

	bigtime_t nextRouteCheck = 0;
	while (!fQuit) {
		if (system_time() >= nextRouteCheck) {
			// the media_server may have connected the mixer to us
			_RouteMixer(false);
			nextRouteCheck = system_time() + 2000000;
		}
		if (!link.IsOpen() && access(kDumpRequest, F_OK) == 0) {
			_DumpSession();
			continue;
		}

		bdaddr_t address;
		if (!BtAudio::ReadDevice(address)) {
			_SetState("no device set (btaudio use XX:XX:XX:XX:XX:XX)");
			for (int i = 0; i < 20 && !fQuit; i++)
				snooze(100000);
			continue;
		}
		if (system_time() < retry) {
			snooze(100000);
			continue;
		}

		char text[32];
		BtAudio::FormatAddress(address, text, sizeof(text));
		status_t status = link.Open(address);
		if (status == B_OK) {
			backoff = 5000000;
			pageBackoff = 8000000;
			char state[96];
			snprintf(state, sizeof(state), "streaming to %s", text);
			_SetState(state);
			_RouteMixer(true);
			_StreamSession(link);
			_RouteMixer(false);
			link.Close();
			_SetState("stream ended");
			retry = system_time() + 3000000;
			continue;
		}

		char state[128];
		if (status == EHOSTUNREACH || status == ENETUNREACH) {
			// no baseband connection (ENETUNREACH: none to that device at
			// all, so no route)
			// no baseband connection: ask for one, it pairs if need be
			status_t request = BtAudio::RequestConnection(address);
			snprintf(state, sizeof(state), "connecting to %s (%s)", text,
				strerror(request));
			_SetState(state);
			// bluetooth_server reads the headset's service records as soon
			// as the link is up, and the link goes down again when that
			// channel closes: open AVDTP while it is up, so try often
			// A channel request while the link is still pairing makes the
			// headset give up pairing: wait for encryption first.
			bigtime_t end = system_time() + 30000000;
			while (!fQuit && system_time() < end) {
				snooze(100000);
				if (!BtAudio::LinkEncrypted(address))
					continue;
				status = link.Open(address);
				if (status != EHOSTUNREACH && status != ENETUNREACH)
					break;
			}
			if (status == B_OK) {
				backoff = 5000000;
				pageBackoff = 8000000;
				snprintf(state, sizeof(state), "streaming to %s", text);
				_SetState(state);
				_RouteMixer(true);
				_StreamSession(link);
				_RouteMixer(false);
				link.Close();
				_SetState("stream ended");
				retry = system_time() + 3000000;
				continue;
			}
			if (status == EHOSTUNREACH || status == ENETUNREACH)
				snprintf(state, sizeof(state), "%s does not answer: is it on?",
					text);
			else {
				snprintf(state, sizeof(state), "%s: %s, retrying", text,
					strerror(status));
			}
			retry = system_time() + pageBackoff;
			if (pageBackoff < 20000000)
				pageBackoff += 4000000;
		} else {
			snprintf(state, sizeof(state), "%s: %s, retrying", text,
				strerror(status));
			retry = system_time() + backoff;
			if (backoff < 30000000)
				backoff *= 2;
		}
		_SetState(state);
	}
}


void
BtA2dpNode::_StreamSession(A2dpLink& link)
{
	SbcEncoder encoder;
	if (encoder.Init(link.Config()) != B_OK)
		return;

	size_t frameLength = encoder.FrameLength();
	int32 channels = encoder.Channels();
	size_t samples = encoder.SamplesPerFrame();
	size_t mtu = link.MediaMTU();
	size_t perPacket = (mtu - kRtpHeader - 1) / frameLength;
	if (perPacket > 15)
		perPacket = 15;
	if (perPacket < 1)
		perPacket = 1;

	uint8* packet = (uint8*)malloc(kRtpHeader + 1 + perPacket * frameLength);
	if (packet == NULL)
		return;
	int16 pcm[16 * 8 * 2];
	uint16 sequence = 0;
	uint32 timestamp = 0;

	fLock.Lock();
	fRingRead = 0;
	fRingFill = 0;
	fLock.Unlock();
	fStreaming = true;

	// Packets go out on the clock: at most kLead ahead of real time, so a
	// stall is never followed by a burst faster than the sink plays, and
	// audio that piled up while the link was stuck is dropped (kMaxQueue).
	const bigtime_t kLead = 40000;
	const bigtime_t kMaxQueue = 150000;
	uint32 rate = link.Config().frequency;
	size_t perPacketSamples = perPacket * samples;
	bigtime_t packetTime = (bigtime_t)perPacketSamples * 1000000 / rate;
	bigtime_t nextDue = -1;
	bigtime_t statsTime = system_time();
	uint32 sent = 0, dropped = 0, stalls = 0;
	bigtime_t worstSend = 0;
	bool starved = true;

	while (!fQuit) {
		if (!link.Poll(0))
			break;
		// without enough PCM, sleep until the mixer delivers some: the next
		// packet's due time may have passed already, waiting for it then
		// spun this thread (and the single CPU) until data came
		bigtime_t wait = 20000;
		if (!starved && nextDue >= 0) {
			bigtime_t untilDue = nextDue - kLead - system_time();
			if (untilDue < wait)
				wait = untilDue > 0 ? untilDue : 0;
		}
		if (wait > 0)
			acquire_sem_etc(fDataSem, 1, B_RELATIVE_TIMEOUT, wait);

		bigtime_t now = system_time();
		if (now - statsTime >= 10000000) {
			fLock.Lock();
			size_t fill = fRingFill;
			fLock.Unlock();
			TRACE("10 s: %u packets, %u dropped, %u stalls, worst send %d ms,"
				" queue %d ms, peak %d\n", (unsigned)sent, (unsigned)dropped,
				(unsigned)stalls, (int)(worstSend / 1000),
				(int)((bigtime_t)fill * 1000 / rate), (int)fPeak);
			fPeak = 0;
			sent = dropped = stalls = 0;
			worstSend = 0;
			statsTime = now;
		}

		while (!fQuit) {
			now = system_time();
			fLock.Lock();
			size_t maxFill = (size_t)(kMaxQueue * rate / 1000000);
			if (fRingFill > maxFill) {
				size_t drop = fRingFill - maxFill;
				fRingRead = (fRingRead + drop) % fRingFrames;
				fRingFill -= drop;
				dropped += drop;
			}
			bool enough = fRingFill >= perPacketSamples;
			fLock.Unlock();
			starved = !enough;
			if (!enough) {
				// nothing to send: the clock starts over with the next data
				if (nextDue >= 0 && now > nextDue + packetTime)
					nextDue = -1;
				break;
			}
			if (nextDue < 0)
				nextDue = now;
			else if (now < nextDue - kLead)
				break;
			else if (now > nextDue + kMaxQueue) {
				// the link was stuck: do not try to catch up
				stalls++;
				nextDue = now;
			}
			nextDue += packetTime;

			size_t offset = kRtpHeader + 1;
			for (size_t f = 0; f < perPacket; f++) {
				_TakeFrame(pcm, samples, channels);
				offset += encoder.Encode(pcm, packet + offset);
			}

			if (link.Suspended())
				continue;

			packet[0] = 0x80;		// RTP version 2
			packet[1] = 0x60;		// dynamic payload type 96
			packet[2] = sequence >> 8;
			packet[3] = sequence & 0xff;
			packet[4] = timestamp >> 24;
			packet[5] = (timestamp >> 16) & 0xff;
			packet[6] = (timestamp >> 8) & 0xff;
			packet[7] = timestamp & 0xff;
			packet[8] = packet[9] = packet[10] = 0;
			packet[11] = 1;			// SSRC
			packet[12] = perPacket;	// SBC payload header: frame count
			sequence++;
			timestamp += perPacket * samples;

			bigtime_t sendStart = system_time();
			status_t status = link.Send(packet, offset);
			bigtime_t sendTime = system_time() - sendStart;
			if (sendTime > worstSend)
				worstSend = sendTime;
			sent++;
			if (status == EMSGSIZE && perPacket > 1) {
				// the sink's MTU is smaller than assumed
				link.SetMediaMTU(offset - 1);
				perPacket--;
				TRACE("media MTU below %zu, %zu frames a packet\n", offset,
					perPacket);
			} else if (status != B_OK) {
				TRACE("send failed: %s\n", strerror(status));
				goto done;
			}
		}
	}

done:
	fStreaming = false;
	free(packet);
}


/*!	Takes \a samples PCM frames from the ring, as \a channels channels
	(stereo is mixed down for mono). False if there are not enough.
*/
bool
BtA2dpNode::_TakeFrame(int16* pcm, size_t samples, int32 channels)
{
	BAutolock _(fLock);
	if (fRingFill < samples)
		return false;
	for (size_t i = 0; i < samples; i++) {
		const int16* frame = fRing + fRingRead * 2;
		if (channels == 1)
			pcm[i] = (frame[0] + frame[1]) / 2;
		else {
			pcm[i * 2] = frame[0];
			pcm[i * 2 + 1] = frame[1];
		}
		fRingRead = (fRingRead + 1) % fRingFrames;
	}
	fRingFill -= samples;
	return true;
}


void
BtA2dpNode::_DumpSession()
{
	sbc_config config = { 44100, 16, 8, SBC_JOINT_STEREO, false, 53 };
	SbcEncoder encoder;
	FILE* file = fopen(kDumpFile, "wb");
	if (file == NULL || encoder.Init(config) != B_OK) {
		if (file != NULL)
			fclose(file);
		unlink(kDumpRequest);
		return;
	}
	_SetState("dumping 3 s of the mixer output");

	fLock.Lock();
	fRingRead = 0;
	fRingFill = 0;
	fLock.Unlock();
	fStreaming = true;

	size_t samples = encoder.SamplesPerFrame();
	size_t want = 3 * 44100 / samples;
	size_t frames = 0;
	int16 pcm[16 * 8 * 2];
	uint8 out[512];
	bigtime_t end = system_time() + 10000000;
	while (!fQuit && frames < want && system_time() < end) {
		if (!_TakeFrame(pcm, samples, encoder.Channels())) {
			acquire_sem_etc(fDataSem, 1, B_RELATIVE_TIMEOUT, 50000);
			continue;
		}
		fwrite(out, 1, encoder.Encode(pcm, out), file);
		frames++;
	}
	fStreaming = false;
	fclose(file);
	unlink(kDumpRequest);

	char state[96];
	snprintf(state, sizeof(state), "dumped %zu SBC frames to %s", frames,
		kDumpFile);
	_SetState(state);
}
