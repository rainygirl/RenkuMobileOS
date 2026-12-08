/*
 * audioprobe: bring-up aid for the speaker path (CS35L26 amp on i2c2),
 * over /dev/misc/rmos_mmio.
 *
 *   audioprobe i2cr BUS ADDR REG [N]   read N bytes from REG (burst if N > 1)
 *   audioprobe i2cw BUS ADDR REG VAL   write one register
 *   audioprobe gpio PIN [0|1]          show or set an AP GPIO output
 *   audioprobe aopgpio PIN [0|1]       the same on the AOP GPIO block
 *   audioprobe cdc init|ping           CS42L75 SPI bridge init, chip ID
 *   audioprobe cdc r ADDR [N] | w ADDR VAL | m ADDR MASK VAL
 *                                      codec registers (24-bit addr)
 *   audioprobe tone SECONDS [AMP]      square wave into the MCA2A TX FIFO
 *                                      (16-bit, slots 12/13), fed by the CPU
 *
 * The I2C sequences follow AppleS5L8940XI2C (iOS 16): a read sends the
 * sub-address with STOP, sets the byte count in reg 0x2c[15:8], then
 * queues START+address+R and one READ|STOP|n entry for all bytes, and
 * waits for the RX FIFO level before draining MRXFIFO.
 *
 * The codec (CS42L75 on spi2, CS = AP GPIO 0x43, mode 0, 8-bit) sits behind
 * an SPI-to-register bridge, as AppleCSSPIv2Audio drives it: control
 * registers are written as [reg, val], status is [0x90, 0] -> RX[1], and
 * register access is 80 A0 A1 A2 81 N0 N1, then polls, then data.
 */
#include <Drivers.h>
#include <OS.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "rmos_mmio.h"

#define GPIO 0x233100000ULL
#define AOP_GPIO 0x2340f0000ULL
#define SPI2 0x22e408000ULL
#define PIN_CODEC_CS 0x43
#define MCA2A_DMA 0x22eb10000ULL

#define I2C_MTXFIFO	0x00
#define I2C_MRXFIFO	0x04
#define I2C_FIFOLVL	0x08	/* [7:0] TX level, [15:8] RX level */
#define I2C_SMSTA	0x14
#define I2C_CTL		0x1c
#define I2C_RDCOUNT	0x2c	/* [15:8] bytes to read */
#define I2C_VERSION	0x28
#define I2C_HOLD	0x44	/* version >= 3: 1 while queueing */

#define SMSTA_XFER_DONE	(1u << 27)
#define SMSTA_RX_DONE	(1u << 20)
#define SMSTA_NAK		(1u << 21)

static int fd = -1;

static uint32
rd(uint64 a)
{
	rmos_mmio_args args = { a, 0 };
	if (ioctl(fd, RMOS_MMIO_READ32, &args, sizeof(args)) != 0) {
		perror("read");
		exit(1);
	}
	return args.value;
}

static void
wr(uint64 a, uint32 v)
{
	rmos_mmio_args args = { a, v };
	if (ioctl(fd, RMOS_MMIO_WRITE32, &args, sizeof(args)) != 0) {
		perror("write");
		exit(1);
	}
}

static uint64
i2c_base(int bus)
{
	static const uint64 kBases[] = { 0x22e200000ULL, 0x22e204000ULL,
		0x22e208000ULL, 0x22e20c000ULL };
	if (bus < 0 || bus > 3) {
		fprintf(stderr, "bus 0..3\n");
		exit(1);
	}
	return kBases[bus];
}

/* waits for \a bit in SMSTA; returns the status, or 0 on timeout */
static uint32
i2c_wait(uint64 base, uint32 bit)
{
	for (int i = 0; i < 1000; i++) {
		uint32 status = rd(base + I2C_SMSTA);
		if ((status & (bit | SMSTA_NAK)) != 0)
			return status;
		snooze(100);
	}
	return 0;
}

static void
i2c_hold(uint64 base, int on)
{
	if ((rd(base + I2C_VERSION) & 0xff) >= 3)
		wr(base + I2C_HOLD, on);
}

