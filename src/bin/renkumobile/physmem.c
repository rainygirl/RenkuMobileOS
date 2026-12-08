/*
 * physmem: read or write physical memory on RenkuMobileOS
 * for hardware bring-up over SSH.
 *
 *   physmem read ADDR LEN        raw bytes to stdout (normal memory)
 *   physmem r32 ADDR [COUNT]     32-bit device register reads
 *   physmem w32 ADDR VALUE       32-bit device register write
 *   physmem gid HEX               AES-256-CBC decrypt with the GID key
 *   physmem spmi SID ADDR LEN     PMU registers over SPMI, raw to stdout
 *   physmem spmiw SID ADDR BYTE   write one PMU register over SPMI
 *
 * Memory goes through /dev/misc/mem, registers through /dev/misc/rmos_mmio
 * (mapped as device memory).
 *
 * A register that is powered down answers with an SError, which is a kernel
 * panic: read the power state first.
 */
#include <Drivers.h>
#include <OS.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "rmos_mmio.h"

static int
mmio(int op, uint64 address, uint32* value)
{
	static int fd = -1;
	if (fd < 0)
		fd = open("/dev/misc/rmos_mmio", O_RDWR);
	if (fd < 0) {
		perror("/dev/misc/rmos_mmio");
		exit(1);
	}
	rmos_mmio_args args = { address, *value };
	if (ioctl(fd, op, &args, sizeof(args)) != 0) {
		fprintf(stderr, "%#llx: %s\n", (unsigned long long)address,
			strerror(errno));
		exit(1);
	}
	*value = args.value;
	return 0;
}


/*!	Apple SPMI controller (t8015: 0x235180700): command word is opcode,
	slave id << 8, register << 16, (length - 1) in the low bits, bit 15
	set; replies come back through the response FIFO, a status word first.
*/
static const uint64 kSpmiBase = 0x235180700ULL;


static void
spmi_read(uint32 sid, uint32 reg, uint8* buffer, uint32 length)
{
	uint32 command = 0x38 | (sid << 8) | (reg << 16) | (length - 1)
		| (1u << 15);	// extended register read long
	mmio(RMOS_MMIO_WRITE32, kSpmiBase + 4, &command);
	uint32 status = 0;
	for (int i = 0; ; i++) {
		mmio(RMOS_MMIO_READ32, kSpmiBase, &status);
		if ((status & (1u << 24)) == 0)
			break;
		if (i > 1000) {
			fprintf(stderr, "spmi: no reply at %#x\n", reg);
			exit(1);
		}
	}
	uint32 word;
	mmio(RMOS_MMIO_READ32, kSpmiBase + 8, &word);	// reply status
	for (uint32 done = 0; done < length; done += 4) {
		mmio(RMOS_MMIO_READ32, kSpmiBase + 8, &word);
		for (uint32 i = 0; i < 4 && done + i < length; i++)
			buffer[done + i] = word >> (8 * i);
	}
}


static void
spmi_write(uint32 sid, uint32 reg, uint8 value)
{
	uint32 command = 0x30 | (sid << 8) | (reg << 16) | (1u << 15);
		// extended register write long, one byte
	mmio(RMOS_MMIO_WRITE32, kSpmiBase + 4, &command);
	uint32 data = value;
	mmio(RMOS_MMIO_WRITE32, kSpmiBase + 4, &data);
	uint32 status = 0;
	for (int i = 0; ; i++) {
		mmio(RMOS_MMIO_READ32, kSpmiBase, &status);
		if ((status & (1u << 24)) == 0)
			break;
		if (i > 1000) {
			fprintf(stderr, "spmi: no reply to write at %#x\n", reg);
			exit(1);
		}
	}
	uint32 reply;
	mmio(RMOS_MMIO_READ32, kSpmiBase + 8, &reply);
}


int
main(int argc, char** argv)
{
	if (argc < 3) {
		fprintf(stderr, "usage: physmem read ADDR LEN | r32 ADDR [COUNT]"
			" | w32 ADDR VALUE\n");
		return 1;
	}
	uint64 address = strtoull(argv[2], NULL, 0);
	if (strcmp(argv[1], "read") == 0 && argc == 4) {
		size_t length = strtoull(argv[3], NULL, 0);
		int fd = open("/dev/misc/mem", O_RDONLY);
		if (fd < 0) {
			perror("/dev/misc/mem");
			return 1;
		}
		char buffer[16384];
		while (length > 0) {
			size_t chunk = length > sizeof(buffer) ? sizeof(buffer) : length;
			ssize_t done = pread(fd, buffer, chunk, address);
			if (done <= 0) {
				perror("read");
				return 1;
			}
			fwrite(buffer, 1, done, stdout);
			address += done;
			length -= done;
		}
	} else if (strcmp(argv[1], "r32") == 0) {
		int count = argc > 3 ? atoi(argv[3]) : 1;
		for (int i = 0; i < count; i++) {
			uint32 value = 0;
			mmio(RMOS_MMIO_READ32, address + i * 4, &value);
			printf("%#llx: %#010x\n", (unsigned long long)address + i * 4,
				value);
		}
	} else if (strcmp(argv[1], "w32") == 0 && argc == 4) {
		uint32 value = strtoul(argv[3], NULL, 0);
		mmio(RMOS_MMIO_WRITE32, address, &value);
		printf("%#llx: %#010x\n", (unsigned long long)address, value);
	} else if (strcmp(argv[1], "gid") == 0 && argc == 3) {
		rmos_aes_args args;
		memset(&args, 0, sizeof(args));
		const char* hex = argv[2];
		size_t digits = strlen(hex);
		if (digits % 32 != 0 || digits / 2 > sizeof(args.data)) {
			fprintf(stderr, "gid: 16 to 64 bytes in hex, whole blocks\n");
			return 1;
		}
		args.length = digits / 2;
		for (uint32 i = 0; i < args.length; i++) {
			unsigned int byte;
			sscanf(hex + 2 * i, "%2x", &byte);
			args.data[i] = byte;
		}
		int fd = open("/dev/misc/rmos_mmio", O_RDWR);
		if (fd < 0 || ioctl(fd, RMOS_AES_GID_DECRYPT, &args, sizeof(args))
				!= 0) {
			perror("gid");
			return 1;
		}
		for (uint32 i = 0; i < args.length; i++)
			printf("%02x", args.data[i]);
		printf("\n");
	} else if (strcmp(argv[1], "spmiw") == 0 && argc == 5) {
		uint32 reg = strtoul(argv[3], NULL, 0);
		spmi_write(address, reg, strtoul(argv[4], NULL, 0));
		uint8 value;
		spmi_read(address, reg, &value, 1);
		printf("%#x: %#04x\n", reg, value);
	} else if (strcmp(argv[1], "spmi") == 0 && argc == 5) {
		uint32 sid = address;
		uint32 reg = strtoul(argv[3], NULL, 0);
		uint32 length = strtoul(argv[4], NULL, 0);
		while (length > 0) {
			uint8 buffer[8];
			uint32 chunk = length > 8 ? 8 : length;
			spmi_read(sid, reg, buffer, chunk);
			fwrite(buffer, 1, chunk, stdout);
			reg += chunk;
			length -= chunk;
		}
	} else {
		fprintf(stderr, "bad arguments\n");
		return 1;
	}
	return 0;
}
