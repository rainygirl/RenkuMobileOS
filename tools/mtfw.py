#!/usr/bin/env python3
"""RenkuMobileOS: turn the multi-touch firmware of an IPSW into the boot
script the touch driver runs.

    mtfw.py MULTITOUCH.im4p ADT OUT [PERSONALITY]

MULTITOUCH.im4p is Firmware/D221_Multitouch.im4p (or the one of another
model): an IM4P "mtfw" whose payload is an IOKit XML plist. It holds, per
touch controller (the ADT's hid-merge-personality, C1R1FC0,2 on D221), a
list of steps: Binary (write a payload at an address), ReadModifyWrite,
Poll, Property (a payload that comes from the device tree, such as the
calibration iBoot puts there) and Metadata / Config.

ADT is the device tree read from the running phone (it has the
calibration); a property it lacks falls back to the plist's own payload.

OUT format, little endian: "RMTF", u32 version (1), u32 step count, then
per step: u8 type (1 write, 2 read-modify-write, 3 poll), u8 flags (bit 0:
skip the ack check), u16 0, u32 address, u32 mask, u32 value, u32 length
(write: payload bytes; poll: timeout in ms), payload padded to 4 bytes.

The firmware is Apple's: keep OUT out of sources and patches.
"""
import base64
import struct
import sys
import xml.etree.ElementTree as ET


def der_payload(data):
	"""The payload OCTET STRING of an IM4P (4th element of the sequence)."""
	def header(offset):
		tag = data[offset]
		length = data[offset + 1]
		offset += 2
		if length & 0x80:
			n = length & 0x7f
			length = int.from_bytes(data[offset:offset + n], "big")
			offset += n
		return tag, length, offset

	tag, length, offset = header(0)
	assert tag == 0x30, "not an IM4P"
	for _ in range(4):
		tag, length, start = header(offset)
		value = data[start:start + length]
		offset = start + length
	assert tag == 0x04, "IM4P payload is not an OCTET STRING"
	return value


def plist(text):
	ids = {}

	def conv(e):
		if "IDREF" in e.attrib:
			return ids[e.attrib["IDREF"]]
		t = e.tag
		if t == "dict":
			items = list(e)
			r = {k.text: conv(v) for k, v in zip(items[::2], items[1::2])}
		elif t == "array":
			r = [conv(x) for x in e]
		elif t == "integer":
			r = int((e.text or "0").strip(), 0)
		elif t == "data":
			r = base64.b64decode(e.text or "")
		elif t == "string":
			r = e.text or ""
		elif t in ("true", "false"):
			r = t == "true"
		else:
			r = e.text
		if "ID" in e.attrib:
			ids[e.attrib["ID"]] = r
		return r

	root = ET.fromstring(text[:text.rindex(b">") + 1])
	return conv(root[0] if root.tag == "plist" else root)


def adt_node(data, path):
	def parse(offset):
		nprops, nchildren = struct.unpack_from("<II", data, offset)
		offset += 8
		props = {}
		for _ in range(nprops):
			name = data[offset:offset + 32].split(b"\0")[0].decode()
			length = struct.unpack_from("<I", data, offset + 32)[0] & 0x7fffffff
			props[name] = data[offset + 36:offset + 36 + length]
			offset += 36 + ((length + 3) & ~3)
		children = []
		for _ in range(nchildren):
			child, offset = parse(offset)
			children.append(child)
		return (props, children), offset

	node, _ = parse(0)
	for name in path:
		node = next(c for c in node[1]
			if c[0].get("name", b"").split(b"\0")[0].decode() == name)
	return node[0]


def main():
	if len(sys.argv) < 4:
		sys.exit(__doc__)
	payload = der_payload(open(sys.argv[1], "rb").read())
	firmware = plist(payload)
	adt = adt_node(open(sys.argv[2], "rb").read(),
		["arm-io", "spi1", "multi-touch"])
	personality = sys.argv[4] if len(sys.argv) > 4 else \
		adt["hid-merge-personality"].split(b"\0")[0].decode()
	script = firmware[personality]

	steps = []
	for step in script:
		kind = step.get("Type")
		if kind == "Binary":
			steps.append((1, 0, step["Address"], 0, 0, step["Payload"]))
		elif kind == "Property":
			data = adt.get(step["Property"])
			if data is None:
				print("%s: not in the ADT, using the plist's" % step["Property"])
				data = step.get("Payload", b"")
			data = data[:step.get("MaxSize", len(data))]
			if data:
				steps.append((1, 0, step["Address"], 0, 0, data))
		elif kind == "ReadModifyWrite":
			steps.append((2, 1 if step.get("SkipCheck") else 0,
				step["Address"], step["Mask"], step["Value"], b""))
		elif kind == "Poll":
			steps.append((3, 0, step["Address"], step["Mask"], step["Value"],
				step.get("TimeoutMs", 1000)))
		elif kind not in ("Metadata", "Config"):
			sys.exit("unknown step type %s" % kind)

	out = bytearray(b"RMTF" + struct.pack("<II", 1, len(steps)))
	for kind, flags, address, mask, value, data in steps:
		if isinstance(data, int):
			out += struct.pack("<BBHIIII", kind, flags, 0, address, mask, value,
				data)
			continue
		out += struct.pack("<BBHIIII", kind, flags, 0, address, mask, value,
			len(data))
		out += data + b"\0" * (-len(data) % 4)
	open(sys.argv[3], "wb").write(out)
	print("%s: %d steps, %d bytes" % (personality, len(steps), len(out)))


main()