static int
i2c_write(int bus, int addr, int reg, int value)
{
	uint64 base = i2c_base(bus);
	wr(base + I2C_SMSTA, rd(base + I2C_SMSTA));
	i2c_hold(base, 1);
	wr(base + I2C_MTXFIFO, 0x100 | (addr << 1));
	wr(base + I2C_MTXFIFO, reg);
	wr(base + I2C_MTXFIFO, 0x200 | value);
	i2c_hold(base, 0);
	uint32 status = i2c_wait(base, SMSTA_XFER_DONE);
	wr(base + I2C_SMSTA, status);
	if (status == 0 || (status & SMSTA_NAK) != 0) {
		fprintf(stderr, "write %#x: %s (smsta %#x)\n", reg,
			status == 0 ? "timeout" : "NAK", rd(base + I2C_SMSTA));
		return -1;
	}
	return 0;
}

static int
i2c_read(int bus, int addr, int reg, int count, uint8* out)
{
	uint64 base = i2c_base(bus);
	if (count > 1)
		reg |= 0x80;	/* auto-increment */
	wr(base + I2C_SMSTA, rd(base + I2C_SMSTA));
	i2c_hold(base, 1);
	wr(base + I2C_MTXFIFO, 0x100 | (addr << 1));
	wr(base + I2C_MTXFIFO, 0x200 | reg);
	uint32 v = rd(base + I2C_RDCOUNT);
	wr(base + I2C_RDCOUNT, (v & ~0xff00u) | (count << 8));
	wr(base + I2C_MTXFIFO, 0x101 | (addr << 1));
	wr(base + I2C_MTXFIFO, 0x600 | count);
	i2c_hold(base, 0);
	uint32 status = i2c_wait(base, SMSTA_RX_DONE);
	if (status == 0 || (status & SMSTA_NAK) != 0) {
		fprintf(stderr, "read %#x: %s (smsta %#x fifo %#x)\n", reg,
			status == 0 ? "timeout" : "NAK", rd(base + I2C_SMSTA),
			rd(base + I2C_FIFOLVL));
		wr(base + I2C_SMSTA, rd(base + I2C_SMSTA));
		return -1;
	}
	for (int i = 0; i < 100 && ((rd(base + I2C_FIFOLVL) >> 8) & 0xff) < count;
			i++)
		snooze(100);
	for (int i = 0; i < count; i++) {
		uint32 data = 0x100;
		for (int t = 0; t < 100 && (data & 0x100) != 0; t++)
			data = rd(base + I2C_MRXFIFO);
		if ((data & 0x100) != 0) {
			fprintf(stderr, "read %#x: RX FIFO empty at byte %d\n", reg, i);
			return -1;
		}
		out[i] = data & 0xff;
	}
	wr(base + I2C_SMSTA, rd(base + I2C_SMSTA));
	return 0;
}

static void
gpio_set(uint64 block, int pin, int high)
{
	uint64 a = block + 4 * pin;
	wr(a, (rd(a) & ~1u) | (high ? 1 : 0));
}

/* full duplex, CS handled by the caller */
static int
spi_xfer(const uint8* tx, uint8* rx, int n)
{
	int sent = 0, got = 0;
	wr(SPI2 + 0x34, n);
	wr(SPI2 + 0x4c, n);
	wr(SPI2 + 0x30, 16);
	wr(SPI2 + 0x38, 0);
	wr(SPI2 + 0x08, 0x40000f);
	wr(SPI2 + 0x04, 0x4018);
	wr(SPI2 + 0x00, 0xd);
	while (sent < n && sent < 16)
		wr(SPI2 + 0x10, tx[sent++]);
	bigtime_t start = system_time();
	while (got < n) {
		uint32 st = rd(SPI2 + 0x08);
		wr(SPI2 + 0x08, st);
		int rxc = (st >> 11) & 0x1f;
		for (int i = 0; i < rxc && got < n; i++)
			rx[got++] = rd(SPI2 + 0x20);
		int txfree = 16 - ((st >> 6) & 0x1f);
		for (int i = 0; i < txfree && sent < n; i++)
			wr(SPI2 + 0x10, tx[sent++]);
		if (system_time() - start > 200000 + n * 2000LL) {
			fprintf(stderr, "spi timeout: sent %d got %d st %#x\n", sent, got,
				st);
			break;
		}
	}
	wr(SPI2 + 0x00, 0);
	return got;
}

static void
cs(int active)
{
	gpio_set(GPIO, PIN_CODEC_CS, !active);
}

