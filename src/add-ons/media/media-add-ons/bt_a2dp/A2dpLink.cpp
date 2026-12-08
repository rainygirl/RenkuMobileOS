/*
 * RenkuMobileOS: A2DP source side of one link to a sink.
 *
 * AVDTP signaling and the media channel are both L2CAP channels on PSM 0x19.
 * The source is the initiator: discover the sink's stream end points, take
 * a free audio sink one, read its capabilities, configure it for SBC, open
 * it, connect the media channel and start. Media packets are an RTP header,
 * the one byte SBC payload header and whole SBC frames (A2DP 4.3.4).
 *
 * Distributed under the terms of the MIT License.
 */


#include "A2dpLink.h"

#include <OS.h>

#include <errno.h>
#include <poll.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <syslog.h>
#include <unistd.h>

#include <bluetooth/L2CAP/btL2CAP.h>


#define TRACE(x...) syslog(LOG_INFO, "bt_a2dp: " x)


static const uint16 kAvdtpPsm = 0x19;
static const uint8 kOwnSeid = 1;
static const bigtime_t kReplyTimeout = 4000000;

// AVDTP signal identifiers
enum {
	AVDTP_DISCOVER = 0x01,
	AVDTP_GET_CAPABILITIES = 0x02,
	AVDTP_SET_CONFIGURATION = 0x03,
	AVDTP_GET_CONFIGURATION = 0x04,
	AVDTP_RECONFIGURE = 0x05,
	AVDTP_OPEN = 0x06,
	AVDTP_START = 0x07,
	AVDTP_CLOSE = 0x08,
	AVDTP_SUSPEND = 0x09,
	AVDTP_ABORT = 0x0a,
	AVDTP_SECURITY_CONTROL = 0x0b,
	AVDTP_GET_ALL_CAPABILITIES = 0x0c,
	AVDTP_DELAY_REPORT = 0x0d
};

// message types (low two bits of the first header byte)
enum {
	AVDTP_COMMAND = 0,
	AVDTP_GENERAL_REJECT = 1,
	AVDTP_ACCEPT = 2,
	AVDTP_REJECT = 3
};

// service categories
enum {
	AVDTP_MEDIA_TRANSPORT = 0x01,
	AVDTP_MEDIA_CODEC = 0x07
};

static const uint8 kAudio = 0x00;
static const uint8 kCodecSbc = 0x00;
static const uint8 kNotSupportedCommand = 0x19;

// what this source can encode: 44.1 kHz, all modes, 16 blocks, 8 subbands,
// loudness, bitpool 2..53
static const uint8 kOwnCodec[4] = { 0x20 | 0x0f, 0x10 | 0x04 | 0x01, 2, 53 };


A2dpLink::A2dpLink()
	:
	fSignal(-1),
	fMedia(-1),
	fLabel(0),
	fRemoteSeid(0),
	fSuspended(false),
	fMediaMTU(672)
{
	memset(&fConfig, 0, sizeof(fConfig));
	memset(fCodec, 0, sizeof(fCodec));
}


A2dpLink::~A2dpLink()
{
	Close();
}


int
A2dpLink::_Connect(const bdaddr_t& address)
{
	int fd = socket(PF_BLUETOOTH, SOCK_SEQPACKET, BLUETOOTH_PROTO_L2CAP);
	// Haiku's error codes are negative, file descriptors are not
	if (fd < 0) {
		int error = errno;
		TRACE("L2CAP socket: %s\n", strerror(error));
		return error;
	}

	// connect() waits for the channel as long as the send timeout says;
	// a first connection pairs before the channel opens, which takes a
	// while (the headset answers "pending" until then)
	struct timeval timeout = { 40, 0 };
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
	// and close() waits for the disconnection response as long as the
	// receive timeout says: without one, a channel the headset never
	// answered for keeps close() (and this thread) waiting forever
	struct timeval closeTimeout = { 5, 0 };
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &closeTimeout,
		sizeof(closeTimeout));

	struct sockaddr_l2cap remote;
	memset(&remote, 0, sizeof(remote));
	remote.l2cap_len = sizeof(remote);
	remote.l2cap_family = PF_BLUETOOTH;
	remote.l2cap_psm = kAvdtpPsm;
	remote.l2cap_bdaddr = address;
	if (connect(fd, (struct sockaddr*)&remote, sizeof(remote)) < 0) {
		int error = errno;
		if (error != EHOSTUNREACH && error != ENETUNREACH)
			TRACE("L2CAP connect: %s\n", strerror(error));
		close(fd);
		return error;
	}
	return fd;
}


