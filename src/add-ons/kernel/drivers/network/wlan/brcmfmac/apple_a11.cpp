/*
 * RenkuMobileOS: Apple A11 (T8015) platform support for the iPhone X WLAN
 * (BCM4357 "herculesk" on apcie port 3).
 *
 *  - SMC: wakes the SMC's RTKit coprocessor and writes the PMU GPIO key
 *    "gP0e" (WL_REG_ON)
 *  - apcie: brings up root port 3 (PERST#/CLKREQ# on AP GPIOs 167/163),
 *    assigns a bus number and the BARs
 *  - DART: maps a DMA pool at I/O address 0x80000000 (stream 0)
 *
 * All addresses are the ones of the D221 Apple device tree. Mainline device
 * trees for the A11 do not describe these blocks, so they are not looked
 * up.
 *
 * Distributed under the terms of the ISC license (see brcmfmac.h).
 */


#include "brcmf_pcie.h"
#include "brcmfmac.h"

#include <stdlib.h>
#include <string.h>

#include <arch/arm64/renku_fdt.h>


//#define TRACE_A11
#ifdef TRACE_A11
#	define A11_TRACE(x...) dprintf("brcmfmac/a11: " x)
#else
#	define A11_TRACE(x...) ;
#endif
#define A11_INFO(x...) dprintf("brcmfmac/a11: " x)


// #pragma mark - addresses (D221 ADT)


static const uint64 kApcieConfig		= 0x610000000ULL;	// ECAM, 16 MB
static const uint64 kApcieConfigSize	= 0x1000000;
static const uint64 kApciePort3			= 0x604000000ULL;
static const uint64 kApciePhy[3]		= { 0x600000000ULL, 0x600080000ULL,
											0x6000c0000ULL };
static const uint64 kApciePhySize[3]	= { 0x50000, 0x4000, 0x40000 };
static const uint64 kDartApcie3			= 0x604008000ULL;
static const uint64 kGpioBase			= 0x233100000ULL;
static const uint64 kPmgrBase			= 0x232080000ULL;	// + 0x80000
static const uint64 kSmcMailbox			= 0x236808000ULL;
static const uint64 kSmcSram			= 0x236e00000ULL;
static const uint64 kSmcSramSize		= 0x40000;

// 32 bit memory window: PCI 0x40000000 is CPU 0x6_40000000
static const uint64 kMmioCpuOffset		= 0x600000000ULL;
static const uint32 kMmioStart			= 0x40000000;
static const uint32 kMmioEnd			= 0x80000000;

static const uint32 kPort				= 3;
static const uint32 kPerstGpio			= 167;
static const uint32 kClkreqGpio			= 163;
static const uint32 kLtssmL0			= 0x11;

// PMGR power states, as offsets from kPmgrBase
static const uint32 kPcieDomains[] = {
	0x148,	// pcie_ref
	0x320,	// pcie_aux
	0x328,	// ans2, parent of pcie_direct
	0x330,	// pcie_direct
	0x318,	// pcie
};

static const uint32 kDmaPoolSize		= 2 * 1024 * 1024;
static const uint32 kDmaIovaBase		= 0x80000000;


// #pragma mark - helpers


static inline uint32
read32(volatile uint8* base, uint32 offset)
{
	return *(volatile uint32*)(base + offset);
}


static inline void
write32(volatile uint8* base, uint32 offset, uint32 value)
{
	*(volatile uint32*)(base + offset) = value;
}


static inline void
rmw32(volatile uint8* base, uint32 offset, uint32 clear, uint32 set)
{
	write32(base, offset, (read32(base, offset) & ~clear) | set);
}


static bool
poll32(volatile uint8* base, uint32 offset, uint32 mask, uint32 min,
	uint32 max, bigtime_t timeout, const char* what)
{
	bigtime_t end = system_time() + timeout;
	uint32 value;
	do {
		value = read32(base, offset) & mask;
		if (value >= min && value <= max)
			return true;
		snooze(1000);
	} while (system_time() < end);
	A11_INFO("%s timed out (%#" B_PRIx32 ")\n", what, value);
	return false;
}


static void
dcache_clean_invalidate(addr_t start, size_t size)
{
	uint64 ctr;
	asm volatile("mrs %0, ctr_el0" : "=r"(ctr));
	size_t line = 4 << ((ctr >> 16) & 0xf);
	for (addr_t address = start & ~(addr_t)(line - 1); address < start + size;
			address += line) {
		asm volatile("dc civac, %0" : : "r"(address) : "memory");
	}
	asm volatile("dsb sy" : : : "memory");
}


static volatile uint8*
map_registers(const char* name, uint64 physical, size_t size, area_id* _area)
{
	size_t offset = physical & (B_PAGE_SIZE - 1);
	size_t mapSize = (offset + size + B_PAGE_SIZE - 1) & ~(B_PAGE_SIZE - 1);
	void* virt;
	area_id area = map_physical_memory(name, physical - offset, mapSize,
		B_ANY_KERNEL_ADDRESS | B_UNCACHED_MEMORY,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, &virt);
	if (area < 0)
		return NULL;
	*_area = area;
	return (volatile uint8*)virt + offset;
}


