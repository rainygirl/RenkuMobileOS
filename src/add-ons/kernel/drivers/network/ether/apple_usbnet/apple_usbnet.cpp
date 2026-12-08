/*
 * RenkuMobileOS: USB Ethernet gadget for Apple A11 (T8015) and friends.
 *
 * The phone's Synopsys DWC2 OTG core ("apple,t8015-dwc2", peripheral only)
 * presents itself to the computer as a CDC-ECM network adapter, which macOS
 * and Linux drive without any extra software. This driver publishes it as
 * ethernet device "net/usbnet/0"; the system configures 10.42.0.1/24 on it,
 * so "ssh baron@10.42.0.1" works over the Lightning cable.
 *
 * The core runs in buffer DMA mode, as iOS and PongoOS run it. In slave
 * (PIO) mode the core now and then did not answer the host's IN tokens for
 * a frame it held: the host saw a transaction error, halted the bulk IN
 * endpoint and never asked again (macOS does not clear the halt), which
 * took the network down after a few hundred KB sent. DMA addresses are 32
 * bit; the USB complex supplies the upper bits (PongoOS sets its widget
 * register to 0x3000088 for DRAM at 0x8_0000_0000), so no DART mapping is
 * needed. m1n1 leaves the USB PHY powered and configured; the driver only
 * makes sure the power domains are on and soft resets the core.
 *
 * Distributed under the terms of the MIT License.
 */


#include <ByteOrder.h>
#include <Drivers.h>
#include <KernelExport.h>
#include <OS.h>
#include <ether_driver.h>
#include <net/if_media.h>

#include <condition_variable.h>
#include <lock.h>
#include <util/AutoLock.h>

#include <arch/arm64/renku_fdt.h>

#include <new>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>


#define TRACE(x...) dprintf("apple_usbnet: " x)

#define DEVICE_NAME			"net/usbnet/0"

int32 api_version = B_CUR_DRIVER_API_VERSION;


// #pragma mark - DWC2 registers


#define GOTGCTL			0x000
#define GAHBCFG			0x008
#define 	GAHBCFG_GLBL_INTR_EN	(1u << 0)
#define 	GAHBCFG_HBSTLEN_INCR16	(7u << 1)
#define 	GAHBCFG_DMA_EN			(1u << 5)
#define 	GAHBCFG_NP_TXF_EMP_LVL	(1u << 7)
#define GUSBCFG			0x00c
#define 	GUSBCFG_FORCEDEVMODE	(1u << 30)
#define 	GUSBCFG_FORCEHOSTMODE	(1u << 29)
#define 	GUSBCFG_USBTRDTIM_SHIFT	10
#define 	GUSBCFG_USBTRDTIM_MASK	(0xfu << 10)
#define GRSTCTL			0x010
#define 	GRSTCTL_CSFTRST			(1u << 0)
#define 	GRSTCTL_RXFFLSH			(1u << 4)
#define 	GRSTCTL_TXFFLSH			(1u << 5)
#define 	GRSTCTL_TXFNUM_SHIFT	6
#define 	GRSTCTL_CSFTRST_DONE	(1u << 29)
#define 	GRSTCTL_AHBIDLE			(1u << 31)
#define GINTSTS			0x014
#define GINTMSK			0x018
#define 	GINT_OTGINT				(1u << 2)
#define 	GINT_RXFLVL				(1u << 4)
#define 	GINT_USBSUSP			(1u << 11)
#define 	GINT_USBRST				(1u << 12)
#define 	GINT_ENUMDONE			(1u << 13)
#define 	GINT_IEPINT				(1u << 18)
#define 	GINT_OEPINT				(1u << 19)
#define 	GINT_DISCONNINT			(1u << 29)
#define 	GINT_WKUPINT			(1u << 31)
#define GRXFSIZ			0x024
#define GNPTXFSIZ		0x028
#define GSNPSID			0x040
#define GHWCFG1			0x044
#define GHWCFG2			0x048
#define GHWCFG3			0x04c
#define GHWCFG4			0x050
#define DPTXFSIZ(n)		(0x104 + 4 * ((n) - 1))

#define DCFG			0x800
#define 	DCFG_DEVSPD_MASK		0x3u
#define 	DCFG_DAD_SHIFT			4
#define 	DCFG_DAD_MASK			(0x7fu << 4)
#define DCTL			0x804
#define 	DCTL_SFTDISCON			(1u << 1)
#define 	DCTL_CGNPINNAK			(1u << 8)
#define 	DCTL_CGOUTNAK			(1u << 10)
#define 	DCTL_PWRONPRGDONE		(1u << 11)
#define DSTS			0x808
#define 	DSTS_ENUMSPD(x)			(((x) >> 1) & 3)
#define DIEPMSK			0x810
#define DOEPMSK			0x814
#define DAINT			0x818
#define DAINTMSK		0x81c

#define DIEPCTL(n)		(0x900 + 0x20 * (n))
#define DIEPINT(n)		(0x908 + 0x20 * (n))
#define DIEPTSIZ(n)		(0x910 + 0x20 * (n))
#define DIEPDMA(n)		(0x914 + 0x20 * (n))
#define DTXFSTS(n)		(0x918 + 0x20 * (n))
#define DOEPCTL(n)		(0xb00 + 0x20 * (n))
#define DOEPINT(n)		(0xb08 + 0x20 * (n))
#define DOEPTSIZ(n)		(0xb10 + 0x20 * (n))
#define DOEPDMA(n)		(0xb14 + 0x20 * (n))
#define 	DEPTSIZ_XFERSIZE_MASK	0x7ffffu
#define 	DEPCTL_MPS_MASK			0x7ffu
#define 	DEPCTL_USBACTEP			(1u << 15)
#define 	DEPCTL_EPTYPE_SHIFT		18
#define 	DEPCTL_STALL			(1u << 21)
#define 	DEPCTL_TXFNUM_SHIFT		22
#define 	DEPCTL_CNAK				(1u << 26)
#define 	DEPCTL_SNAK				(1u << 27)
#define 	DEPCTL_SETD0PID			(1u << 28)
#define 	DEPCTL_EPDIS			(1u << 30)
#define 	DEPCTL_EPENA			(1u << 31)
#define 	DEPTSIZ_PKTCNT_SHIFT	19
#define 	DOEPTSIZ0_SUPCNT_SHIFT	29
#define 	DEPINT_XFERCOMPL		(1u << 0)
#define 	DEPINT_EPDISBLD			(1u << 1)
#define 	DOEPINT_SETUP			(1u << 3)
#define 	DOEPINT_STSPHSERCVD		(1u << 5)

#define PCGCCTL			0xe00
#define FIFO(n)			(0x1000 * ((n) + 1))

#define EPTYPE_CONTROL		0
#define EPTYPE_BULK			2
#define EPTYPE_INTERRUPT	3

