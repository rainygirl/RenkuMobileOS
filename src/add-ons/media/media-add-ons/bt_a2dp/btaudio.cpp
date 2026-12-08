/*
 * RenkuMobileOS: btaudio, picks the Bluetooth audio device that the
 * bt_a2dp media add-on streams the system sound to.
 *
 *   btaudio scan [seconds]  inquiry: lists devices in pairing mode, then
 *                           "name ADDRESS NAME" lines
 *   btaudio use ADDRESS     sound goes to this device (connects and pairs)
 *   btaudio forget          back to no Bluetooth output
 *   btaudio status          the device and the stream state
 *   btaudio tone [seconds]  plays a 440 Hz test tone through the system mixer
 *
 * Distributed under the terms of the MIT License.
 */


#include <Application.h>
#include <ObjectList.h>
#include <SoundPlayer.h>

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <bluetooth/DeviceClass.h>
#include <bluetooth/DiscoveryAgent.h>
#include <bluetooth/DiscoveryListener.h>
#include <bluetooth/LocalDevice.h>
#include <bluetooth/RemoteDevice.h>

#include "BtAudioDevice.h"


struct Found {
	bdaddr_t		address;
	uint32			record;
	RemoteDevice*	device;		// owned by the listener
};


class ScanListener : public DiscoveryListener {
public:
	BObjectList<Found, true>	fFound;

	virtual void DeviceDiscovered(RemoteDevice* device, DeviceClass cod)
	{
		bdaddr_t address = device->GetBluetoothAddress();
		for (int32 i = 0; i < fFound.CountItems(); i++) {
			if (memcmp(&fFound.ItemAt(i)->address, &address,
					sizeof(address)) == 0)
				return;
		}
		Found* found = new Found;
		found->address = address;
		found->record = cod.Record();
		found->device = device;
		fFound.AddItem(found);

		char text[32];
		BtAudio::FormatAddress(address, text, sizeof(text));
		// major class 4: audio/video
		printf("%s  class %06" B_PRIx32 "%s\n", text, cod.Record(),
			cod.MajorDeviceClass() == 4 ? "  audio" : "");
		fflush(stdout);
	}

	virtual void InquiryCompleted(int discType)
	{
	}
};


static int
scan(int seconds)
{
	LocalDevice* local = LocalDevice::GetLocalDevice();
	if (local == NULL) {
		fprintf(stderr, "btaudio: no Bluetooth controller (is "
			"bluetooth_server running?)\n");
		return 1;
	}
	ScanListener* listener = new ScanListener;
	// DiscoveryListener's constructor may already run the looper
	if (listener->Thread() < 0)
		listener->Run();

	// inquiry length is in units of 1.28 s
	int length = (seconds * 100 + 127) / 128;
	if (length < 1)
		length = 1;
	// the listener is the reply handler: its looper has to be locked
	listener->Lock();
	status_t status = local->GetDiscoveryAgent()->StartInquiry(BT_GIAC,
		listener, length);
	listener->Unlock();
	if (status != B_OK) {
		fprintf(stderr, "btaudio: inquiry: %s\n", strerror(status));
		return 1;
	}
	printf("scanning %d s; put the headphones or speaker in pairing mode\n",
		seconds);
	fflush(stdout);
	// the end of the inquiry is not reported reliably: wait it out
	snooze((bigtime_t)length * 1280000 + 1000000);
	local->GetDiscoveryAgent()->CancelInquiry(listener);
	if (listener->fFound.CountItems() == 0) {
		printf("nothing found\n");
		return 0;
	}

	// names: one remote name request each, after the inquiry
	for (int32 i = 0; i < listener->fFound.CountItems(); i++) {
		Found* found = listener->fFound.ItemAt(i);
		BString name = found->device->GetFriendlyName(true);
		// a failed name request comes back as "#CommandFailed#..."
		if (name.Length() == 0 || name[0] == '#')
			continue;
		char text[32];
		BtAudio::FormatAddress(found->address, text, sizeof(text));
		printf("name %s %s\n", text, name.String());
		fflush(stdout);
	}
	return 0;
}