static void
cdc_ctl_write(int reg, int value)
{
	uint8 tx[2] = { reg, value }, rx[2];
	cs(1);
	spi_xfer(tx, rx, 2);
	cs(0);
}

static int
cdc_status(void)
{
	uint8 tx[2] = { 0x90, 0 }, rx[2];
	cs(1);
	spi_xfer(tx, rx, 2);
	cs(0);
	return rx[1];
}

static int
cdc_init(void)
{
	cdc_ctl_write(0xa1, 0x50);
	snooze(1000);
	for (int i = 0; i < 49; i++) {
		int st = cdc_status();
		if ((st & 0x90) == 0x90) {
			cdc_ctl_write(0xa1, 0x40);
			return 0;
		}
		snooze(1000);
	}
	fprintf(stderr, "bridge not ready (status %#x)\n", cdc_status());
	return -1;
}

static int
cdc_read(uint32 addr, int n, uint8* out)
{
	uint8 tx[80], rx[80];
	int len = 0;
	tx[len++] = 0x80;
	tx[len++] = addr; tx[len++] = addr >> 8; tx[len++] = addr >> 16;
	tx[len++] = 0x81; tx[len++] = n; tx[len++] = n >> 8;
	int tail = len;
	tx[len++] = 0xc6; tx[len++] = 0;
	for (int i = 0; i < (n < 32 ? n : 32); i++) {
		tx[len++] = 0; tx[len++] = 0;
	}
	tx[len++] = 0xc6; tx[len++] = 0;
	cs(1);
	spi_xfer(tx, rx, len);
	int tries = 0;
	while ((rx[len - 1] & 0x50) == 0 && tries++ < 31)
		spi_xfer(tx + tail, rx + tail, len - tail);
	if ((rx[len - 1] & 0x50) == 0) {
		cs(0);
		fprintf(stderr, "read %#x: not ready (%#x)\n", addr, rx[len - 1]);
		return -1;
	}
	memset(tx, 0, n);
	spi_xfer(tx, out, n);
	cs(0);
	return 0;
}

static int
poll_ready(uint8* tx, uint8* rx)
{
	for (int round = 0; round < 6; round++) {
		for (int i = 0; i < 10; i++) {
			tx[2 * i] = 0x90; tx[2 * i + 1] = 0;
		}
		spi_xfer(tx, rx, 20);
		for (int i = 0; i < 20; i++) {
			if ((rx[i] & 0x90) == 0x90)
				return 0;
		}
	}
	return -1;
}

static int
cdc_write(uint32 addr, int value)
{
	uint8 tx[32], rx[32];
	uint8 head[7] = { 0x80, addr, addr >> 8, addr >> 16, 0x81, 1, 0 };
	cs(1);
	spi_xfer(head, rx, 7);
	if (poll_ready(tx, rx) != 0) {
		cs(0);
		fprintf(stderr, "write %#x: not ready after header\n", addr);
		return -1;
	}
	uint8 data[2] = { 0xb5, value };
	spi_xfer(data, rx, 2);
	int result = poll_ready(tx, rx);
	cs(0);
	if (result != 0)
		fprintf(stderr, "write %#x: not ready after data\n", addr);
	return result;
}