status_t
A2dpLink::Open(const bdaddr_t& address)
{
	Close();

	int fd = _Connect(address);
	if (fd < 0)
		return fd;
	fSignal = fd;

	// discover: two bytes per stream end point
	uint8 reply[256];
	size_t length = sizeof(reply);
	status_t status = _Command(AVDTP_DISCOVER, NULL, 0, reply, &length);
	if (status != B_OK) {
		TRACE("discover failed: %s\n", strerror(status));
		Close();
		return status;
	}

	uint8 seids[32];
	int32 count = 0;
	for (size_t i = 0; i + 1 < length && count < 32; i += 2) {
		uint8 seid = reply[i] >> 2;
		bool inUse = (reply[i] & 0x02) != 0;
		uint8 mediaType = reply[i + 1] >> 4;
		bool sink = (reply[i + 1] & 0x08) != 0;
		TRACE("end point %u: media %u, %s%s\n", seid, mediaType,
			sink ? "sink" : "source", inUse ? ", in use" : "");
		if (!inUse && sink && mediaType == kAudio)
			seids[count++] = seid;
	}

	// the first audio sink end point that does SBC
	status = B_NOT_SUPPORTED;
	for (int32 i = 0; i < count; i++) {
		uint8 seid = seids[i] << 2;
		length = sizeof(reply);
		if (_Command(AVDTP_GET_CAPABILITIES, &seid, 1, reply, &length)
				!= B_OK)
			continue;
		if (_ChooseConfig(reply, length, fCodec) == B_OK) {
			fRemoteSeid = seids[i];
			status = B_OK;
			break;
		}
	}
	if (status != B_OK) {
		TRACE("no SBC sink end point\n");
		Close();
		return status;
	}

	uint8 configuration[] = {
		(uint8)(fRemoteSeid << 2), (uint8)(kOwnSeid << 2),
		AVDTP_MEDIA_TRANSPORT, 0,
		AVDTP_MEDIA_CODEC, 6, kAudio << 4, kCodecSbc,
		fCodec[0], fCodec[1], fCodec[2], fCodec[3]
	};
	length = sizeof(reply);
	status = _Command(AVDTP_SET_CONFIGURATION, configuration,
		sizeof(configuration), reply, &length);
	if (status != B_OK) {
		TRACE("set configuration failed: %s\n", strerror(status));
		Close();
		return status;
	}

	uint8 seid = fRemoteSeid << 2;
	length = sizeof(reply);
	status = _Command(AVDTP_OPEN, &seid, 1, reply, &length);
	if (status != B_OK) {
		TRACE("open failed: %s\n", strerror(status));
		Close();
		return status;
	}

	fd = _Connect(address);
	if (fd < 0) {
		TRACE("media channel: %s\n", strerror(fd));
		Close();
		return fd;
	}
	fMedia = fd;

	length = sizeof(reply);
	status = _Command(AVDTP_START, &seid, 1, reply, &length);
	if (status != B_OK) {
		TRACE("start failed: %s\n", strerror(status));
		Close();
		return status;
	}
	fSuspended = false;

	TRACE("streaming: %u Hz, mode %u, bitpool %u, end point %u\n",
		(unsigned)fConfig.frequency, fConfig.channelMode, fConfig.bitpool,
		fRemoteSeid);
	return B_OK;
}


void
A2dpLink::Close()
{
	if (fSignal >= 0 && fMedia >= 0) {
		uint8 seid = fRemoteSeid << 2;
		uint8 reply[16];
		size_t length = sizeof(reply);
		if (_Command(AVDTP_CLOSE, &seid, 1, reply, &length) != B_OK) {
			length = sizeof(reply);
			_Command(AVDTP_ABORT, &seid, 1, reply, &length);
		}
	}
	if (fMedia >= 0)
		close(fMedia);
	if (fSignal >= 0)
		close(fSignal);
	fMedia = -1;
	fSignal = -1;
}


status_t
A2dpLink::Send(const void* data, size_t length)
{
	if (fMedia < 0)
		return B_NOT_INITIALIZED;
	// the L2CAP send queue can be full for a moment
	for (int i = 0; i < 20; i++) {
		if (send(fMedia, data, length, 0) >= 0)
			return B_OK;
		if (errno != ENOBUFS && errno != EAGAIN && errno != EWOULDBLOCK)
			return errno;
		snooze(2000);
	}
	return ENOBUFS;
}