// Apple PMGR power state registers: target in 3:0, actual in 7:4
#define PMGR_PS_TARGET_MASK	0xfu
#define PMGR_PS_ACTUAL(x)	(((x) >> 4) & 0xf)
#define PMGR_PS_ACTIVE		0xf


// A11 defaults, for device trees without the USB complex (mainline)
#define T8015_DWC2_BASE		0x230100000ULL
#define T8015_DWC2_IRQ		(32 + 324)
#define T8015_PMGR_BASE		0x232000000ULL
static const uint32 kT8015UsbPowerDomains[] = { 0x80270, 0x80278, 0x80298 };


// #pragma mark - USB descriptors


#define USB_VENDOR		0x1209		// pid.codes
#define USB_PRODUCT		0x0001
#define FRAME_MAX		1514
#define RX_QUEUE_SIZE	64
#define NOTIFY_SIZE		16

enum {
	STRING_LANGUAGE = 0,
	STRING_MANUFACTURER,
	STRING_PRODUCT,
	STRING_SERIAL,
	STRING_MAC,
	STRING_COUNT
};

static const uint8 kDeviceDescriptor[18] = {
	18, 1,				// device
	0x00, 0x02,			// USB 2.0
	0x02, 0x00, 0x00,	// CDC
	64,					// EP0 max packet
	USB_VENDOR & 0xff, USB_VENDOR >> 8,
	USB_PRODUCT & 0xff, USB_PRODUCT >> 8,
	0x00, 0x01,			// bcdDevice
	STRING_MANUFACTURER, STRING_PRODUCT, STRING_SERIAL,
	1					// configurations
};

static const uint8 kQualifierDescriptor[10] = {
	10, 6, 0x00, 0x02, 0x02, 0x00, 0x00, 64, 1, 0
};

// endpoint numbers are patched in at runtime (they depend on the core)
#define CONFIG_LENGTH	(9 + 9 + 5 + 5 + 13 + 7 + 9 + 9 + 7 + 7)
static uint8 sConfigDescriptor[CONFIG_LENGTH];

static void
build_config_descriptor(bool highSpeed, uint8 notifyEp, uint8 inEp,
	uint8 outEp, uint8 descriptorType)
{
	uint16 bulkSize = highSpeed ? 512 : 64;
	uint8* d = sConfigDescriptor;
	const uint8 config[] = {
		9, descriptorType, CONFIG_LENGTH & 0xff, CONFIG_LENGTH >> 8,
		2, 1, 0, 0xc0, 50,
		// communication interface
		9, 4, 0, 0, 1, 0x02, 0x06, 0x00, 0,
		5, 0x24, 0x00, 0x10, 0x01,			// CDC header 1.10
		5, 0x24, 0x06, 0, 1,				// union: master 0, slave 1
		13, 0x24, 0x0f, STRING_MAC, 0, 0, 0, 0,
			FRAME_MAX & 0xff, FRAME_MAX >> 8, 0, 0, 0,	// ethernet
		7, 5, (uint8)(0x80 | notifyEp), EPTYPE_INTERRUPT, NOTIFY_SIZE, 0,
			(uint8)(highSpeed ? 9 : 32),
		// data interface: alt 0 without endpoints, alt 1 with
		9, 4, 1, 0, 0, 0x0a, 0x00, 0x00, 0,
		9, 4, 1, 1, 2, 0x0a, 0x00, 0x00, 0,
		7, 5, (uint8)(0x80 | inEp), EPTYPE_BULK,
			(uint8)(bulkSize & 0xff), (uint8)(bulkSize >> 8), 0,
		7, 5, outEp, EPTYPE_BULK,
			(uint8)(bulkSize & 0xff), (uint8)(bulkSize >> 8), 0,
	};
	static_assert(sizeof(config) == CONFIG_LENGTH, "config length");
	memcpy(d, config, sizeof(config));
}


// #pragma mark - device state


struct usbnet_device {
	volatile uint32*	regs;
	area_id				regsArea;
	int32				irq;

	mutex				lock;			// hardware and state
	sem_id				eventSem;
	thread_id			thread;
	volatile bool		stop;

	uint8				notifyEp;
	uint8				inEp;
	uint8				outEp;
	bool				highSpeed;
	uint16				bulkSize;
	uint8				configuration;
	uint8				dataAlt;
	bool				linkUp;
	sem_id				linkStateSem;

	// EP0
	uint8				setup[8];
	const uint8*		ep0Data;
	uint32				ep0Remaining;
	bool				ep0ZeroPacket;
	uint8				ep0Buffer[256];
	uint8				pendingAddress;

	// DMA memory: Normal non-cacheable, one physically contiguous block
	area_id				dmaCachedArea;
	area_id				dmaArea;
	uint8*				dma;
	uint32				dmaPhysical;	// the low 32 bits the core uses

	// received frames
	uint8*				rxQueue[RX_QUEUE_SIZE];
	uint16				rxQueueLength[RX_QUEUE_SIZE];
	int32				rxHead;
	int32				rxCount;
	ConditionVariable	rxCondition;

	// bulk IN
	bool				txBusy;
	uint32				txResets;
	ConditionVariable	txCondition;

	bool				nonBlocking;
	int32				openCount;
	uint8				macAddress[6];		// ours
	uint8				hostAddress[6];		// the computer's, for iMACAddress
};


static usbnet_device* sDevice;
static const char* sDeviceNames[] = { DEVICE_NAME, NULL };


static inline uint32
rd(usbnet_device* dev, uint32 offset)
{
	return dev->regs[offset / 4];
}


static inline void
wr(usbnet_device* dev, uint32 offset, uint32 value)
{
	dev->regs[offset / 4] = value;
}


static inline void
set_bits(usbnet_device* dev, uint32 offset, uint32 bits)
{
	wr(dev, offset, rd(dev, offset) | bits);
}


static inline void
clear_bits(usbnet_device* dev, uint32 offset, uint32 bits)
{
	wr(dev, offset, rd(dev, offset) & ~bits);
}


static bool
wait_bits(usbnet_device* dev, uint32 offset, uint32 mask, uint32 value,
	bigtime_t timeout)
{
	bigtime_t end = system_time() + timeout;
	while ((rd(dev, offset) & mask) != value) {
		if (system_time() > end)
			return false;
		spin(10);
	}
	return true;
}


// #pragma mark - power and core setup


