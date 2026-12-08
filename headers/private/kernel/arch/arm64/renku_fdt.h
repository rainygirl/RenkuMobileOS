/*
 * RenkuMobileOS: minimal read-only device tree access for drivers.
 *
 * The kernel keeps a copy of the flattened device tree as boot item
 * "RENKU_FDT" (see arch_platform.cpp). Apple SoC devices (USB, PCIe, ...)
 * are only described there, so drivers look up their node by compatible.
 *
 * Distributed under the terms of the MIT License.
 */
#ifndef _RENKU_FDT_H
#define _RENKU_FDT_H


#include <ByteOrder.h>
#include <SupportDefs.h>
#include <boot_item.h>

#include <string.h>


#define RENKU_FDT_MAX_DEPTH	16


struct renku_fdt_node {
	const uint8*	fdt;
	uint32			offset;			// of the node's FDT_BEGIN_NODE token
	uint32			addressCells;	// of the parent bus, for "reg"
	uint32			sizeCells;
};


static inline uint32
renku_fdt32(const void* p)
{
	return B_BENDIAN_TO_HOST_INT32(*(const uint32*)p);
}


static inline const uint8*
renku_fdt_get()
{
	size_t size;
	const uint8* fdt = (const uint8*)get_boot_item("RENKU_FDT", &size);
	if (fdt == NULL || size < 40 || renku_fdt32(fdt) != 0xd00dfeed)
		return NULL;
	return fdt;
}


/*!	Iterates over the properties of the node starting at \a offset (which
	must point at FDT_BEGIN_NODE). Returns the property value or NULL.
*/
static inline const void*
renku_fdt_node_property(const uint8* fdt, uint32 offset, const char* name,
	uint32* _length)
{
	const uint8* structs = fdt + renku_fdt32(fdt + 8);
	const char* strings = (const char*)fdt + renku_fdt32(fdt + 12);

	if (renku_fdt32(structs + offset) != 1)
		return NULL;
	offset += 4;
	offset += (strlen((const char*)structs + offset) + 1 + 3) & ~3u;

	while (true) {
		uint32 token = renku_fdt32(structs + offset);
		if (token == 4) {				// FDT_NOP
			offset += 4;
			continue;
		}
		if (token != 3)					// FDT_PROP
			return NULL;
		uint32 length = renku_fdt32(structs + offset + 4);
		const char* propName = strings + renku_fdt32(structs + offset + 8);
		if (strcmp(propName, name) == 0) {
			if (_length != NULL)
				*_length = length;
			return structs + offset + 12;
		}
		offset += 12 + ((length + 3) & ~3u);
	}
}


static inline bool
renku_fdt_string_list_contains(const char* list, uint32 length,
	const char* string)
{
	uint32 position = 0;
	while (position < length) {
		if (strcmp(list + position, string) == 0)
			return true;
		position += strlen(list + position) + 1;
	}
	return false;
}


/*!	Finds the first node (after \a after, if given) whose "compatible"
	contains \a compatible.
*/
static inline bool
renku_fdt_find_compatible(const char* compatible, renku_fdt_node* node,
	const renku_fdt_node* after = NULL)
{
	const uint8* fdt = renku_fdt_get();
	if (fdt == NULL)
		return false;

	const uint8* structs = fdt + renku_fdt32(fdt + 8);
	uint32 structsSize = renku_fdt32(fdt + 36);
	uint32 addressCells[RENKU_FDT_MAX_DEPTH];
	uint32 sizeCells[RENKU_FDT_MAX_DEPTH];
	int32 depth = 0;
	addressCells[0] = 2;
	sizeCells[0] = 1;

	uint32 offset = 0;
	while (offset < structsSize) {
		uint32 token = renku_fdt32(structs + offset);
		if (token == 1) {				// FDT_BEGIN_NODE
			uint32 nodeOffset = offset;
			// properties of this node apply to its children
			uint32 parentAddress = addressCells[depth];
			uint32 parentSize = sizeCells[depth];
			if (depth + 1 >= RENKU_FDT_MAX_DEPTH)
				return false;
			depth++;
			addressCells[depth] = 2;
			sizeCells[depth] = 1;
			uint32 length;
			const void* value = renku_fdt_node_property(fdt, nodeOffset,
				"#address-cells", &length);
			if (value != NULL && length == 4)
				addressCells[depth] = renku_fdt32(value);
			value = renku_fdt_node_property(fdt, nodeOffset, "#size-cells",
				&length);
			if (value != NULL && length == 4)
				sizeCells[depth] = renku_fdt32(value);

			bool past = after == NULL || nodeOffset > after->offset;
			const char* list = (const char*)renku_fdt_node_property(fdt,
				nodeOffset, "compatible", &length);
			if (past && list != NULL
				&& renku_fdt_string_list_contains(list, length, compatible)) {
				node->fdt = fdt;
				node->offset = nodeOffset;
				node->addressCells = parentAddress;
				node->sizeCells = parentSize;
				return true;
			}

			offset += 4;
			offset += (strlen((const char*)structs + offset) + 1 + 3) & ~3u;
		} else if (token == 2) {		// FDT_END_NODE
			if (--depth < 0)
				return false;
			offset += 4;
		} else if (token == 3) {		// FDT_PROP
			offset += 12 + ((renku_fdt32(structs + offset + 4) + 3) & ~3u);
		} else if (token == 4) {		// FDT_NOP
			offset += 4;
		} else
			return false;				// FDT_END or garbage
	}
	return false;
}


static inline const void*
renku_fdt_property(const renku_fdt_node* node, const char* name,
	uint32* _length = NULL)
{
	return renku_fdt_node_property(node->fdt, node->offset, name, _length);
}


static inline uint64
renku_fdt_read_cells(const void* data, uint32 cells)
{
	uint64 value = 0;
	for (uint32 i = 0; i < cells; i++)
		value = (value << 32) | renku_fdt32((const uint8*)data + 4 * i);
	return value;
}


/*!	Returns entry \a index of the node's "reg" (bus addresses, which are
	CPU physical addresses on Apple SoCs: all buses use identity "ranges").
*/
static inline bool
renku_fdt_reg(const renku_fdt_node* node, uint32 index, uint64* _address,
	uint64* _size)
{
	uint32 length;
	const uint8* reg = (const uint8*)renku_fdt_property(node, "reg", &length);
	uint32 entry = 4 * (node->addressCells + node->sizeCells);
	if (reg == NULL || entry == 0 || (index + 1) * entry > length)
		return false;
	reg += index * entry;
	*_address = renku_fdt_read_cells(reg, node->addressCells);
	*_size = renku_fdt_read_cells(reg + 4 * node->addressCells,
		node->sizeCells);
	return true;
}


/*!	Returns the Haiku vector of the node's interrupt \a index, for Apple AIC
	style 3 cell specifiers <type number flags> (type 0 = IRQ).
*/
static inline int32
renku_fdt_aic_irq(const renku_fdt_node* node, uint32 index)
{
	uint32 length;
	const uint8* irqs = (const uint8*)renku_fdt_property(node, "interrupts",
		&length);
	if (irqs == NULL || (index + 1) * 12 > length)
		return -1;
	irqs += index * 12;
	if (renku_fdt32(irqs) != 0)
		return -1;
	return 32 + renku_fdt32(irqs + 4);
}


#endif	// _RENKU_FDT_H
