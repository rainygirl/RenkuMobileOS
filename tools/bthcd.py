#!/usr/bin/env python3
"""RenkuMobileOS: take a Bluetooth patch (Broadcom .hcd) out of iOS's BlueTool.

    bthcd.py BLUETOOL NAME OUT    write the patch whose configuration names
                                  NAME (e.g. "BCM4357B1 Olympic Hercules-E USI")

iOS keeps the controller patches inside /usr/sbin/BlueTool. A patch is a list
of vendor HCI commands (opcode, length, parameters) ending with Launch RAM
(0xfc4e). The patch is Apple's: it stays on the machine that extracts it.
"""
import sys


def patches(data):
	"""Yields (start, end) of every complete command chain in data."""
	pos = 0
	while True:
		start = data.find(b"\x4c\xfc", pos)
		if start < 0:
			return
		i = start
		count = 0
		while i + 3 <= len(data):
			opcode = data[i] | (data[i + 1] << 8)
			if opcode >> 10 != 0x3f:
				break
			i += 3 + data[i + 2]
			count += 1
			if opcode == 0xfc4e:
				break
		if count > 50 and opcode == 0xfc4e:
			yield (start, i)
			pos = i
		else:
			pos = start + 1


def main():
	if len(sys.argv) != 4:
		sys.exit(__doc__)
	data = open(sys.argv[1], "rb").read()
	name = sys.argv[2].encode()
	for (start, end) in patches(data):
		blob = data[start:end]
		at = blob.find(name)
		# the configuration holds the name as a counted, NUL ended string
		if at >= 0 and blob[at + len(name)] == 0:
			open(sys.argv[3], "wb").write(blob)
			print("%s: %d bytes" % (sys.argv[3], len(blob)))
			return
	sys.exit("no patch for %s" % sys.argv[2])


if __name__ == "__main__":
	main()
