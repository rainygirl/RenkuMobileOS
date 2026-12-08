/* RenkuMobileOS: /dev/misc/rmos_mmio interface */
#ifndef RMOS_MMIO_H
#define RMOS_MMIO_H

#include <Drivers.h>

enum {
	RMOS_MMIO_READ32 = B_DEVICE_OP_CODES_END + 0x524d,
	RMOS_MMIO_WRITE32,
	RMOS_AES_GID_DECRYPT
};

/* RMOS_AES_GID_DECRYPT: AES-256-CBC (zero IV) decrypt in place with the
   SoC's GID key, as an IM4P key bag needs; length a multiple of 16, at most
   sizeof(data). Only works while nothing has disabled the GID key yet. */
typedef struct {
	uint32	length;
	uint8	data[64];
} rmos_aes_args;

typedef struct {
	uint64	address;
	uint32	value;
} rmos_mmio_args;

#endif
