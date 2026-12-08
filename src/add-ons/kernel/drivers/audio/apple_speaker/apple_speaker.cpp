/*
 * RenkuMobileOS: iPhone X (D221) top speaker, as a multi_audio device
 * (audio/hmulti/apple_speaker/1) for the media_server's hmulti_audio add-on.
 *
 * Signal path, as iOS 16 sets it up (AppleMCA2-T8015, AppleCS42L75Audio,
 * AppleCS35L26Amp):
 *
 *   MCA2A TX (pin0, clock slave) -> CS42L75 ASP3 RX slot 13 -> mixer 0
 *   -> CS42L75 ASP1 TX slot 1 -> CS35L26 (i2c2 0x40) -> top speaker
 *
 * The codec is the TDM clock master on both of its ports (250 BCLK per
 * 48 kHz frame, 16-bit slots); it runs from a 12 MHz MCLK that the SoC puts
 * on pin0 (PMGR MCLK 1). The amp needs its own 12 MHz MCLK on pin2 (PMGR
 * MCLK 2) before it leaves reset. The bottom speaker belongs to the AOP and
 * is not used.
 *
 * MCA block configuration (TX 0x304-0x318, frame clock 0x104-0x10c) is only
 * written while that block is disabled: writing it while it runs is an
 * SError. Everything is configured once, then left running; playback start
 * and stop only power the amp up and down.
 *
 * No DMA yet: a 250 us periodic timer tops up the 16-entry TX FIFO by
 * programmed I/O. Only slot 13 is sent (one 16-bit sample per FIFO entry,
 * left and right mixed), which gives 333 us of slack per refill.
 */


#include <Drivers.h>
#include <KernelExport.h>
#include <new>
#include <stdlib.h>
#include <string.h>

#include <hmulti_audio.h>
#undef ASSERT
#undef TRACE
#include <kernel.h>
#include <lock.h>
#include <util/AutoLock.h>


#define TRACE(x...) dprintf("apple_speaker: " x)
#define ERROR(x...) dprintf("apple_speaker: " x)


int32 api_version = B_CUR_DRIVER_API_VERSION;

static const char* sDeviceNames[] = { "audio/hmulti/apple_speaker/1", NULL };


// register blocks (D221 live ADT)
static const phys_addr_t kPmgrPs = 0x232080000ULL;		// PS regs +0x170..
static const phys_addr_t kPmgrMclk = 0x232040000ULL;	// _mclk_cfg[n] +0x98
static const phys_addr_t kMca = 0x22ea00000ULL;			// clusters, 0x4000 each
static const size_t kMcaSize = 0x18000;
static const phys_addr_t kMca2aFifo = 0x22eb10000ULL;
static const phys_addr_t kGpio = 0x233100000ULL;
static const phys_addr_t kAopGpio = 0x2340f0000ULL;
static const phys_addr_t kSpi2 = 0x22e408000ULL;
static const phys_addr_t kI2c2 = 0x22e208000ULL;

// PMGR power states of MCA0-MCA5 (the mca-switch needs all of them)
static const uint32 kMcaPs[] = { 0x170, 0x178, 0x180, 0x188, 0x190, 0x198 };

static const uint32 kMclkCodec = 1;		// PMGR MCLK 1 -> pin0 (codec)
static const uint32 kMclkAmp = 2;		// PMGR MCLK 2 -> pin2 (amp)
static const uint32 kMclk12MHz = 0x8a101000;

// pins
static const int kPinCodecCs = 0x43;	// AP GPIO
static const int kPinAmpReset = 9;		// AP GPIO, high = running
static const int kPinCodecReset = 0x16;	// AOP GPIO, high = running

static const uint8 kAmpAddress = 0x40;

// MCA2A TX, mono in slot 13
static const uint32 kTxSlotMask = ~(1u << 13);
static const int kFifoDepth = 16;

static const int kFrameRate = 48000;
static const bigtime_t kTimerPeriod = 250;
static const uint32 kFramesPerBuffer = 480;	// 10 ms
static const uint32 kBufferCount = 2;
static const uint32 kChannels = 2;


struct mapping {
	area_id	area;
	uint8*	base;
};

struct speaker_timer {
	timer	event;		// first: the hook gets this pointer
	struct speaker_device* device;
};

struct speaker_device {
	mutex			lock;
	int32			openCount;

	mapping			pmgrPs, pmgrMclk, mca, fifo, gpio, aopGpio, spi, i2c;

	bool			configured;		// MCA, MCLKs and codec set up
	bool			running;		// timer on, amp up

	// playback buffers (interleaved stereo int16)
	area_id			bufferArea;
	int16*			buffers[kBufferCount];
	sem_id			bufferSem;

	// state shared with the timer hook
	spinlock		streamLock;
	speaker_timer	timer;
	uint32			cycle;			// buffer being played
	uint32			position;		// frame in that buffer
	int64			framesPlayed;
	bigtime_t		realTime;
	uint32			underruns;
};

static speaker_device* sDevice;


//	#pragma mark - registers


