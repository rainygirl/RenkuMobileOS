/*
 * RenkuMobileOS: iPhone X (D221) touch screen.
 *
 * The touch controller sits on spi1 and boots from the host: power it (the
 * display PMU's analog rail), start its 24 MHz clock, reset it, then send it
 * the multi-touch firmware script over the HBPP bootloader protocol. After
 * that it speaks HIDSPI: when it pulls its interrupt line (an AOP GPIO) low
 * the host reads a 512 byte packet that holds an input report of the
 * "grape" interface: report 0x44, a 24 byte header and one 30 byte record
 * per finger.
 *
 * The screen is published as a tablet (input/tablet/apple_touch/0): a
 * finger presses the primary button where it lands and holds it until it
 * lifts, so that what is touched shows as pressed in every app; a moving
 * finger drags.
 *
 * The firmware script is made from the IPSW by tools/mtfw.py and installed
 * as data/firmware/multitouch/d221.rmtf. It is Apple's: it is not part of
 * the sources.
 *
 * The register map is that of D221 (ADT arm-io/spi1/multi-touch).
 */


#include <Drivers.h>
#include <KernelExport.h>
#include <driver_settings.h>
#include <fcntl.h>
#include <new>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <condition_variable.h>
#include <kernel.h>
#include <lock.h>
#include <util/AutoLock.h>

#include <keyboard_mouse_driver.h>


//#define TRACE_TOUCH
#ifdef TRACE_TOUCH
#	define TRACE(x...) dprintf("apple_touch: " x)
#else
#	define TRACE(x...)
#endif
#define ERROR(x...) dprintf("apple_touch: " x)


int32 api_version = B_CUR_DRIVER_API_VERSION;

static const char* sDeviceNames[] = { "input/tablet/apple_touch/0", NULL };

static const char* kFirmwarePaths[] = {
	"/boot/system/non-packaged/data/firmware/multitouch/d221.rmtf",
	"/boot/system/data/firmware/multitouch/d221.rmtf",
	NULL
};

// registers
static const phys_addr_t kSpiBase = 0x22e404000ULL;
static const phys_addr_t kGpioBase = 0x233100000ULL;
static const phys_addr_t kAopGpioBase = 0x2340f0000ULL;
static const phys_addr_t kI2cBase = 0x22e20c000ULL;
static const phys_addr_t kTouchClock = 0x232078000ULL;

enum {
	SPI_CTRL		= 0x00,
	SPI_CFG			= 0x04,
	SPI_STATUS		= 0x08,
	SPI_TXDATA		= 0x10,
	SPI_RXDATA		= 0x20,
	SPI_CLKDIV		= 0x30,
	SPI_COUNT		= 0x34,
	SPI_WORD_DELAY	= 0x38,
	SPI_COUNT_V1	= 0x4c,
};

static const uint32 kSpiCfgHbpp = 0x10401e;		// mode 3
static const uint32 kSpiCfgHidspi = 0x4018;		// mode 0
static const uint32 kSpiFifoSize = 16;
static const uint32 kHbppClockDivider = 8;
static const bigtime_t kHbppByteGap = 5;
static const bigtime_t kChipSelectDelay = 200;

static const uint32 kPinReset = 0x21;
static const uint32 kPinChipSelect = 0x8a;
static const uint32 kAopPinInterrupt = 0x15;

// display PMU on i2c3: register 5 holds the touch rails
static const uint32 kPmuAddress = 0x2a;
static const uint32 kPmuRailRegister = 0x05;
static const uint32 kPmuRailValue = 0x0f;

// HIDSPI
static const size_t kPadding = 4;
static const size_t kPacketSize = 512;
static const size_t kTransferSize = kPadding + kPacketSize;
static const uint8 kPacketRead = 0x20;
static const uint8 kMessageInputReport = 0x10;
static const uint8 kReportMultitouch = 0x44;
static const size_t kFingerSize = 30;

// gestures
// how far a finger may roll before a tap becomes a drag, as a fraction of
// the screen's width and height (about 4 mm either way on a D221)
static const float kTapDistanceX = 0.065f;
static const float kTapDistanceY = 0.03f;
static const int32 kQueueSize = 64;

enum {
	BUTTON_PRIMARY		= 0x01,
	BUTTON_SECONDARY	= 0x02,
};

enum gesture_state {
	GESTURE_NONE,		// no finger
	GESTURE_PENDING,	// a finger that has not moved yet (the button is down)
	GESTURE_DRAG,		// a finger that moves
};


