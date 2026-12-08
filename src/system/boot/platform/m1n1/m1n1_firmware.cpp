/*
 * RenkuMobileOS m1n1 boot platform: a minimal UEFI environment.
 *
 * m1n1 (iPhone X) and QEMU's -kernel start a Linux style Image with the MMU
 * off and a device tree in x0, and offer no firmware services at all. This
 * file supplies the small part of UEFI that Haiku's EFI loader actually uses
 * (page allocation, a memory map, a block device for the initrd, a frame
 * buffer, a console, timers), so that the unmodified EFI loader sources run
 * on top of it.
 *
 * Built with -mstrict-align: m1n1_main() runs with the MMU off, where every
 * data access is Device memory and unaligned accesses fault.
 *
 * Distributed under the terms of the MIT License.
 */


#include <string.h>

#include <OS.h>
#include <SupportDefs.h>

#include <boot/stage2.h>
#include <boot/kernel_args.h>
#include <KernelExport.h>

#include <efi/system-table.h>
#include <efi/boot-services.h>
#include <efi/runtime-services.h>
#include <efi/protocol/block-io.h>
#include <efi/protocol/graphics-output.h>
#include <efi/protocol/loaded-image.h>
#include <efi/protocol/simple-text-input.h>
#include <efi/protocol/simple-text-output.h>

extern "C" {
#include <libfdt.h>
}

#include <zlib.h>


extern "C" efi_status efi_main(efi_handle image, efi_system_table* table);
extern "C" void m1n1_main(void* fdt, void* imageBase);
extern "C" uint8 _end;


// The shim's "EFI page" is the kernel page: AllocatePages() counts and the
// memory map are in B_PAGE_SIZE units, so the EFI loader code, which does
// NumberOfPages * B_PAGE_SIZE throughout, stays right with 16 KiB pages.
// This firmware only ever runs our own loader.
#define EFI_PAGE			((uint64)B_PAGE_SIZE)
#define MAX_RANGES			64
#define MAX_ALLOCATIONS		512
#define MAX_EVENTS			16

#define ROUND_DOWN(x, a)	((x) & ~((uint64)(a) - 1))
#define ROUND_UP(x, a)		(((x) + (a) - 1) & ~((uint64)(a) - 1))


struct range {
	uint64	start;
	uint64	size;
};

struct allocation {
	uint64	start;
	uint64	size;
	uint32	type;
};

struct m1n1_event {
	bool	used;
	bool	timer;
	bool	periodic;
	uint64	deadline;
	uint64	period;
};


static void* sFdt;
static uint64 sFdtSize;
static uint64 sImageStart;
static uint64 sImageEnd;

static range sMemory[MAX_RANGES];
static uint32 sMemoryCount;
static range sReserved[MAX_RANGES];
static uint32 sReservedCount;
static uint32 sFirmwareReservedCount;
static range sFree[MAX_RANGES * 2];
static uint32 sFreeCount;
static allocation sAllocations[MAX_ALLOCATIONS];
static uint32 sAllocationCount;
static size_t sMapKey;
	// changes with every allocation and free, as UEFI's map key does

static range sInitrd;
static uint64 sUartBase;
static bool sUartPL011;

static uint64 sFrameBuffer;
static uint32 sFrameWidth;
static uint32 sFrameHeight;
static uint32 sFrameStride;
static efi_graphics_pixel_format sFrameFormat;
static bool sFrame30;			// x2r10g10b10, as iBoot sets up on iPhones

static uint32 sPsciMethod;		// 0 none, 1 smc, 2 hvc

static m1n1_event sEvents[MAX_EVENTS];
static m1n1_event* sKeyEvent;

static uint8 sImageHandle;
static uint8 sRamdiskHandle;

// PongoOS "bootr": iBoot's boot_args instead of a device tree, and the
// installer's payload (device tree, gzip compressed system image) right
// behind this image
struct pongo_payload {
	char	magic[8];		// "RMOSPAY1"
	uint32	dtbSize;
	uint32	imageSize;		// compressed
	uint64	rawSize;		// uncompressed
	uint64	reserved;
};

static bool sPongo;
static uint64 sPongoPhysBase;
static uint64 sPongoArgs;
static uint64 sPongoAdt;
static uint32 sPongoAdtSize;
static uint64 sPongoMemSize;
static uint64 sPongoTopOfKernelData;
static const uint8* sPongoImage;
static uint32 sPongoImageSize;
static uint64 sPongoRawSize;


//	#pragma mark - low level helpers


static inline uint64
read_cntpct()
{
	uint64 value;
	asm volatile("isb; mrs %0, cntpct_el0" : "=r"(value));
	return value;
}


static inline uint64
read_cntfrq()
{
	uint64 value;
	asm volatile("mrs %0, cntfrq_el0" : "=r"(value));
	return value != 0 ? value : 24000000;
}


static inline uint64
microseconds()
{
	return read_cntpct() * 1000000 / read_cntfrq();
}


static void
uart_putc(char c)
{
	if (sUartBase == 0 || !sUartPL011)
		return;
	volatile uint32* regs = (volatile uint32*)sUartBase;
	while ((regs[0x18 / 4] & (1 << 5)) != 0)
		;
	regs[0] = (uint8)c;
}


static void
uart_puts(const char* s)
{
	for (; *s != '\0'; s++) {
		if (*s == '\n')
			uart_putc('\r');
		uart_putc(*s);
	}
}


static void
uart_puthex(uint64 value)
{
	char buffer[19];
	buffer[0] = '0';
	buffer[1] = 'x';
	for (int i = 0; i < 16; i++) {
		uint32 digit = (value >> ((15 - i) * 4)) & 0xf;
		buffer[2 + i] = digit < 10 ? '0' + digit : 'a' + digit - 10;
	}
	buffer[18] = '\0';
	uart_puts(buffer);
}


static uint64
fdt_read_cells(const uint32* cells, int count)
{
	uint64 value = 0;
	for (int i = 0; i < count; i++)
		value = (value << 32) | fdt32_to_cpu(cells[i]);
	return value;
}


static int
fdt_cells(const void* fdt, int node, const char* name, int fallback)
{
	int length;
	const uint32* value = (const uint32*)fdt_getprop(fdt, node, name, &length);
	if (value == NULL || length < 4)
		return fallback;
	return fdt32_to_cpu(*value);
}


static bool
fdt_get_reg(const void* fdt, int node, int index, range& result)
{
	int parent = fdt_parent_offset(fdt, node);
	if (parent < 0)
		parent = 0;
	int addressCells = fdt_cells(fdt, parent, "#address-cells", 2);
	int sizeCells = fdt_cells(fdt, parent, "#size-cells", 1);

	int length;
	const uint32* reg = (const uint32*)fdt_getprop(fdt, node, "reg", &length);
	if (reg == NULL)
		return false;
	int entry = addressCells + sizeCells;
	if ((index + 1) * entry * 4 > length)
		return false;
	reg += index * entry;
	result.start = fdt_read_cells(reg, addressCells);
	result.size = fdt_read_cells(reg + addressCells, sizeCells);
	return true;
}


static void
add_range(range* ranges, uint32& count, uint64 start, uint64 size)
{
	if (size == 0 || count >= MAX_RANGES)
		return;
	ranges[count].start = start;
	ranges[count].size = size;
	count++;
}


static bool
is_memory(uint64 start, uint64 size)
{
	for (uint32 i = 0; i < sMemoryCount; i++) {
		if (start < sMemory[i].start + sMemory[i].size
			&& sMemory[i].start < start + size)
			return true;
	}
	return false;
}


//	#pragma mark - device tree scan


