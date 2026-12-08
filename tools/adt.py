#!/usr/bin/env python3
"""RenkuMobileOS: print an Apple device tree (ADT) as text.

    adt.py FILE.adt              whole tree
    adt.py FILE.adt PATTERN      only nodes whose path contains PATTERN

FILE is the decompressed payload of an IPSW DeviceTree.*.im4p (or a copy
read from a running phone). Node: u32 property count, u32 child count,
properties, children. Property: name[32], u32 size (top bit: placeholder
iBoot fills in), value padded to 4 bytes.
"""
import struct
import sys


def show(value):
	if len(value) > 1 and value[-1] == 0 and all(
			32 <= c < 127 or c == 0 for c in value[:-1]) and value[0] != 0:
		return " | ".join(s.decode() for s in value.rstrip(b"\0").split(b"\0"))
	if len(value) % 4 == 0 and len(value) <= 256:
		return " ".join("%08x" % w for w in struct.unpack(
			"<%dI" % (len(value) // 4), value))
	return value[:64].hex() + ("..." if len(value) > 64 else "")


def walk(data, offset, path, out, pattern):
	nprops, nchildren = struct.unpack_from("<II", data, offset)
	offset += 8
	props = []
	for _ in range(nprops):
		name = data[offset:offset + 32].split(b"\0")[0].decode(errors="replace")
		size, = struct.unpack_from("<I", data, offset + 32)
		length = size & 0x7fffffff
		value = data[offset + 36:offset + 36 + length]
		props.append((name, value, size >> 31))
		offset += 36 + ((length + 3) & ~3)
	name = next((v.rstrip(b"\0").decode(errors="replace")
		for n, v, _ in props if n == "name"), "?")
	here = path + "/" + name if path else name
	if pattern is None or pattern in here:
		out.append(here)
		for n, v, placeholder in props:
			if n != "name":
				out.append("    %s%s = %s" % (n, " (placeholder)"
					if placeholder else "", show(v)))
	for _ in range(nchildren):
		offset = walk(data, offset, here, out, pattern)
	return offset


def main():
	data = open(sys.argv[1], "rb").read()
	out = []
	walk(data, 0, "", out, sys.argv[2] if len(sys.argv) > 2 else None)
	print("\n".join(out))


if __name__ == "__main__":
	main()