/*!	Allocates physically contiguous memory and returns a Normal non-cacheable
	alias of it. The cached mapping is cleaned once and not used again.
*/
static uint8*
alloc_dma_memory(const char* name, size_t size, phys_addr_t* _physical,
	area_id* _cachedArea, area_id* _area)
{
	void* cached;
	area_id cachedArea = create_area(name, &cached, B_ANY_KERNEL_ADDRESS,
		size, B_CONTIGUOUS, B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA);
	if (cachedArea < 0)
		return NULL;

	physical_entry entry;
	if (get_memory_map(cached, size, &entry, 1) != B_OK) {
		delete_area(cachedArea);
		return NULL;
	}
	memset(cached, 0, size);
	dcache_clean_invalidate((addr_t)cached, size);

	void* virt;
	area_id area = map_physical_memory(name, entry.address, size,
		B_ANY_KERNEL_ADDRESS | B_WRITE_COMBINING_MEMORY,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, &virt);
	if (area < 0) {
		delete_area(cachedArea);
		return NULL;
	}

	*_physical = entry.address;
	*_cachedArea = cachedArea;
	*_area = area;
	return (uint8*)virt;
}


// #pragma mark - SMC (RTKit + key writes)


enum {
	MBOX_A2I_CONTROL	= 0x108,
	MBOX_I2A_CONTROL	= 0x10c,
		MBOX_FULL			= 1 << 16,
		MBOX_EMPTY			= 1 << 17,
	MBOX_A2I_SEND0		= 0x800,
	MBOX_A2I_SEND1		= 0x808,
	MBOX_I2A_RECV0		= 0x830,
	MBOX_I2A_RECV1		= 0x838,
};

enum {
	RTKIT_EP_MGMT		= 0,
	RTKIT_EP_CRASHLOG	= 1,
	RTKIT_EP_SYSLOG		= 2,
	RTKIT_EP_DEBUG		= 3,
	RTKIT_EP_IOREPORT	= 4,
	RTKIT_EP_OSLOG		= 8,

	MGMT_HELLO				= 1,
	MGMT_HELLO_REPLY		= 2,
	MGMT_STARTEP			= 5,
	MGMT_SET_IOP_PWR_STATE	= 6,
	MGMT_IOP_PWR_STATE_ACK	= 7,
	MGMT_EPMAP				= 8,
	MGMT_SET_AP_PWR_STATE	= 0xb,

	PWR_STATE_ON			= 0x20,
	PWR_STATE_INIT			= 0x220,

	SMC_MSG_WRITE_KEY		= 0x11,
	SMC_MSG_INITIALIZE		= 0x17,
	SMC_MSG_NOTIFICATION	= 0x18,
};


struct smc_state {
	area_id				mailboxArea;
	area_id				sramArea;
	volatile uint8*		mailbox;
	volatile uint8*		sram;
	uint32				endpoints[8];
	uint32				version;
	uint32				appStart;
	bool				epmapDone;
	bool				iopAck;
	bool				apAck;
	uint8				endpoint;
	uint64				shmem;
	uint8				messageId;
	bool				ready;
};

static smc_state sSmc;
static mutex sSmcLock = MUTEX_INITIALIZER("apple smc");


static status_t
mbox_send(uint8 endpoint, uint64 message)
{
	bigtime_t end = system_time() + 200000;
	while ((read32(sSmc.mailbox, MBOX_A2I_CONTROL) & MBOX_FULL) != 0) {
		if (system_time() > end)
			return B_TIMED_OUT;
		spin(10);
	}
	*(volatile uint64*)(sSmc.mailbox + MBOX_A2I_SEND0) = message;
	*(volatile uint64*)(sSmc.mailbox + MBOX_A2I_SEND1) = endpoint;
	return B_OK;
}


static bool
mbox_receive(uint8* _endpoint, uint64* _message, bigtime_t timeout)
{
	bigtime_t end = system_time() + timeout;
	while ((read32(sSmc.mailbox, MBOX_I2A_CONTROL) & MBOX_EMPTY) != 0) {
		if (system_time() > end)
			return false;
		spin(20);
	}
	*_message = *(volatile uint64*)(sSmc.mailbox + MBOX_I2A_RECV0);
	*_endpoint = *(volatile uint64*)(sSmc.mailbox + MBOX_I2A_RECV1) & 0xff;
	return true;
}


static void
mgmt_send(uint32 type, uint64 payload)
{
	mbox_send(RTKIT_EP_MGMT, ((uint64)type << 52) | payload);
}


static void
rtkit_start_endpoint(uint32 endpoint)
{
	mgmt_send(MGMT_STARTEP, ((uint64)endpoint << 32) | (1 << 1));
}