static uint32
cpio_hex(const char* field)
{
	uint32 value = 0;
	for (int i = 0; i < 8; i++) {
		char c = field[i];
		value <<= 4;
		if (c >= '0' && c <= '9')
			value |= c - '0';
		else if (c >= 'a' && c <= 'f')
			value |= c - 'a' + 10;
		else if (c >= 'A' && c <= 'F')
			value |= c - 'A' + 10;
	}
	return value;
}


/*!	m1n1 only passes an initramfs on (gzip/xz compressed cpio), so the
	installer wraps the system image as the single file of a "newc" cpio
	archive. Point sInitrd at that file's data; a bare image is used as is.
*/
static void
unwrap_cpio_initrd()
{
	const char* base = (const char*)sInitrd.start;
	uint64 offset = 0;
	while (offset + 110 <= sInitrd.size) {
		const char* header = base + offset;
		if (memcmp(header, "070701", 6) != 0 && memcmp(header, "070702", 6) != 0)
			return;
		uint32 mode = cpio_hex(header + 14);
		uint32 fileSize = cpio_hex(header + 54);
		uint32 nameSize = cpio_hex(header + 94);
		const char* name = header + 110;
		uint64 data = ROUND_UP(offset + 110 + nameSize, 4);
		if (strcmp(name, "TRAILER!!!") == 0)
			return;
		if ((mode & 0170000) == 0100000 && fileSize >= 1024 * 1024
				&& data + fileSize <= sInitrd.size) {
			sInitrd.start += data;
			sInitrd.size = fileSize;
			return;
		}
		offset = ROUND_UP(data + fileSize, 4);
	}
}


static void
scan_device_tree()
{
	const void* fdt = sFdt;
	sFdtSize = fdt_totalsize(fdt);

	int depth = 0;
	for (int node = fdt_next_node(fdt, -1, &depth); node >= 0;
			node = fdt_next_node(fdt, node, &depth)) {
		const char* type = (const char*)fdt_getprop(fdt, node, "device_type",
			NULL);
		if (type != NULL && strcmp(type, "memory") == 0) {
			range reg;
			for (int i = 0; fdt_get_reg(fdt, node, i, reg); i++)
				add_range(sMemory, sMemoryCount, reg.start, reg.size);
		}
	}

	// firmware reserved memory
	int count = fdt_num_mem_rsv(fdt);
	for (int i = 0; i < count; i++) {
		uint64 address, size;
		if (fdt_get_mem_rsv(fdt, i, &address, &size) == 0)
			add_range(sReserved, sReservedCount, address, size);
	}
	int reserved = fdt_path_offset(fdt, "/reserved-memory");
	if (reserved >= 0) {
		int child;
		fdt_for_each_subnode(child, fdt, reserved) {
			range reg;
			for (int i = 0; fdt_get_reg(fdt, child, i, reg); i++)
				add_range(sReserved, sReservedCount, reg.start, reg.size);
		}
	}

	int chosen = fdt_path_offset(fdt, "/chosen");
	if (chosen >= 0) {
		// initrd: the RenkuMobileOS system image
		int length;
		const uint32* start = (const uint32*)fdt_getprop(fdt, chosen,
			"linux,initrd-start", &length);
		const uint32* end = (const uint32*)fdt_getprop(fdt, chosen,
			"linux,initrd-end", NULL);
		if (start != NULL && end != NULL) {
			sInitrd.start = fdt_read_cells(start, length / 4);
			sInitrd.size = fdt_read_cells(end, length / 4) - sInitrd.start;
			unwrap_cpio_initrd();
		}

		// simple-framebuffer set up by m1n1 (iBoot's boot frame buffer)
		int child;
		fdt_for_each_subnode(child, fdt, chosen) {
			const char* compatible = (const char*)fdt_getprop(fdt, child,
				"compatible", NULL);
			if (compatible == NULL
				|| strcmp(compatible, "simple-framebuffer") != 0)
				continue;
			const char* status = (const char*)fdt_getprop(fdt, child,
				"status", NULL);
			if (status != NULL && strcmp(status, "okay") != 0
				&& strcmp(status, "ok") != 0)
				continue;
			range reg;
			if (!fdt_get_reg(fdt, child, 0, reg))
				continue;
			const char* format = (const char*)fdt_getprop(fdt, child,
				"format", NULL);
			if (format == NULL)
				continue;
			if (strcmp(format, "a8r8g8b8") == 0
				|| strcmp(format, "x8r8g8b8") == 0)
				sFrameFormat = PixelBlueGreenRedReserved8BitPerColor;
			else if (strcmp(format, "a8b8g8r8") == 0
				|| strcmp(format, "x8b8g8r8") == 0)
				sFrameFormat = PixelRedGreenBlueReserved8BitPerColor;
			else {
				uart_puts("m1n1: unsupported frame buffer format ");
				uart_puts(format);
				uart_puts("\n");
				continue;
			}
			sFrameBuffer = reg.start;
			sFrameWidth = fdt_cells(fdt, child, "width", 0);
			sFrameHeight = fdt_cells(fdt, child, "height", 0);
			sFrameStride = fdt_cells(fdt, child, "stride", sFrameWidth * 4);
			add_range(sReserved, sReservedCount, reg.start, reg.size);
			break;
		}

		// serial console (only PL011 is driven, for QEMU)
		const char* stdoutPath = (const char*)fdt_getprop(fdt, chosen,
			"stdout-path", &length);
		if (stdoutPath != NULL) {
			char path[128];
			int i = 0;
			for (; i < length && i < 127 && stdoutPath[i] != ':'
				&& stdoutPath[i] != '\0'; i++)
				path[i] = stdoutPath[i];
			path[i] = '\0';
			int uart = fdt_path_offset(fdt, path);
			if (uart < 0)
				uart = fdt_path_offset(fdt, fdt_get_alias(fdt, path) ?: "/");
			range reg;
			if (uart >= 0 && fdt_get_reg(fdt, uart, 0, reg)) {
				sUartBase = reg.start;
				sUartPL011 = fdt_node_check_compatible(fdt, uart, "arm,pl011")
					== 0;
			}
		}
	}

	int psci = fdt_node_offset_by_compatible(fdt, -1, "arm,psci-1.0");
	if (psci < 0)
		psci = fdt_node_offset_by_compatible(fdt, -1, "arm,psci-0.2");
	if (psci >= 0) {
		const char* method = (const char*)fdt_getprop(fdt, psci, "method",
			NULL);
		if (method != NULL)
			sPsciMethod = strcmp(method, "hvc") == 0 ? 2 : 1;
	}

	if (sPongo) {
		// the device tree's memory node is a placeholder m1n1 fills in:
		// take RAM from boot_args, and keep what iBoot and PongoOS used
		// below topOfKernelData
		sMemoryCount = 0;
		add_range(sMemory, sMemoryCount, sPongoPhysBase, sPongoMemSize);
		add_range(sReserved, sReservedCount, sPongoPhysBase,
			ROUND_UP(sPongoTopOfKernelData - sPongoPhysBase, EFI_PAGE));
		if (sFrameBuffer != 0) {
			add_range(sReserved, sReservedCount,
				ROUND_DOWN(sFrameBuffer, EFI_PAGE),
				ROUND_UP((uint64)sFrameStride * sFrameHeight, EFI_PAGE));
		}
	}

	sFirmwareReservedCount = sReservedCount;
	add_range(sReserved, sReservedCount, ROUND_DOWN((uint64)sFdt, EFI_PAGE),
		ROUND_UP(sFdtSize + ((uint64)sFdt & (EFI_PAGE - 1)), EFI_PAGE));
	if (sInitrd.size != 0) {
		add_range(sReserved, sReservedCount,
			ROUND_DOWN(sInitrd.start, EFI_PAGE),
			ROUND_UP(sInitrd.size + (sInitrd.start & (EFI_PAGE - 1)),
				EFI_PAGE));
	}
	add_range(sReserved, sReservedCount, sImageStart,
		ROUND_UP(sImageEnd - sImageStart, EFI_PAGE));
}