int
main(int argc, char** argv)
{
	fd = open("/dev/misc/rmos_mmio", O_RDWR);
	if (fd < 0) {
		perror("/dev/misc/rmos_mmio");
		return 1;
	}
	if (argc >= 5 && !strcmp(argv[1], "i2cr")) {
		int count = argc > 5 ? atoi(argv[5]) : 1;
		uint8 data[64];
		if (count < 1 || count > 64)
			return 1;
		if (i2c_read(atoi(argv[2]), strtoul(argv[3], NULL, 0),
				strtoul(argv[4], NULL, 0), count, data) != 0)
			return 1;
		for (int i = 0; i < count; i++)
			printf("%02x%c", data[i], i == count - 1 ? '\n' : ' ');
		return 0;
	}
	if (argc == 6 && !strcmp(argv[1], "i2cw"))
		return i2c_write(atoi(argv[2]), strtoul(argv[3], NULL, 0),
			strtoul(argv[4], NULL, 0), strtoul(argv[5], NULL, 0)) != 0;
	if (argc >= 3 && !strcmp(argv[1], "gpio")) {
		uint64 a = GPIO + 4 * strtoul(argv[2], NULL, 0);
		if (argc > 3)
			wr(a, (rd(a) & ~1u) | (atoi(argv[3]) ? 1 : 0));
		printf("%#x\n", rd(a));
		return 0;
	}
	if (argc >= 3 && !strcmp(argv[1], "aopgpio")) {
		uint64 a = AOP_GPIO + 4 * strtoul(argv[2], NULL, 0);
		if (argc > 3)
			wr(a, (rd(a) & ~1u) | (atoi(argv[3]) ? 1 : 0));
		printf("%#x\n", rd(a));
		return 0;
	}
	if (argc >= 3 && !strcmp(argv[1], "cdc")) {
		if (!strcmp(argv[2], "init"))
			return cdc_init() != 0;
		if (!strcmp(argv[2], "status")) {
			printf("%#x\n", cdc_status());
			return 0;
		}
		if (!strcmp(argv[2], "ping")) {
			static const int kRegs[] = { 0, 1, 2, 4 };
			for (int i = 0; i < 4; i++) {
				uint8 v;
				if (cdc_read(kRegs[i], 1, &v) != 0)
					return 1;
				printf("%d: %02x\n", kRegs[i], v);
			}
			return 0;
		}
		if (!strcmp(argv[2], "r") && argc >= 4) {
			int n = argc > 4 ? atoi(argv[4]) : 1;
			uint8 data[32];
			if (n < 1 || n > 32
				|| cdc_read(strtoul(argv[3], NULL, 0), n, data) != 0)
				return 1;
			for (int i = 0; i < n; i++)
				printf("%02x%c", data[i], i == n - 1 ? '\n' : ' ');
			return 0;
		}
		if (!strcmp(argv[2], "m") && argc == 6) {
			uint32 addr = strtoul(argv[3], NULL, 0);
			int mask = strtoul(argv[4], NULL, 0);
			uint8 v;
			if (cdc_read(addr, 1, &v) != 0)
				return 1;
			return cdc_write(addr, (v & ~mask)
				| (strtoul(argv[5], NULL, 0) & mask)) != 0;
		}
		if (!strcmp(argv[2], "w") && argc == 5)
			return cdc_write(strtoul(argv[3], NULL, 0),
				strtoul(argv[4], NULL, 0)) != 0;
	}
	if (argc >= 2 && !strcmp(argv[1], "drain")) {
		/* fill the TX FIFO with silence, time how long it takes to empty */
		for (int i = rd(MCA2A_DMA + 0x08) & 0x1f; i < 16; i++)
			wr(MCA2A_DMA + 0x0c, 0);
		bigtime_t start = system_time();
		uint32 level = 16;
		while ((level = rd(MCA2A_DMA + 0x08) & 0x1f) != 0
			&& system_time() - start < 100000)
			;
		printf("16 words drained in %lld us (level %u)\n",
			(long long)(system_time() - start), level);
		return 0;
	}
	if (argc >= 3 && !strcmp(argv[1], "tone")) {
		/* 1 kHz square wave, one 16-bit sample per word, L/R interleaved;
		   the FIFO holds 16 words (~166 us at 48 kHz stereo) */
		bigtime_t end = system_time() + atof(argv[2]) * 1000000;
		int amp = argc > 3 ? atoi(argv[3]) : 1500;
		long words = 0, underruns = 0;
		while (system_time() < end) {
			uint32 level = rd(MCA2A_DMA + 0x08) & 0x1f;
			if (level == 0)
				underruns++;
			for (uint32 i = level; i < 16; i++) {
				int frame = words / 2;
				int16 sample = (frame / 24) % 2 ? amp : -amp;
				/* the sample in both halves: the FIFO's 32 - bits
				   field leaves it open which half a 16-bit slot takes */
				wr(MCA2A_DMA + 0x0c, ((uint32)(uint16)sample << 16)
					| (uint16)sample);
				words++;
			}
		}
		printf("%ld words, %ld empty polls\n", words, underruns);
		return 0;
	}
	fprintf(stderr, "usage: audioprobe i2cr BUS ADDR REG [N] | "
		"i2cw BUS ADDR REG VAL | gpio PIN [0|1]\n");
	return 1;
}