static void
power_on_domains(uint64 pmgrBase, const uint32* offsets, int count)
{
	uint32 maxOffset = 0;
	for (int i = 0; i < count; i++)
		maxOffset = max_c(maxOffset, offsets[i]);

	void* virt;
	area_id area = map_physical_memory("t8015 pmgr", pmgrBase,
		(maxOffset + 4 + B_PAGE_SIZE - 1) / B_PAGE_SIZE * B_PAGE_SIZE, B_ANY_KERNEL_ADDRESS,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, &virt);
	if (area < 0) {
		TRACE("cannot map PMGR: %s\n", strerror(area));
		return;
	}

	for (int i = 0; i < count; i++) {
		volatile uint32* reg = (volatile uint32*)((addr_t)virt + offsets[i]);
		uint32 value = *reg;
		if (PMGR_PS_ACTUAL(value) == PMGR_PS_ACTIVE)
			continue;
		*reg = (value & ~PMGR_PS_TARGET_MASK) | PMGR_PS_ACTIVE;
		bigtime_t end = system_time() + 100000;
		while (PMGR_PS_ACTUAL(*reg) != PMGR_PS_ACTIVE
			&& system_time() < end) {
			spin(10);
		}
		TRACE("power domain %#" B_PRIx32 ": %#" B_PRIx32 "\n", offsets[i],
			*reg);
	}
	delete_area(area);
}


static void
flush_fifos(usbnet_device* dev)
{
	wait_bits(dev, GRSTCTL, GRSTCTL_AHBIDLE, GRSTCTL_AHBIDLE, 100000);
	wr(dev, GRSTCTL, GRSTCTL_TXFFLSH | (0x10 << GRSTCTL_TXFNUM_SHIFT));
	wait_bits(dev, GRSTCTL, GRSTCTL_TXFFLSH, 0, 100000);
	wr(dev, GRSTCTL, GRSTCTL_RXFFLSH);
	wait_bits(dev, GRSTCTL, GRSTCTL_RXFFLSH, 0, 100000);
}


/*!	Picks endpoints the core can do in the needed direction (GHWCFG1 has two
	bits per endpoint: 0 = both, 1 = IN only, 2 = OUT only).
*/
static status_t
choose_endpoints(usbnet_device* dev)
{
	uint32 hwcfg1 = rd(dev, GHWCFG1);
	uint32 count = min_c(((rd(dev, GHWCFG2) >> 10) & 0xf) + 1, 16u);
	int32 out = -1;
	// prefer an OUT only endpoint for OUT, keeping bidirectional ones for IN
	for (int pass = 0; pass < 2 && out < 0; pass++) {
		for (uint32 ep = 1; ep < count; ep++) {
			uint32 dir = (hwcfg1 >> (2 * ep)) & 3;
			if ((pass == 0 && dir == 2) || (pass == 1 && dir == 0)) {
				out = ep;
				break;
			}
		}
	}
	int32 in[2] = { -1, -1 };
	int32 found = 0;
	for (uint32 ep = 1; ep < count && found < 2; ep++) {
		uint32 dir = (hwcfg1 >> (2 * ep)) & 3;
		if ((int32)ep != out && (dir == 0 || dir == 1))
			in[found++] = ep;
	}
	if (out < 0 || found < 2) {
		TRACE("not enough endpoints (hwcfg1 %#" B_PRIx32 ", %" B_PRIu32
			")\n", hwcfg1, count);
		return B_ERROR;
	}
	dev->inEp = in[0];
	dev->notifyEp = in[1];
	dev->outEp = out;
	TRACE("endpoints: bulk in %d, bulk out %d, notify %d\n", dev->inEp,
		dev->outEp, dev->notifyEp);
	return B_OK;
}


static status_t
core_init(usbnet_device* dev)
{
	uint32 id = rd(dev, GSNPSID);
	TRACE("DWC2 %#" B_PRIx32 ", hwcfg %#" B_PRIx32 " %#" B_PRIx32 " %#"
		B_PRIx32 " %#" B_PRIx32 "\n", id, rd(dev, GHWCFG1), rd(dev, GHWCFG2),
		rd(dev, GHWCFG3), rd(dev, GHWCFG4));
	if (id == 0 || id == 0xffffffff) {
		TRACE("no core there\n");
		return B_DEVICE_NOT_FOUND;
	}
	if ((id & 0xffff0000) != 0x4f540000)
		TRACE("unexpected core id, trying anyway\n");

	// drop whatever m1n1 had on the bus, then reset the core (the PHY
	// configuration in GUSBCFG survives this)
	set_bits(dev, DCTL, DCTL_SFTDISCON);
	wr(dev, GAHBCFG, 0);
	wr(dev, GINTMSK, 0);
	snooze(3000);

	wait_bits(dev, GRSTCTL, GRSTCTL_AHBIDLE, GRSTCTL_AHBIDLE, 100000);
	wr(dev, GRSTCTL, GRSTCTL_CSFTRST);
	if (!wait_bits(dev, GRSTCTL, GRSTCTL_CSFTRST, 0, 100000)
		&& (rd(dev, GRSTCTL) & GRSTCTL_CSFTRST_DONE) == 0) {
		TRACE("core reset timed out\n");
		return B_TIMED_OUT;
	}
	if ((rd(dev, GRSTCTL) & GRSTCTL_CSFTRST_DONE) != 0) {
		// newer cores: acknowledge
		wr(dev, GRSTCTL, (rd(dev, GRSTCTL) & ~GRSTCTL_CSFTRST)
			| GRSTCTL_CSFTRST_DONE);
	}
	wait_bits(dev, GRSTCTL, GRSTCTL_AHBIDLE, GRSTCTL_AHBIDLE, 100000);
	snooze(1000);

	uint32 usbcfg = rd(dev, GUSBCFG);
	usbcfg &= ~(GUSBCFG_FORCEHOSTMODE | GUSBCFG_USBTRDTIM_MASK);
	usbcfg |= GUSBCFG_FORCEDEVMODE | (9 << GUSBCFG_USBTRDTIM_SHIFT);
		// 9: turnaround for a 8 bit UTMI+ PHY
	wr(dev, GUSBCFG, usbcfg);
	snooze(25000);

	if (choose_endpoints(dev) != B_OK)
		return B_ERROR;

	// FIFOs (in 32 bit words): RX, EP0 TX, bulk IN TX, notify TX
	uint32 depth = rd(dev, GHWCFG3) >> 16;
	uint32 rxSize = 0x120, ep0Size = 0x40, bulkSize = 0x200, notifySize = 0x20;
	if (rxSize + ep0Size + bulkSize + notifySize > depth) {
		bulkSize = 0x100;
		rxSize = 0x110;
	}
	TRACE("FIFO depth %" B_PRIu32 " words\n", depth);
	wr(dev, GRXFSIZ, rxSize);
	wr(dev, GNPTXFSIZ, (ep0Size << 16) | rxSize);
	uint32 start = rxSize + ep0Size;
	for (uint32 ep = 1; ep < 16; ep++) {
		uint32 size = ep == dev->inEp ? bulkSize
			: ep == dev->notifyEp ? notifySize : 0;
		if (size == 0)
			continue;
		wr(dev, DPTXFSIZ(ep), (size << 16) | start);
		start += size;
	}
	flush_fifos(dev);

	// device mode: high speed, address 0, disconnected until we are ready
	wr(dev, DCFG, rd(dev, DCFG) & ~(DCFG_DEVSPD_MASK | DCFG_DAD_MASK));
	wr(dev, DIEPMSK, DEPINT_XFERCOMPL);
	wr(dev, DOEPMSK, DEPINT_XFERCOMPL | DOEPINT_SETUP);
	wr(dev, DAINTMSK, 0);
	wr(dev, GINTSTS, 0xffffffff);
	wr(dev, GINTMSK, GINT_USBRST | GINT_ENUMDONE
		| GINT_IEPINT | GINT_OEPINT | GINT_USBSUSP | GINT_OTGINT);
	wr(dev, GAHBCFG, GAHBCFG_DMA_EN | GAHBCFG_HBSTLEN_INCR16
		| GAHBCFG_GLBL_INTR_EN);
	return B_OK;
}


