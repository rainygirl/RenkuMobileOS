/*
 * RenkuMobileOS: /dev/misc/rmos_mmio, 32-bit device register access for
 * hardware bring-up from user space (the physmem tool). The registers are
 * mapped as device memory: a cached mapping of Apple SoC registers aborts.
 * Root only.
 */

#include <Drivers.h>
#include <KernelExport.h>
#include <string.h>
#include <unistd.h>

#include "rmos_mmio.h"


int32 api_version = B_CUR_DRIVER_API_VERSION;

static const char* sDeviceNames[] = { "misc/rmos_mmio", NULL };


static status_t
mmio_access(rmos_mmio_args* args, bool write)
{
	if ((args->address & 3) != 0)
		return B_BAD_VALUE;
	phys_addr_t page = args->address & ~(phys_addr_t)(B_PAGE_SIZE - 1);
	void* virt;
	area_id area = map_physical_memory("rmos mmio", page, B_PAGE_SIZE,
		B_ANY_KERNEL_ADDRESS | B_UNCACHED_MEMORY,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, &virt);
	if (area < 0)
		return area;
	volatile uint32* reg = (volatile uint32*)((uint8*)virt
		+ (args->address - page));
	if (write) {
		*reg = args->value;
		__asm__ volatile("dsb sy" : : : "memory");
	}
	args->value = *reg;
	delete_area(area);
	return B_OK;
}


// T8015 AES engine (ADT arm-io/aes) and its PMGR clock gate
static const phys_addr_t kAesBase = 0x22e008000ULL;
static const phys_addr_t kAesClock = 0x232080240ULL;


static void
cache_flush(void* start, size_t length)
{
	for (addr_t line = (addr_t)start & ~(addr_t)63;
			line < (addr_t)start + length; line += 64)
		__asm__ volatile("dc civac, %0" : : "r"(line) : "memory");
	__asm__ volatile("dsb sy" : : : "memory");
}


static status_t
aes_gid_decrypt(rmos_aes_args* args)
{
	if (args->length == 0 || args->length > sizeof(args->data)
		|| (args->length & 15) != 0)
		return B_BAD_VALUE;

	void* buffer;
	area_id bufferArea = create_area("rmos aes", &buffer, B_ANY_KERNEL_ADDRESS,
		B_PAGE_SIZE, B_CONTIGUOUS, B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA);
	if (bufferArea < 0)
		return bufferArea;
	physical_entry entry;
	get_memory_map(buffer, B_PAGE_SIZE, &entry, 1);
	uint64 physical = entry.address;

	void* regs;
	area_id regsArea = map_physical_memory("rmos aes regs", kAesBase,
		B_PAGE_SIZE, B_ANY_KERNEL_ADDRESS | B_UNCACHED_MEMORY,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, &regs);
	void* clock;
	area_id clockArea = map_physical_memory("rmos aes clock",
		kAesClock & ~(phys_addr_t)(B_PAGE_SIZE - 1), B_PAGE_SIZE,
		B_ANY_KERNEL_ADDRESS | B_UNCACHED_MEMORY,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, &clock);
	if (regsArea < 0 || clockArea < 0) {
		delete_area(bufferArea);
		if (regsArea >= 0)
			delete_area(regsArea);
		if (clockArea >= 0)
			delete_area(clockArea);
		return B_ERROR;
	}

	volatile uint32* control = (volatile uint32*)((uint8*)regs + 0x008);
	volatile uint32* interrupt = (volatile uint32*)((uint8*)regs + 0x018);
	volatile uint32* pipe = (volatile uint32*)((uint8*)regs + 0x200);
	volatile uint32* gate = (volatile uint32*)((uint8*)clock
		+ (kAesClock & (B_PAGE_SIZE - 1)));

	// clock on: PMGR target state active, wait for the actual state
	uint32 savedGate = *gate;
	*gate = (savedGate & ~0xfu) | 0xf;
	for (int i = 0; i < 1000 && ((*gate >> 4) & 0xf) != 0xf; i++)
		spin(10);

	memcpy(buffer, args->data, args->length);
	cache_flush(buffer, args->length);

	*interrupt = 0x20;
	*control = 1;							// block start
	*pipe = 0x10000000 | (2u << 24) | (2u << 22) | (1u << 16);
		// key: GID0, 256 bits, decrypt, CBC
	*pipe = 0x20000000;						// zero IV
	for (int i = 0; i < 4; i++)
		*pipe = 0;
	*pipe = 0x50000000 | (args->length & 0xfffff0);
	*pipe = (uint32)(((physical >> 16) & 0xff0000) | ((physical >> 32) & 0xff));
	*pipe = (uint32)physical;				// source
	*pipe = (uint32)physical;				// destination
	*pipe = 0x80000000 | 0x04000000 | 0x08000000;	// stop, interrupt

	status_t status = B_TIMED_OUT;
	for (int i = 0; i < 100000; i++) {
		if ((*interrupt & 0x20) != 0) {
			status = B_OK;
			break;
		}
		spin(10);
	}
	*interrupt = 0x20;
	*control = 2;							// block stop
	*gate = savedGate;

	cache_flush(buffer, args->length);
	if (status == B_OK)
		memcpy(args->data, buffer, args->length);

	delete_area(clockArea);
	delete_area(regsArea);
	delete_area(bufferArea);
	return status;
}


static status_t
mmio_open(const char*, uint32, void** cookie)
{
	if (geteuid() != 0)
		return B_PERMISSION_DENIED;
	*cookie = NULL;
	return B_OK;
}


static status_t
mmio_close(void*)
{
	return B_OK;
}


static status_t
mmio_free(void*)
{
	return B_OK;
}


static status_t
mmio_ioctl(void*, uint32 op, void* buffer, size_t)
{
	if (op == RMOS_AES_GID_DECRYPT) {
		rmos_aes_args args;
		if (user_memcpy(&args, buffer, sizeof(args)) != B_OK)
			return B_BAD_ADDRESS;
		status_t status = aes_gid_decrypt(&args);
		if (status != B_OK)
			return status;
		return user_memcpy(buffer, &args, sizeof(args));
	}
	if (op != RMOS_MMIO_READ32 && op != RMOS_MMIO_WRITE32)
		return B_DEV_INVALID_IOCTL;
	rmos_mmio_args args;
	if (user_memcpy(&args, buffer, sizeof(args)) != B_OK)
		return B_BAD_ADDRESS;
	status_t status = mmio_access(&args, op == RMOS_MMIO_WRITE32);
	if (status != B_OK)
		return status;
	return user_memcpy(buffer, &args, sizeof(args));
}


static status_t
mmio_read(void*, off_t, void*, size_t* length)
{
	*length = 0;
	return B_OK;
}


static status_t
mmio_write(void*, off_t, const void*, size_t* length)
{
	*length = 0;
	return B_NOT_ALLOWED;
}


status_t
init_hardware()
{
	return B_OK;
}


status_t
init_driver()
{
	return B_OK;
}


void
uninit_driver()
{
}


const char**
publish_devices()
{
	return sDeviceNames;
}


device_hooks*
find_device(const char*)
{
	static device_hooks hooks = {
		mmio_open, mmio_close, mmio_free, mmio_ioctl, mmio_read, mmio_write,
		NULL, NULL, NULL, NULL
	};
	return &hooks;
}