static status_t
map_registers(mapping& map, phys_addr_t address, size_t size, const char* name)
{
	phys_addr_t page = address & ~(phys_addr_t)(B_PAGE_SIZE - 1);
	size_t length = (address - page + size + B_PAGE_SIZE - 1)
		& ~(size_t)(B_PAGE_SIZE - 1);
	void* virt;
	map.area = map_physical_memory(name, page, length,
		B_ANY_KERNEL_ADDRESS | B_UNCACHED_MEMORY,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, &virt);
	if (map.area < 0)
		return map.area;
	map.base = (uint8*)virt + (address - page);
	return B_OK;
}


static void
unmap_registers(mapping& map)
{
	if (map.area >= 0)
		delete_area(map.area);
	map.area = -1;
}


static inline uint32
rd(const mapping& map, uint32 offset)
{
	return *(volatile uint32*)(map.base + offset);
}


static inline void
wr(const mapping& map, uint32 offset, uint32 value)
{
	*(volatile uint32*)(map.base + offset) = value;
	__asm__ volatile("dsb sy" : : : "memory");
}


static inline void
setbits(const mapping& map, uint32 offset, uint32 mask, uint32 value)
{
	wr(map, offset, (rd(map, offset) & ~mask) | value);
}


static status_t
poll_clear(const mapping& map, uint32 offset, uint32 mask, const char* what)
{
	for (int i = 0; i < 1000; i++) {
		if ((rd(map, offset) & mask) == 0)
			return B_OK;
		spin(1);
	}
	ERROR("%s did not clear (%#" B_PRIx32 ")\n", what, rd(map, offset));
	return B_TIMED_OUT;
}


static void
gpio_set(const mapping& map, int pin, bool high)
{
	setbits(map, pin * 4, 1, high ? 1 : 0);
}


//	#pragma mark - power and clocks


static status_t
power_on_mca(speaker_device* device)
{
	for (size_t i = 0; i < B_COUNT_OF(kMcaPs); i++) {
		setbits(device->pmgrPs, kMcaPs[i], 0xf, 0xf);
		int tries = 0;
		while (((rd(device->pmgrPs, kMcaPs[i]) >> 4) & 0xf) != 0xf) {
			if (++tries > 1000) {
				ERROR("MCA%d does not power up\n", (int)i);
				return B_TIMED_OUT;
			}
			spin(1);
		}
	}
	return B_OK;
}


/*!	Puts PMGR MCLK \a mclk at 12 MHz on the pad of \a pin (the pin block
	lives in cluster \a pin's register range).
*/
static status_t
enable_mclk(speaker_device* device, uint32 mclk, uint32 pin)
{
	uint32 reg = 0x98 + 4 * mclk;
	if (rd(device->pmgrMclk, reg) != kMclk12MHz) {
		wr(device->pmgrMclk, reg, 0);
		if (poll_clear(device->pmgrMclk, reg, 1u << 30, "MCLK") != B_OK)
			return B_TIMED_OUT;
		if (mclk == kMclkCodec)
			setbits(device->mca, mclk * 0x4000 + 0x004, 7, 1);
		wr(device->pmgrMclk, reg, kMclk12MHz);
		if (poll_clear(device->pmgrMclk, reg, 1u << 30, "MCLK") != B_OK)
			return B_TIMED_OUT;
	}
	uint32 pinBlock = pin * 0x4000;
	setbits(device->mca, pinBlock + 0x604, 7, mclk + 1);	// pad source
	setbits(device->mca, pinBlock + 0x600, 1, 1);			// MCLK out
	return B_OK;
}


//	#pragma mark - MCA2A TX


/*!	MCA2A TX as a clock slave on pin0, configured and primed but not
	enabled. Must run before the codec starts clocking, with TX and
	syncgen 0 disabled.
*/
static status_t
setup_tx(speaker_device* device)
{
	const mapping& mca = device->mca;
	if ((rd(mca, 0x8300) & 1) != 0 || (rd(mca, 0x100) & 1) != 0) {
		ERROR("MCA2A TX or syncgen 0 already running\n");
		return B_BUSY;
	}

	// pin0: data out from tx.4 (mca2a), BCLK/LRCK are inputs
	setbits(mca, 0x608, 0x10, 0x10);
	setbits(mca, 0x600, 0x0e, 0x08);

	// syncgen 0: frame from pin0, 250 BCLK per frame
	setbits(mca, 0x104, 0xf, 7);
	wr(mca, 0x108, 0);
	wr(mca, 0x10c, 248);

	// TX reset, then config: 15 x 16-bit slots, delay 1, syncgen 0
	wr(mca, 0x8300, 0);
	wr(mca, 0x8300, 2);
	if (poll_clear(mca, 0x8300, 2, "TX reset") != B_OK)
		return B_TIMED_OUT;
	wr(mca, 0x8318, kTxSlotMask);
	wr(mca, 0x8314, 0xffffffff);
	wr(mca, 0x8310, kTxSlotMask);
	wr(mca, 0x830c, 0xffffffff);
	wr(mca, 0x8308, 2);
	wr(mca, 0x8304, 0x1704e);

	// FIFO: reset, 16-bit samples, burst 4, then prime it with silence
	wr(device->fifo, 0x04, 1);
	if (poll_clear(device->fifo, 0x04, 1, "FIFO reset") != B_OK)
		return B_TIMED_OUT;
	wr(device->fifo, 0x00, 0x50);
	for (int i = 0; i < kFifoDepth; i++)
		wr(device->fifo, 0x0c, 0);
	return B_OK;
}


