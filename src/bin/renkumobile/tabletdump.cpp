/* tabletdump: print the movements a tablet driver reports (bring-up) */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include <keyboard_mouse_driver.h>


int
main(int argc, char** argv)
{
	const char* path = argc > 1 ? argv[1] : "/dev/input/tablet/apple_touch/0";
	int fd = open(path, O_RDONLY);
	if (fd < 0) {
		perror(path);
		return 1;
	}
	int count = argc > 2 ? atoi(argv[2]) : 50;
	for (int i = 0; i < count; i++) {
		tablet_movement movement;
		if (ioctl(fd, MS_READ, &movement, sizeof(movement)) != 0) {
			perror("MS_READ");
			break;
		}
		printf("x %.3f y %.3f buttons %#x switches %#x clicks %d contact %d\n",
			movement.xpos, movement.ypos, (unsigned)movement.buttons,
			(unsigned)movement.switches, (int)movement.clicks,
			movement.has_contact);
		fflush(stdout);
	}
	close(fd);
	return 0;
}
