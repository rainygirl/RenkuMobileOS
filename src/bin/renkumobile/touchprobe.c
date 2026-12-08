/* touchprobe: poke the iPhone X touch controller on spi1 by PIO (bring-up) */
#include <Drivers.h>
#include <OS.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "rmos_mmio.h"

#define SPI 0x22e404000ULL
#define GPIO 0x233100000ULL
#define PIN_CS 0x8a
#define PIN_RESET 0x21

static int fd = -1;

static uint32 rd(uint64 a)
{
	rmos_mmio_args args = { a, 0 };
	if (ioctl(fd, RMOS_MMIO_READ32, &args, sizeof(args)) != 0) {
		perror("read"); exit(1);
	}
	return args.value;
}

static void wr(uint64 a, uint32 v)
{
	rmos_mmio_args args = { a, v };
	if (ioctl(fd, RMOS_MMIO_WRITE32, &args, sizeof(args)) != 0) {
		perror("write"); exit(1);
	}
}

static void gpio(int pin, int high)
{
	uint64 a = GPIO + 4 * pin;
	uint32 v = rd(a);
	wr(a, (v & ~1u) | (high ? 1 : 0));
}

#define I2C 0x22e20c000ULL
#define PMU_ADDR 0x2a

/* PA Semi style I2C master (i2c3, display PMU) */
static int i2c_wait_rx(void)
{
	bigtime_t start = system_time();
	while (rd(I2C + 0x04) & 0x100) {
		if (system_time() - start > 50000)
			return -1;
	}
	return rd(I2C + 0x04) & 0xff;
}

static int i2c_read(int reg)
{
	wr(I2C + 0x14, rd(I2C + 0x14));
	wr(I2C + 0x00, 0x100 | (PMU_ADDR << 1));
	wr(I2C + 0x00, reg);
	wr(I2C + 0x00, 0x100 | (PMU_ADDR << 1) | 1);
	wr(I2C + 0x00, 0x400 | 0x200 | 1);
	int v = i2c_wait_rx();
	snooze(1000);
	if (v < 0)
		fprintf(stderr, "i2c read %#x timeout smsta %#x\n", reg, rd(I2C + 0x14));
	return v;
}

static void i2c_write(int reg, int value)
{
	wr(I2C + 0x14, rd(I2C + 0x14));
	wr(I2C + 0x00, 0x100 | (PMU_ADDR << 1));
	wr(I2C + 0x00, reg);
	wr(I2C + 0x00, 0x200 | value);
	snooze(2000);
	uint32 st = rd(I2C + 0x14);
	if (st & (1 << 21))
		fprintf(stderr, "i2c write %#x nak smsta %#x\n", reg, st);
}

static uint32 gCfg = 0x10401e;
static uint32 gDiv = 8;

static int xfer(const uint8* tx, uint8* rx, int n)
{
	int sent = 0, got = 0;
	wr(SPI + 0x34, n);
	wr(SPI + 0x4c, n);
	wr(SPI + 0x30, gDiv);
	wr(SPI + 0x38, 0);
	wr(SPI + 0x08, 0x40000f);
	wr(SPI + 0x04, gCfg);
	wr(SPI + 0x00, 0xd);
	gpio(PIN_CS, 0);
	while (sent < n && sent < 16)
		wr(SPI + 0x10, tx[sent++]);
	bigtime_t start = system_time();
	while (got < n) {
		uint32 st = rd(SPI + 0x08);
		wr(SPI + 0x08, st);
		int rxc = (st >> 11) & 0x1f;
		for (int i = 0; i < rxc && got < n; i++)
			rx[got++] = rd(SPI + 0x20);
		int txfree = 16 - ((st >> 6) & 0x1f);
		for (int i = 0; i < txfree && sent < n; i++)
			wr(SPI + 0x10, tx[sent++]);
		if (system_time() - start > 200000 + n * 2000LL) {
			fprintf(stderr, "timeout: sent %d got %d st %#x ctrl %#x\n",
				sent, got, st, rd(SPI));
			break;
		}
	}
	gpio(PIN_CS, 1);
	wr(SPI + 0x00, 0);
	return got;
}

/* HBPP bootloader protocol (hbpp-version 0x105) */
static uint8* enc(uint8* p, uint32 w)
{
	p[0] = w >> 8; p[1] = w; p[2] = w >> 24; p[3] = w >> 16;
	return p + 4;
}

static uint32 dec(const uint8* p)
{
	return p[0] << 8 | p[1] | (uint32)p[2] << 24 | p[3] << 16;
}

static uint16 sum(const uint8* p, int n)
{
	uint16 s = 0;
	while (n-- > 0)
		s += *p++;
	return s;
}