static void
start_tx(speaker_device* device)
{
	setbits(device->mca, 0x100, 1, 1);	// syncgen 0
	wr(device->mca, 0x8300, 1);
}


//	#pragma mark - SPI and the codec's register bridge


static int
spi_transfer(speaker_device* device, const uint8* tx, uint8* rx, int length)
{
	const mapping& spi = device->spi;
	int sent = 0, received = 0;
	wr(spi, 0x34, length);
	wr(spi, 0x4c, length);
	wr(spi, 0x30, 16);
	wr(spi, 0x38, 0);
	wr(spi, 0x08, 0x40000f);
	wr(spi, 0x04, 0x4018);		// mode 0, 8-bit
	wr(spi, 0x00, 0xd);
	while (sent < length && sent < 16)
		wr(spi, 0x10, tx[sent++]);
	bigtime_t start = system_time();
	while (received < length) {
		uint32 status = rd(spi, 0x08);
		wr(spi, 0x08, status);
		int count = (status >> 11) & 0x1f;
		for (int i = 0; i < count && received < length; i++)
			rx[received++] = rd(spi, 0x20);
		int space = 16 - ((status >> 6) & 0x1f);
		for (int i = 0; i < space && sent < length; i++)
			wr(spi, 0x10, tx[sent++]);
		if (system_time() - start > 50000) {
			ERROR("SPI timeout (%d of %d)\n", received, length);
			break;
		}
	}
	wr(spi, 0x00, 0);
	return received;
}


static void
codec_select(speaker_device* device, bool active)
{
	gpio_set(device->gpio, kPinCodecCs, !active);
}


static void
codec_control(speaker_device* device, uint8 reg, uint8 value)
{
	uint8 tx[2] = { reg, value }, rx[2];
	codec_select(device, true);
	spi_transfer(device, tx, rx, 2);
	codec_select(device, false);
}


static status_t
codec_read(speaker_device* device, uint32 address, uint8* value)
{
	uint8 tx[13] = { 0x80, (uint8)address, (uint8)(address >> 8),
		(uint8)(address >> 16), 0x81, 1, 0, 0xc6, 0, 0, 0, 0xc6, 0 };
	uint8 rx[13];
	codec_select(device, true);
	spi_transfer(device, tx, rx, 13);
	for (int tries = 0; (rx[12] & 0x50) == 0 && tries < 31; tries++)
		spi_transfer(device, tx + 7, rx + 7, 6);
	status_t status = B_IO_ERROR;
	if ((rx[12] & 0x50) != 0) {
		uint8 zero = 0;
		spi_transfer(device, &zero, value, 1);
		status = B_OK;
	}
	codec_select(device, false);
	return status;
}


static bool
codec_poll_ready(speaker_device* device)
{
	uint8 tx[20], rx[20];
	for (int i = 0; i < 10; i++) {
		tx[2 * i] = 0x90;
		tx[2 * i + 1] = 0;
	}
	for (int round = 0; round < 6; round++) {
		spi_transfer(device, tx, rx, 20);
		for (int i = 0; i < 20; i++) {
			if ((rx[i] & 0x90) == 0x90)
				return true;
		}
	}
	return false;
}


static status_t
codec_write(speaker_device* device, uint32 address, uint8 value)
{
	uint8 head[7] = { 0x80, (uint8)address, (uint8)(address >> 8),
		(uint8)(address >> 16), 0x81, 1, 0 };
	uint8 rx[7];
	codec_select(device, true);
	spi_transfer(device, head, rx, 7);
	bool ready = codec_poll_ready(device);
	if (ready) {
		uint8 data[2] = { 0xb5, value };
		spi_transfer(device, data, rx, 2);
		ready = codec_poll_ready(device);
	}
	codec_select(device, false);
	if (!ready) {
		ERROR("codec write %#" B_PRIx32 " not acknowledged\n", address);
		return B_IO_ERROR;
	}
	return B_OK;
}


static status_t
codec_update(speaker_device* device, uint32 address, uint8 mask, uint8 value)
{
	uint8 old;
	status_t status = codec_read(device, address, &old);
	if (status != B_OK)
		return status;
	return codec_write(device, address, (old & ~mask) | (value & mask));
}


struct codec_op {
	uint32	address;
	uint8	mask;		// 0xff: plain write
	uint8	value;
};

/*	Start-time setup (MCLK input 1, fixups, ASP1 clocks) and the speaker
	route (tdmC enable) of AppleCS42L75Audio. The codec must already have
	MCLK on pin0: once 0x000005 bit1 is cleared it runs from it. */