//	#pragma mark - identity mapped MMU for the loader


#if B_PAGE_SIZE == 16384
	// 16 KiB granule, 39 bit VA: level 1 has 8 entries of 64 GiB, level 2
	// tables have 2048 blocks of 32 MiB. One level 2 table covers the
	// first 64 GiB, which holds DRAM and MMIO on both T8015 and QEMU virt.
#	define GRANULE			16384
#	define L2_ENTRIES		2048
#	define BLOCK_SIZE		(32ULL << 20)
#	define TCR_TG0_BITS		((2ULL << 14) | (1ULL << 30))
		// TG0 and TG1 16 KiB (A11 implements no other granule)
#else
	// 4 KiB granule, 39 bit VA: level 1 has 512 entries of 1 GiB blocks.
#	define GRANULE			4096
#	define BLOCK_SIZE		(1ULL << 30)
#	define TCR_TG0_BITS		(0ULL << 14)
#endif

static uint64 sLevel1[GRANULE / 8] __attribute__((aligned(GRANULE)));
#if B_PAGE_SIZE == 16384
static uint64 sLevel2[L2_ENTRIES] __attribute__((aligned(GRANULE)));
#endif


static uint64
block_descriptor(uint64 address)
{
	// AF | inner shareable | AttrIndx | block
	uint64 attributes = (1ULL << 10) | 1;
	if (is_memory(address, BLOCK_SIZE))
		attributes |= (3ULL << 8) | (1ULL << 2);		// normal write-back
	else
		attributes |= (1ULL << 54) | (1ULL << 53);	// device, never execute
	return address | attributes;
}


static void
enable_identity_mmu()
{
#if B_PAGE_SIZE == 16384
	for (uint32 i = 0; i < L2_ENTRIES; i++)
		sLevel2[i] = block_descriptor(i * BLOCK_SIZE);
	sLevel1[0] = (uint64)sLevel2 | 3;
#else
	for (uint32 i = 0; i < 512; i++)
		sLevel1[i] = block_descriptor(i * BLOCK_SIZE);
#endif

	uint64 mmfr0;
	asm volatile("mrs %0, id_aa64mmfr0_el1" : "=r"(mmfr0));
	uint64 ips = mmfr0 & 0xf;
	if (ips > 5)
		ips = 5;

	// MAIR: index 0 device nGnRnE, index 1 normal write-back
	uint64 mair = 0x00ULL | (0xffULL << 8);
	// T0SZ 25 (39 bit), walks cacheable, inner shareable, TTBR1 walks off
	uint64 tcr = 25 | (1ULL << 8) | (1ULL << 10) | (3ULL << 12)
		| TCR_TG0_BITS | (1ULL << 23) | (ips << 32);

	asm volatile(
		"dsb sy\n"
		"msr mair_el1, %0\n"
		"msr tcr_el1, %1\n"
		"msr ttbr0_el1, %2\n"
		"isb\n"
		"tlbi vmalle1\n"
		"dsb sy\n"
		"isb\n"
		: : "r"(mair), "r"(tcr), "r"((uint64)sLevel1) : "memory");

	uint64 sctlr;
	asm volatile("mrs %0, sctlr_el1" : "=r"(sctlr));
	sctlr |= (1 << 0) | (1 << 2) | (1 << 12);	// M, C, I
	sctlr &= ~(uint64)((1 << 1) | (1 << 19));	// no alignment check, no WXN
	asm volatile("msr sctlr_el1, %0; isb" : : "r"(sctlr) : "memory");
}


//	#pragma mark - physical page allocator


static void
build_free_list()
{
	sFreeCount = 0;
	for (uint32 i = 0; i < sMemoryCount; i++) {
		uint64 start = ROUND_UP(sMemory[i].start, EFI_PAGE);
		uint64 end = ROUND_DOWN(sMemory[i].start + sMemory[i].size, EFI_PAGE);
		while (start < end) {
			// find the first reserved range overlapping [start, end)
			uint64 cut = end;
			uint64 resume = end;
			for (uint32 j = 0; j < sReservedCount; j++) {
				uint64 rStart = ROUND_DOWN(sReserved[j].start, EFI_PAGE);
				uint64 rEnd = ROUND_UP(sReserved[j].start + sReserved[j].size,
					EFI_PAGE);
				if (rEnd <= start || rStart >= end)
					continue;
				if (rStart <= start) {
					cut = start;
					if (rEnd > resume || resume == end)
						resume = rEnd;
					break;
				}
				if (rStart < cut) {
					cut = rStart;
					resume = rEnd;
				}
			}
			if (cut > start && sFreeCount < MAX_RANGES * 2) {
				sFree[sFreeCount].start = start;
				sFree[sFreeCount].size = cut - start;
				sFreeCount++;
			}
			if (resume <= start)
				break;
			start = resume;
		}
	}
}


static void
record_allocation(uint64 start, uint64 size, uint32 type)
{
	if (sAllocationCount < MAX_ALLOCATIONS) {
		sAllocations[sAllocationCount].start = start;
		sAllocations[sAllocationCount].size = size;
		sAllocations[sAllocationCount].type = type;
		sAllocationCount++;
	}
	sMapKey++;
}


static bool
take_free(uint64 start, uint64 size)
{
	for (uint32 i = 0; i < sFreeCount; i++) {
		range& free = sFree[i];
		if (start < free.start || start + size > free.start + free.size)
			continue;
		uint64 tailStart = start + size;
		uint64 tailSize = free.start + free.size - tailStart;
		free.size = start - free.start;
		if (tailSize > 0 && sFreeCount < MAX_RANGES * 2) {
			sFree[sFreeCount].start = tailStart;
			sFree[sFreeCount].size = tailSize;
			sFreeCount++;
		}
		return true;
	}
	return false;
}


static uint64
allocate_pages(uint64 size, uint64 maxAddress, uint64 alignment)
{
	// top down, like most firmware, keeping low memory for the kernel
	uint64 best = 0;
	for (uint32 i = 0; i < sFreeCount; i++) {
		uint64 end = sFree[i].start + sFree[i].size;
		if (maxAddress != 0 && end > maxAddress + 1)
			end = maxAddress + 1;
		if (end < size)
			continue;
		uint64 start = ROUND_DOWN(end - size, alignment);
		if (start < sFree[i].start || start + size > end)
			continue;
		if (start > best)
			best = start;
	}
	if (best == 0 || !take_free(best, size))
		return 0;
	return best;
}


//	#pragma mark - boot services


static efi_status EFIAPI
m1n1_allocate_pages(efi_allocate_type type, efi_memory_type memoryType,
	size_t pages, efi_physical_addr* memory)
{
	uint64 size = pages * EFI_PAGE;
	uint64 address = 0;
	// keep the kernel's page size alignment for anything bigger than a page
	uint64 alignment = size >= B_PAGE_SIZE ? B_PAGE_SIZE : EFI_PAGE;

	switch (type) {
		case AllocateAnyPages:
			address = allocate_pages(size, 0, alignment);
			break;
		case AllocateMaxAddress:
			address = allocate_pages(size, *memory, alignment);
			break;
		case AllocateAddress:
			if (take_free(*memory, size))
				address = *memory;
			break;
		default:
			return EFI_INVALID_PARAMETER;
	}
	if (address == 0)
		return EFI_OUT_OF_RESOURCES;

	record_allocation(address, size, memoryType);
	*memory = address;
	return EFI_SUCCESS;
}


