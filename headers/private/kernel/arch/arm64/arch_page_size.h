/*
 * RenkuMobileOS: the arm64 page size in one place, usable from assembly.
 * Apple A11 (iPhone X) only implements the 16 KiB translation granule.
 * Distributed under the terms of the MIT License.
 */
#ifndef _KERNEL_ARCH_ARM64_ARCH_PAGE_SIZE_H
#define _KERNEL_ARCH_ARM64_ARCH_PAGE_SIZE_H

#ifndef ARM64_PAGE_SHIFT
#	define ARM64_PAGE_SHIFT	14
#endif
#define ARM64_PAGE_SIZE		(1 << ARM64_PAGE_SHIFT)

#endif