struct mapping {
	area_id		area;
	uint8*		base;
};

struct touch_device {
	mutex				lock;
	ConditionVariable	condition;

	tablet_movement		queue[kQueueSize];
	int32				queueStart;
	int32				queueCount;
	bigtime_t			clickSpeed;

	thread_id			thread;
	volatile bool		stop;
	volatile bool		failed;
	uint32				goodPackets;
	uint32				badPackets;
	int32				openCount;

	mapping				spi;
	mapping				gpio;
	mapping				aopGpio;
	mapping				i2c;
	mapping				clock;

	// raw coordinates of the left, right, top and bottom screen edges
	int32				minX;
	int32				maxX;
	int32				minY;
	int32				maxY;
	bool				traceRaw;

	gesture_state		state;
	bigtime_t			contactTime;
	float				startX;
	float				startY;
	float				lastX;
	float				lastY;
	bigtime_t			lastClickTime;
	float				lastClickX;
	float				lastClickY;
	int32				clickCount;
};

static touch_device* sDevice;


//	#pragma mark - registers


static status_t
map_registers(mapping& map, phys_addr_t address, const char* name)
{
	phys_addr_t page = address & ~(phys_addr_t)(B_PAGE_SIZE - 1);
	void* virt;
	map.area = map_physical_memory(name, page, B_PAGE_SIZE,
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


static void
set_gpio(touch_device* device, uint32 pin, bool high)
{
	uint32 value = rd(device->gpio, 4 * pin);
	wr(device->gpio, 4 * pin, (value & ~1u) | (high ? 1 : 0));
}


static bool
interrupt_pending(touch_device* device)
{
	// active low, level
	return (rd(device->aopGpio, 4 * kAopPinInterrupt) & 1) == 0;
}


//	#pragma mark - power


/*!	Writes a register of the display PMU (i2c3 is a PA Semi style
	controller: commands go into its TX FIFO).
*/
static void
pmu_write(touch_device* device, uint32 reg, uint32 value)
{
	wr(device->i2c, 0x14, rd(device->i2c, 0x14));
	wr(device->i2c, 0x00, 0x100 | (kPmuAddress << 1));
	wr(device->i2c, 0x00, reg);
	wr(device->i2c, 0x00, 0x200 | value);
	snooze(2000);
	if ((rd(device->i2c, 0x14) & (1 << 21)) != 0)
		ERROR("PMU write %#" B_PRIx32 " not acknowledged\n", reg);
}


static void
clock_enable(touch_device* device)
{
	uint32 value = rd(device->clock, 0);
	if ((value & 0x80000000) == 0 && (value & 0x80000) != 0)
		return;
	wr(device->clock, 0, value & 0x7fffffff);
	wr(device->clock, 0, (value & 0x7ffffc00) | 1 | 0x80000);
	for (int i = 0; i < 1000 && (rd(device->clock, 0) & (1 << 18)) != 0; i++)
		spin(10);
}


static void
reset_controller(touch_device* device)
{
	set_gpio(device, kPinChipSelect, true);
	set_gpio(device, kPinReset, false);
	snooze(50000);
	set_gpio(device, kPinReset, true);
	snooze(100000);
}


//	#pragma mark - SPI


static void
spi_transfer(touch_device* device, uint32 config, const uint8* tx, uint8* rx,
	size_t length)
{
	const mapping& spi = device->spi;
	size_t sent = 0;
	size_t received = 0;

	wr(spi, SPI_COUNT, length);
	wr(spi, SPI_COUNT_V1, length);
	wr(spi, SPI_CLKDIV, config == kSpiCfgHbpp ? kHbppClockDivider : 8);
	wr(spi, SPI_WORD_DELAY, 0);
	wr(spi, SPI_STATUS, 0x40000f);
	wr(spi, SPI_CFG, config);
	set_gpio(device, kPinChipSelect, false);
	// the controller wants time between chip select and the first clock
	// (the firmware's SPI config: CS Delay 200000 ns)
	spin(kChipSelectDelay);
	wr(spi, SPI_CTRL, 0xd);

	size_t prefill = config == kSpiCfgHbpp ? 1 : kSpiFifoSize;
	while (sent < length && sent < prefill)
		wr(spi, SPI_TXDATA, tx != NULL ? tx[sent++] : (sent++, 0));

	bigtime_t timeout = system_time() + 100000 + length * 200;
	while (received < length) {
		uint32 status = rd(spi, SPI_STATUS);
		wr(spi, SPI_STATUS, status);
		uint32 rxLevel = (status >> 11) & 0x1f;
		for (uint32 i = 0; i < rxLevel && received < length; i++) {
			uint8 byte = rd(spi, SPI_RXDATA);
			if (rx != NULL)
				rx[received] = byte;
			received++;
		}
		uint32 txFree = kSpiFifoSize - ((status >> 6) & 0x1f);
		if (config == kSpiCfgHbpp && txFree > 1) {
			// the bootloader wants gaps between the bytes
			txFree = 1;
			spin(kHbppByteGap);
		}
		for (uint32 i = 0; i < txFree && sent < length; i++)
			wr(spi, SPI_TXDATA, tx != NULL ? tx[sent++] : (sent++, 0));
		if (system_time() > timeout) {
			ERROR("SPI timeout: sent %" B_PRIuSIZE " received %" B_PRIuSIZE
				"\n", sent, received);
			break;
		}
	}

	set_gpio(device, kPinChipSelect, true);
	wr(spi, SPI_CTRL, 0);
}


//	#pragma mark - HBPP bootloader


static uint8*
hbpp_encode(uint8* p, uint32 word)
{
	p[0] = word >> 8;
	p[1] = word;
	p[2] = word >> 24;
	p[3] = word >> 16;
	return p + 4;
}


static uint32
hbpp_decode(const uint8* p)
{
	return p[0] << 8 | p[1] | (uint32)p[2] << 24 | p[3] << 16;
}


static uint16
byte_sum(const uint8* p, size_t length)
{
	uint16 sum = 0;
	while (length-- > 0)
		sum += *p++;
	return sum;
}


static uint16
hbpp_ack(touch_device* device)
{
	uint8 tx[2] = { 0x1a, 0xa1 };
	uint8 rx[2];
	snooze(50);
	spi_transfer(device, kSpiCfgHbpp, tx, rx, 2);
	return rx[0] << 8 | rx[1];
}


static status_t
hbpp_rmw(touch_device* device, uint32 address, uint32 mask, uint32 value,
	bool skipCheck)
{
	uint8 tx[16];
	uint8 rx[16];
	tx[0] = 0x1e;
	tx[1] = 0x33;
	hbpp_encode(hbpp_encode(hbpp_encode(tx + 2, address), mask), value);
	uint16 sum = byte_sum(tx + 2, 12);
	tx[14] = sum >> 8;
	tx[15] = sum;
	spi_transfer(device, kSpiCfgHbpp, tx, rx, sizeof(tx));
	uint16 ack = hbpp_ack(device);
	if (!skipCheck && ack != 0x4ad1) {
		ERROR("RMW %#" B_PRIx32 ": ack %04x\n", address, ack);
		return B_ERROR;
	}
	return B_OK;
}


static status_t
hbpp_read(touch_device* device, uint32 address, uint32* _value)
{
	uint8 tx[8];
	uint8 rx[8];
	tx[0] = 0x1c;
	tx[1] = 0x73;
	hbpp_encode(tx + 2, address);
	uint16 sum = byte_sum(tx + 2, 4);
	tx[6] = sum >> 8;
	tx[7] = sum;
	spi_transfer(device, kSpiCfgHbpp, tx, rx, sizeof(tx));

	static const uint8 kLongAck[8]
		= { 0x1a, 0xa1, 0x18, 0xe1, 0x18, 0xe1, 0x18, 0xe1 };
	// the answer can take a while once the controller's CPU runs
	bigtime_t timeout = system_time() + 200000;
	do {
		snooze(500);
		spi_transfer(device, kSpiCfgHbpp, kLongAck, rx, sizeof(rx));
	} while (rx[0] == 0x48 && rx[1] == 0x79 && system_time() < timeout);
	if (rx[0] != 0x4c || rx[1] != 0x39
		|| byte_sum(rx + 2, 4) != (uint16)(rx[6] << 8 | rx[7])) {
		static int32 sLogged;
		if (atomic_add(&sLogged, 1) < 6) {
			ERROR("read %#" B_PRIx32 ": %02x %02x %02x %02x %02x %02x %02x "
				"%02x\n", address, rx[0], rx[1], rx[2], rx[3], rx[4], rx[5],
				rx[6], rx[7]);
		}
		return B_ERROR;
	}
	*_value = hbpp_decode(rx + 2);
	return B_OK;
}


static status_t
hbpp_write(touch_device* device, uint32 address, const uint8* data,
	uint32 length)
{
	uint32 words = (length + 3) / 4;
	uint32 size = 10 + words * 4 + 4;
	uint32 pad = (4 - size % 4) % 4;
	uint8* buffer = (uint8*)malloc(size + pad);
	if (buffer == NULL)
		return B_NO_MEMORY;

	for (uint32 i = 0; i < pad; i += 2) {
		buffer[i] = 0x18;
		buffer[i + 1] = 0xe1;
	}
	uint8* tx = buffer + pad;
	tx[0] = 0x30;
	tx[1] = 0x01;
	tx[2] = (words - 1) >> 8;
	tx[3] = words - 1;
	hbpp_encode(tx + 4, address);
	uint16 sum = byte_sum(tx + 2, 6);
	tx[8] = sum >> 8;
	tx[9] = sum;
	uint8* p = tx + 10;
	uint32 total = 0;
	for (uint32 i = 0; i < words; i++) {
		uint8 b[4] = { 0, 0, 0, 0 };
		uint32 left = length - 4 * i;
		memcpy(b, data + 4 * i, left < 4 ? left : 4);
		total += b[0] + b[1] + b[2] + b[3];
		p = hbpp_encode(p, b[0] | b[1] << 8 | b[2] << 16 | (uint32)b[3] << 24);
	}
	hbpp_encode(p, total);

	spi_transfer(device, kSpiCfgHbpp, buffer, NULL, size + pad);
	free(buffer);
	// give the controller time to take the data in
	snooze(1000 + size / 8);

	// once the controller's CPU runs, acknowledgements can lag behind
	uint16 ack = hbpp_ack(device);
	for (int i = 0; i < 3 && ack != 0x4bc1; i++) {
		snooze(5000);
		ack = hbpp_ack(device);
	}
	if (ack != 0x4bc1) {
		TRACE("write %#" B_PRIx32 " (%" B_PRIu32 " bytes): ack %04x\n",
			address, length, ack);
		return B_ERROR;
	}
	return B_OK;
}


/*!	Runs the firmware script (see tools/mtfw.py for its format). */
static status_t
load_firmware(touch_device* device, const uint8* data, size_t size)
{
	if (size < 12 || memcmp(data, "RMTF", 4) != 0)
		return B_BAD_DATA;

	uint32 count;
	memcpy(&count, data + 8, 4);
	const uint8* p = data + 12;
	const uint8* end = data + size;

	for (uint32 i = 0; i < count; i++) {
		if (p + 20 > end || device->stop)
			return B_BAD_DATA;
		uint8 type = p[0];
		uint8 flags = p[1];
		uint32 address, mask, value, length;
		memcpy(&address, p + 4, 4);
		memcpy(&mask, p + 8, 4);
		memcpy(&value, p + 12, 4);
		memcpy(&length, p + 16, 4);
		p += 20;

		status_t status = B_OK;
		switch (type) {
			case 1:
				if (p + length > end)
					return B_BAD_DATA;
				for (int attempt = 0; attempt < 4; attempt++) {
					status = hbpp_write(device, address, p, length);
					if (status == B_OK)
						break;
				}
				p += (length + 3) & ~3;
				break;

			case 2:
				status = hbpp_rmw(device, address, mask, value,
					(flags & 1) != 0);
				break;

			case 3:
			{
				bigtime_t timeout = system_time() + length * 1000LL;
				uint32 read = 0;
				int reads = 0, good = 0;
				for (;;) {
					status = hbpp_read(device, address, &read);
					reads++;
					if (status == B_OK)
						good++;
					if (status == B_OK && (read & mask) == value)
						break;
					if (system_time() > timeout) {
						ERROR("poll %#" B_PRIx32 ": %d reads, %d answered, last "
							"%#" B_PRIx32 "\n", address, reads, good, read);
						status = B_TIMED_OUT;
						break;
					}
					snooze(1000);
				}
				break;
			}

			default:
				return B_BAD_DATA;
		}

		if (status != B_OK) {
			ERROR("firmware step %" B_PRIu32 " (type %u, address %#" B_PRIx32
				") failed\n", i, type, address);
			return status;
		}
	}
	return B_OK;
}


static status_t
read_firmware(uint8** _data, size_t* _size)
{
	for (int i = 0; kFirmwarePaths[i] != NULL; i++) {
		int fd = open(kFirmwarePaths[i], O_RDONLY);
		if (fd < 0)
			continue;
		off_t size = lseek(fd, 0, SEEK_END);
		lseek(fd, 0, SEEK_SET);
		uint8* data = size > 0 && size < 8 * 1024 * 1024
			? (uint8*)malloc(size) : NULL;
		if (data == NULL) {
			close(fd);
			return B_NO_MEMORY;
		}
		ssize_t bytesRead = read(fd, data, size);
		close(fd);
		if (bytesRead != size) {
			free(data);
			return B_IO_ERROR;
		}
		*_data = data;
		*_size = size;
		return B_OK;
	}
	ERROR("no firmware (%s)\n", kFirmwarePaths[0]);
	return B_ENTRY_NOT_FOUND;
}


/*!	Powers the controller up into its bootloader and loads the firmware. */
static status_t
boot_controller(touch_device* device)
{
	uint8* firmware;
	size_t firmwareSize;
	status_t status = read_firmware(&firmware, &firmwareSize);
	if (status != B_OK)
		return status;

	clock_enable(device);

	// the first rail write after boot does not always take: check that the
	// bootloader answers before sending it the firmware
	status = B_ERROR;
	for (int attempt = 0; attempt < 3 && status != B_OK; attempt++) {
		pmu_write(device, kPmuRailRegister, kPmuRailValue);
		snooze(10000);
		reset_controller(device);

		static const uint8 kProbe[4] = { 0x1a, 0xa1, 0x18, 0xe1 };
		uint8 rx[4];
		for (int i = 0; i < 3; i++) {
			spi_transfer(device, kSpiCfgHbpp, kProbe, rx, sizeof(rx));
			if ((rx[0] == 0x1f && rx[1] == 0x01) || (rx[0] == 0x48
					&& rx[1] == 0x79)) {
				status = B_OK;
				break;
			}
		}
		if (status != B_OK)
			ERROR("no bootloader (%02x %02x %02x %02x)\n", rx[0], rx[1],
				rx[2], rx[3]);
	}

	if (status == B_OK) {
		bigtime_t start = system_time();
		status = load_firmware(device, firmware, firmwareSize);
		dprintf("apple_touch: firmware %s in %" B_PRId64 " ms\n",
			status == B_OK ? "loaded" : "failed",
			(system_time() - start) / 1000);
	}
	free(firmware);
	return status;
}


//	#pragma mark - events


static void
queue_movement(touch_device* device, uint32 buttons, int32 clicks, float x,
	float y)
{
	tablet_movement movement;
	memset(&movement, 0, sizeof(movement));
	movement.xpos = x;
	movement.ypos = y;
	// the tablet add-on only sends events while there is contact, so a
	// release is a contact without a button
	movement.has_contact = true;
	// the tablet add-on maps the tip switch to the primary button
	movement.switches = (buttons & BUTTON_PRIMARY) != 0 ? B_TIP_SWITCH : 0;
	movement.buttons = buttons & BUTTON_SECONDARY;
	movement.pressure = buttons != 0 ? 1.0f : 0.0f;
	movement.clicks = clicks;
	movement.timestamp = system_time();

	MutexLocker locker(device->lock);
	if (device->queueCount == kQueueSize) {
		device->queueStart = (device->queueStart + 1) % kQueueSize;
		device->queueCount--;
	}
	device->queue[(device->queueStart + device->queueCount) % kQueueSize]
		= movement;
	device->queueCount++;
	device->condition.NotifyAll();
}


static inline float
distance(float delta)
{
	return delta < 0 ? -delta : delta;
}


static void
press_primary(touch_device* device)
{
	bigtime_t now = system_time();
	bigtime_t clickSpeed;
	{
		MutexLocker locker(device->lock);
		clickSpeed = device->clickSpeed;
	}
	float x = device->startX;
	float y = device->startY;

	if (device->lastClickTime + clickSpeed > now
		&& distance(x - device->lastClickX) < kTapDistanceX
		&& distance(y - device->lastClickY) < kTapDistanceY) {
		// put the second tap exactly on the first one
		device->clickCount++;
		x = device->lastClickX;
		y = device->lastClickY;
		device->startX = x;
		device->startY = y;
	} else
		device->clickCount = 1;

	device->lastClickTime = now;
	device->lastClickX = x;
	device->lastClickY = y;
	queue_movement(device, BUTTON_PRIMARY, device->clickCount, x, y);
}


static void
finger_lifted(touch_device* device)
{
	if (device->state != GESTURE_NONE) {
		dprintf("apple_touch: up (%s)\n", device->state == GESTURE_PENDING
			? "tap" : "drag");
	}
	switch (device->state) {
		case GESTURE_PENDING:
			// the button went down with the finger
			queue_movement(device, 0, 0, device->startX, device->startY);
			break;
		case GESTURE_DRAG:
			queue_movement(device, 0, 0, device->lastX, device->lastY);
			break;
		default:
			break;
	}
	device->state = GESTURE_NONE;
}


/*!	Maps \a raw to 0..1, where \a first is the raw value at the left or top
	edge and \a last the one at the right or bottom edge.
*/
static float
scale(int32 raw, int32 first, int32 last)
{
	float value = (float)(raw - first) / (last != first ? last - first : 1);
	if (value < 0.0f)
		return 0.0f;
	if (value > 1.0f)
		return 1.0f;
	return value;
}


static void
finger_at(touch_device* device, int32 rawX, int32 rawY)
{
	float x = scale(rawX, device->minX, device->maxX);
	float y = scale(rawY, device->minY, device->maxY);

	if (device->state == GESTURE_NONE) {
		dprintf("apple_touch: down at %" B_PRId32 ",%" B_PRId32 " (%d%%, %d%%)"
			"\n", rawX, rawY, (int)(x * 100), (int)(y * 100));
	}

	switch (device->state) {
		case GESTURE_NONE:
			// a new contact: move the pointer there and press, so that a
			// button shows pressed for as long as the finger is on it
			device->state = GESTURE_PENDING;
			device->contactTime = system_time();
			device->startX = x;
			device->startY = y;
			queue_movement(device, 0, 0, x, y);
			press_primary(device);
			break;

		case GESTURE_PENDING:
			// a finger rolls a little while it rests: only a real move drags
			if (distance(x - device->startX) >= kTapDistanceX
				|| distance(y - device->startY) >= kTapDistanceY) {
				device->state = GESTURE_DRAG;
				queue_movement(device, BUTTON_PRIMARY, 0, x, y);
			}
			break;

		case GESTURE_DRAG:
			if (x != device->lastX || y != device->lastY)
				queue_movement(device, BUTTON_PRIMARY, 0, x, y);
			break;

	}

	device->lastX = x;
	device->lastY = y;
}


static uint16
crc16(const uint8* p, size_t length)
{
	uint16 crc = 0;
	while (length-- > 0) {
		crc ^= *p++;
		for (int i = 0; i < 8; i++)
			crc = (crc & 1) != 0 ? (crc >> 1) ^ 0xa001 : crc >> 1;
	}
	return crc;
}


/*!	Handles one HIDSPI packet: the first finger of a multi-touch report
	drives the pointer.
*/
static bool
handle_packet(touch_device* device, const uint8* packet)
{
	uint16 length = packet[6] | packet[7] << 8;
	if (packet[0] != kPacketRead)
		return false;
	if (length < 8 || length > kPacketSize - 10
		|| crc16(packet, kPacketSize - 2)
			!= (packet[kPacketSize - 2] | packet[kPacketSize - 1] << 8)) {
		device->badPackets++;
		return false;
	}
	device->goodPackets++;

	const uint8* message = packet + 8;
	uint16 reportLength = message[6] | message[7] << 8;
	if (message[0] != kMessageInputReport || reportLength + 8u > length)
		return false;

	const uint8* report = message + 8;
	if (reportLength < 18 || report[0] != kReportMultitouch)
		return false;

	uint32 headerSize = report[2];
	uint32 fingers = report[16];
	uint32 fingerSize = report[17];
	if (fingerSize < 8)
		fingerSize = kFingerSize;

	for (uint32 i = 0; i < fingers; i++) {
		const uint8* finger = report + headerSize + i * fingerSize;
		if (finger + 8 > report + reportLength)
			break;
		uint8 state = finger[1];
		int16 x = finger[4] | finger[5] << 8;
		int16 y = finger[6] | finger[7] << 8;
		if (device->traceRaw)
			dprintf("apple_touch: finger %u state %u x %d y %d\n", finger[0],
				state, x, y);
		// 3: touch down, 4: touching; the others are hovering or lifted
		if (state == 3 || state == 4) {
			finger_at(device, x, y);
			return true;
		}
	}
	finger_lifted(device);
	return true;
}


static void load_settings(touch_device* device);


static status_t
touch_thread(void* data)
{
	touch_device* device = (touch_device*)data;

	// not in init_driver(): that can run while devfs holds its locks
	load_settings(device);
	status_t status = B_ERROR;
	for (int attempt = 0; attempt < 3 && status != B_OK && !device->stop;
			attempt++) {
		status = boot_controller(device);
	}
	if (status != B_OK) {
		device->failed = true;
		return status;
	}

	uint8* tx = (uint8*)calloc(1, kTransferSize);
	uint8* rx = (uint8*)malloc(kTransferSize);
	if (tx == NULL || rx == NULL) {
		free(tx);
		free(rx);
		return B_NO_MEMORY;
	}

	int32 idlePackets = 0;
	bigtime_t settingsTime = system_time();
	uint32 lastBad = 0;
	while (!device->stop) {
		if (system_time() - settingsTime > 5000000) {
			// pick up changed limits and tracing without a restart
			load_settings(device);
			settingsTime = system_time();
			if (device->badPackets != lastBad) {
				dprintf("apple_touch: %" B_PRIu32 " good, %" B_PRIu32
					" bad packets\n", device->goodPackets, device->badPackets);
				lastBad = device->badPackets;
			}
		}
		if (!interrupt_pending(device)) {
			idlePackets = 0;
			snooze(4000);
			continue;
		}
		spi_transfer(device, kSpiCfgHidspi, tx, rx, kTransferSize);
		// read reports back to back while the line is low, so that the
		// pointer does not fall behind the finger
		if (handle_packet(device, rx + kPadding))
			idlePackets = 0;
		else if (++idlePackets > 8) {
			// the line stays low without input: do not spin on it
			snooze(2000);
		}
	}

	free(tx);
	free(rx);
	return B_OK;
}


//	#pragma mark - device hooks


static void
load_settings(touch_device* device)
{
	// measured on a D221 (the sensor's y axis points up); driver settings
	// "apple_touch" can override them: left, right, top, bottom
	device->minX = 0;
	device->maxX = 5720;
	device->minY = 13100;
	device->maxY = -100;
	device->traceRaw = false;

	void* handle = load_driver_settings("apple_touch");
	if (handle == NULL)
		return;
	const char* value;
	if ((value = get_driver_parameter(handle, "min_x", NULL, NULL)) != NULL)
		device->minX = strtol(value, NULL, 0);
	if ((value = get_driver_parameter(handle, "max_x", NULL, NULL)) != NULL)
		device->maxX = strtol(value, NULL, 0);
	if ((value = get_driver_parameter(handle, "min_y", NULL, NULL)) != NULL)
		device->minY = strtol(value, NULL, 0);
	if ((value = get_driver_parameter(handle, "max_y", NULL, NULL)) != NULL)
		device->maxY = strtol(value, NULL, 0);
	device->traceRaw = get_driver_boolean_parameter(handle, "trace", false,
		true);
	unload_driver_settings(handle);
}


static status_t
touch_open(const char*, uint32, void** _cookie)
{
	touch_device* device = sDevice;
	MutexLocker locker(device->lock);

	if (device->thread >= 0 && device->failed) {
		// the last boot failed: try again
		status_t result;
		wait_for_thread(device->thread, &result);
		device->thread = -1;
	}
	if (device->openCount++ == 0 && device->thread < 0) {
		device->failed = false;
		device->queueStart = 0;
		device->queueCount = 0;
		device->stop = false;
		device->thread = spawn_kernel_thread(touch_thread, "apple_touch",
			B_DISPLAY_PRIORITY, device);
		if (device->thread >= 0)
			resume_thread(device->thread);
	}
	*_cookie = device;
	return B_OK;
}


static status_t
touch_close(void*)
{
	touch_device* device = sDevice;
	MutexLocker locker(device->lock);
	device->openCount--;
	// wake up readers: the tablet add-on reads until the file is closed
	device->condition.NotifyAll();
	return B_OK;
}


static status_t
touch_free(void*)
{
	return B_OK;
}


static status_t
touch_control(void*, uint32 op, void* buffer, size_t length)
{
	touch_device* device = sDevice;

	switch (op) {
		case B_GET_DEVICE_NAME:
		{
			static const char kName[] = "Apple Touch Screen";
			if (!IS_USER_ADDRESS(buffer))
				return B_BAD_ADDRESS;
			return user_strlcpy((char*)buffer, kName, length) >= 0
				? B_OK : B_BAD_ADDRESS;
		}

		case MS_READ:
		{
			if (length < sizeof(tablet_movement))
				return B_BUFFER_OVERFLOW;
			if (!IS_USER_ADDRESS(buffer))
				return B_BAD_ADDRESS;

			MutexLocker locker(device->lock);
			while (device->queueCount == 0) {
				if (device->openCount == 0 || device->stop)
					return B_FILE_ERROR;
				status_t status = device->condition.Wait(&device->lock,
					B_CAN_INTERRUPT);
				if (status == B_INTERRUPTED)
					return status;
			}
			tablet_movement movement = device->queue[device->queueStart];
			device->queueStart = (device->queueStart + 1) % kQueueSize;
			device->queueCount--;
			locker.Unlock();

			return user_memcpy(buffer, &movement, sizeof(movement)) == B_OK
				? B_OK : B_BAD_ADDRESS;
		}

		case MS_NUM_EVENTS:
		{
			MutexLocker locker(device->lock);
			return device->queueCount;
		}

		case MS_SET_CLICKSPEED:
		{
			bigtime_t clickSpeed;
			if (!IS_USER_ADDRESS(buffer)
				|| user_memcpy(&clickSpeed, buffer, sizeof(clickSpeed))
					!= B_OK) {
				return B_BAD_ADDRESS;
			}
			MutexLocker locker(device->lock);
			device->clickSpeed = clickSpeed;
			return B_OK;
		}
	}

	return B_DEV_INVALID_IOCTL;
}


static status_t
touch_read(void*, off_t, void*, size_t* _length)
{
	*_length = 0;
	return B_NOT_ALLOWED;
}


static status_t
touch_write(void*, off_t, const void*, size_t* _length)
{
	*_length = 0;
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
	TRACE("init_driver\n");
	touch_device* device = new(std::nothrow) touch_device;
	if (device == NULL)
		return B_NO_MEMORY;
	memset((void*)device, 0, sizeof(*device));
	mutex_init(&device->lock, "apple_touch");
	device->condition.Init(device, "apple_touch events");
	device->thread = -1;
	device->clickSpeed = 500000;
	device->spi.area = device->gpio.area = device->aopGpio.area
		= device->i2c.area = device->clock.area = -1;

	status_t status = map_registers(device->spi, kSpiBase, "apple_touch spi");
	if (status == B_OK)
		status = map_registers(device->gpio, kGpioBase, "apple_touch gpio");
	if (status == B_OK) {
		status = map_registers(device->aopGpio, kAopGpioBase,
			"apple_touch aop gpio");
	}
	if (status == B_OK)
		status = map_registers(device->i2c, kI2cBase, "apple_touch i2c");
	if (status == B_OK) {
		status = map_registers(device->clock, kTouchClock,
			"apple_touch clock");
	}
	if (status != B_OK) {
		ERROR("cannot map the registers: %s\n", strerror(status));
		unmap_registers(device->spi);
		unmap_registers(device->gpio);
		unmap_registers(device->aopGpio);
		unmap_registers(device->i2c);
		unmap_registers(device->clock);
		mutex_destroy(&device->lock);
		delete device;
		return B_ERROR;
	}

	sDevice = device;
	TRACE("init_driver done\n");
	return B_OK;
}


void
uninit_driver()
{
	TRACE("uninit_driver\n");
	touch_device* device = sDevice;
	if (device == NULL)
		return;

	device->stop = true;
	{
		MutexLocker locker(device->lock);
		device->condition.NotifyAll();
	}
	if (device->thread >= 0) {
		status_t result;
		wait_for_thread(device->thread, &result);
	}
	unmap_registers(device->spi);
	unmap_registers(device->gpio);
	unmap_registers(device->aopGpio);
	unmap_registers(device->i2c);
	unmap_registers(device->clock);
	mutex_destroy(&device->lock);
	delete device;
	sDevice = NULL;
}


const char**
publish_devices()
{
	TRACE("publish_devices\n");
	return sDeviceNames;
}


device_hooks*
find_device(const char* name)
{
	TRACE("find_device %s\n", name);
	static device_hooks hooks = {
		touch_open, touch_close, touch_free, touch_control, touch_read,
		touch_write, NULL, NULL, NULL, NULL
	};
	return &hooks;
}