static const codec_op kCodecStart[] = {
	{ 0x020000, 0x31, 0x10 },	// start init: MCLK input 1
	{ 0x000005, 0x06, 0x00 },
	{ 0x000007, 0x02, 0x00 },
	{ 0x00000f, 0xff, 0x99 },	// fixups
	{ 0x12002d, 0xff, 0x66 },
	{ 0x13002d, 0xff, 0x66 },
	{ 0x00000f, 0xff, 0x00 },
	{ 0x03000f, 0xff, 0x00 },
	{ 0x000011, 0x03, 0x02 },	// ASP1 (amp bus)
	{ 0x010000, 0x02, 0x02 },
	{ 0x32002d, 0xff, 0x22 },
	{ 0x300003, 0xff, 0x00 },
	{ 0x01000c, 0x20, 0x20 },
	{ 0x010011, 0x03, 0x00 },
	{ 0x410014, 0x04, 0x00 },
	{ 0x410014, 0x04, 0x04 },
	{ 0x010011, 0x03, 0x03 },
	{ 0x010000, 0x01, 0x00 },	// speaker route: PDN_ALL off, core clock from MCLK, RCO off
	{ 0x020000, 0x08, 0x00 },
	{ 0x010000, 0x10, 0x10 },
	{ 0x010000, 0x02, 0x02 },
	{ 0x020001, 0xff, 0x01 },	// ASP1 clocks: master, 250 BCLK per frame
	{ 0x020002, 0xff, 0x01 },
	{ 0x020003, 0xff, 0x00 },
	{ 0x020004, 0xff, 0xf9 },
	{ 0x020005, 0xff, 0x38 },
	{ 0x020006, 0xff, 0x82 },
	{ 0x02000d, 0xff, 0x01 },	// ASP3 (SoC side): the same
	{ 0x02000e, 0xff, 0x01 },
	{ 0x02000f, 0xff, 0x00 },
	{ 0x020010, 0xff, 0xf9 },
	{ 0x020011, 0xff, 0x38 },
	{ 0x020012, 0xff, 0x82 },
	{ 0x460008, 0xff, 0xc0 },	// ASP3 RX ch8/ch9 = slots 12/13
	{ 0x460012, 0x07, 0x05 },
	{ 0x460009, 0xff, 0xd0 },
	{ 0x460013, 0x07, 0x05 },
	{ 0x010009, 0x10, 0x10 },
	{ 0x32002a, 0xff, 0x3b },	// mixer 0 <- ASP3 ch9 (top), mixer 1 <- ch8
	{ 0x300000, 0xff, 0x00 },
	{ 0x32002c, 0xff, 0x3a },
	{ 0x300002, 0xff, 0x00 },
	{ 0x010004, 0x20, 0x20 },
	{ 0x410000, 0xff, 0x00 },	// ASP1 TX ch0 slot 0, ch1 slot 1 (top amp)
	{ 0x41000a, 0x07, 0x05 },
	{ 0x320000, 0xff, 0x59 },
	{ 0x410001, 0xff, 0x10 },
	{ 0x41000b, 0x07, 0x05 },
	{ 0x320001, 0xff, 0x58 },
	{ 0x410014, 0xff, 0x04 },
	{ 0x010009, 0x03, 0x03 },	// ASP1 SDIN + SDOUT
};


static status_t
start_codec(speaker_device* device)
{
	// reset, then the bridge
	gpio_set(device->aopGpio, kPinCodecReset, false);
	snooze(2000);
	gpio_set(device->aopGpio, kPinCodecReset, true);
	snooze(10000);
	codec_control(device, 0xa1, 0x50);
	snooze(1000);
	bool ready = false;
	for (int i = 0; i < 49 && !ready; i++) {
		uint8 tx[2] = { 0x90, 0 }, rx[2];
		codec_select(device, true);
		spi_transfer(device, tx, rx, 2);
		codec_select(device, false);
		ready = (rx[1] & 0x90) == 0x90;
		if (!ready)
			snooze(1000);
	}
	// right after reset the status can read 0 although the bridge works:
	// like iOS, go on, the chip ID read below decides
	if (!ready)
		ERROR("codec bridge status not ready, continuing\n");
	codec_control(device, 0xa1, 0x40);

	uint8 id[4];
	static const uint32 kIdRegs[] = { 0, 1, 2, 4 };
	for (int i = 0; i < 4; i++) {
		if (codec_read(device, kIdRegs[i], &id[i]) != B_OK) {
			ERROR("codec does not answer\n");
			return B_DEV_NOT_READY;
		}
	}
	if (id[0] != 0x42 || id[1] != 0xa7 || id[2] != 0x50
		|| (id[3] & 0xfe) != 0xa0) {
		ERROR("not a CS42L75: %02x %02x %02x %02x\n", id[0], id[1], id[2],
			id[3]);
		return B_DEV_NOT_READY;
	}

	for (size_t i = 0; i < B_COUNT_OF(kCodecStart); i++) {
		const codec_op& op = kCodecStart[i];
		status_t status = op.mask == 0xff
			? codec_write(device, op.address, op.value)
			: codec_update(device, op.address, op.mask, op.value);
		if (status != B_OK) {
			ERROR("codec setup stopped at %#" B_PRIx32 "\n", op.address);
			return status;
		}
	}
	return B_OK;
}


//	#pragma mark - I2C and the amp


static uint32
i2c_wait(speaker_device* device, uint32 bit)
{
	for (int i = 0; i < 1000; i++) {
		uint32 status = rd(device->i2c, 0x14);
		if ((status & (bit | (1u << 21))) != 0)
			return status;
		snooze(100);
	}
	return 0;
}


static void
i2c_hold(speaker_device* device, bool hold)
{
	if ((rd(device->i2c, 0x28) & 0xff) >= 3)
		wr(device->i2c, 0x44, hold ? 1 : 0);
}