static void
connect(usbnet_device* dev)
{
	wr(dev, DCTL, (rd(dev, DCTL) & ~DCTL_SFTDISCON) | DCTL_PWRONPRGDONE);
}


// #pragma mark - DMA memory


// offsets into the DMA block
#define DMA_EP0_OUT		0x0000		// SETUP packets, status stages (64)
#define DMA_EP0_IN		0x0100		// replies, a packet at a time (64)
#define DMA_NOTIFY		0x0200		// notifications (16)
#define DMA_BULK_IN		0x0400		// a frame to send (2048)
#define DMA_BULK_OUT	0x1000		// a frame being received (2048)
#define DMA_SIZE		0x2000
#define BULK_OUT_SIZE	2048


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


/*!	Physically contiguous memory for the core, used through a Normal
	non-cacheable alias (no cache maintenance per transfer). The core takes
	32 bit addresses; the USB complex adds the upper bits, which have to be
	those of DRAM, 0x8.
*/
static status_t
alloc_dma(usbnet_device* dev)
{
	void* cached;
	dev->dmaCachedArea = create_area("usbnet dma", &cached,
		B_ANY_KERNEL_ADDRESS, DMA_SIZE, B_CONTIGUOUS,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA);
	if (dev->dmaCachedArea < 0)
		return dev->dmaCachedArea;
	physical_entry entry;
	get_memory_map(cached, DMA_SIZE, &entry, 1);
	memset(cached, 0, DMA_SIZE);
	dcache_clean_invalidate((addr_t)cached, DMA_SIZE);
	if ((entry.address >> 32) != 8) {
		TRACE("DMA memory at %#" B_PRIxPHYSADDR ", outside the core's "
			"window\n", entry.address);
		delete_area(dev->dmaCachedArea);
		return B_NO_MEMORY;
	}

	void* virt;
	dev->dmaArea = map_physical_memory("usbnet dma alias", entry.address,
		DMA_SIZE, B_ANY_KERNEL_ADDRESS | B_WRITE_COMBINING_MEMORY,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, &virt);
	if (dev->dmaArea < 0) {
		delete_area(dev->dmaCachedArea);
		return dev->dmaArea;
	}
	dev->dma = (uint8*)virt;
	dev->dmaPhysical = (uint32)entry.address;
	return B_OK;
}


//!	Starts the IN transfer of \a length bytes that are at \a offset.
static void
in_start(usbnet_device* dev, uint32 ep, uint32 offset, uint32 length,
	uint32 packetSize)
{
	uint32 packets = length == 0 ? 1 : (length + packetSize - 1) / packetSize;
	// the data must be in memory before the core fetches it
	asm volatile("dsb st" : : : "memory");
	wr(dev, DIEPDMA(ep), dev->dmaPhysical + offset);
	wr(dev, DIEPTSIZ(ep), (packets << DEPTSIZ_PKTCNT_SHIFT) | length);
	set_bits(dev, DIEPCTL(ep), DEPCTL_EPENA | DEPCTL_CNAK);
}


// #pragma mark - endpoint 0


static void
ep0_arm_setup(usbnet_device* dev)
{
	wr(dev, DOEPDMA(0), dev->dmaPhysical + DMA_EP0_OUT);
	wr(dev, DOEPTSIZ(0), (3u << DOEPTSIZ0_SUPCNT_SHIFT)
		| (1u << DEPTSIZ_PKTCNT_SHIFT) | 64);
	set_bits(dev, DOEPCTL(0), DEPCTL_EPENA | DEPCTL_CNAK);
}


/*!	Copies the SETUP packet the core received: the last one it wrote,
	just below where its DMA address now points.
*/
static void
ep0_fetch_setup(usbnet_device* dev)
{
	uint32 end = rd(dev, DOEPDMA(0)) - (dev->dmaPhysical + DMA_EP0_OUT);
	uint32 offset = end >= 8 && end <= 64 ? end - 8 : 0;
	memcpy(dev->setup, dev->dma + DMA_EP0_OUT + offset, 8);
}


static void
ep0_stall(usbnet_device* dev)
{
	set_bits(dev, DIEPCTL(0), DEPCTL_STALL);
	set_bits(dev, DOEPCTL(0), DEPCTL_STALL);
	ep0_arm_setup(dev);
}


static void
ep0_send_next(usbnet_device* dev)
{
	uint32 length = min_c(dev->ep0Remaining, 64u);
	if (length > 0)
		memcpy(dev->dma + DMA_EP0_IN, dev->ep0Data, length);
	in_start(dev, 0, DMA_EP0_IN, length, 64);
	dev->ep0Data += length;
	dev->ep0Remaining -= length;
}


static void
ep0_reply(usbnet_device* dev, const void* data, uint32 length)
{
	uint16 requested = dev->setup[6] | (dev->setup[7] << 8);
	length = min_c(length, (uint32)requested);
	dev->ep0Data = (const uint8*)data;
	dev->ep0Remaining = length;
	// a reply shorter than asked for that fills whole packets needs a zero
	// length packet to end it
	dev->ep0ZeroPacket = length < requested && length > 0
		&& length % 64 == 0;
	ep0_send_next(dev);
	// the status stage (OUT, zero length) arrives through the armed setup
	// transfer
	ep0_arm_setup(dev);
}


static void
ep0_status_in(usbnet_device* dev)
{
	dev->ep0Remaining = 0;
	dev->ep0ZeroPacket = false;
	in_start(dev, 0, DMA_EP0_IN, 0, 64);
	ep0_arm_setup(dev);
}


static uint32
string_descriptor(usbnet_device* dev, uint8 index, uint8* buffer)
{
	char text[32];
	switch (index) {
		case STRING_LANGUAGE:
			buffer[0] = 4;
			buffer[1] = 3;
			buffer[2] = 0x09;
			buffer[3] = 0x04;
			return 4;
		case STRING_MANUFACTURER:
			strlcpy(text, "RenkuOS", sizeof(text));
			break;
		case STRING_PRODUCT:
			strlcpy(text, "RenkuMobileOS iPhone", sizeof(text));
			break;
		case STRING_SERIAL:
			snprintf(text, sizeof(text), "%02x%02x%02x", dev->macAddress[3],
				dev->macAddress[4], dev->macAddress[5]);
			break;
		case STRING_MAC:
			snprintf(text, sizeof(text), "%02X%02X%02X%02X%02X%02X",
				dev->hostAddress[0], dev->hostAddress[1], dev->hostAddress[2],
				dev->hostAddress[3], dev->hostAddress[4],
				dev->hostAddress[5]);
			break;
		default:
			return 0;
	}
	uint32 length = strlen(text);
	buffer[0] = 2 + 2 * length;
	buffer[1] = 3;
	for (uint32 i = 0; i < length; i++) {
		buffer[2 + 2 * i] = text[i];
		buffer[3 + 2 * i] = 0;
	}
	return buffer[0];
}