static uint16 ack(void)
{
	uint8 tx[2] = { 0x1a, 0xa1 }, rx[2];
	snooze(50);
	xfer(tx, rx, 2);
	return rx[0] << 8 | rx[1];
}

static int hbpp_rmw(uint32 a, uint32 mask, uint32 v, int skip)
{
	uint8 tx[16], rx[16];
	tx[0] = 0x1e; tx[1] = 0x33;
	enc(enc(enc(tx + 2, a), mask), v);
	uint16 s = sum(tx + 2, 12);
	tx[14] = s >> 8; tx[15] = s;
	xfer(tx, rx, 16);
	uint16 r = ack();
	if (!skip && r != 0x4ad1) {
		fprintf(stderr, "rmw %#x: ack %04x\n", a, r);
		return -1;
	}
	return 0;
}

static int hbpp_read(uint32 a, uint32* v)
{
	uint8 tx[8], rx[8];
	tx[0] = 0x1c; tx[1] = 0x73;
	enc(tx + 2, a);
	uint16 s = sum(tx + 2, 4);
	tx[6] = s >> 8; tx[7] = s;
	xfer(tx, rx, 8);
	uint8 a2[8] = { 0x1a, 0xa1, 0x18, 0xe1, 0x18, 0xe1, 0x18, 0xe1 };
	for (int i = 0; i < 50; i++) {
		snooze(100);
		xfer(a2, rx, 8);
		if (rx[0] != 0x48 || rx[1] != 0x79)
			break;
	}
	if (rx[0] != 0x4c || rx[1] != 0x39
		|| sum(rx + 2, 4) != (uint16)(rx[6] << 8 | rx[7])) {
		fprintf(stderr, "read %#x: %02x %02x %02x %02x %02x %02x %02x %02x\n",
			a, rx[0], rx[1], rx[2], rx[3], rx[4], rx[5], rx[6], rx[7]);
		return -1;
	}
	*v = dec(rx + 2);
	return 0;
}

static int hbpp_write(uint32 a, const uint8* data, uint32 len)
{
	uint32 words = (len + 3) / 4;
	uint32 n = 10 + words * 4 + 4;
	uint32 pad = (4 - n % 4) % 4;
	uint8* buffer = malloc(n + pad);
	uint8* rx = malloc(n + pad);
	for (uint32 i = 0; i < pad; i += 2) {
		buffer[i] = 0x18;
		buffer[i + 1] = 0xe1;
	}
	uint8* tx = buffer + pad;
	tx[0] = 0x30; tx[1] = 0x01;
	tx[2] = (words - 1) >> 8; tx[3] = words - 1;
	enc(tx + 4, a);
	uint16 s = sum(tx + 2, 6);
	tx[8] = s >> 8; tx[9] = s;
	uint8* p = tx + 10;
	uint32 total = 0;
	for (uint32 i = 0; i < words; i++) {
		uint8 b[4] = { 0, 0, 0, 0 };
		memcpy(b, data + 4 * i, len - 4 * i < 4 ? len - 4 * i : 4);
		total += b[0] + b[1] + b[2] + b[3];
		p = enc(p, b[0] | b[1] << 8 | b[2] << 16 | (uint32)b[3] << 24);
	}
	enc(p, total);
	xfer(buffer, rx, n + pad);
	free(buffer);
	free(rx);
	uint16 r = ack();
	for (int i = 0; i < 3 && r != 0x4bc1; i++) {
		fprintf(stderr, "write %#x: ack %04x, again\n", a, r);
		snooze(5000);
		r = ack();
	}
	if (r != 0x4bc1) {
		fprintf(stderr, "write %#x (%u bytes): ack %04x\n", a, len, r);
		return -1;
	}
	return 0;
}

static uint16 crc16(const uint8* p, int n)
{
	uint16 c = 0;
	while (n-- > 0) {
		c ^= *p++;
		for (int i = 0; i < 8; i++)
			c = (c & 1) ? (c >> 1) ^ 0xa001 : c >> 1;
	}
	return c;
}

static uint32 gStopAt = 0xffffffff;