static void
rtkit_buffer_request(uint8 endpoint, uint64 message, uint64 iova,
	uint32 pages, uint32 type, int typeShift)
{
	// Buffers inside the SMC SRAM are already there; others have to come
	// from us. The SMC has no DART, so it gets a physical address.
	if (iova != 0)
		return;

	void* buffer;
	area_id area = create_area("smc rtkit buffer", &buffer,
		B_ANY_KERNEL_ADDRESS, (pages * 4096 + B_PAGE_SIZE - 1)
			& ~(B_PAGE_SIZE - 1), B_CONTIGUOUS,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA);
	if (area < 0)
		return;
	physical_entry entry;
	get_memory_map(buffer, B_PAGE_SIZE, &entry, 1);
	memset(buffer, 0, pages * 4096);
	dcache_clean_invalidate((addr_t)buffer, pages * 4096);

	uint64 reply = ((uint64)type << typeShift);
	if (endpoint == RTKIT_EP_OSLOG)
		reply |= ((uint64)(pages << 12) << 36) | entry.address;
	else
		reply |= ((uint64)pages << 44) | entry.address;
	mbox_send(endpoint, reply);
}


static void
rtkit_handle(uint8 endpoint, uint64 message)
{
	if (endpoint == RTKIT_EP_MGMT) {
		uint32 type = (message >> 52) & 0xff;
		switch (type) {
			case MGMT_HELLO:
			{
				uint32 minVersion = message & 0xffff;
				uint32 maxVersion = (message >> 16) & 0xffff;
				uint32 version = min_c(maxVersion, 12);
				if (minVersion > 12 || maxVersion < 10) {
					A11_INFO("SMC RTKit version %" B_PRIu32 "-%" B_PRIu32
						" unsupported\n", minVersion, maxVersion);
				}
				sSmc.version = version;
				sSmc.appStart = version < 11 ? 6 : 0x20;
				mgmt_send(MGMT_HELLO_REPLY, version | (version << 16));
				A11_TRACE("SMC RTKit version %" B_PRIu32 "\n", version);
				break;
			}
			case MGMT_EPMAP:
			{
				uint32 bitmap = message & 0xffffffff;
				uint32 base = (message >> 32) & 0x7;
				bool last = (message & (1ULL << 51)) != 0;
				sSmc.endpoints[base] |= bitmap;
				uint64 reply = (uint64)base << 32;
				if (sSmc.version > 10)
					reply |= last ? (1ULL << 51) : 1;
				mgmt_send(MGMT_EPMAP, reply);
				if (sSmc.version > 10 && !last)
					break;
				for (uint32 ep = 1; ep < sSmc.appStart; ep++) {
					if ((sSmc.endpoints[ep / 32] & (1u << (ep % 32))) == 0)
						continue;
					switch (ep) {
						case RTKIT_EP_CRASHLOG:
						case RTKIT_EP_SYSLOG:
						case RTKIT_EP_DEBUG:
						case RTKIT_EP_IOREPORT:
						case RTKIT_EP_OSLOG:
							rtkit_start_endpoint(ep);
							break;
					}
				}
				sSmc.epmapDone = true;
				break;
			}
			case MGMT_IOP_PWR_STATE_ACK:
				sSmc.iopAck = true;
				break;
			case MGMT_SET_AP_PWR_STATE:
				sSmc.apAck = true;
				break;
			default:
				A11_TRACE("SMC management message %#" B_PRIx64 "\n", message);
				break;
		}
		return;
	}

	switch (endpoint) {
		case RTKIT_EP_CRASHLOG:
		case RTKIT_EP_SYSLOG:
		case RTKIT_EP_IOREPORT:
		{
			uint32 type = (message >> 52) & 0xff;
			if (type == 1) {
				rtkit_buffer_request(endpoint, message,
					message & ((1ULL << 44) - 1), (message >> 44) & 0xff,
					type, 52);
			} else if (endpoint == RTKIT_EP_CRASHLOG) {
				A11_INFO("SMC crashed (%#" B_PRIx64 ")\n", message);
			} else if ((endpoint == RTKIT_EP_SYSLOG && type == 5)
				|| (endpoint == RTKIT_EP_IOREPORT
					&& (type == 8 || type == 0xc))) {
				mbox_send(endpoint, message);	// acknowledge
			}
			break;
		}
		case RTKIT_EP_OSLOG:
			if ((message >> 56) == 1) {
				rtkit_buffer_request(endpoint, message,
					message & ((1ULL << 36) - 1),
					((message >> 36) & 0xfffff) >> 12, 1, 56);
			}
			break;
		default:
			break;
	}
}


