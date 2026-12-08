/*
 * RenkuMobileOS: settimezone ZONE (e.g. Asia/Seoul)
 *
 * Writes the zone to ~/config/settings/Time settings, where the launch
 * daemon picks it up at boot, and hands it to the kernel right away.
 */

#include <stdio.h>
#include <string.h>

#include <File.h>
#include <FindDirectory.h>
#include <Message.h>
#include <Path.h>
#include <TimeZone.h>

#include <syscalls.h>


int
main(int argc, char** argv)
{
	if (argc != 2) {
		fprintf(stderr, "usage: settimezone ZONE (e.g. Asia/Seoul)\n");
		return 1;
	}

	BTimeZone zone(argv[1]);
	if (zone.InitCheck() != B_OK || zone.ID() != argv[1]) {
		fprintf(stderr, "settimezone: unknown zone %s (%s, \"%s\")\n",
			argv[1], strerror(zone.InitCheck()), zone.ID().String());
		return 1;
	}

	BPath path;
	if (find_directory(B_USER_SETTINGS_DIRECTORY, &path) != B_OK
		|| path.Append("Time settings") != B_OK) {
		fprintf(stderr, "settimezone: no settings directory\n");
		return 1;
	}
	BMessage settings;
	BFile file(path.Path(), B_READ_ONLY);
	if (file.InitCheck() == B_OK)
		settings.Unflatten(&file);
	settings.RemoveName("timezone");
	settings.AddString("timezone", argv[1]);

	file.SetTo(path.Path(), B_WRITE_ONLY | B_CREATE_FILE | B_ERASE_FILE);
	if (file.InitCheck() != B_OK || settings.Flatten(&file) != B_OK) {
		fprintf(stderr, "settimezone: cannot write %s\n", path.Path());
		return 1;
	}

	_kern_set_timezone(zone.OffsetFromGMT(), argv[1], zone.ID().Length());
	printf("timezone %s, %+d seconds from GMT\n", argv[1],
		(int)zone.OffsetFromGMT());
	return 0;
}