static efi_status EFIAPI
m1n1_free_pages(efi_physical_addr memory, size_t pages)
{
	uint64 size = pages * EFI_PAGE;
	for (uint32 i = 0; i < sAllocationCount; i++) {
		allocation& entry = sAllocations[i];
		if (memory < entry.start || memory + size > entry.start + entry.size)
			continue;
		// only whole allocations go back; partial frees just stay allocated
		if (memory == entry.start && size == entry.size) {
			entry = sAllocations[--sAllocationCount];
			sMapKey++;
			if (sFreeCount < MAX_RANGES * 2) {
				sFree[sFreeCount].start = memory;
				sFree[sFreeCount].size = size;
				sFreeCount++;
			}
		}
		return EFI_SUCCESS;
	}
	return EFI_NOT_FOUND;
}


struct map_piece {
	uint64	start;
	uint64	end;
	uint32	type;
};


static void
sort_pieces(map_piece* pieces, uint32 count)
{
	for (uint32 i = 1; i < count; i++) {
		map_piece piece = pieces[i];
		uint32 j = i;
		for (; j > 0 && pieces[j - 1].start > piece.start; j--)
			pieces[j] = pieces[j - 1];
		pieces[j] = piece;
	}
}


static efi_status EFIAPI
m1n1_get_memory_map(size_t* mapSize, efi_memory_descriptor* map,
	size_t* mapKey, size_t* descriptorSize, uint32_t* descriptorVersion)
{
	static map_piece sTyped[MAX_ALLOCATIONS + MAX_RANGES + 4];
	uint32 typedCount = 0;

	for (uint32 i = 0; i < sAllocationCount; i++) {
		sTyped[typedCount].start = sAllocations[i].start;
		sTyped[typedCount].end = sAllocations[i].start + sAllocations[i].size;
		sTyped[typedCount].type = sAllocations[i].type;
		typedCount++;
	}
	sTyped[typedCount].start = sImageStart;
	sTyped[typedCount].end = ROUND_UP(sImageEnd, EFI_PAGE);
	sTyped[typedCount].type = EfiLoaderCode;
	typedCount++;
	if (sInitrd.size != 0) {
		// stays allocated: the kernel's boot RAM disk lives in it
		sTyped[typedCount].start = ROUND_DOWN(sInitrd.start, EFI_PAGE);
		sTyped[typedCount].end = ROUND_UP(sInitrd.start + sInitrd.size,
			EFI_PAGE);
		sTyped[typedCount].type = EfiLoaderData;
		typedCount++;
	}
	sTyped[typedCount].start = ROUND_DOWN((uint64)sFdt, EFI_PAGE);
	sTyped[typedCount].end = ROUND_UP((uint64)sFdt + sFdtSize, EFI_PAGE);
	sTyped[typedCount].type = EfiBootServicesData;
	typedCount++;
	// the remaining reserved ranges (firmware carve-outs, frame buffer);
	// the image, DTB and initrd are already typed above
	for (uint32 i = 0; i < sFirmwareReservedCount; i++) {
		sTyped[typedCount].start = ROUND_DOWN(sReserved[i].start, EFI_PAGE);
		sTyped[typedCount].end = ROUND_UP(sReserved[i].start
			+ sReserved[i].size, EFI_PAGE);
		sTyped[typedCount].type = EfiReservedMemoryType;
		typedCount++;
	}
	sort_pieces(sTyped, typedCount);

	static efi_memory_descriptor sMap[MAX_ALLOCATIONS * 2 + MAX_RANGES * 4];
	uint32 count = 0;

	for (uint32 m = 0; m < sMemoryCount; m++) {
		uint64 position = ROUND_UP(sMemory[m].start, EFI_PAGE);
		uint64 end = ROUND_DOWN(sMemory[m].start + sMemory[m].size, EFI_PAGE);
		for (uint32 t = 0; t <= typedCount && position < end; t++) {
			uint64 pieceStart = t < typedCount ? sTyped[t].start : end;
			uint64 pieceEnd = t < typedCount ? sTyped[t].end : end;
			if (pieceEnd <= position)
				continue;
			if (pieceStart > end)
				pieceStart = end;
			if (pieceStart > position) {
				efi_memory_descriptor& entry = sMap[count++];
				entry.Type = EfiConventionalMemory;
				entry.PhysicalStart = position;
				entry.VirtualStart = position;
				entry.NumberOfPages = (pieceStart - position) / EFI_PAGE;
				entry.Attribute = EFI_MEMORY_WB;
				position = pieceStart;
			}
			if (t == typedCount || position >= end)
				break;
			if (pieceEnd > end)
				pieceEnd = end;
			if (pieceEnd > position) {
				efi_memory_descriptor& entry = sMap[count++];
				entry.Type = sTyped[t].type;
				entry.PhysicalStart = position;
				entry.VirtualStart = position;
				entry.NumberOfPages = (pieceEnd - position) / EFI_PAGE;
				entry.Attribute = EFI_MEMORY_WB;
				position = pieceEnd;
			}
		}
	}

	*descriptorSize = sizeof(efi_memory_descriptor);
	*descriptorVersion = EFI_MEMORY_DESCRIPTOR_VERSION;
	*mapKey = sMapKey;
	size_t needed = count * sizeof(efi_memory_descriptor);
	if (*mapSize < needed || map == NULL) {
		*mapSize = needed;
		return EFI_BUFFER_TOO_SMALL;
	}
	memcpy(map, sMap, needed);
	*mapSize = needed;
	return EFI_SUCCESS;
}


static efi_status EFIAPI
m1n1_allocate_pool(efi_memory_type type, size_t size, void** buffer)
{
	efi_physical_addr address;
	efi_status status = m1n1_allocate_pages(AllocateAnyPages, type,
		ROUND_UP(size, EFI_PAGE) / EFI_PAGE, &address);
	if (status == EFI_SUCCESS)
		*buffer = (void*)address;
	return status;
}


static efi_status EFIAPI
m1n1_free_pool(void* buffer)
{
	for (uint32 i = 0; i < sAllocationCount; i++) {
		if (sAllocations[i].start == (uint64)buffer)
			return m1n1_free_pages((uint64)buffer,
				sAllocations[i].size / EFI_PAGE);
	}
	return EFI_NOT_FOUND;
}


static efi_status EFIAPI
m1n1_create_event(uint32_t type, efi_tpl notifyTpl, efi_event_notify notify,
	void* context, efi_event* event)
{
	for (uint32 i = 0; i < MAX_EVENTS; i++) {
		if (!sEvents[i].used) {
			memset(&sEvents[i], 0, sizeof(m1n1_event));
			sEvents[i].used = true;
			*event = &sEvents[i];
			return EFI_SUCCESS;
		}
	}
	return EFI_OUT_OF_RESOURCES;
}


static efi_status EFIAPI
m1n1_set_timer(efi_event event, efi_timer_delay type, uint64_t triggerTime)
{
	m1n1_event* timer = (m1n1_event*)event;
	if (timer == NULL)
		return EFI_INVALID_PARAMETER;
	// trigger time is in 100 ns units
	uint64 delay = triggerTime / 10;
	timer->timer = type != TimerCancel;
	timer->periodic = type == TimerPeriodic;
	timer->period = delay;
	timer->deadline = microseconds() + delay;
	return EFI_SUCCESS;
}