static status_t
amp_write(speaker_device* device, uint8 reg, uint8 value)
{
	const mapping& i2c = device->i2c;
	wr(i2c, 0x14, rd(i2c, 0x14));
	i2c_hold(device, true);
	wr(i2c, 0x00, 0x100 | (kAmpAddress << 1));
	wr(i2c, 0x00, reg);
	wr(i2c, 0x00, 0x200 | value);
	i2c_hold(device, false);
	uint32 status = i2c_wait(device, 1u << 27);
	wr(i2c, 0x14, status);
	if (status == 0 || (status & (1u << 21)) != 0) {
		ERROR("amp write %#x failed (%#" B_PRIx32 ")\n", reg, status);
		return B_IO_ERROR;
	}
	return B_OK;
}


static status_t
amp_read(speaker_device* device, uint8 reg, uint8* data, int count)
{
	const mapping& i2c = device->i2c;
	if (count > 1)
		reg |= 0x80;
	wr(i2c, 0x14, rd(i2c, 0x14));
	i2c_hold(device, true);
	wr(i2c, 0x00, 0x100 | (kAmpAddress << 1));
	wr(i2c, 0x00, 0x200 | reg);
	setbits(i2c, 0x2c, 0xff00, count << 8);
	wr(i2c, 0x00, 0x101 | (kAmpAddress << 1));
	wr(i2c, 0x00, 0x600 | count);
	i2c_hold(device, false);
	uint32 status = i2c_wait(device, 1u << 20);
	if (status == 0 || (status & (1u << 21)) != 0) {
		wr(i2c, 0x14, rd(i2c, 0x14));
		return B_IO_ERROR;
	}
	for (int i = 0; i < 100 && ((rd(i2c, 0x08) >> 8) & 0xff) < (uint32)count;
			i++)
		snooze(100);
	for (int i = 0; i < count; i++) {
		uint32 value = 0x100;
		for (int t = 0; t < 1000 && (value & 0x100) != 0; t++)
			value = rd(i2c, 0x04);
		if ((value & 0x100) != 0)
			return B_IO_ERROR;
		data[i] = value & 0xff;
	}
	wr(i2c, 0x14, rd(i2c, 0x14));
	return B_OK;
}


struct amp_op {
	uint8	reg;
	uint8	value;
};

// AppleCS35L26Amp init for D221 (speaker-config), playback without
// speaker sense outputs, audio from TDM slot 1
static const amp_op kAmpInit[] = {
	{ 0x1e, 0x0b }, { 0x17, 0x0d }, { 0x15, 0x00 },
	{ 0x3a, 0x08 }, { 0x3b, 0xf0 }, { 0x3c, 0xe8 }, { 0x3d, 0x40 },
	{ 0x52, 0x80 }, { 0x53, 0x80 }, { 0x54, 0x80 }, { 0x55, 0x80 },
	{ 0x56, 0x80 }, { 0x57, 0x80 }, { 0x58, 0x80 }, { 0x59, 0x80 },
	{ 0x61, 0x80 },
	{ 0x5a, 0x00 }, { 0x5b, 0x00 }, { 0x5c, 0x00 }, { 0x5d, 0x00 },
	{ 0x7f, 0x99 }, { 0x00, 0x99 }, { 0x6b, 0x9c }, { 0x00, 0x00 },
	{ 0x7f, 0x00 },
	{ 0x5e, 0x22 }, { 0x5f, 0x80 }, { 0x60, 0x80 },
	{ 0x08, 0x3c }, { 0x16, 0x00 }, { 0x06, 0x00 }, { 0x07, 0xc8 },
};

static const amp_op kAmpRun[] = {
	{ 0x7f, 0x99 }, { 0x00, 0x99 }, { 0x19, 0x42 }, { 0x62, 0x50 },
	{ 0x00, 0x00 }, { 0x7f, 0x00 },
	{ 0x1d, 0x3a },
	{ 0x08, 0x38 },		// unmute
};


static status_t
amp_power_up(speaker_device* device)
{
	gpio_set(device->gpio, kPinAmpReset, false);
	snooze(10000);
	gpio_set(device->gpio, kPinAmpReset, true);
	snooze(10000);

	uint8 id[3];
	if (amp_read(device, 0x01, id, 3) != B_OK) {
		ERROR("amp does not answer\n");
		return B_DEV_NOT_READY;
	}
	if (id[0] != 0x35 || id[1] != 0xa2 || (id[2] >> 4) != 6) {
		ERROR("not a CS35L26: %02x %02x %02x\n", id[0], id[1], id[2]);
		return B_DEV_NOT_READY;
	}
	for (size_t i = 0; i < B_COUNT_OF(kAmpInit); i++) {
		if (amp_write(device, kAmpInit[i].reg, kAmpInit[i].value) != B_OK)
			return B_IO_ERROR;
	}
	snooze(10000);
	for (size_t i = 0; i < B_COUNT_OF(kAmpRun); i++) {
		if (amp_write(device, kAmpRun[i].reg, kAmpRun[i].value) != B_OK)
			return B_IO_ERROR;
	}
	uint8 status[4];
	amp_read(device, 0x74, status, 4);
	amp_read(device, 0x74, status, 4);
	TRACE("amp up, status %02x %02x %02x %02x\n", status[0], status[1],
		status[2], status[3]);
	return B_OK;
}


