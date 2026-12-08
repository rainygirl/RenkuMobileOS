/*
 * RenkuMobileOS: wall clock from the Apple PMU (Dialog D2422 on iPhone X),
 * read over the SoC's SPMI controller.
 *
 * The PMU keeps a free running counter at 0x1402 (6 bytes, little endian,
 * 16.16 fixed point seconds) and iOS keeps the offset from that counter to
 * Unix time in the PMU's scratch area at 0x6004 (signed 32 bit). Their sum
 * is the time of day. Only read here: the offset is never written, so
 * setting the clock lasts until the next boot.
 */


#include "arch_rtc_apple_pmu.h"

#include <KernelExport.h>
#include <vm/vm.h>


// t8015 SPMI controller (ADT arm-io/spmi) and the PMU's slave id
static const phys_addr_t kSpmiBase = 0x235180700ULL;
static const uint32 kPmuSid = 0xf;

static const uint32 kSpmiStatus = 0x0;
static const uint32 kSpmiCommand = 0x4;
static const uint32 kSpmiReply = 0x8;
static const uint32 kSpmiReplyEmpty = 1u << 24;
static const uint32 kSpmiReadLong = 0x38;	// extended register read long

static const uint32 kPmuCounter = 0x1402;
static const uint32 kPmuTimeOffset = 0x6004;

static volatile uint32* sSpmi = NULL;
static int32 sTimeOffset = 0;


static inline uint32
spmi_reg(uint32 reg)
{
	return sSpmi[reg / 4];
}


static bool
spmi_read(uint32 address, uint8* buffer, uint32 length)
{
	sSpmi[kSpmiCommand / 4] = kSpmiReadLong | (kPmuSid << 8)
		| (address << 16) | (length - 1) | (1u << 15);
	for (int i = 0; (spmi_reg(kSpmiStatus) & kSpmiReplyEmpty) != 0; i++) {
		if (i > 10000)
			return false;
		spin(10);
	}
	spmi_reg(kSpmiReply);	// status of the transfer
	for (uint32 done = 0; done < length; done += 4) {
		uint32 word = spmi_reg(kSpmiReply);
		for (uint32 i = 0; i < 4 && done + i < length; i++)
			buffer[done + i] = word >> (8 * i);
	}
	return true;
}


static bool
pmu_counter_seconds(uint32* seconds)
{
	uint8 counter[6];
	if (!spmi_read(kPmuCounter, counter, sizeof(counter)))
		return false;
	*seconds = counter[2] | (counter[3] << 8) | (counter[4] << 16)
		| ((uint32)counter[5] << 24);
	return true;
}


bool
apple_pmu_rtc_init()
{
	phys_addr_t page = kSpmiBase & ~(phys_addr_t)(B_PAGE_SIZE - 1);
	void* base = NULL;
	area_id area = vm_map_physical_memory(B_SYSTEM_TEAM, "spmi", &base,
		B_ANY_KERNEL_ADDRESS | B_UNCACHED_MEMORY, B_PAGE_SIZE,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, page, false);
	if (area < 0)
		return false;
	sSpmi = (volatile uint32*)((uint8*)base + (kSpmiBase - page));

	uint8 offset[4];
	uint32 seconds;
	if (!spmi_read(kPmuTimeOffset, offset, sizeof(offset))
		|| !pmu_counter_seconds(&seconds)) {
		dprintf("apple pmu rtc: no reply over SPMI\n");
		delete_area(area);
		sSpmi = NULL;
		return false;
	}
	sTimeOffset = (int32)(offset[0] | (offset[1] << 8) | (offset[2] << 16)
		| ((uint32)offset[3] << 24));
	dprintf("apple pmu rtc: time %" B_PRIu64 "\n",
		(uint64)seconds + sTimeOffset);
	return true;
}


uint64
apple_pmu_rtc_get()
{
	uint32 seconds;
	if (sSpmi == NULL || !pmu_counter_seconds(&seconds))
		return 0;
	return (uint64)((int64)seconds + sTimeOffset);
}


void
apple_pmu_rtc_set(uint64 time)
{
	uint32 seconds;
	if (sSpmi != NULL && pmu_counter_seconds(&seconds))
		sTimeOffset = (int32)((int64)time - seconds);
}