static void
activate_endpoint(usbnet_device* dev, uint8 ep, bool in, uint32 type,
	uint32 maxPacket)
{
	uint32 ctl = maxPacket | DEPCTL_USBACTEP | (type << DEPCTL_EPTYPE_SHIFT)
		| DEPCTL_SETD0PID | DEPCTL_SNAK;
	if (in) {
		ctl |= (uint32)ep << DEPCTL_TXFNUM_SHIFT;
		wr(dev, DIEPCTL(ep), ctl);
		set_bits(dev, DAINTMSK, 1u << ep);
	} else {
		wr(dev, DOEPCTL(ep), ctl);
		set_bits(dev, DAINTMSK, 1u << (16 + ep));
	}
}


static void
deactivate_endpoint(usbnet_device* dev, uint8 ep, bool in)
{
	uint32 reg = in ? DIEPCTL(ep) : DOEPCTL(ep);
	if ((rd(dev, reg) & DEPCTL_EPENA) != 0) {
		set_bits(dev, reg, DEPCTL_SNAK);
		set_bits(dev, reg, DEPCTL_EPDIS);
		wait_bits(dev, in ? DIEPINT(ep) : DOEPINT(ep), DEPINT_EPDISBLD,
			DEPINT_EPDISBLD, 10000);
		wr(dev, in ? DIEPINT(ep) : DOEPINT(ep), DEPINT_EPDISBLD);
	}
	wr(dev, reg, 0);
	clear_bits(dev, DAINTMSK, 1u << (in ? ep : 16 + ep));
}


static void set_link(usbnet_device* dev, bool up);


/*!	Takes the bulk IN endpoint out of a transfer that did not complete and
	empties its FIFO; the frame is lost (TCP sends it again). Programming a
	new transfer over a running one wedges the endpoint for good.

	It does not complete when the host saw a transaction error on the
	endpoint: the host then halts its end and stops asking for data.
*/
static void
tx_reset(usbnet_device* dev)
{
	uint32 ep = dev->inEp;
	TRACE("TX stuck: DIEPCTL %#" B_PRIx32 " DIEPTSIZ %#" B_PRIx32 " DTXFSTS %#"
		B_PRIx32 " DIEPINT %#" B_PRIx32 " GINTSTS %#" B_PRIx32 " DSTS %#"
		B_PRIx32 "\n", rd(dev, DIEPCTL(ep)), rd(dev, DIEPTSIZ(ep)),
		rd(dev, DTXFSTS(ep)), rd(dev, DIEPINT(ep)), rd(dev, GINTSTS),
		rd(dev, DSTS));
	if ((rd(dev, DIEPCTL(ep)) & DEPCTL_EPENA) != 0) {
		set_bits(dev, DIEPCTL(ep), DEPCTL_SNAK);
		wait_bits(dev, DIEPINT(ep), 1u << 6, 1u << 6, 10000);	// INEPNAKEFF
		set_bits(dev, DIEPCTL(ep), DEPCTL_EPDIS);
		wait_bits(dev, DIEPINT(ep), DEPINT_EPDISBLD, DEPINT_EPDISBLD, 10000);
	}
	wr(dev, DIEPINT(ep), rd(dev, DIEPINT(ep)));
	wait_bits(dev, GRSTCTL, GRSTCTL_AHBIDLE, GRSTCTL_AHBIDLE, 10000);
	wr(dev, GRSTCTL, GRSTCTL_TXFFLSH | (ep << GRSTCTL_TXFNUM_SHIFT));
	wait_bits(dev, GRSTCTL, GRSTCTL_TXFFLSH, 0, 10000);
	set_bits(dev, DIEPCTL(ep), DEPCTL_SETD0PID);
	dev->txBusy = false;
	dev->txResets++;
	dev->txCondition.NotifyAll();
	TRACE("TX reset %" B_PRIu32 "\n", dev->txResets);

	// macOS does not clear the halt on its end: only a new enumeration
	// gets the endpoint going again
	set_bits(dev, DCTL, DCTL_SFTDISCON);
	set_link(dev, false);
	spin(20000);
	wr(dev, DCTL, rd(dev, DCTL) & ~DCTL_SFTDISCON);
}


/*!	Arms the bulk OUT endpoint for one frame: the transfer ends with the
	frame's short (or zero length) packet.
*/
static void
bulk_out_arm(usbnet_device* dev)
{
	wr(dev, DOEPDMA(dev->outEp), dev->dmaPhysical + DMA_BULK_OUT);
	wr(dev, DOEPTSIZ(dev->outEp),
		((BULK_OUT_SIZE / dev->bulkSize) << DEPTSIZ_PKTCNT_SHIFT)
			| BULK_OUT_SIZE);
	set_bits(dev, DOEPCTL(dev->outEp), DEPCTL_EPENA | DEPCTL_CNAK);
}


static void
set_link(usbnet_device* dev, bool up)
{
	if (dev->linkUp == up)
		return;
	dev->linkUp = up;
	TRACE("link %s\n", up ? "up" : "down");
	if (!up) {
		dev->txBusy = false;
		dev->txCondition.NotifyAll();
	}
	if (dev->linkStateSem >= 0)
		release_sem_etc(dev->linkStateSem, 1, B_DO_NOT_RESCHEDULE);
}


static void
send_notifications(usbnet_device* dev)
{
	// NETWORK_CONNECTION (connected), then CONNECTION_SPEED_CHANGE; the
	// notify FIFO holds both
	uint8 message[16 + 8] = {
		0xa1, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00,
	};
	memcpy(dev->dma + DMA_NOTIFY, message, 8);
	in_start(dev, dev->notifyEp, DMA_NOTIFY, 8, NOTIFY_SIZE);
}


static void
set_data_alternate(usbnet_device* dev, uint8 alt)
{
	if (alt == dev->dataAlt)
		return;
	dev->dataAlt = alt;
	if (alt == 1) {
		activate_endpoint(dev, dev->inEp, true, EPTYPE_BULK, dev->bulkSize);
		activate_endpoint(dev, dev->outEp, false, EPTYPE_BULK, dev->bulkSize);
		dev->txBusy = false;
		bulk_out_arm(dev);
		send_notifications(dev);
		set_link(dev, true);
	} else {
		deactivate_endpoint(dev, dev->inEp, true);
		deactivate_endpoint(dev, dev->outEp, false);
		set_link(dev, false);
	}
}