static void
amp_power_down(speaker_device* device)
{
	uint8 value;
	if (amp_read(device, 0x08, &value, 1) == B_OK)
		amp_write(device, 0x08, value | 0x04);
	amp_write(device, 0x07, 0xfb);
	amp_write(device, 0x06, 0x01);
	for (int i = 0; i < 50; i++) {
		if (amp_read(device, 0x75, &value, 1) == B_OK && (value & 0x10) != 0)
			break;
		snooze(1000);
	}
	amp_write(device, 0x08, 0xbe);
	gpio_set(device->gpio, kPinAmpReset, false);
}


//	#pragma mark - bring-up


static status_t
configure(speaker_device* device)
{
	status_t status = power_on_mca(device);
	if (status == B_OK)
		status = enable_mclk(device, kMclkCodec, 0);
	if (status == B_OK)
		status = enable_mclk(device, kMclkAmp, 2);
	if (status == B_OK)
		status = setup_tx(device);
	if (status == B_OK)
		status = start_codec(device);
	if (status != B_OK)
		return status;

	start_tx(device);
	snooze(1000);
	if ((rd(device->fifo, 0x08) & 0x1f) == kFifoDepth) {
		ERROR("TX FIFO does not drain: no clocks from the codec\n");
		return B_DEV_NOT_READY;
	}
	TRACE("MCA2A TX running\n");
	return B_OK;
}


//	#pragma mark - feeding the FIFO


static int32
feed_fifo(timer* event)
{
	speaker_device* device = ((speaker_timer*)event)->device;
	bool bufferDone = false;

	acquire_spinlock(&device->streamLock);
	uint32 level = rd(device->fifo, 0x08) & 0x1f;
	if (level == 0)
		device->underruns++;
	const int16* buffer = device->buffers[device->cycle];
	for (; level < kFifoDepth; level++) {
		const int16* frame = buffer + device->position * kChannels;
		int32 mono = ((int32)frame[0] + frame[1]) / 2;
		uint32 sample = (uint16)mono;
		// a 16-bit sample in both halves: which half the slot takes is
		// not known
		wr(device->fifo, 0x0c, (sample << 16) | sample);
		if (++device->position == kFramesPerBuffer) {
			device->position = 0;
			device->cycle = (device->cycle + 1) % kBufferCount;
			buffer = device->buffers[device->cycle];
			device->framesPlayed += kFramesPerBuffer;
			device->realTime = system_time();
			bufferDone = true;
		}
	}
	release_spinlock(&device->streamLock);

	if (bufferDone) {
		release_sem_etc(device->bufferSem, 1, B_DO_NOT_RESCHEDULE);
		return B_INVOKE_SCHEDULER;
	}
	return B_HANDLED_INTERRUPT;
}


static status_t
start_playback(speaker_device* device)
{
	if (device->running)
		return B_OK;
	if (!device->configured) {
		status_t status = configure(device);
		if (status != B_OK)
			return status;
		device->configured = true;
	}
	status_t status = amp_power_up(device);
	if (status != B_OK)
		return status;

	memset(device->buffers[0], 0,
		kFramesPerBuffer * kChannels * sizeof(int16) * kBufferCount);
	device->cycle = 0;
	device->position = 0;
	device->underruns = 0;
	device->running = true;
	device->timer.device = device;
	add_timer(&device->timer.event, feed_fifo, kTimerPeriod,
		B_PERIODIC_TIMER);
	TRACE("playing\n");
	return B_OK;
}


static void
stop_playback(speaker_device* device)
{
	if (!device->running)
		return;
	cancel_timer(&device->timer.event);
	device->running = false;
	amp_power_down(device);
	TRACE("stopped (%" B_PRIu32 " underruns)\n", device->underruns);
}


//	#pragma mark - multi_audio


static status_t
get_description(speaker_device* device, multi_description* data)
{
	multi_description description;
	if (user_memcpy(&description, data, sizeof(description)) != B_OK)
		return B_BAD_ADDRESS;

	static const multi_channel_info kChannelInfo[] = {
		{ 0, B_MULTI_OUTPUT_CHANNEL, B_CHANNEL_LEFT | B_CHANNEL_STEREO_BUS, 0 },
		{ 1, B_MULTI_OUTPUT_CHANNEL, B_CHANNEL_RIGHT | B_CHANNEL_STEREO_BUS, 0 },
		{ 2, B_MULTI_OUTPUT_BUS, B_CHANNEL_LEFT | B_CHANNEL_STEREO_BUS,
			B_CHANNEL_MINI_JACK_STEREO },
		{ 3, B_MULTI_OUTPUT_BUS, B_CHANNEL_RIGHT | B_CHANNEL_STEREO_BUS,
			B_CHANNEL_MINI_JACK_STEREO },
	};

	description.interface_version = B_CURRENT_INTERFACE_VERSION;
	description.interface_minimum = B_CURRENT_INTERFACE_VERSION;
	strcpy(description.friendly_name, "Phone speaker");
	strcpy(description.vendor_info, "RenkuMobileOS");
	description.output_channel_count = 2;
	description.input_channel_count = 0;
	description.output_bus_channel_count = 2;
	description.input_bus_channel_count = 0;
	description.aux_bus_channel_count = 0;
	description.output_rates = B_SR_48000;
	description.input_rates = 0;
	description.max_cvsr_rate = 0;
	description.min_cvsr_rate = 0;
	description.output_formats = B_FMT_16BIT;
	description.input_formats = 0;
	description.lock_sources = B_MULTI_LOCK_INTERNAL;
	description.timecode_sources = 0;
	description.interface_flags = B_MULTI_INTERFACE_PLAYBACK;
	description.start_latency = 30000;
	strcpy(description.control_panel, "");

	if (user_memcpy(data, &description, sizeof(description)) != B_OK)
		return B_BAD_ADDRESS;
	if (description.request_channel_count >= (int32)B_COUNT_OF(kChannelInfo)
		&& user_memcpy(description.channels, kChannelInfo,
			sizeof(kChannelInfo)) != B_OK) {
		return B_BAD_ADDRESS;
	}
	return B_OK;
}