static int load(const char* path)
{
	FILE* f = fopen(path, "rb");
	if (f == NULL) { perror(path); return 1; }
	fseek(f, 0, SEEK_END);
	long size = ftell(f);
	fseek(f, 0, SEEK_SET);
	uint8* data = malloc(size);
	fread(data, 1, size, f);
	fclose(f);
	if (memcmp(data, "RMTF", 4) != 0) { fprintf(stderr, "bad file\n"); return 1; }
	uint32 count = *(uint32*)(data + 8);
	uint8* p = data + 12;
	bigtime_t start = system_time();
	for (uint32 i = 0; i < count && i < gStopAt; i++) {
		uint8 type = p[0], flags = p[1];
		uint32 a = *(uint32*)(p + 4), mask = *(uint32*)(p + 8),
			value = *(uint32*)(p + 12), len = *(uint32*)(p + 16);
		p += 20;
		int err = 0;
		if (type == 1) {
			for (int t = 0; t < 4; t++) {
				err = hbpp_write(a, p, len);
				if (err == 0)
					break;
			}
			p += (len + 3) & ~3;
		} else if (type == 2) {
			err = hbpp_rmw(a, mask, value, flags & 1);
		} else if (type == 3) {
			bigtime_t until = system_time() + len * 1000LL;
			uint32 v = 0;
			for (;;) {
				err = hbpp_read(a, &v);
				if (err == 0 && (v & mask) == value)
					break;
				if (system_time() > until) {
					err = -1;
					break;
				}
				snooze(1000);
			}
			if (err)
				fprintf(stderr, "poll %#x: %#x\n", a, v);
		}
		printf("step %u type %u addr %#x len %u: %s\n", i, type, a,
			type == 1 ? len : 0, err ? "FAILED" : "ok");
		if (err)
			return 1;
	}
	printf("loaded in %d ms\n", (int)((system_time() - start) / 1000));
	return 0;
}