static void
handle_setup(usbnet_device* dev)
{
	uint8 type = dev->setup[0];
	uint8 request = dev->setup[1];
	uint16 value = dev->setup[2] | (dev->setup[3] << 8);
	uint16 index = dev->setup[4] | (dev->setup[5] << 8);

	if ((type & 0x60) == 0x20) {
		// class requests: SET_ETHERNET_PACKET_FILTER and friends
		if ((type & 0x80) == 0) {
			ep0_status_in(dev);
			return;
		}
		ep0_stall(dev);
		return;
	}
	if ((type & 0x60) != 0) {
		ep0_stall(dev);
		return;
	}

	switch (request) {
		case 0x00:	// GET_STATUS
		{
			static const uint8 status[2] = { 1, 0 };	// self powered
			ep0_reply(dev, status, 2);
			return;
		}
		case 0x01:	// CLEAR_FEATURE
		case 0x03:	// SET_FEATURE
			if ((type & 0x1f) == 2 && value == 0) {
				// endpoint halt
				uint8 ep = index & 0xf;
				bool in = (index & 0x80) != 0;
				uint32 reg = in ? DIEPCTL(ep) : DOEPCTL(ep);
				if (request == 0x03)
					set_bits(dev, reg, DEPCTL_STALL);
				else if (in && ep == dev->inEp && dev->txBusy) {
					// the host gave up on the frame being sent: drop it
					clear_bits(dev, reg, DEPCTL_STALL);
					tx_reset(dev);
				} else {
					clear_bits(dev, reg, DEPCTL_STALL);
					set_bits(dev, reg, DEPCTL_SETD0PID);
				}
			}
			ep0_status_in(dev);
			return;
		case 0x05:	// SET_ADDRESS
			wr(dev, DCFG, (rd(dev, DCFG) & ~DCFG_DAD_MASK)
				| ((value & 0x7f) << DCFG_DAD_SHIFT));
			ep0_status_in(dev);
			return;
		case 0x06:	// GET_DESCRIPTOR
		{
			uint8 descriptor = value >> 8;
			switch (descriptor) {
				case 1:
					ep0_reply(dev, kDeviceDescriptor,
						sizeof(kDeviceDescriptor));
					return;
				case 2:
				case 7:	// other speed configuration
				{
					bool highSpeed = descriptor == 2
						? dev->highSpeed : !dev->highSpeed;
					build_config_descriptor(highSpeed, dev->notifyEp,
						dev->inEp, dev->outEp, descriptor);
					ep0_reply(dev, sConfigDescriptor, CONFIG_LENGTH);
					return;
				}
				case 3:
				{
					uint32 length = string_descriptor(dev, value & 0xff,
						dev->ep0Buffer);
					if (length == 0)
						break;
					ep0_reply(dev, dev->ep0Buffer, length);
					return;
				}
				case 6:
					ep0_reply(dev, kQualifierDescriptor,
						sizeof(kQualifierDescriptor));
					return;
			}
			ep0_stall(dev);
			return;
		}
		case 0x08:	// GET_CONFIGURATION
			ep0_reply(dev, &dev->configuration, 1);
			return;
		case 0x09:	// SET_CONFIGURATION
			if (value > 1) {
				ep0_stall(dev);
				return;
			}
			set_data_alternate(dev, 0);
			if (value == 1 && dev->configuration == 0) {
				activate_endpoint(dev, dev->notifyEp, true,
					EPTYPE_INTERRUPT, NOTIFY_SIZE);
			} else if (value == 0 && dev->configuration != 0)
				deactivate_endpoint(dev, dev->notifyEp, true);
			dev->configuration = value;
			ep0_status_in(dev);
			return;
		case 0x0a:	// GET_INTERFACE
		{
			uint8 alt = index == 1 ? dev->dataAlt : 0;
			dev->ep0Buffer[0] = alt;
			ep0_reply(dev, dev->ep0Buffer, 1);
			return;
		}
		case 0x0b:	// SET_INTERFACE
			if (dev->configuration == 0 || index > 1
				|| (index == 0 && value != 0) || value > 1) {
				ep0_stall(dev);
				return;
			}
			if (index == 1)
				set_data_alternate(dev, value);
			ep0_status_in(dev);
			return;
	}
	ep0_stall(dev);
}


// #pragma mark - events


static void
queue_frame(usbnet_device* dev, const uint8* data, uint32 length)
{
	if (length < 14 || dev->rxCount == RX_QUEUE_SIZE)
		return;
	int32 slot = (dev->rxHead + dev->rxCount) % RX_QUEUE_SIZE;
	if (dev->rxQueue[slot] == NULL)
		dev->rxQueue[slot] = (uint8*)malloc(FRAME_MAX);
	if (dev->rxQueue[slot] == NULL)
		return;
	memcpy(dev->rxQueue[slot], data, min_c(length, (uint32)FRAME_MAX));
	dev->rxQueueLength[slot] = min_c(length, (uint32)FRAME_MAX);
	dev->rxCount++;
	dev->rxCondition.NotifyAll();
}


//!	A frame arrived on bulk OUT: queue it and arm for the next one.
static void
bulk_out_done(usbnet_device* dev)
{
	uint32 left = rd(dev, DOEPTSIZ(dev->outEp)) & DEPTSIZ_XFERSIZE_MASK;
	uint32 length = BULK_OUT_SIZE - min_c(left, (uint32)BULK_OUT_SIZE);
	if (length <= FRAME_MAX)
		queue_frame(dev, dev->dma + DMA_BULK_OUT, length);
	bulk_out_arm(dev);
}


static void
handle_bus_reset(usbnet_device* dev)
{
	TRACE("bus reset\n");
	set_data_alternate(dev, 0);
	if (dev->configuration != 0)
		deactivate_endpoint(dev, dev->notifyEp, true);
	dev->configuration = 0;
	set_link(dev, false);
	flush_fifos(dev);
	wr(dev, DCFG, rd(dev, DCFG) & ~DCFG_DAD_MASK);
	wr(dev, DAINTMSK, (1u << 0) | (1u << 16));
	ep0_arm_setup(dev);
}


static void
handle_enum_done(usbnet_device* dev)
{
	uint32 speed = DSTS_ENUMSPD(rd(dev, DSTS));
	dev->highSpeed = speed == 0;
	dev->bulkSize = dev->highSpeed ? 512 : 64;
	TRACE("enumerated at %s speed\n", dev->highSpeed ? "high" : "full");
	// EP0 max packet 64 (MPS encoding 0)
	wr(dev, DIEPCTL(0), rd(dev, DIEPCTL(0)) & ~3u);
	set_bits(dev, DCTL, DCTL_CGNPINNAK);
	ep0_arm_setup(dev);
}