static status_t
get_enabled_channels(multi_channel_enable* data)
{
	multi_channel_enable enable;
	if (user_memcpy(&enable, data, sizeof(enable)) != B_OK)
		return B_BAD_ADDRESS;
	uint32 bits = 3;
	if (enable.enable_bits != NULL
		&& user_memcpy(enable.enable_bits, &bits, 1) != B_OK)
		return B_BAD_ADDRESS;
	return B_OK;
}


static status_t
get_global_format(multi_format_info* data)
{
	multi_format_info info;
	memset(&info, 0, sizeof(info));
	info.output_latency = kFramesPerBuffer * 1000000LL / kFrameRate;
	info.output.rate = B_SR_48000;
	info.output.cvsr = kFrameRate;
	info.output.format = B_FMT_16BIT;
	return user_memcpy(data, &info, sizeof(info));
}


static status_t
get_buffers(speaker_device* device, multi_buffer_list* data)
{
	multi_buffer_list list;
	if (user_memcpy(&list, data, sizeof(list)) != B_OK)
		return B_BAD_ADDRESS;

	list.flags = 0;
	list.return_playback_buffers = kBufferCount;
	list.return_playback_channels = kChannels;
	list.return_playback_buffer_size = kFramesPerBuffer;
	list.return_record_buffers = 0;
	list.return_record_channels = 0;
	list.return_record_buffer_size = 0;

	for (uint32 b = 0; b < kBufferCount; b++) {
		for (uint32 c = 0; c < kChannels; c++) {
			buffer_desc desc;
			desc.base = (char*)(device->buffers[b] + c);
			desc.stride = kChannels * sizeof(int16);
			if (user_memcpy(&list.playback_buffers[b][c], &desc,
					sizeof(desc)) != B_OK)
				return B_BAD_ADDRESS;
		}
	}
	return user_memcpy(data, &list, sizeof(list));
}


static status_t
buffer_exchange(speaker_device* device, multi_buffer_info* data)
{
	multi_buffer_info info;
	if (user_memcpy(&info, data, sizeof(info)) != B_OK)
		return B_BAD_ADDRESS;

	if (!device->running) {
		MutexLocker locker(device->lock);
		status_t status = start_playback(device);
		if (status != B_OK)
			return status;
	}

	status_t status = acquire_sem_etc(device->bufferSem, 1,
		B_CAN_INTERRUPT | B_RELATIVE_TIMEOUT, 100000);
	if (status != B_OK && status != B_TIMED_OUT)
		return status;

	cpu_status state = disable_interrupts();
	acquire_spinlock(&device->streamLock);
	// the buffer being played (the node fills the one before it), as hda
	info.playback_buffer_cycle = device->cycle;
	info.played_real_time = device->realTime;
	info.played_frames_count = device->framesPlayed;
	release_spinlock(&device->streamLock);
	restore_interrupts(state);

	info.record_buffer_cycle = 0;
	info.recorded_real_time = 0;
	info.recorded_frames_count = 0;
	return user_memcpy(data, &info, sizeof(info));
}


//	#pragma mark - device hooks


static status_t
speaker_open(const char* name, uint32 flags, void** cookie)
{
	speaker_device* device = sDevice;
	MutexLocker locker(device->lock);
	device->openCount++;
	*cookie = device;
	return B_OK;
}


static status_t
speaker_close(void* cookie)
{
	return B_OK;
}


static status_t
speaker_free(void* cookie)
{
	speaker_device* device = (speaker_device*)cookie;
	MutexLocker locker(device->lock);
	if (--device->openCount == 0)
		stop_playback(device);
	return B_OK;
}


static status_t
speaker_control(void* cookie, uint32 op, void* arg, size_t length)
{
	speaker_device* device = (speaker_device*)cookie;
	switch (op) {
		case B_MULTI_GET_DESCRIPTION:
			return get_description(device, (multi_description*)arg);
		case B_MULTI_GET_ENABLED_CHANNELS:
			return get_enabled_channels((multi_channel_enable*)arg);
		case B_MULTI_SET_ENABLED_CHANNELS:
		case B_MULTI_SET_GLOBAL_FORMAT:
			return B_OK;
		case B_MULTI_GET_GLOBAL_FORMAT:
			return get_global_format((multi_format_info*)arg);
		case B_MULTI_LIST_MIX_CONTROLS:
		{
			multi_mix_control_info info;
			if (user_memcpy(&info, arg, sizeof(info)) != B_OK)
				return B_BAD_ADDRESS;
			info.control_count = 0;
			return user_memcpy(arg, &info, sizeof(info));
		}
		case B_MULTI_GET_BUFFERS:
			return get_buffers(device, (multi_buffer_list*)arg);
		case B_MULTI_BUFFER_EXCHANGE:
			return buffer_exchange(device, (multi_buffer_info*)arg);
		case B_MULTI_BUFFER_FORCE_STOP:
		{
			MutexLocker locker(device->lock);
			stop_playback(device);
			return B_OK;
		}
	}
	return B_BAD_VALUE;
}