bool
A2dpLink::Poll(bigtime_t timeout)
{
	if (fSignal < 0)
		return false;
	struct pollfd fds = { fSignal, POLLIN, 0 };
	if (poll(&fds, 1, timeout / 1000) <= 0)
		return true;
	if ((fds.revents & (POLLHUP | POLLERR)) != 0)
		return false;
	uint8 packet[256];
	ssize_t length = recv(fSignal, packet, sizeof(packet), 0);
	if (length <= 0)
		return false;
	return _HandleIncoming(packet, length);
}


/*!	Sends a command and waits for its response. Commands from the sink in
	between are answered. On acceptance, the response parameters (after the
	two header bytes) go to \a reply.
*/
status_t
A2dpLink::_Command(uint8 signal, const uint8* data, size_t length,
	uint8* reply, size_t* replyLength)
{
	uint8 label = fLabel;
	fLabel = (fLabel + 1) & 0x0f;

	uint8 packet[64];
	if (length + 2 > sizeof(packet))
		return B_BAD_VALUE;
	packet[0] = (label << 4) | AVDTP_COMMAND;
	packet[1] = signal;
	if (length > 0)
		memcpy(packet + 2, data, length);
	if (send(fSignal, packet, length + 2, 0) < 0)
		return errno;

	bigtime_t end = system_time() + kReplyTimeout;
	while (system_time() < end) {
		struct pollfd fds = { fSignal, POLLIN, 0 };
		int timeout = (end - system_time()) / 1000;
		if (poll(&fds, 1, timeout > 0 ? timeout : 0) <= 0)
			continue;
		uint8 incoming[512];
		ssize_t got = recv(fSignal, incoming, sizeof(incoming), 0);
		if (got < 0)
			return errno;
		if (got < 2)
			continue;
		uint8 type = incoming[0] & 0x03;
		if (type == AVDTP_COMMAND) {
			if (!_HandleIncoming(incoming, got))
				return B_CANCELED;
			continue;
		}
		if ((incoming[0] >> 4) != label || (incoming[1] & 0x3f) != signal)
			continue;
		if ((incoming[0] & 0x0c) != 0) {
			// fragmented responses don't come for what is asked here
			return B_BAD_DATA;
		}
		if (type != AVDTP_ACCEPT) {
			TRACE("signal %#x rejected (%u, error %#x)\n", signal, type,
				got > 2 ? incoming[got - 1] : 0);
			return B_NOT_ALLOWED;
		}
		size_t size = got - 2;
		if (size > *replyLength)
			size = *replyLength;
		memcpy(reply, incoming + 2, size);
		*replyLength = size;
		return B_OK;
	}
	return B_TIMED_OUT;
}


void
A2dpLink::_Respond(uint8 label, uint8 signal, uint8 type, const uint8* data,
	size_t length)
{
	uint8 packet[64];
	if (length + 2 > sizeof(packet))
		return;
	packet[0] = (label << 4) | type;
	packet[1] = signal;
	if (length > 0)
		memcpy(packet + 2, data, length);
	send(fSignal, packet, length + 2, 0);
}