/*!	Runs the mailbox until \a done is set, or the timeout expires. Messages
	of the SMC endpoint end up in \a _reply.
*/
static bool
smc_wait(volatile bool* done, bigtime_t timeout, uint64* _reply = NULL)
{
	bigtime_t end = system_time() + timeout;
	while (!*done) {
		bigtime_t left = end - system_time();
		if (left <= 0)
			return false;
		uint8 endpoint;
		uint64 message;
		if (!mbox_receive(&endpoint, &message, left))
			return false;
		if (sSmc.ready && endpoint == sSmc.endpoint) {
			if ((message & 0xff) == SMC_MSG_NOTIFICATION)
				continue;
			if (_reply != NULL)
				*_reply = message;
			*(bool*)done = true;
			continue;
		}
		if (!sSmc.ready && sSmc.endpoint != 0 && endpoint == sSmc.endpoint) {
			if (_reply != NULL)
				*_reply = message;
			*(bool*)done = true;
			continue;
		}
		rtkit_handle(endpoint, message);
	}
	return true;
}


static status_t
smc_init()
{
	if (sSmc.ready)
		return B_OK;

	if (sSmc.mailbox == NULL) {
		// The SMC block sits behind its own domains in the always-on PMGR
		// (pmgr_mini: smc_fabric, smc_i2cm1, then smc_cpu). An access while
		// they are off is a synchronous external abort, a kernel panic.
		// After a checkm8/PongoOS boot smc_cpu is off and the SMC is not
		// running (its SRAM still aborts once the CPU is powered): nothing
		// here gets further than that yet, hence the driver setting.
		static const uint64 kPmgrMiniBase = 0x235280000ULL;
		static const uint32 kSmcDomains[] = { 0x30, 0xa8, 0x140 };
		area_id pmgrArea;
		volatile uint8* pmgr = map_registers("apple smc pmgr", kPmgrMiniBase,
			0x400, &pmgrArea);
		if (pmgr == NULL)
			return B_NO_MEMORY;
		for (size_t i = 0; i < B_COUNT_OF(kSmcDomains); i++) {
			uint32 value = read32(pmgr, kSmcDomains[i]);
			A11_INFO("SMC power domain %#" B_PRIx32 ": %#" B_PRIx32 "\n",
				kSmcDomains[i], value);
			if (((value >> 4) & 0xf) == 0xf)
				continue;
			write32(pmgr, kSmcDomains[i], (value & ~0xfu) | 0xf);
			bigtime_t end = system_time() + 100000;
			while (((read32(pmgr, kSmcDomains[i]) >> 4) & 0xf) != 0xf) {
				if (system_time() > end) {
					A11_INFO("SMC power domain %#" B_PRIx32 " stays off\n",
						kSmcDomains[i]);
					delete_area(pmgrArea);
					return B_TIMED_OUT;
				}
				spin(10);
			}
		}
		delete_area(pmgrArea);

		sSmc.mailbox = map_registers("apple smc mailbox", kSmcMailbox, 0x4000,
			&sSmc.mailboxArea);
		sSmc.sram = map_registers("apple smc sram", kSmcSram, kSmcSramSize,
			&sSmc.sramArea);
		if (sSmc.mailbox == NULL || sSmc.sram == NULL)
			return B_NO_MEMORY;
	}

	// drain stale messages
	uint8 endpoint;
	uint64 message;
	while (mbox_receive(&endpoint, &message, 0))
		;

	sSmc.version = 0;
	sSmc.appStart = 0x20;
	sSmc.epmapDone = sSmc.iopAck = sSmc.apAck = false;
	memset(sSmc.endpoints, 0, sizeof(sSmc.endpoints));

	mgmt_send(MGMT_SET_IOP_PWR_STATE, PWR_STATE_INIT);
	if (!smc_wait(&sSmc.iopAck, 1000000))
		A11_INFO("SMC: no IOP power state ack\n");
	if (!smc_wait(&sSmc.epmapDone, 1000000)) {
		// already booted before us: carry on with the defaults
		A11_INFO("SMC: no RTKit hello, assuming it is running\n");
	}
	mgmt_send(MGMT_SET_AP_PWR_STATE, PWR_STATE_ON);
	if (!smc_wait(&sSmc.apAck, 1000000))
		A11_INFO("SMC: no AP power state ack\n");

	sSmc.endpoint = sSmc.appStart;
	rtkit_start_endpoint(sSmc.endpoint);
	snooze(1000);

	bool done = false;
	uint64 reply = 0;
	mbox_send(sSmc.endpoint, SMC_MSG_INITIALIZE);
	if (!smc_wait(&done, 500000, &reply)) {
		A11_INFO("SMC: initialize timed out\n");
		return B_TIMED_OUT;
	}
	sSmc.shmem = reply;
	if (sSmc.shmem < kSmcSram || sSmc.shmem + 0x1000 > kSmcSram + kSmcSramSize) {
		A11_INFO("SMC: shared memory %#" B_PRIx64 " outside SRAM\n",
			sSmc.shmem);
		return B_ERROR;
	}
	sSmc.ready = true;
	A11_INFO("SMC up (RTKit v%" B_PRIu32 ", endpoint %#x)\n", sSmc.version,
		sSmc.endpoint);
	return B_OK;
}


