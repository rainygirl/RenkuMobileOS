/*
 * speakertest: plays a sine through a multi_audio device without the
 * media_server.
 *
 *   speakertest [SECONDS] [HZ] [DEVICE]
 */
#include <OS.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <hmulti_audio.h>


int
main(int argc, char** argv)
{
	double seconds = argc > 1 ? atof(argv[1]) : 3;
	double hz = argc > 2 ? atof(argv[2]) : 1000;
	const char* path = argc > 3 ? argv[3] : "/dev/audio/hmulti/apple_speaker/1";

	int fd = open(path, O_RDWR);
	if (fd < 0) {
		perror(path);
		return 1;
	}

	multi_channel_info channels[8];
	multi_description description;
	memset(&description, 0, sizeof(description));
	description.info_size = sizeof(description);
	description.request_channel_count = 8;
	description.channels = channels;
	if (ioctl(fd, B_MULTI_GET_DESCRIPTION, &description, sizeof(description))
			!= 0) {
		perror("get description");
		return 1;
	}
	printf("%s: %s, %d out\n", path, description.friendly_name,
		(int)description.output_channel_count);

	buffer_desc playback[8][2];
	buffer_desc* playbackList[8];
	for (int i = 0; i < 8; i++)
		playbackList[i] = playback[i];
	multi_buffer_list list;
	memset(&list, 0, sizeof(list));
	list.info_size = sizeof(list);
	list.request_playback_buffers = 2;
	list.request_playback_channels = 2;
	list.playback_buffers = playbackList;
	if (ioctl(fd, B_MULTI_GET_BUFFERS, &list, sizeof(list)) != 0) {
		perror("get buffers");
		return 1;
	}
	int frames = list.return_playback_buffer_size;
	int count = list.return_playback_buffers;
	printf("%d buffers of %d frames\n", count, frames);

	multi_buffer_info info;
	memset(&info, 0, sizeof(info));
	info.info_size = sizeof(info);
	double phase = 0, step = 2 * M_PI * hz / 48000;
	bigtime_t end = system_time() + (bigtime_t)(seconds * 1000000);
	int exchanges = 0;
	int64 lastFrames = 0;
	bigtime_t lastTime = 0;
	while (system_time() < end) {
		if (ioctl(fd, B_MULTI_BUFFER_EXCHANGE, &info, sizeof(info)) != 0) {
			perror("buffer exchange");
			break;
		}
		// fill the buffer before the one being played
		int cycle = (info.playback_buffer_cycle + count - 1) % count;
		for (int f = 0; f < frames; f++) {
			int16 sample = (int16)(8000 * sin(phase));
			phase += step;
			for (int c = 0; c < 2; c++) {
				*(int16*)(playback[cycle][c].base
					+ f * playback[cycle][c].stride) = sample;
			}
		}
		if (++exchanges == 1) {
			lastFrames = info.played_frames_count;
			lastTime = info.played_real_time;
		}
	}
	if (exchanges > 1 && info.played_real_time > lastTime) {
		printf("%d exchanges, %.0f frames/s\n", exchanges,
			(info.played_frames_count - lastFrames) * 1e6
				/ (info.played_real_time - lastTime));
	}
	ioctl(fd, B_MULTI_BUFFER_FORCE_STOP, NULL, 0);
	close(fd);
	return 0;
}