static efi_status EFIAPI
m1n1_wait_for_event(size_t count, efi_event* events, size_t* index)
{
	while (true) {
		uint64 now = microseconds();
		bool anyTimer = false;
		for (size_t i = 0; i < count; i++) {
			m1n1_event* event = (m1n1_event*)events[i];
			if (event == NULL || !event->timer)
				continue;
			anyTimer = true;
			if (now >= event->deadline) {
				if (event->periodic)
					event->deadline = now + event->period;
				else
					event->timer = false;
				*index = i;
				return EFI_SUCCESS;
			}
		}
		if (!anyTimer) {
			// nothing can ever fire (there is no keyboard here)
			*index = 0;
			return EFI_SUCCESS;
		}
	}
}


static efi_status EFIAPI
m1n1_close_event(efi_event event)
{
	m1n1_event* entry = (m1n1_event*)event;
	if (entry != NULL && entry != sKeyEvent)
		entry->used = false;
	return EFI_SUCCESS;
}


static efi_status EFIAPI
m1n1_check_event(efi_event event)
{
	m1n1_event* entry = (m1n1_event*)event;
	if (entry != NULL && entry->timer && microseconds() >= entry->deadline)
		return EFI_SUCCESS;
	return EFI_NOT_READY;
}


static efi_status EFIAPI
m1n1_stall(size_t microSeconds)
{
	uint64 end = microseconds() + microSeconds;
	while (microseconds() < end)
		;
	return EFI_SUCCESS;
}


static efi_status EFIAPI
m1n1_set_watchdog(size_t timeout, uint64_t code, size_t dataSize,
	char16_t* data)
{
	return EFI_SUCCESS;
}


static void pongo_mark(uint32 color, uint32 band);


static efi_status EFIAPI
m1n1_exit_boot_services(efi_handle image, size_t mapKey)
{
	// Like real firmware, refuse a stale map: the loader then fetches the
	// map again, and the kernel learns about everything allocated since
	// (the kernel page tables, for one).
	if (mapKey != sMapKey)
		return EFI_INVALID_PARAMETER;
	if (sPongo) {
		static bool logged;
		if (!logged) {
			// for bring-up: where iBoot's device tree is (read it through
			// /dev/misc/mem)
			dprintf("RenkuMobile: boot_args at %#" B_PRIx64 ", ADT at %#"
				B_PRIx64 " (%" B_PRIu32 " bytes), kernel data %#" B_PRIx64
				"-%#" B_PRIx64 "\n", sPongoArgs, sPongoAdt, sPongoAdtSize,
				sPongoPhysBase, sPongoTopOfKernelData);
			logged = true;
		}
	}
	return EFI_SUCCESS;
}


static efi_status EFIAPI
m1n1_unsupported()
{
	return EFI_UNSUPPORTED;
}


//	#pragma mark - protocols


static efi_block_io_media sRamdiskMedia;
static efi_block_io_protocol sRamdisk;


static efi_status EFIAPI
ramdisk_reset(efi_block_io_protocol* self, bool extended)
{
	return EFI_SUCCESS;
}


static efi_status EFIAPI
ramdisk_read(efi_block_io_protocol* self, uint32_t mediaId, uint64_t lba,
	size_t size, void* buffer)
{
	uint64 offset = lba * sRamdiskMedia.BlockSize;
	if (offset + size > sInitrd.size)
		return EFI_INVALID_PARAMETER;
	memcpy(buffer, (void*)(sInitrd.start + offset), size);
	return EFI_SUCCESS;
}


static efi_status EFIAPI
ramdisk_write(efi_block_io_protocol* self, uint32_t mediaId, uint64_t lba,
	size_t size, const void* buffer)
{
	uint64 offset = lba * sRamdiskMedia.BlockSize;
	if (offset + size > sInitrd.size)
		return EFI_INVALID_PARAMETER;
	memcpy((void*)(sInitrd.start + offset), buffer, size);
	return EFI_SUCCESS;
}


static efi_status
ramdisk_flush(efi_block_io_protocol* self)
{
	return EFI_SUCCESS;
}


static efi_graphics_output_mode_information sGopInfo;
static efi_graphics_output_mode sGopMode;
static efi_graphics_output_protocol sGop;


static efi_status EFIAPI
gop_query_mode(efi_graphics_output_protocol* self, uint32_t mode,
	size_t* infoSize, efi_graphics_output_mode_information** info)
{
	if (mode != 0)
		return EFI_INVALID_PARAMETER;
	*infoSize = sizeof(sGopInfo);
	*info = &sGopInfo;
	return EFI_SUCCESS;
}


static efi_status EFIAPI
gop_set_mode(efi_graphics_output_protocol* self, uint32_t mode)
{
	return mode == 0 ? EFI_SUCCESS : EFI_UNSUPPORTED;
}


static efi_status EFIAPI
gop_blt(efi_graphics_output_protocol* self, efi_graphics_output_blt_pixel* buf,
	efi_graphics_output_blt_operation operation, size_t srcX, size_t srcY,
	size_t destX, size_t destY, size_t width, size_t height, size_t delta)
{
	return EFI_UNSUPPORTED;
}


static simple_text_output_mode sConOutMode;
static efi_simple_text_output_protocol sConOut;
static efi_simple_text_input_protocol sConIn;


static efi_status EFIAPI
conout_reset(efi_simple_text_output_protocol* self, bool extended)
{
	return EFI_SUCCESS;
}


static efi_status EFIAPI
conout_output_string(efi_simple_text_output_protocol* self, char16_t* string)
{
	for (; *string != 0; string++) {
		char c = *string < 0x80 ? (char)*string : '?';
		uart_putc(c);
	}
	return EFI_SUCCESS;
}


static efi_status EFIAPI
conout_test_string(efi_simple_text_output_protocol* self, char16_t* string)
{
	return EFI_SUCCESS;
}


static efi_status EFIAPI
conout_query_mode(efi_simple_text_output_protocol* self, size_t mode,
	size_t* columns, size_t* rows)
{
	if (mode != 0)
		return EFI_UNSUPPORTED;
	*columns = 80;
	*rows = 25;
	return EFI_SUCCESS;
}


static efi_status EFIAPI
conout_set_mode(efi_simple_text_output_protocol* self, size_t mode)
{
	return mode == 0 ? EFI_SUCCESS : EFI_UNSUPPORTED;
}


static efi_status EFIAPI
conout_set_attribute(efi_simple_text_output_protocol* self, size_t attribute)
{
	return EFI_SUCCESS;
}


static efi_status EFIAPI
conout_clear_screen(efi_simple_text_output_protocol* self)
{
	return EFI_SUCCESS;
}


static efi_status EFIAPI
conout_set_cursor(efi_simple_text_output_protocol* self, size_t column,
	size_t row)
{
	return EFI_SUCCESS;
}


static efi_status EFIAPI
conout_enable_cursor(efi_simple_text_output_protocol* self, bool visible)
{
	return EFI_SUCCESS;
}


static efi_status EFIAPI
conin_reset(efi_simple_text_input_protocol* self, bool extended)
{
	return EFI_SUCCESS;
}


static efi_status EFIAPI
conin_read_key(efi_simple_text_input_protocol* self, efi_input_key* key)
{
	return EFI_NOT_READY;
}


static efi_loaded_image_protocol sLoadedImage;

static efi_guid sBlockIoGuid = EFI_BLOCK_IO_PROTOCOL_GUID;
static efi_guid sGopGuid = EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID;
static efi_guid sLoadedImageGuid = EFI_LOADED_IMAGE_PROTOCOL_GUID;
static efi_guid sDeviceTreeGuid = {0xb1b621d5, 0xf19c, 0x41a5,
	{0x83, 0x0b, 0xd9, 0x15, 0x2c, 0x69, 0xaa, 0xe0}};