status_t
apple_smc_write_key(uint32 key, const void* data, size_t size)
{
	if (size > 255)
		return B_BAD_VALUE;

	MutexLocker locker(sSmcLock);
	status_t status = smc_init();
	if (status != B_OK)
		return status;

	volatile uint8* shmem = sSmc.sram + (sSmc.shmem - kSmcSram);
	for (size_t i = 0; i < size; i++)
		shmem[i] = ((const uint8*)data)[i];
	asm volatile("dsb sy" : : : "memory");

	sSmc.messageId = (sSmc.messageId + 1) & 0xf;
	uint64 message = SMC_MSG_WRITE_KEY | ((uint64)size << 16)
		| ((uint64)sSmc.messageId << 12) | ((uint64)key << 32);
	bool done = false;
	uint64 reply = 0;
	status = mbox_send(sSmc.endpoint, message);
	if (status != B_OK)
		return status;
	if (!smc_wait(&done, 500000, &reply))
		return B_TIMED_OUT;
	if (((reply >> 12) & 0xf) != sSmc.messageId || (reply & 0xff) != 0) {
		A11_INFO("SMC: key write failed (%#" B_PRIx64 ")\n", reply);
		return B_IO_ERROR;
	}
	return B_OK;
}


// #pragma mark - AppleA11Pcie


AppleA11Pcie::AppleA11Pcie()
	:
	fAreaCount(0),
	fConfig(NULL),
	fPort(NULL),
	fDart(NULL),
	fGpio(NULL),
	fPmgr(NULL),
	fBus(0),
	fDeviceId(0),
	fBar0(NULL),
	fBar0Size(0),
	fBar2(NULL),
	fBar2Size(0),
	fPool(NULL),
	fPoolPhys(0),
	fPoolUsed(0)
{
	memset(fPhy, 0, sizeof(fPhy));
}


AppleA11Pcie::~AppleA11Pcie()
{
	// Hold the chip in reset and stop translation before the DMA memory
	// goes away.
	if (fGpio != NULL)
		_SetGpio(kPerstGpio, false);
	if (fDart != NULL)
		write32(fDart, 0x0100, 0);	// stream 0 translation off
	for (int32 i = 0; i < fAreaCount; i++) {
		if (fAreas[i] >= 0)
			delete_area(fAreas[i]);
	}
}


/*static*/ bool
AppleA11Pcie::IsPresent()
{
	renku_fdt_node node;
	return renku_fdt_find_compatible("apple,t8015-aic", &node);
}


status_t
AppleA11Pcie::_MapAll()
{
	struct {
		const char*			name;
		uint64				physical;
		size_t				size;
		volatile uint8**	virt;
	} maps[] = {
		{ "apcie config", kApcieConfig, kApcieConfigSize, &fConfig },
		{ "apcie port3", kApciePort3, 0x4000, &fPort },
		{ "apcie phy0", kApciePhy[0], kApciePhySize[0], &fPhy[0] },
		{ "apcie phy1", kApciePhy[1], kApciePhySize[1], &fPhy[1] },
		{ "apcie phy2", kApciePhy[2], kApciePhySize[2], &fPhy[2] },
		{ "dart apcie3", kDartApcie3, 0x4000, &fDart },
		{ "t8015 gpio", kGpioBase, 0x1000, &fGpio },
		{ "t8015 pmgr", kPmgrBase, 0x400, &fPmgr },
	};
	for (size_t i = 0; i < B_COUNT_OF(maps); i++) {
		*maps[i].virt = map_registers(maps[i].name, maps[i].physical,
			maps[i].size, &fAreas[fAreaCount]);
		if (*maps[i].virt == NULL)
			return B_NO_MEMORY;
		fAreaCount++;
	}
	return B_OK;
}


void
AppleA11Pcie::_SetGpio(uint32 pin, bool value)
{
	// mode (bits 3:1) 1 = output, function (bits 6:5) 0 = GPIO
	rmw32(fGpio, pin * 4, 0x6f, (1 << 1) | (value ? 1 : 0));
}


bool
AppleA11Pcie::_GetGpio(uint32 pin)
{
	return (read32(fGpio, pin * 4) & 1) != 0;
}


status_t
AppleA11Pcie::_PowerOn()
{
	for (size_t i = 0; i < B_COUNT_OF(kPcieDomains); i++) {
		uint32 offset = kPcieDomains[i];
		uint32 value = read32(fPmgr, offset);
		if (((value >> 4) & 0xf) == 0xf)
			continue;
		write32(fPmgr, offset, (value & ~0xfu) | 0xf);
		if (!poll32(fPmgr, offset, 0xf0, 0xf0, 0xf0, 100000, "power domain"))
			return B_TIMED_OUT;
	}
	return B_OK;
}


/*!	WL_REG_ON is GPIO 14 of the PMU (Dialog D2422). iOS has the SMC drive
	it (key "gP0e"); here the PMU is told directly over the SPMI bus. Its
	GPIO configuration registers start at 0x1a00, two bytes per GPIO from
	GPIO 1; 0x80 in the first byte is a push-pull output, bit 0 its level.
*/
static const uint64 kSpmiBase = 0x235180700ULL;
static const uint32 kPmuSid = 0xf;
static const uint32 kPmuWlanRegOn = 0x1a00 + (14 - 1) * 2;