int main(int argc, char** argv)
{
	fd = open("/dev/misc/rmos_mmio", O_RDWR);
	if (fd < 0) { perror("rmos_mmio"); return 1; }
	if (getenv("CFG")) gCfg = strtoul(getenv("CFG"), NULL, 0);
	if (getenv("STOP")) gStopAt = strtoul(getenv("STOP"), NULL, 0);
	if (getenv("DIV")) gDiv = strtoul(getenv("DIV"), NULL, 0);
	if (argc < 2) {
		fprintf(stderr, "touchprobe reset | xfer HEXBYTES... | gpio PIN 0|1\n");
		return 1;
	}
	if (!strcmp(argv[1], "reset")) {
		gpio(PIN_CS, 1);
		gpio(PIN_RESET, 0);
		snooze(50000);
		gpio(PIN_RESET, 1);
		snooze(100000);
		printf("reset %#x cs %#x\n", rd(GPIO + 4 * PIN_RESET),
			rd(GPIO + 4 * PIN_CS));
		return 0;
	}
	if (!strcmp(argv[1], "i2cr") && argc >= 3) {
		int reg = strtoul(argv[2], NULL, 0);
		int n = argc > 3 ? atoi(argv[3]) : 1;
		for (int i = 0; i < n; i++)
			printf("%02x: %02x\n", reg + i, i2c_read(reg + i) & 0xff);
		return 0;
	}
	if (!strcmp(argv[1], "i2cw") && argc == 4) {
		i2c_write(strtoul(argv[2], NULL, 0), strtoul(argv[3], NULL, 0));
		return 0;
	}
	if (!strcmp(argv[1], "load") && argc == 3)
		return load(argv[2]);
	if (!strcmp(argv[1], "testw") && argc == 4) {
		uint32 len = strtoul(argv[3], NULL, 0);
		uint8* d = calloc(1, len);
		for (uint32 i = 0; i < len; i++)
			d[i] = i * 7;
		int err = hbpp_write(strtoul(argv[2], NULL, 0), d, len);
		printf("testw %u: %s\n", len, err ? "FAILED" : "ok");
		return 0;
	}
	if (!strcmp(argv[1], "raw") && argc >= 4) {
		/* raw FLAGS HEX: one HIDSPI packet with HEX as data (msg crc added if CRC set) */
		gCfg = 0x4018;
		uint8 tx[516], rx[516];
		memset(tx, 0, sizeof(tx));
		uint8* pk = tx + 4;
		int n = 0;
		for (const char* q = argv[3]; q[0] && q[1]; q += 2) {
			char b[3] = { q[0], q[1], 0 };
			pk[8 + n++] = strtoul(b, NULL, 16);
		}
		if (getenv("CRC")) {
			uint16 c = crc16(pk + 8, n);
			pk[8 + n++] = c; pk[8 + n++] = c >> 8;
		}
		pk[0] = strtoul(argv[2], NULL, 0);
		pk[1] = getenv("DEV") ? strtoul(getenv("DEV"), NULL, 0) : 0xd0;
		pk[6] = n;
		uint16 c = crc16(pk, 510);
		pk[510] = c; pk[511] = c >> 8;
		xfer(tx, rx, 516);
		snooze(200);
		uint8 t0[516];
		memset(t0, 0, sizeof(t0));
		bigtime_t until = system_time() + 1000000;
		int forced = getenv("FORCE") != NULL;
		while (system_time() < until) {
			if (!forced && (rd(0x2340f0054ULL) & 1)) {
				snooze(500);
				continue;
			}
			if (forced)
				snooze(50000);
			xfer(t0, rx, 516);
			uint8* r = rx + 4;
			int len = r[6] | r[7] << 8;
			if (forced && r[0] == 0x80 && len == 0)
				continue;
			printf("rx %02x %02x off %d remain %d len %d:", r[0], r[1],
				r[2] | r[3] << 8, r[4] | r[5] << 8, len);
			for (int i = 0; i < len && i < 502; i++)
				printf(" %02x", r[8 + i]);
			printf("\n");
		}
		return 0;
	}
	if (!strcmp(argv[1], "hid") && argc >= 5) {
		/* hid U0 U1 U2 [RSPLEN]: one HIDSPI request to device 0xd0 */
		gCfg = 0x4018;
		uint8 tx[516], rx[516];
		memset(tx, 0, sizeof(tx));
		uint8* pk = tx + 4;
		uint8* m = pk + 8;
		m[0] = strtoul(argv[2], NULL, 0);
		m[1] = strtoul(argv[3], NULL, 0);
		m[2] = strtoul(argv[4], NULL, 0);
		m[3] = getenv("ID") ? strtoul(getenv("ID"), NULL, 0) : 1;
		uint16 rsplen = argc > 5 ? strtoul(argv[5], NULL, 0) : 0;
		m[4] = rsplen; m[5] = rsplen >> 8;
		uint16 c = crc16(m, 8);
		m[8] = c; m[9] = c >> 8;
		pk[0] = getenv("FLAGS") ? strtoul(getenv("FLAGS"), NULL, 0) : 0x10; pk[1] = 0xd0; pk[6] = 10;
		c = crc16(pk, 510);
		pk[510] = c; pk[511] = c >> 8;
		xfer(tx, rx, 516);
		snooze(200);
		uint8 z[8] = { 0 }, st[8];
		xfer(z, st, 8);
		printf("status %02x %02x %02x %02x\n", st[0], st[1], st[2], st[3]);
		bigtime_t until = system_time() + 1000000;
		uint8 t0[516];
		memset(t0, 0, sizeof(t0));
		int forced = getenv("FORCE") != NULL;
		while (system_time() < until) {
			if (!forced && (rd(0x2340f0054ULL) & 1)) {
				snooze(500);
				continue;
			}
			if (forced)
				snooze(100000);
			xfer(t0, rx, 516);
			uint8* r = rx + 4;
			int len = r[6] | r[7] << 8;
			uint16 got = r[510] | r[511] << 8;
			printf("rx %02x %02x off %d remain %d len %d crc %s:", r[0], r[1],
				r[2] | r[3] << 8, r[4] | r[5] << 8, len,
				crc16(r, 510) == got ? "ok" : "BAD");
			for (int i = 0; i < len && i < 502; i++)
				printf(" %02x", r[8 + i]);
			printf("\n");
		}
		return 0;
	}
	if (!strcmp(argv[1], "poll") && argc >= 3) {
		gCfg = 0x4018;
		bigtime_t until = system_time() + atoi(argv[2]) * 1000000LL;
		int count = 0;
		uint8 tx[516], rx[516];
		memset(tx, 0, sizeof(tx));
		while (system_time() < until) {
			if (rd(0x2340f0054ULL) & 1) {
				snooze(1000);
				continue;
			}
			xfer(tx, rx, 516);
			int len = rx[10] | rx[11] << 8;
			printf("pkt %d: ", count++);
			for (int i = 4; i < 12 + len && i < 516; i++)
				printf("%02x", rx[i]);
			printf(" .. %02x%02x\n", rx[514], rx[515]);
		}
		return 0;
	}
	if (!strcmp(argv[1], "readw") && argc == 3) {
		uint32 v;
		if (hbpp_read(strtoul(argv[2], NULL, 0), &v) == 0)
			printf("%#x\n", v);
		return 0;
	}
	if (!strcmp(argv[1], "gpio") && argc == 4) {
		gpio(strtoul(argv[2], NULL, 0), atoi(argv[3]));
		return 0;
	}
	if (!strcmp(argv[1], "xfer")) {
		uint8 tx[4096], rx[4096];
		int n = 0;
		for (int i = 2; i < argc; i++) {
			const char* s = argv[i];
			while (s[0] && s[1] && n < (int)sizeof(tx)) {
				char b[3] = { s[0], s[1], 0 };
				tx[n++] = strtoul(b, NULL, 16);
				s += 2;
			}
		}
		memset(rx, 0, sizeof(rx));
		int got = xfer(tx, rx, n);
		for (int i = 0; i < got; i++)
			printf("%02x%s", rx[i], (i % 32) == 31 ? "\n" : " ");
		printf("\n");
		return 0;
	}
	return 1;
}