static status_t
speaker_read(void* cookie, off_t position, void* buffer, size_t* length)
{
	*length = 0;
	return B_NOT_ALLOWED;
}


static status_t
speaker_write(void* cookie, off_t position, const void* buffer,
	size_t* length)
{
	*length = 0;
	return B_NOT_ALLOWED;
}


//	#pragma mark - driver API


status_t
init_hardware()
{
	return B_OK;
}


status_t
init_driver()
{
	speaker_device* device = new(std::nothrow) speaker_device;
	if (device == NULL)
		return B_NO_MEMORY;
	memset((void*)device, 0, sizeof(*device));
	mutex_init(&device->lock, "apple_speaker");
	B_INITIALIZE_SPINLOCK(&device->streamLock);
	device->pmgrPs.area = device->pmgrMclk.area = device->mca.area
		= device->fifo.area = device->gpio.area = device->aopGpio.area
		= device->spi.area = device->i2c.area = -1;
	device->bufferArea = -1;
	device->bufferSem = -1;

	status_t status = map_registers(device->pmgrPs, kPmgrPs, 0x200,
		"apple_speaker pmgr");
	if (status == B_OK) {
		status = map_registers(device->pmgrMclk, kPmgrMclk, 0x100,
			"apple_speaker mclk");
	}
	if (status == B_OK)
		status = map_registers(device->mca, kMca, kMcaSize, "apple_speaker mca");
	if (status == B_OK) {
		status = map_registers(device->fifo, kMca2aFifo, 0x100,
			"apple_speaker fifo");
	}
	if (status == B_OK)
		status = map_registers(device->gpio, kGpio, 0x400, "apple_speaker gpio");
	if (status == B_OK) {
		status = map_registers(device->aopGpio, kAopGpio, 0x100,
			"apple_speaker aop gpio");
	}
	if (status == B_OK)
		status = map_registers(device->spi, kSpi2, 0x100, "apple_speaker spi");
	if (status == B_OK)
		status = map_registers(device->i2c, kI2c2, 0x100, "apple_speaker i2c");

	if (status == B_OK) {
		size_t size = (kFramesPerBuffer * kChannels * sizeof(int16)
			* kBufferCount + B_PAGE_SIZE - 1) & ~(size_t)(B_PAGE_SIZE - 1);
		void* buffers;
		device->bufferArea = create_area("apple_speaker buffers", &buffers,
			B_ANY_KERNEL_ADDRESS, size, B_FULL_LOCK,
			B_READ_AREA | B_WRITE_AREA | B_KERNEL_READ_AREA
				| B_KERNEL_WRITE_AREA);
		if (device->bufferArea < 0)
			status = device->bufferArea;
		else {
			for (uint32 i = 0; i < kBufferCount; i++) {
				device->buffers[i] = (int16*)buffers
					+ i * kFramesPerBuffer * kChannels;
			}
		}
	}
	if (status == B_OK) {
		device->bufferSem = create_sem(0, "apple_speaker buffer");
		if (device->bufferSem < 0)
			status = device->bufferSem;
	}

	if (status != B_OK) {
		ERROR("init failed: %s\n", strerror(status));
		unmap_registers(device->pmgrPs);
		unmap_registers(device->pmgrMclk);
		unmap_registers(device->mca);
		unmap_registers(device->fifo);
		unmap_registers(device->gpio);
		unmap_registers(device->aopGpio);
		unmap_registers(device->spi);
		unmap_registers(device->i2c);
		if (device->bufferArea >= 0)
			delete_area(device->bufferArea);
		mutex_destroy(&device->lock);
		delete device;
		return status;
	}

	sDevice = device;
	return B_OK;
}


void
uninit_driver()
{
	speaker_device* device = sDevice;
	if (device == NULL)
		return;
	{
		MutexLocker locker(device->lock);
		stop_playback(device);
	}
	delete_sem(device->bufferSem);
	delete_area(device->bufferArea);
	unmap_registers(device->pmgrPs);
	unmap_registers(device->pmgrMclk);
	unmap_registers(device->mca);
	unmap_registers(device->fifo);
	unmap_registers(device->gpio);
	unmap_registers(device->aopGpio);
	unmap_registers(device->spi);
	unmap_registers(device->i2c);
	mutex_destroy(&device->lock);
	delete device;
	sDevice = NULL;
}


const char**
publish_devices()
{
	return sDeviceNames;
}


device_hooks*
find_device(const char* name)
{
	static device_hooks hooks = {
		speaker_open, speaker_close, speaker_free, speaker_control,
		speaker_read, speaker_write, NULL, NULL, NULL, NULL
	};
	return &hooks;
}