static status_t
pmu_write(uint32 reg, uint8 value)
{
	area_id area;
	volatile uint8* spmi = map_registers("apple spmi", kSpmiBase, 0x10,
		&area);
	if (spmi == NULL)
		return B_NO_MEMORY;

	// extended register write long of one byte, then the data word
	write32(spmi, 0x4, 0x30 | (kPmuSid << 8) | (reg << 16) | (1u << 15));
	write32(spmi, 0x4, value);
	bool replied = poll32(spmi, 0x0, 1u << 24, 0, 0, 100000,
		"spmi reply");
	if (replied)
		read32(spmi, 0x8);
	delete_area(area);
	return replied ? B_OK : B_TIMED_OUT;
}


status_t
AppleA11Pcie::_WlanRegOn()
{
	status_t status = pmu_write(kPmuWlanRegOn, 0x80);
	if (status != B_OK)
		return status;
	snooze(20000);
	status = pmu_write(kPmuWlanRegOn, 0x81);
	if (status == B_OK)
		snooze(150000);
	return status;
}


status_t
AppleA11Pcie::_PortUp()
{
	volatile uint8* common = fPhy[0];
	volatile uint8* phyIp = fPhy[2];
	volatile uint8* root = fConfig + (kPort << 15);
	const uint32 port = 0x4000 * (kPort + 1);	// per port common registers

	uint32 linkStatus = read32(fPort, 0x208);
	if ((linkStatus & 1) != 0 && ((linkStatus >> 8) & 0x3f) == kLtssmL0) {
		A11_INFO("port %" B_PRIu32 " link already up\n", kPort);
		return B_OK;
	}

	// iBoot brings the PHY up and applies its tunables; only the PHY IP
	// enables are left
	if ((read32(common, 0x24) & 1) == 0) {
		A11_INFO("apcie PHY is not up\n");
		return B_NOT_SUPPORTED;
	}
	rmw32(phyIp, 0x74, 0, 6);
	snooze(100);
	rmw32(phyIp, 0x134, 0, 0x10);

	_SetGpio(kPerstGpio, false);

	// port enable, with the port clock off meanwhile
	rmw32(common, port + 0x134, 1, 0);
	rmw32(common, port + 0x124, 0, 1);
	if (!poll32(common, 0x24, 1, 1, 1, 100000, "phy ready"))
		return B_TIMED_OUT;
	snooze(100);
	rmw32(common, port, 0x100, 0);		// no appclk auto disable
	rmw32(common, port + 0x128, 0x10, 0);
	rmw32(common, port, 0, 1);
	snooze(60);							// perst-to-refclk-delay-us
	rmw32(common, port + 0x134, 0, 1);	// port clock on
	if (!poll32(common, port + 4, 1, 1, 1, 100000, "port enable"))
		return B_TIMED_OUT;

	// core clock running
	if (!poll32(fPort, 0x208, 4, 0, 0, 250000, "core clock"))
		return B_TIMED_OUT;

	// apcie-config-tunables of pci-bridge3
	rmw32(fPort, 0x90, 0xffffff, 0x3a980);
	rmw32(fPort, 0x130, 0xf, 7);
	rmw32(fPort, 0x134, 1, 1);
	rmw32(fPort, 0x138, 0x7f7f, 0);
	rmw32(fPort, 0x13c, 3, 2);
	rmw32(fPort, 0x140, 0x8073ffff, 0x703d09);

	// pcie-rc-tunables, and maximum-link-speed 2 (5 GT/s)
	rmw32(root, 0x98, 0xf, 0);
	rmw32(root, 0x164, 0xf8ff1f, 0x1f);
	rmw32(root, 0x890, 0x201, 0x200);
	rmw32(root, 0x8e0, 5, 5);
	uint32 capability = read32(root, 0x34) & 0xfc;
	while (capability != 0) {
		uint32 header = read32(root, capability);
		if ((header & 0xff) == 0x10) {
			rmw32(root, capability + 0x30, 0xf, 2);
			break;
		}
		capability = (header >> 8) & 0xfc;
	}

	write32(fPort, 0x100, read32(fPort, 0x100));	// IRQ status
	rmw32(fPort, 0x140, 0, 0x80000000);	// enable

	bigtime_t end = system_time() + 250000;
	while (_GetGpio(kClkreqGpio) && system_time() < end)
		snooze(1000);
	if (_GetGpio(kClkreqGpio))
		A11_INFO("CLKREQ# not asserted, continuing\n");
	_SetGpio(kPerstGpio, true);
	snooze(1000);

	rmw32(fPort, 0x80, 0, 1);			// LTSSM enable
	end = system_time() + 500000;
	while (true) {
		linkStatus = read32(fPort, 0x208);
		if ((linkStatus & 1) != 0 && ((linkStatus >> 8) & 0x3f) == kLtssmL0)
			break;
		if (system_time() > end) {
			A11_INFO("link training timed out (%#" B_PRIx32 ")\n", linkStatus);
			return B_TIMED_OUT;
		}
		snooze(1000);
	}

	A11_INFO("port %" B_PRIu32 " link up (%#" B_PRIx32 ")\n", kPort,
		linkStatus);
	return B_OK;
}