static efi_status EFIAPI
m1n1_handle_protocol(efi_handle handle, efi_guid* protocol, void** interface)
{
	if (handle == &sImageHandle && protocol->equals(sLoadedImageGuid)) {
		*interface = &sLoadedImage;
		return EFI_SUCCESS;
	}
	if (handle == &sRamdiskHandle && sInitrd.size != 0
		&& protocol->equals(sBlockIoGuid)) {
		*interface = &sRamdisk;
		return EFI_SUCCESS;
	}
	return EFI_UNSUPPORTED;
}


static efi_status EFIAPI
m1n1_open_protocol(efi_handle handle, efi_guid* protocol, void** interface,
	efi_handle agent, efi_handle controller, uint32_t attributes)
{
	return m1n1_handle_protocol(handle, protocol, interface);
}


static efi_status EFIAPI
m1n1_close_protocol(efi_handle handle, efi_guid* protocol, efi_handle agent,
	efi_handle controller)
{
	return EFI_SUCCESS;
}


static efi_status EFIAPI
m1n1_locate_handle(efi_locate_search_type searchType, efi_guid* protocol,
	void* searchKey, size_t* bufferSize, efi_handle* buffer)
{
	if (searchType != ByProtocol || protocol == NULL
		|| !protocol->equals(sBlockIoGuid) || sInitrd.size == 0)
		return EFI_NOT_FOUND;
	if (*bufferSize < sizeof(efi_handle) || buffer == NULL) {
		*bufferSize = sizeof(efi_handle);
		return EFI_BUFFER_TOO_SMALL;
	}
	buffer[0] = &sRamdiskHandle;
	*bufferSize = sizeof(efi_handle);
	return EFI_SUCCESS;
}


static efi_status EFIAPI
m1n1_locate_protocol(efi_guid* protocol, void* registration, void** interface)
{
	if (protocol->equals(sGopGuid) && sFrameBuffer != 0) {
		*interface = &sGop;
		return EFI_SUCCESS;
	}
	return EFI_NOT_FOUND;
}


//	#pragma mark - runtime services


static efi_status EFIAPI
m1n1_set_virtual_address_map(size_t mapSize, size_t descriptorSize,
	uint32_t version, efi_memory_descriptor* map)
{
	return EFI_SUCCESS;
}


static efi_status EFIAPI
m1n1_get_time(efi_time* time, efi_time_capabilities* capabilities)
{
	return EFI_UNSUPPORTED;
}


static efi_status EFIAPI
m1n1_reset_system(efi_reset_type type, efi_status status, size_t dataSize,
	void* data)
{
	// PSCI SYSTEM_OFF / SYSTEM_RESET where available (QEMU); the iPhone
	// has no PSCI and simply stops here
	uint64 function = type == EfiResetShutdown ? 0x84000008 : 0x84000009;
	if (sPsciMethod == 1)
		asm volatile("mov x0, %0; smc #0" : : "r"(function) : "x0");
	else if (sPsciMethod == 2)
		asm volatile("mov x0, %0; hvc #0" : : "r"(function) : "x0");
	while (true)
		asm volatile("wfi");
	return EFI_SUCCESS;
}


static efi_boot_services sBootServices;
static efi_runtime_services sRuntimeServices;
static efi_configuration_table sConfigurationTable[1];
static efi_system_table sSystemTable;
static char16_t sVendor[] = { 'm', '1', 'n', '1', 0 };


//	#pragma mark - QEMU ramfb, for testing the same loader under -kernel


static void
fw_cfg_dma(uint64 base, uint32 control, void* data, uint32 length)
{
	struct {
		uint32	control;
		uint32	length;
		uint64	address;
	} __attribute__((aligned(16))) access;
	access.control = __builtin_bswap32(control);
	access.length = __builtin_bswap32(length);
	access.address = __builtin_bswap64((uint64)data);
	asm volatile("dsb sy" ::: "memory");
	*(volatile uint64*)(base + 16) = __builtin_bswap64((uint64)&access);
	uint32 result;
	while (((result = __builtin_bswap32(*(volatile uint32*)&access.control))
			& ~1U) != 0)
		;
	if (result != 0) {
		uart_puts("fw_cfg: DMA error ");
		uart_puthex(result);
		uart_puts("\n");
	}
}


static void
setup_qemu_ramfb()
{
	int node = fdt_node_offset_by_compatible(sFdt, -1, "qemu,fw-cfg-mmio");
	range reg;
	if (node < 0 || !fdt_get_reg(sFdt, node, 0, reg))
		return;
	uint64 base = reg.start;

	// file directory: select 0x19, then big endian count and entries
	*(volatile uint16*)(base + 8) = __builtin_bswap16(0x19);
	uint32 count = 0;
	for (int i = 0; i < 4; i++)
		count = (count << 8) | *(volatile uint8*)base;
	uint16 select = 0;
	for (uint32 i = 0; i < count && select == 0; i++) {
		uint8 entry[64];
		for (int j = 0; j < 64; j++)
			entry[j] = *(volatile uint8*)base;
		if (strcmp((const char*)entry + 8, "etc/ramfb") == 0)
			select = (entry[4] << 8) | entry[5];
	}
	uart_puts("ramfb: fw_cfg ");
	uart_puthex(base);
	uart_puts(" files ");
	uart_puthex(count);
	uart_puts(" select ");
	uart_puthex(select);
	uart_puts("\n");
	if (select == 0)
		return;

	// a phone shaped portrait screen
	uint32 width = 720, height = 1280;
	efi_physical_addr buffer;
	if (m1n1_allocate_pages(AllocateAnyPages, EfiReservedMemoryType,
			ROUND_UP(width * height * 4, EFI_PAGE) / EFI_PAGE, &buffer)
			!= EFI_SUCCESS)
		return;
	memset((void*)buffer, 0, width * height * 4);

	struct {
		uint64	address;
		uint32	fourcc;
		uint32	flags;
		uint32	width;
		uint32	height;
		uint32	stride;
	} __attribute__((packed, aligned(16))) config;
	config.address = __builtin_bswap64(buffer);
	config.fourcc = __builtin_bswap32(0x34325258);	// XR24
	config.flags = 0;
	config.width = __builtin_bswap32(width);
	config.height = __builtin_bswap32(height);
	config.stride = __builtin_bswap32(width * 4);
	// exactly QEMU's RAMFBCfg (28 bytes): aligned(16) pads sizeof() to 32,
	// and fw_cfg refuses a write longer than the file
	fw_cfg_dma(base, ((uint32)select << 16) | 0x08 | 0x10, &config, 28);

	sFrameBuffer = buffer;
	sFrameWidth = width;
	sFrameHeight = height;
	sFrameStride = width * 4;
	sFrameFormat = PixelBlueGreenRedReserved8BitPerColor;
}


//	#pragma mark - entry