/*!	Answers a command of the sink. Returns false when the sink ends the
	stream.
*/
bool
A2dpLink::_HandleIncoming(const uint8* packet, size_t length)
{
	if (length < 2 || (packet[0] & 0x03) != AVDTP_COMMAND)
		return true;
	uint8 label = packet[0] >> 4;
	uint8 signal = packet[1] & 0x3f;

	switch (signal) {
		case AVDTP_DISCOVER:
		{
			// one audio source end point, in use once configured
			uint8 sep[2] = { (uint8)((kOwnSeid << 2)
				| (fMedia >= 0 ? 0x02 : 0)), kAudio << 4 };
			_Respond(label, signal, AVDTP_ACCEPT, sep, sizeof(sep));
			return true;
		}
		case AVDTP_GET_CAPABILITIES:
		case AVDTP_GET_ALL_CAPABILITIES:
		{
			uint8 caps[] = { AVDTP_MEDIA_TRANSPORT, 0, AVDTP_MEDIA_CODEC, 6,
				kAudio << 4, kCodecSbc, kOwnCodec[0], kOwnCodec[1],
				kOwnCodec[2], kOwnCodec[3] };
			_Respond(label, signal, AVDTP_ACCEPT, caps, sizeof(caps));
			return true;
		}
		case AVDTP_GET_CONFIGURATION:
		{
			uint8 caps[] = { AVDTP_MEDIA_TRANSPORT, 0, AVDTP_MEDIA_CODEC, 6,
				kAudio << 4, kCodecSbc, fCodec[0], fCodec[1], fCodec[2],
				fCodec[3] };
			_Respond(label, signal, AVDTP_ACCEPT, caps, sizeof(caps));
			return true;
		}
		case AVDTP_DELAY_REPORT:
			_Respond(label, signal, AVDTP_ACCEPT, NULL, 0);
			return true;
		case AVDTP_START:
			fSuspended = false;
			_Respond(label, signal, AVDTP_ACCEPT, NULL, 0);
			return true;
		case AVDTP_SUSPEND:
			fSuspended = true;
			_Respond(label, signal, AVDTP_ACCEPT, NULL, 0);
			TRACE("sink suspended the stream\n");
			return true;
		case AVDTP_CLOSE:
		case AVDTP_ABORT:
			_Respond(label, signal, AVDTP_ACCEPT, NULL, 0);
			TRACE("sink closed the stream (%#x)\n", signal);
			// the channels go away with the sink: no CLOSE of our own
			if (fMedia >= 0)
				close(fMedia);
			fMedia = -1;
			return false;
		default:
		{
			uint8 error = kNotSupportedCommand;
			if (signal == 0 || signal > AVDTP_DELAY_REPORT)
				_Respond(label, signal, AVDTP_GENERAL_REJECT, NULL, 0);
			else
				_Respond(label, signal, AVDTP_REJECT, &error, 1);
			return true;
		}
	}
}


/*!	Picks SBC settings from the sink's capabilities: 44.1 kHz, joint stereo
	if it can (else stereo, dual channel, mono), 16 blocks, 8 subbands,
	loudness, and the high quality bitpool (53) or the sink's maximum.
*/
status_t
A2dpLink::_ChooseConfig(const uint8* capabilities, size_t length,
	uint8 codec[4])
{
	const uint8* sbc = NULL;
	for (size_t i = 0; i + 2 <= length; ) {
		uint8 category = capabilities[i];
		uint8 size = capabilities[i + 1];
		if (i + 2 + size > length)
			break;
		const uint8* info = capabilities + i + 2;
		if (category == AVDTP_MEDIA_CODEC && size >= 6
			&& (info[0] >> 4) == kAudio && info[1] == kCodecSbc)
			sbc = info + 2;
		i += 2 + size;
	}
	if (sbc == NULL)
		return B_NOT_SUPPORTED;

	TRACE("sink SBC: %02x %02x bitpool %u..%u\n", sbc[0], sbc[1], sbc[2],
		sbc[3]);
	if ((sbc[0] & 0x20) == 0 || (sbc[1] & 0x10) == 0 || (sbc[1] & 0x04) == 0
		|| (sbc[1] & 0x01) == 0)
		return B_NOT_SUPPORTED;

	uint8 mode;
	uint8 modeBit;
	if ((sbc[0] & 0x01) != 0) {
		mode = SBC_JOINT_STEREO;
		modeBit = 0x01;
	} else if ((sbc[0] & 0x02) != 0) {
		mode = SBC_STEREO;
		modeBit = 0x02;
	} else if ((sbc[0] & 0x04) != 0) {
		mode = SBC_DUAL_CHANNEL;
		modeBit = 0x04;
	} else {
		mode = SBC_MONO;
		modeBit = 0x08;
	}

	uint8 minBitpool = sbc[2] < 2 ? 2 : sbc[2];
	// medium quality (about 230 kbit/s at 44.1 kHz): the phone's Bluetooth
	// shares its radio with Wi-Fi, and at the high quality bitpool (53)
	// the controller flushed packets it could not get out in time while
	// an internet radio stream came in
	uint8 bitpool = mode == SBC_MONO || mode == SBC_DUAL_CHANNEL ? 19 : 35;
	if (bitpool > sbc[3])
		bitpool = sbc[3];
	if (bitpool < minBitpool)
		return B_NOT_SUPPORTED;

	codec[0] = 0x20 | modeBit;
	codec[1] = 0x10 | 0x04 | 0x01;
	codec[2] = minBitpool;
	codec[3] = bitpool;

	fConfig.frequency = 44100;
	fConfig.blocks = 16;
	fConfig.subbands = 8;
	fConfig.channelMode = mode;
	fConfig.snr = false;
	fConfig.bitpool = bitpool;
	return B_OK;
}