static void
handle_in_endpoints(usbnet_device* dev)
{
	uint32 daint = rd(dev, DAINT) & 0xffff;
	for (uint32 ep = 0; daint != 0; ep++, daint >>= 1) {
		if ((daint & 1) == 0)
			continue;
		uint32 status = rd(dev, DIEPINT(ep));
		wr(dev, DIEPINT(ep), status);
		if ((status & DEPINT_XFERCOMPL) == 0)
			continue;
		if (ep == 0) {
			if (dev->ep0Remaining > 0)
				ep0_send_next(dev);
			else if (dev->ep0ZeroPacket) {
				dev->ep0ZeroPacket = false;
				ep0_send_next(dev);
			}
		} else if (ep == dev->inEp) {
			dev->txBusy = false;
			dev->txCondition.NotifyAll();
		}
	}
}


static void
handle_out_endpoints(usbnet_device* dev)
{
	uint32 daint = rd(dev, DAINT) >> 16;
	for (uint32 ep = 0; daint != 0; ep++, daint >>= 1) {
		if ((daint & 1) == 0)
			continue;
		uint32 status = rd(dev, DOEPINT(ep));
		wr(dev, DOEPINT(ep), status);
		if (ep == 0) {
			if ((status & DOEPINT_SETUP) != 0) {
				ep0_fetch_setup(dev);
				handle_setup(dev);
			}
			else if ((status & DEPINT_XFERCOMPL) != 0)
				ep0_arm_setup(dev);
		} else if (ep == dev->outEp && (status & DEPINT_XFERCOMPL) != 0
			&& dev->dataAlt == 1) {
			bulk_out_done(dev);
		}
	}
}


static void
handle_events(usbnet_device* dev)
{
	for (int round = 0; round < 64; round++) {
		uint32 status = rd(dev, GINTSTS) & rd(dev, GINTMSK);
		if (status == 0)
			break;
		if ((status & GINT_USBRST) != 0) {
			wr(dev, GINTSTS, GINT_USBRST);
			handle_bus_reset(dev);
		}
		if ((status & GINT_ENUMDONE) != 0) {
			wr(dev, GINTSTS, GINT_ENUMDONE);
			handle_enum_done(dev);
		}
		if ((status & GINT_USBSUSP) != 0) {
			wr(dev, GINTSTS, GINT_USBSUSP);
		}
		if ((status & GINT_OTGINT) != 0) {
			// session end: cable pulled
			uint32 otg = rd(dev, 0x004);
			wr(dev, 0x004, otg);
			if ((otg & (1u << 2)) != 0) {
				set_data_alternate(dev, 0);
				set_link(dev, false);
			}
		}
		if ((status & GINT_IEPINT) != 0)
			handle_in_endpoints(dev);
		if ((status & GINT_OEPINT) != 0)
			handle_out_endpoints(dev);
	}
}


static int32
usbnet_interrupt(void* data)
{
	usbnet_device* dev = (usbnet_device*)data;
	if ((rd(dev, GINTSTS) & rd(dev, GINTMSK)) == 0)
		return B_UNHANDLED_INTERRUPT;
	// the worker thread handles it; until then keep the line quiet
	clear_bits(dev, GAHBCFG, GAHBCFG_GLBL_INTR_EN);
	release_sem_etc(dev->eventSem, 1, B_DO_NOT_RESCHEDULE);
	return B_INVOKE_SCHEDULER;
}


static status_t
usbnet_worker(void* data)
{
	usbnet_device* dev = (usbnet_device*)data;
	while (!dev->stop) {
		// interrupts are the fast path; polling covers a missing IRQ route
		acquire_sem_etc(dev->eventSem, 1, B_RELATIVE_TIMEOUT, 2000);
		MutexLocker locker(dev->lock);
		handle_events(dev);
		set_bits(dev, GAHBCFG, GAHBCFG_GLBL_INTR_EN);
	}
	return B_OK;
}


// #pragma mark - device hooks


static status_t
usbnet_open(const char* name, uint32 flags, void** cookie)
{
	usbnet_device* dev = sDevice;
	MutexLocker locker(dev->lock);
	dev->openCount++;
	dev->nonBlocking = (flags & O_NONBLOCK) != 0;
	*cookie = dev;
	return B_OK;
}


static status_t
usbnet_close(void* cookie)
{
	usbnet_device* dev = (usbnet_device*)cookie;
	MutexLocker locker(dev->lock);
	dev->rxCondition.NotifyAll();
	dev->txCondition.NotifyAll();
	return B_OK;
}


static status_t
usbnet_free(void* cookie)
{
	usbnet_device* dev = (usbnet_device*)cookie;
	MutexLocker locker(dev->lock);
	dev->openCount--;
	return B_OK;
}


static status_t
usbnet_read(void* cookie, off_t position, void* buffer, size_t* _length)
{
	usbnet_device* dev = (usbnet_device*)cookie;
	MutexLocker locker(dev->lock);
	while (dev->rxCount == 0) {
		if (dev->nonBlocking) {
			*_length = 0;
			return B_WOULD_BLOCK;
		}
		ConditionVariableEntry entry;
		dev->rxCondition.Add(&entry);
		locker.Unlock();
		status_t status = entry.Wait(B_CAN_INTERRUPT);
		locker.Lock();
		if (status == B_INTERRUPTED) {
			*_length = 0;
			return status;
		}
	}

	int32 slot = dev->rxHead;
	size_t length = min_c((size_t)dev->rxQueueLength[slot], *_length);
	locker.Unlock();
	status_t status = user_memcpy(buffer, dev->rxQueue[slot], length);
	locker.Lock();
	dev->rxHead = (dev->rxHead + 1) % RX_QUEUE_SIZE;
	dev->rxCount--;
	*_length = length;
	return status;
}


static status_t
usbnet_write(void* cookie, off_t position, const void* buffer,
	size_t* _length)
{
	usbnet_device* dev = (usbnet_device*)cookie;
	size_t length = *_length;
	if (length < 14 || length > FRAME_MAX)
		return B_BAD_VALUE;

	uint8 frame[FRAME_MAX + 1];
	if (user_memcpy(frame, buffer, length) != B_OK)
		return B_BAD_ADDRESS;

	MutexLocker locker(dev->lock);
	bigtime_t timeout = system_time() + 250000;
	while (dev->txBusy && dev->linkUp) {
		ConditionVariableEntry entry;
		dev->txCondition.Add(&entry);
		locker.Unlock();
		status_t status = entry.Wait(B_ABSOLUTE_TIMEOUT | B_CAN_INTERRUPT,
			timeout);
		locker.Lock();
		if (status == B_TIMED_OUT) {
			tx_reset(dev);
			break;
		}
		if (status != B_OK)
			return status;
	}
	if (!dev->linkUp) {
		// no computer listening: drop it, like a cable that is unplugged
		return B_OK;
	}

	// a frame that fills whole packets would need a zero length packet to
	// end it; one byte of padding does the same (IP ignores it)
	uint32 sendLength = length;
	if (sendLength % dev->bulkSize == 0)
		frame[sendLength++] = 0;

	dev->txBusy = true;
	memcpy(dev->dma + DMA_BULK_IN, frame, sendLength);
	in_start(dev, dev->inEp, DMA_BULK_IN, sendLength, dev->bulkSize);
	return B_OK;
}