uint32
AppleA11Pcie::ConfigRead(uint32 offset)
{
	return read32(fConfig, (fBus << 20) + (offset & 0xffc));
}


void
AppleA11Pcie::ConfigWrite(uint32 offset, uint32 value)
{
	write32(fConfig, (fBus << 20) + (offset & 0xffc), value);
}


status_t
AppleA11Pcie::_Enumerate()
{
	volatile uint8* root = fConfig + (kPort << 15);

	// pick a bus number no other root port uses
	uint32 used = 1;			// bus 0
	uint32 windows[4][2];
	int32 windowCount = 0;
	for (uint32 port = 0; port < 4; port++) {
		if (port == kPort)
			continue;
		volatile uint8* other = fConfig + (port << 15);
		if ((read32(other, 0) & 0xffff) == 0xffff)
			continue;
		uint32 buses = read32(other, 0x18);
		uint32 secondary = (buses >> 8) & 0xff;
		uint32 subordinate = (buses >> 16) & 0xff;
		for (uint32 bus = secondary; bus != 0 && bus <= subordinate
				&& bus < 32; bus++) {
			used |= 1u << bus;
		}
		uint32 memory = read32(other, 0x20);
		uint32 base = (memory & 0xfff0) << 16;
		uint32 limit = ((memory >> 16) & 0xfff0) << 16 | 0xfffff;
		if (limit > base) {
			windows[windowCount][0] = base;
			windows[windowCount][1] = limit;
			windowCount++;
		}
	}
	fBus = 0;
	for (uint32 bus = 1; bus <= 8; bus++) {
		if ((used & (1u << bus)) == 0) {
			fBus = bus;
			break;
		}
	}
	if (fBus == 0)
		return B_BUSY;

	write32(root, 0x18, (fBus << 16) | (fBus << 8));

	// wait for the device (configuration request retry status)
	bigtime_t end = system_time() + 1000000;
	uint32 id;
	while (true) {
		id = ConfigRead(0);
		if ((id & 0xffff) == 0x14e4)
			break;
		if (system_time() > end) {
			A11_INFO("no WLAN device on bus %" B_PRIu32 " (%#" B_PRIx32 ")\n",
				fBus, id);
			return B_DEVICE_NOT_FOUND;
		}
		snooze(10000);
	}
	fDeviceId = id >> 16;

	// BAR sizes
	uint32 sizes[2];
	static const uint32 kBars[2] = { 0x10, 0x18 };
	for (int i = 0; i < 2; i++) {
		ConfigWrite(kBars[i], 0xffffffff);
		uint32 mask = ConfigRead(kBars[i]) & ~0xfu;
		sizes[i] = ~mask + 1;
		if (mask == 0 || sizes[i] > 0x2000000)
			return B_BAD_DATA;
	}

	// a 64 MB slot of the 32 bit window that no other port decodes
	const uint32 kSlotSize = 0x4000000;
	uint32 slot = 0;
	for (uint32 candidate = kMmioEnd - kSlotSize; candidate >= kMmioStart;
			candidate -= kSlotSize) {
		bool overlaps = false;
		for (int32 i = 0; i < windowCount; i++) {
			if (candidate <= windows[i][1]
				&& candidate + kSlotSize - 1 >= windows[i][0]) {
				overlaps = true;
			}
		}
		if (!overlaps) {
			slot = candidate;
			break;
		}
	}
	if (slot == 0)
		return B_BUSY;

	uint32 bar2 = slot;
	uint32 bar0 = slot + kSlotSize / 2;
	ConfigWrite(0x10, bar0);
	ConfigWrite(0x14, 0);
	ConfigWrite(0x18, bar2);
	ConfigWrite(0x1c, 0);

	write32(root, 0x20, ((slot >> 16) & 0xfff0)
		| ((((slot + kSlotSize - 1) >> 16) & 0xfff0) << 16));
	write32(root, 0x24, 0x0000fff0);		// no prefetchable window
	write32(root, 0x28, 0);
	write32(root, 0x2c, 0);
	rmw32(root, 0x04, 0, 0x6);				// memory, bus master
	ConfigWrite(0x04, ConfigRead(0x04) | 0x6);

	fBar0Size = sizes[0];
	fBar2Size = sizes[1];
	fBar0 = map_registers("brcmfmac bar0", kMmioCpuOffset + bar0, fBar0Size,
		&fAreas[fAreaCount]);
	if (fBar0 == NULL)
		return B_NO_MEMORY;
	fAreaCount++;
	fBar2 = map_registers("brcmfmac bar2", kMmioCpuOffset + bar2, fBar2Size,
		&fAreas[fAreaCount]);
	if (fBar2 == NULL)
		return B_NO_MEMORY;
	fAreaCount++;

	A11_INFO("device %04x:%04x on bus %" B_PRIu32 ", BAR0 %#" B_PRIx32
		" (%" B_PRIu32 " KB), BAR2 %#" B_PRIx32 " (%" B_PRIu32 " KB)\n",
		id & 0xffff, fDeviceId, fBus, bar0, sizes[0] / 1024, bar2,
		sizes[1] / 1024);
	return B_OK;
}