static void
setup_tables(void* imageBase)
{
	sBootServices.Hdr.Signature = EFI_BOOT_SERVICES_SIGNATURE;
	sBootServices.AllocatePages = m1n1_allocate_pages;
	sBootServices.FreePages = m1n1_free_pages;
	sBootServices.GetMemoryMap = m1n1_get_memory_map;
	sBootServices.AllocatePool = m1n1_allocate_pool;
	sBootServices.FreePool = m1n1_free_pool;
	sBootServices.CreateEvent = m1n1_create_event;
	sBootServices.SetTimer = m1n1_set_timer;
	sBootServices.WaitForEvent = m1n1_wait_for_event;
	sBootServices.CloseEvent = m1n1_close_event;
	sBootServices.CheckEvent = m1n1_check_event;
	sBootServices.HandleProtocol = m1n1_handle_protocol;
	sBootServices.OpenProtocol = m1n1_open_protocol;
	sBootServices.CloseProtocol = m1n1_close_protocol;
	sBootServices.LocateHandle = m1n1_locate_handle;
	sBootServices.LocateProtocol = m1n1_locate_protocol;
	sBootServices.ExitBootServices = m1n1_exit_boot_services;
	sBootServices.Stall = m1n1_stall;
	sBootServices.SetWatchdogTimer = m1n1_set_watchdog;
	// everything else fails cleanly instead of jumping to NULL
	void** slots = (void**)&sBootServices.RaiseTPL;
	void** end = (void**)(&sBootServices + 1);
	for (; slots < end; slots++) {
		if (*slots == NULL)
			*slots = (void*)m1n1_unsupported;
	}

	sRuntimeServices.Hdr.Signature = EFI_RUNTIME_SERVICES_SIGNATURE;
	sRuntimeServices.GetTime = m1n1_get_time;
	sRuntimeServices.SetVirtualAddressMap = m1n1_set_virtual_address_map;
	sRuntimeServices.ResetSystem = m1n1_reset_system;
	slots = (void**)&sRuntimeServices.GetTime;
	end = (void**)(&sRuntimeServices + 1);
	for (; slots < end; slots++) {
		if (*slots == NULL)
			*slots = (void*)m1n1_unsupported;
	}

	sConOutMode.MaxMode = 1;
	sConOut.Reset = conout_reset;
	sConOut.OutputString = conout_output_string;
	sConOut.TestString = conout_test_string;
	sConOut.QueryMode = conout_query_mode;
	sConOut.SetMode = conout_set_mode;
	sConOut.SetAttribute = conout_set_attribute;
	sConOut.ClearScreen = conout_clear_screen;
	sConOut.SetCursorPosition = conout_set_cursor;
	sConOut.EnableCursor = conout_enable_cursor;
	sConOut.Mode = &sConOutMode;

	efi_event keyEvent;
	m1n1_create_event(0, 0, NULL, NULL, &keyEvent);
	sKeyEvent = (m1n1_event*)keyEvent;
	sConIn.Reset = conin_reset;
	sConIn.ReadKeyStroke = conin_read_key;
	sConIn.WaitForKey = keyEvent;

	sRamdiskMedia.MediaId = 1;
	sRamdiskMedia.MediaPresent = true;
	sRamdiskMedia.BlockSize = 512;
	sRamdiskMedia.LastBlock = sInitrd.size / 512 - 1;
	sRamdisk.Revision = 0x00010000;
	sRamdisk.Media = &sRamdiskMedia;
	sRamdisk.Reset = ramdisk_reset;
	sRamdisk.ReadBlocks = ramdisk_read;
	sRamdisk.WriteBlocks = ramdisk_write;
	sRamdisk.FlushBlocks = ramdisk_flush;

	if (sFrameBuffer != 0) {
		sGopInfo.HorizontalResolution = sFrameWidth;
		sGopInfo.VerticalResolution = sFrameHeight;
		sGopInfo.PixelFormat = sFrameFormat;
		if (sFrameFormat == PixelBitMask) {
			// the masks the EFI loader takes as 30 bit (B_RGB30)
			sGopInfo.PixelInformation.RedMask = 0x3ff00000;
			sGopInfo.PixelInformation.GreenMask = 0x000ffc00;
			sGopInfo.PixelInformation.BlueMask = 0x000003ff;
			sGopInfo.PixelInformation.ReservedMask = 0xc0000000;
		}
		sGopInfo.PixelsPerScanLine = sFrameStride / 4;
		sGopMode.MaxMode = 1;
		sGopMode.Mode = 0;
		sGopMode.Info = &sGopInfo;
		sGopMode.SizeOfInfo = sizeof(sGopInfo);
		sGopMode.FrameBufferBase = sFrameBuffer;
		sGopMode.FrameBufferSize = (size_t)sFrameStride * sFrameHeight;
		sGop.QueryMode = gop_query_mode;
		sGop.SetMode = gop_set_mode;
		sGop.Blt = gop_blt;
		sGop.Mode = &sGopMode;
	}

	sLoadedImage.Revision = 0x1000;
	sLoadedImage.SystemTable = &sSystemTable;
	sLoadedImage.DeviceHandle = sInitrd.size != 0 ? &sRamdiskHandle : NULL;
	sLoadedImage.ImageBase = imageBase;
	sLoadedImage.ImageSize = sImageEnd - sImageStart;
	sLoadedImage.ImageCodeType = EfiLoaderCode;
	sLoadedImage.ImageDataType = EfiLoaderData;

	sConfigurationTable[0].VendorGuid = sDeviceTreeGuid;
	sConfigurationTable[0].VendorTable = sFdt;

	sSystemTable.Hdr.Signature = EFI_SYSTEM_TABLE_SIGNATURE;
	sSystemTable.Hdr.Revision = EFI_2_60_SYSTEM_TABLE_REVISION;
	sSystemTable.FirmwareVendor = sVendor;
	sSystemTable.ConIn = &sConIn;
	sSystemTable.ConOut = &sConOut;
	sSystemTable.StdErr = &sConOut;
	sSystemTable.RuntimeServices = &sRuntimeServices;
	sSystemTable.BootServices = &sBootServices;
	sSystemTable.NumberOfTableEntries = 1;
	sSystemTable.ConfigurationTable = sConfigurationTable;
}


extern "C" void
m1n1_exception(uint64 kind, uint64 esr, uint64 elr, uint64 far, uint64 sp)
{
	uart_puts("\nm1n1 loader exception ");
	uart_puthex(kind);
	uart_puts(" esr ");
	uart_puthex(esr);
	uart_puts(" elr ");
	uart_puthex(elr);
	uart_puts(" (+");
	uart_puthex(elr - sImageStart);
	uart_puts(") far ");
	uart_puthex(far);
	uart_puts(" sp ");
	uart_puthex(sp);
	uart_puts("\n");
}


/*!	The RAM disk the kernel boots from: the physical range of the initrd. */
extern "C" void
m1n1_get_boot_ramdisk(uint64* start, uint64* size)
{
	*start = sInitrd.start;
	*size = sInitrd.size;
}


/*!	Writes back the data cache for all of RAM by address. The EFI loader
	cleans by set/way when it turns the MMU off for the kernel, which does
	not reach every cache level on Apple cores; this runs first, while the
	identity map is still up.
*/
extern "C" void
m1n1_clean_dcache_all()
{
	uint64 ctr;
	asm volatile("mrs %0, ctr_el0" : "=r"(ctr));
	uint64 line = 4ULL << ((ctr >> 16) & 0xf);
	for (uint32 i = 0; i < sMemoryCount; i++) {
		uint64 end = sMemory[i].start + sMemory[i].size;
		for (uint64 address = ROUND_DOWN(sMemory[i].start, line);
				address < end; address += line)
			asm volatile("dc cvac, %0" : : "r"(address) : "memory");
	}
	asm volatile("dsb sy" : : : "memory");
}


//	#pragma mark - PongoOS


/*!	Paints a band at the top of the screen: the only sign of life on an
	iPhone, which has no serial console. Only a stop paints one (red, the
	band telling which step: 0 entry, 1 unpacking the system image).
*/
static void
pongo_mark(uint32 color, uint32 band)
{
	if (sFrameBuffer == 0)
		return;
	if (sFrame30) {
		color = ((((color >> 16) & 0xff) * 1023 / 255) << 20)
			| ((((color >> 8) & 0xff) * 1023 / 255) << 10)
			| ((color & 0xff) * 1023 / 255);
	}
	for (uint32 y = band * 48; y < (band + 1) * 48 && y < sFrameHeight; y++) {
		volatile uint32* row = (volatile uint32*)(sFrameBuffer
			+ (uint64)y * sFrameStride);
		for (uint32 x = 0; x < sFrameWidth; x++)
			row[x] = color;
	}
}