static int
status()
{
	bdaddr_t address;
	if (BtAudio::ReadDevice(address)) {
		char text[32];
		BtAudio::FormatAddress(address, text, sizeof(text));
		printf("device: %s\n", text);
	} else
		printf("device: none\n");

	FILE* file = fopen("/tmp/bt_audio.state", "r");
	char line[256];
	if (file != NULL && fgets(line, sizeof(line), file) != NULL)
		printf("state: %s", line);
	else
		printf("state: unknown (bt_a2dp.media_addon not running)\n");
	if (file != NULL)
		fclose(file);
	return 0;
}


static void
play_tone(void* cookie, void* buffer, size_t size,
	const media_raw_audio_format& format)
{
	// the mixer's default format: float, interleaved
	double* phase = (double*)cookie;
	float* samples = (float*)buffer;
	size_t frames = size / sizeof(float) / format.channel_count;
	for (size_t i = 0; i < frames; i++) {
		float value = 0.3f * sinf(*phase);
		*phase += 2 * M_PI * 440 / format.frame_rate;
		if (*phase > 2 * M_PI)
			*phase -= 2 * M_PI;
		for (uint32 c = 0; c < format.channel_count; c++)
			samples[i * format.channel_count + c] = value;
	}
}


static int
tone(int seconds)
{
	media_raw_audio_format format = media_raw_audio_format::wildcard;
	format.format = media_raw_audio_format::B_AUDIO_FLOAT;
	format.channel_count = 2;
	format.byte_order = B_MEDIA_HOST_ENDIAN;
	double phase = 0;
	BSoundPlayer player(&format, "btaudio tone", play_tone, NULL, &phase);
	if (player.InitCheck() != B_OK) {
		fprintf(stderr, "btaudio: no sound: %s\n",
			strerror(player.InitCheck()));
		return 1;
	}
	player.Start();
	player.SetHasData(true);
	printf("440 Hz for %d s\n", seconds);
	fflush(stdout);
	snooze((bigtime_t)seconds * 1000000);
	player.Stop();
	return 0;
}


static void
usage()
{
	fprintf(stderr, "usage: btaudio scan [seconds]\n"
		"       btaudio use XX:XX:XX:XX:XX:XX\n"
		"       btaudio forget\n"
		"       btaudio status\n"
		"       btaudio tone [seconds]\n");
}


int
main(int argc, char** argv)
{
	if (argc < 2) {
		usage();
		return 1;
	}

	BApplication app("application/x-vnd.RenkuMobile-btaudio");

	if (strcmp(argv[1], "scan") == 0)
		return scan(argc > 2 ? atoi(argv[2]) : 10);
	if (strcmp(argv[1], "status") == 0)
		return status();
	if (strcmp(argv[1], "tone") == 0)
		return tone(argc > 2 ? atoi(argv[2]) : 3);
	if (strcmp(argv[1], "dump") == 0) {
		// debugging: the media add-on writes 3 s of SBC to /tmp/bt_audio.sbc
		FILE* file = fopen("/tmp/bt_audio.dump", "w");
		if (file != NULL)
			fclose(file);
		return 0;
	}
	if (strcmp(argv[1], "connect") == 0) {
		// debugging: ask bluetooth_server for the baseband connection the
		// media add-on would ask for
		bdaddr_t address;
		if (!BtAudio::ReadDevice(address)) {
			printf("no device set\n");
			return 1;
		}
		status_t status = BtAudio::RequestConnection(address);
		printf("connection request: %s\n", strerror(status));
		return status == B_OK ? 0 : 1;
	}
	if (strcmp(argv[1], "forget") == 0) {
		BtAudio::WriteDevice(NULL);
		printf("no Bluetooth audio device\n");
		return 0;
	}
	if (strcmp(argv[1], "use") == 0 && argc > 2) {
		bdaddr_t address;
		if (!BtAudio::ParseAddress(argv[2], address)) {
			usage();
			return 1;
		}
		status_t status = BtAudio::WriteDevice(&address);
		if (status != B_OK) {
			fprintf(stderr, "btaudio: settings: %s\n", strerror(status));
			return 1;
		}
		// the bt_a2dp media add-on connects (and pairs) by itself: a second
		// connection request from here would collide with its own
		printf("sound goes to %s; the media add-on connects to it\n",
			argv[2]);
		printf("check with: btaudio status\n");
		return 0;
	}
	usage();
	return 1;
}