status_t
AppleA11Pcie::_SetupDart()
{
	// dart,t8015 (ADT dart-apcie3: 4 KB pages, stream 0 only); register
	// layout as seen live: error at 0x40, SID remap at 0x80, per-stream
	// TCR at 0x100, per-stream TTBRs at 0x200
	enum {
		DART_STREAM_COMMAND	= 0x0020,
			STREAM_INVALIDATE	= 1 << 20,
			STREAM_BUSY			= 1 << 2,
		DART_STREAM_SELECT	= 0x0034,
		DART_ERROR			= 0x0040,
		DART_TCR			= 0x0100,	// + 4 * sid
			TCR_TRANSLATE		= 1 << 7,
		DART_TTBR			= 0x0200,	// + 16 * sid + 4 * index
			TTBR_VALID			= 1u << 31,
	};
	const uint64 kPteMask = 0xffffff000ULL;

	// page tables: L1 is 4 contiguous 4 KB pages, one L2 covers 2 MB
	phys_addr_t tablePhys;
	area_id cached, area;
	uint8* tables = alloc_dma_memory("dart apcie3 tables", 5 * B_PAGE_SIZE,
		&tablePhys, &cached, &area);
	if (tables == NULL)
		return B_NO_MEMORY;
	fAreas[fAreaCount++] = area;
	fAreas[fAreaCount++] = cached;

	fPool = alloc_dma_memory("brcmfmac dma", kDmaPoolSize, &fPoolPhys, &cached,
		&area);
	if (fPool == NULL)
		return B_NO_MEMORY;
	fAreas[fAreaCount++] = area;
	fAreas[fAreaCount++] = cached;
	if (fPoolPhys + kDmaPoolSize > (1ULL << 36))
		return B_BAD_ADDRESS;

	uint64* l1 = (uint64*)tables;
	uint64* l2 = (uint64*)(tables + 4 * B_PAGE_SIZE);
	phys_addr_t l2Phys = tablePhys + 4 * B_PAGE_SIZE;
	for (uint32 i = 0; i < kDmaPoolSize / 4096; i++)
		l2[i] = ((fPoolPhys + i * 4096) & kPteMask) | 3;
	// one L1 entry per TTBR: which TTBR the DART picks for I/O address
	// 0x80000000 (its vm-offset) is not known yet
	for (uint32 i = 0; i < 4; i++)
		l1[512 * i + ((kDmaIovaBase >> 21) & 0x1ff)] = (l2Phys & kPteMask) | 3;
	asm volatile("dsb sy" : : : "memory");

	write32(fDart, DART_TCR, 0);
	for (uint32 i = 0; i < 4; i++) {
		write32(fDart, DART_TTBR + 4 * i,
			(uint32)(((tablePhys >> 12) + i) & 0xffffff) | TTBR_VALID);
	}
	write32(fDart, DART_STREAM_SELECT, 1);
	write32(fDart, DART_STREAM_COMMAND, STREAM_INVALIDATE);
	poll32(fDart, DART_STREAM_COMMAND, STREAM_BUSY, 0, 0, 10000, "DART flush");
	write32(fDart, DART_ERROR, read32(fDart, DART_ERROR));
	write32(fDart, DART_TCR, TCR_TRANSLATE);

	A11_TRACE("DART: pool %#" B_PRIxPHYSADDR " at I/O %#" B_PRIx32 "\n",
		fPoolPhys, kDmaIovaBase);
	return B_OK;
}


void*
AppleA11Pcie::DmaAlloc(size_t size, uint32* _iova)
{
	size_t offset = (fPoolUsed + 127) & ~(size_t)127;
	if (fPool == NULL || offset + size > kDmaPoolSize)
		return NULL;
	fPoolUsed = offset + size;
	memset(fPool + offset, 0, size);
	*_iova = kDmaIovaBase + offset;
	return fPool + offset;
}


status_t
AppleA11Pcie::Init()
{
	status_t status = _MapAll();
	if (status != B_OK)
		return status;

	_SetGpio(kPerstGpio, false);

	status = _PowerOn();
	if (status != B_OK) {
		A11_INFO("cannot power up apcie: %s\n", strerror(status));
		return status;
	}

	status = _WlanRegOn();
	if (status != B_OK) {
		A11_INFO("cannot switch on WL_REG_ON: %s\n", strerror(status));
		return status;
	}

	status = _PortUp();
	if (status != B_OK)
		return status;
	snooze(100000);

	status = _Enumerate();
	if (status != B_OK)
		return status;

	return _SetupDart();
}
