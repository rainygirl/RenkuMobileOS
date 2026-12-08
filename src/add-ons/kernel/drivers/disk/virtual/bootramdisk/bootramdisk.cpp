/*
 * RenkuMobileOS boot RAM disk.
 *
 * The m1n1 loader is handed the system image as an initrd and boots from it;
 * the loader keeps that memory allocated and reports its physical range in
 * the kernel args. This driver publishes it as disk/virtual/bootram/raw, so
 * the kernel finds the very volume the loader booted from. It is the boot
 * medium on the iPhone X until a native storage driver exists.
 *
 * Distributed under the terms of the MIT License.
 */


#include <Drivers.h>
#include <KernelExport.h>

#include <boot_item.h>
#include <boot/kernel_args.h>
#include <kernel.h>

#include <string.h>


int32 api_version = B_CUR_DRIVER_API_VERSION;

// literal initializers: kernel add-ons get no static constructors
#define kDeviceName "disk/virtual/bootram/raw"
static const char* kPublished[] = { kDeviceName, NULL };
static const uint32 kBlockSize = 512;

static uint8* sBase;
static off_t sSize;


static status_t
bootram_open(const char* name, uint32 flags, void** cookie)
{
	*cookie = NULL;
	return B_OK;
}


static status_t
bootram_close(void* cookie)
{
	return B_OK;
}


static status_t
bootram_free(void* cookie)
{
	return B_OK;
}


static status_t
bootram_read(void* cookie, off_t position, void* buffer, size_t* length)
{
	if (position < 0 || position >= sSize) {
		*length = 0;
		return position == sSize ? B_OK : B_BAD_VALUE;
	}
	size_t toCopy = min_c(*length, (size_t)(sSize - position));
	status_t status = user_memcpy(buffer, sBase + position, toCopy);
	*length = status == B_OK ? toCopy : 0;
	return status;
}


static status_t
bootram_write(void* cookie, off_t position, const void* buffer,
	size_t* length)
{
	if (position < 0 || position >= sSize) {
		*length = 0;
		return B_BAD_VALUE;
	}
	size_t toCopy = min_c(*length, (size_t)(sSize - position));
	status_t status = user_memcpy(sBase + position, buffer, toCopy);
	*length = status == B_OK ? toCopy : 0;
	return status;
}


static status_t
bootram_control(void* cookie, uint32 op, void* buffer, size_t length)
{
	switch (op) {
		case B_GET_DEVICE_SIZE:
		{
			size_t size = (size_t)sSize;
			return user_memcpy(buffer, &size, sizeof(size));
		}
		case B_GET_MEDIA_STATUS:
		{
			status_t status = B_OK;
			return user_memcpy(buffer, &status, sizeof(status));
		}
		case B_GET_GEOMETRY:
		case B_GET_BIOS_GEOMETRY:
		{
			device_geometry geometry;
			memset(&geometry, 0, sizeof(geometry));
			geometry.bytes_per_sector = kBlockSize;
			geometry.sectors_per_track = 1;
			geometry.cylinder_count = sSize / kBlockSize;
			geometry.head_count = 1;
			geometry.device_type = B_DISK;
			geometry.removable = false;
			geometry.read_only = false;
			geometry.write_once = false;
			geometry.bytes_per_physical_sector = kBlockSize;
			return user_memcpy(buffer, &geometry,
				min_c(length, sizeof(geometry)));
		}
		case B_FLUSH_DRIVE_CACHE:
			return B_OK;
	}
	return B_DEV_INVALID_IOCTL;
}


static device_hooks sHooks = {
	bootram_open,
	bootram_close,
	bootram_free,
	bootram_control,
	bootram_read,
	bootram_write,
	NULL, NULL, NULL, NULL
};


status_t
init_hardware()
{
	size_t size;
	addr_range* range = (addr_range*)get_boot_item("RENKU_BOOT_RAMDISK",
		&size);
	return range != NULL && range->size != 0 ? B_OK : B_ERROR;
}


status_t
init_driver()
{
	size_t size;
	addr_range* range = (addr_range*)get_boot_item("RENKU_BOOT_RAMDISK",
		&size);
	if (range == NULL || range->size == 0)
		return B_ERROR;

	// The loader kept the initrd allocated and it is RAM, so the kernel's
	// cacheable physical map already covers it.
	sBase = (uint8*)(KERNEL_PMAP_BASE + range->start);
	sSize = range->size - range->size % kBlockSize;
	dprintf("bootramdisk: %" B_PRIdOFF " bytes at physical %#" B_PRIx64 "\n",
		sSize, range->start);
	return B_OK;
}


void
uninit_driver()
{
}


const char**
publish_devices()
{
	return kPublished;
}


device_hooks*
find_device(const char* name)
{
	return strcmp(name, kDeviceName) == 0 ? &sHooks : NULL;
}