static status_t
usbnet_control(void* cookie, uint32 op, void* buffer, size_t length)
{
	usbnet_device* dev = (usbnet_device*)cookie;
	switch (op) {
		case ETHER_INIT:
			return B_OK;
		case ETHER_GETADDR:
			return user_memcpy(buffer, dev->macAddress, 6);
		case ETHER_GETFRAMESIZE:
		{
			uint32 size = 1500;
			return user_memcpy(buffer, &size, sizeof(size));
		}
		case ETHER_NONBLOCK:
		{
			int32 value;
			if (user_memcpy(&value, buffer, sizeof(value)) != B_OK)
				return B_BAD_ADDRESS;
			dev->nonBlocking = value != 0;
			return B_OK;
		}
		case ETHER_SETPROMISC:
		case ETHER_ADDMULTI:
		case ETHER_REMMULTI:
			return B_OK;
		case ETHER_SET_LINK_STATE_SEM:
		{
			sem_id sem;
			if (user_memcpy(&sem, buffer, sizeof(sem)) != B_OK)
				return B_BAD_ADDRESS;
			dev->linkStateSem = sem;
			return B_OK;
		}
		case ETHER_GET_LINK_STATE:
		{
			ether_link_state state;
			state.media = IFM_ETHER | IFM_FULL_DUPLEX
				| (dev->linkUp ? IFM_ACTIVE : 0);
			state.quality = 1000;
			state.speed = dev->highSpeed ? 480000000 : 12000000;
			return user_memcpy(buffer, &state, sizeof(state));
		}
	}
	return B_DEV_INVALID_IOCTL;
}


static device_hooks sHooks = {
	usbnet_open,
	usbnet_close,
	usbnet_free,
	usbnet_control,
	usbnet_read,
	usbnet_write,
	NULL, NULL, NULL, NULL
};


// #pragma mark - driver


static bool
find_controller(uint64* _base, int32* _irq, bool* _defaults)
{
	renku_fdt_node node;
	if (renku_fdt_find_compatible("apple,dwc2", &node)) {
		uint64 size;
		if (renku_fdt_reg(&node, 0, _base, &size)) {
			*_irq = renku_fdt_aic_irq(&node, 0);
			*_defaults = false;
			return true;
		}
	}
	// mainline A11 device trees lack the USB complex
	if (renku_fdt_find_compatible("apple,t8015-aic", &node)) {
		*_base = T8015_DWC2_BASE;
		*_irq = T8015_DWC2_IRQ;
		*_defaults = true;
		return true;
	}
	return false;
}


status_t
init_hardware()
{
	uint64 base;
	int32 irq;
	bool defaults;
	return find_controller(&base, &irq, &defaults) ? B_OK : B_ERROR;
}


status_t
init_driver()
{
	uint64 base;
	int32 irq;
	bool defaults;
	if (!find_controller(&base, &irq, &defaults))
		return B_ERROR;
	TRACE("controller at %#" B_PRIx64 ", vector %" B_PRId32 "%s\n", base,
		irq, defaults ? " (A11 defaults)" : "");

	power_on_domains(T8015_PMGR_BASE, kT8015UsbPowerDomains,
		B_COUNT_OF(kT8015UsbPowerDomains));

	usbnet_device* dev = new(std::nothrow) usbnet_device;
	if (dev == NULL)
		return B_NO_MEMORY;
	memset((void*)dev->rxQueue, 0, sizeof(dev->rxQueue));
	dev->rxHead = dev->rxCount = 0;
	dev->configuration = 0;
	dev->dataAlt = 0;
	dev->linkUp = false;
	dev->txResets = 0;
	dev->linkStateSem = -1;
	dev->txBusy = false;
	dev->nonBlocking = false;
	dev->openCount = 0;
	dev->highSpeed = true;
	dev->bulkSize = 512;
	dev->ep0Remaining = 0;
	dev->ep0ZeroPacket = false;
	dev->stop = false;
	dev->irq = irq;
	mutex_init(&dev->lock, "usbnet");
	dev->rxCondition.Init(dev, "usbnet rx");
	dev->txCondition.Init(dev, "usbnet tx");

	// locally administered addresses, stable per boot
	uint32 seed = (uint32)system_time() ^ (uint32)(base >> 12);
	const uint8 mac[6] = { 0x02, 0x52, 0x4b, (uint8)(seed >> 16),
		(uint8)(seed >> 8), (uint8)seed };
	memcpy(dev->macAddress, mac, 6);
	memcpy(dev->hostAddress, mac, 6);
	dev->hostAddress[0] = 0x06;

	void* regs;
	dev->regsArea = map_physical_memory("dwc2 regs", base, 0x20000,
		B_ANY_KERNEL_ADDRESS, B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA,
		&regs);
	if (dev->regsArea < 0) {
		status_t status = dev->regsArea;
		delete dev;
		return status;
	}
	dev->regs = (volatile uint32*)regs;

	status_t status = alloc_dma(dev);
	if (status != B_OK) {
		delete_area(dev->regsArea);
		delete dev;
		return status;
	}

	status = core_init(dev);
	if (status != B_OK) {
		delete_area(dev->regsArea);
		delete dev;
		return status;
	}

	dev->eventSem = create_sem(0, "usbnet events");
	if (irq >= 0) {
		if (install_io_interrupt_handler(irq, usbnet_interrupt, dev, 0)
				!= B_OK) {
			TRACE("no interrupt, polling\n");
			dev->irq = -1;
		}
	}
	dev->thread = spawn_kernel_thread(usbnet_worker, "usbnet worker",
		B_REAL_TIME_DISPLAY_PRIORITY, dev);
	resume_thread(dev->thread);

	sDevice = dev;
	connect(dev);
	return B_OK;
}


void
uninit_driver()
{
	usbnet_device* dev = sDevice;
	if (dev == NULL)
		return;
	set_bits(dev, DCTL, DCTL_SFTDISCON);
	wr(dev, GAHBCFG, 0);
	dev->stop = true;
	release_sem(dev->eventSem);
	status_t result;
	wait_for_thread(dev->thread, &result);
	if (dev->irq >= 0)
		remove_io_interrupt_handler(dev->irq, usbnet_interrupt, dev);
	delete_sem(dev->eventSem);
	delete_area(dev->dmaArea);
	delete_area(dev->dmaCachedArea);
	delete_area(dev->regsArea);
	for (int i = 0; i < RX_QUEUE_SIZE; i++)
		free(dev->rxQueue[i]);
	mutex_destroy(&dev->lock);
	delete dev;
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
	return &sHooks;
}