static void
pongo_halt(uint32 band)
{
	pongo_mark(0x00ff0000, band);
	while (true)
		asm volatile("wfe");
}


/*!	x0 was not a device tree: see whether it is iBoot's boot_args, as
	PongoOS's "bootr" passes them, with our payload behind the image.
*/
static void*
pongo_setup(void* args, void* imageBase)
{
	const uint8* bootArgs = (const uint8*)args;
	if (bootArgs == NULL)
		return NULL;
	uint16 revision = *(const uint16*)bootArgs;
	uint64 physBase = *(const uint64*)(bootArgs + 16);
	uint64 memSize = *(const uint64*)(bootArgs + 24);
	if (revision < 1 || revision > 3 || memSize == 0
		|| (uint64)args < physBase || (uint64)args >= physBase + memSize)
		return NULL;

	sPongoPhysBase = physBase;
	sPongoMemSize = memSize;
	sPongoTopOfKernelData = *(const uint64*)(bootArgs + 32);

	// iBoot's own device tree (the ADT): bring-up reads it from the running
	// system through /dev/misc/mem, at the address logged below
	sPongoArgs = (uint64)args;
	uint64 virtBase = *(const uint64*)(bootArgs + 8);
	uint64 adt = *(const uint64*)(bootArgs + 96);
	sPongoAdtSize = *(const uint32*)(bootArgs + 104);
	if (adt >= virtBase && adt - virtBase < memSize)
		sPongoAdt = adt - virtBase + physBase;

	// Boot_Video: iBoot's frame buffer, 32 bits per pixel; the low byte of
	// v_depth says how they are used: 30 is x2r10g10b10, 32 x8r8g8b8
	sFrameBuffer = *(const uint64*)(bootArgs + 40);
	sFrameStride = *(const uint64*)(bootArgs + 56);
	sFrameWidth = *(const uint64*)(bootArgs + 64);
	sFrameHeight = *(const uint64*)(bootArgs + 72);
	sFrame30 = (*(const uint64*)(bootArgs + 80) & 0xff) == 30;
	sFrameFormat = sFrame30 ? PixelBitMask
		: PixelBlueGreenRedReserved8BitPerColor;
	if (sFrameStride < sFrameWidth * 4)
		sFrameBuffer = 0;

	uint64 imageSize = *(const uint64*)((const uint8*)imageBase + 16);
	const pongo_payload* payload = (const pongo_payload*)((const uint8*)
		imageBase + ROUND_UP(imageSize, 16384));
	if (memcmp(payload->magic, "RMOSPAY1", 8) != 0)
		pongo_halt(0);

	const uint8* dtb = (const uint8*)(payload + 1);
	sPongoImage = dtb + ROUND_UP(payload->dtbSize, 16);
	sPongoImageSize = payload->imageSize;
	sPongoRawSize = payload->rawSize;
	sImageEnd = (uint64)sPongoImage + sPongoImageSize;
	sPongo = true;
	return (void*)dtb;
}


// zlib's state lives here: the loader's heap does not exist yet
static uint8 sZlibHeap[64 * 1024] __attribute__((aligned(16)));
static size_t sZlibHeapUsed;


static voidpf
zlib_alloc(voidpf, uInt items, uInt size)
{
	size_t bytes = ROUND_UP((size_t)items * size, 16);
	if (sZlibHeapUsed + bytes > sizeof(sZlibHeap))
		return Z_NULL;
	void* result = sZlibHeap + sZlibHeapUsed;
	sZlibHeapUsed += bytes;
	return result;
}


static void
zlib_free(voidpf, voidpf)
{
}


/*!	Unpacks the system image into free RAM and makes it the initrd. Runs
	with the MMU and caches on.
*/
static void
pongo_unpack_image()
{
	if (sPongoAdt != 0 && (sPongoAdt < sPongoPhysBase
			|| sPongoAdt + sPongoAdtSize > sPongoTopOfKernelData)) {
		// keep it out of the free memory all the same
		add_range(sReserved, sReservedCount, ROUND_DOWN(sPongoAdt, EFI_PAGE),
			ROUND_UP(sPongoAdt + sPongoAdtSize, EFI_PAGE)
				- ROUND_DOWN(sPongoAdt, EFI_PAGE));
	}

	uint64 size = ROUND_UP(sPongoRawSize, EFI_PAGE);
	uint64 address = allocate_pages(size, 0, EFI_PAGE);
	if (address == 0)
		pongo_halt(1);

	z_stream stream;
	memset(&stream, 0, sizeof(stream));
	stream.zalloc = zlib_alloc;
	stream.zfree = zlib_free;
	if (inflateInit2(&stream, 16 + MAX_WBITS) != Z_OK)
		pongo_halt(1);

	// zlib counts in uInt: feed and drain it in pieces
	const uint8* in = sPongoImage;
	uint64 inLeft = sPongoImageSize;
	uint8* out = (uint8*)address;
	uint64 outLeft = sPongoRawSize;
	int status = Z_OK;
	while (status == Z_OK) {
		if (stream.avail_in == 0 && inLeft > 0) {
			stream.next_in = (Bytef*)in;
			stream.avail_in = inLeft > (1u << 30) ? (1u << 30) : inLeft;
			in += stream.avail_in;
			inLeft -= stream.avail_in;
		}
		if (stream.avail_out == 0 && outLeft > 0) {
			stream.next_out = out;
			stream.avail_out = outLeft > (1u << 30) ? (1u << 30) : outLeft;
			out += stream.avail_out;
			outLeft -= stream.avail_out;
		}
		status = inflate(&stream, Z_NO_FLUSH);
	}
	if (status != Z_STREAM_END || stream.total_out != sPongoRawSize)
		pongo_halt(1);

	sInitrd.start = address;
	sInitrd.size = sPongoRawSize;
	// keep it out of the free memory the EFI loader hands out
	add_range(sReserved, sReservedCount, address, size);
	build_free_list();
}


extern "C" void
m1n1_main(void* fdt, void* imageBase)
{
	sFdt = fdt;
	sImageStart = (uint64)imageBase;
	sImageEnd = (uint64)&_end;

	if (fdt == NULL || fdt32_to_cpu(((const uint32*)fdt)[0]) != FDT_MAGIC) {
		fdt = pongo_setup(fdt, imageBase);
		if (fdt == NULL || fdt32_to_cpu(((const uint32*)fdt)[0]) != FDT_MAGIC) {
			while (true)
				asm volatile("wfe");
		}
		sFdt = fdt;
	}

	// First map only the blocks holding this image and the device tree as
	// normal memory, so the device tree can be parsed with caches on and
	// without alignment faults, then map all of RAM once it is known.
	add_range(sMemory, sMemoryCount, sImageStart, sImageEnd - sImageStart);
	add_range(sMemory, sMemoryCount, (uint64)fdt,
		fdt32_to_cpu(((const uint32*)fdt)[1]));
	enable_identity_mmu();
	sMemoryCount = 0;

	scan_device_tree();
	enable_identity_mmu();

	uart_puts("\nRenkuMobileOS m1n1 loader at ");
	uart_puthex(sImageStart);
	uart_puts(", dtb ");
	uart_puthex((uint64)fdt);
	uart_puts(", initrd ");
	uart_puthex(sInitrd.start);
	uart_puts(" + ");
	uart_puthex(sInitrd.size);
	uart_puts("\n");

	build_free_list();
	if (sPongo)
		pongo_unpack_image();
	if (sFrameBuffer == 0)
		setup_qemu_ramfb();
	setup_tables(imageBase);

	efi_main(&sImageHandle, &sSystemTable);

	uart_puts("m1n1 loader: efi_main returned\n");
	while (true)
		asm volatile("wfe");
}
