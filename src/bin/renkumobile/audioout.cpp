/*
 * audioout: lists the physical audio outputs, or makes one the default
 * (the media_server applies it on its next start).
 *
 *   audioout              list, '*' marks the default
 *   audioout NAME         make the output whose name contains NAME default
 */
#include <Application.h>
#include <MediaRoster.h>
#include <TimeSource.h>
#include <stdio.h>
#include <string.h>


int
main(int argc, char** argv)
{
	BApplication app("application/x-vnd.renku-audioout");
	status_t status;
	BMediaRoster* roster = BMediaRoster::Roster(&status);
	if (roster == NULL) {
		fprintf(stderr, "no media roster: %s\n", strerror(status));
		return 1;
	}

	media_format format;
	format.type = B_MEDIA_RAW_AUDIO;
	live_node_info nodes[32];
	int32 count = 32;
	status = roster->GetLiveNodes(nodes, &count, &format, NULL, NULL,
		B_BUFFER_CONSUMER | B_PHYSICAL_OUTPUT);
	if (status != B_OK) {
		fprintf(stderr, "cannot list outputs: %s\n", strerror(status));
		return 1;
	}

	if (argc >= 2 && strcmp(argv[1], "--clock") == 0) {
		// how fast the system time source runs against real time
		media_node node;
		BTimeSource* clock = NULL;
		if (roster->GetTimeSource(&node) == B_OK)
			clock = roster->MakeTimeSourceFor(node);
		if (clock == NULL) {
			fprintf(stderr, "no time source\n");
			return 1;
		}
		bigtime_t real0 = system_time(), perf0 = clock->Now();
		snooze(10000000);
		bigtime_t real1 = system_time(), perf1 = clock->Now();
		printf("time source %" B_PRId32 " (%s): %.4f x real time\n", node.node,
			clock->IsRunning() ? "running" : "stopped",
			(double)(perf1 - perf0) / (real1 - real0));
		clock->Release();
		return 0;
	}

	media_node current;
	bool hasCurrent = roster->GetAudioOutput(&current) == B_OK;
	for (int32 i = 0; i < count; i++) {
		bool isDefault = hasCurrent && nodes[i].node.node == current.node;
		if (argc < 2) {
			printf("%c %s\n", isDefault ? '*' : ' ', nodes[i].name);
			continue;
		}
		if (strstr(nodes[i].name, argv[1]) == NULL)
			continue;
		status = roster->SetAudioOutput(nodes[i].node);
		printf("%s: %s\n", nodes[i].name, strerror(status));
		return status == B_OK ? 0 : 1;
	}
	if (argc < 2) {
		media_node mixer;
		media_output output;
		int32 n = 0;
		if (roster->GetAudioMixer(&mixer) == B_OK
			&& roster->GetConnectedOutputsFor(mixer, &output, 1, &n) == B_OK
			&& n == 1) {
			const char* name = "?";
			for (int32 i = 0; i < count; i++) {
				if (nodes[i].node.port == output.destination.port)
					name = nodes[i].name;
			}
			printf("mixer -> %s (%.0f Hz)\n", name,
				output.format.u.raw_audio.frame_rate);
		} else
			printf("mixer -> nothing\n");
	}
	if (argc >= 2) {
		fprintf(stderr, "no output named like \"%s\"\n", argv[1]);
		return 1;
	}
	return 0;
}
