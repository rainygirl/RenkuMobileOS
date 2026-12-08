#!/usr/bin/env python3
"""RenkuMobileOS: build the single upload PongoOS's "bootr" boots.

    pongo_payload.py LOADER DTB IMAGE.gz OUT

Layout: the loader (an arm64 Linux Image) padded to 16 KiB, a 32 byte
header ("RMOSPAY1", dtb size, compressed size, uncompressed size), the
device tree (padded to 16 bytes), the gzip compressed system image. The
loader finds the header behind itself; see m1n1_firmware.cpp.
"""
import struct
import sys

UPLOAD_MAX = 128 << 20		# PongoOS usbloader.c UPLOADSZ_MAX

loader, dtb, image, out = sys.argv[1:5]
L = open(loader, "rb").read()
D = open(dtb, "rb").read()
G = open(image, "rb").read()
if G[:2] != b"\x1f\x8b":
	sys.exit("%s: not gzip" % image)
raw = struct.unpack("<I", G[-4:])[0]	# gzip ISIZE: images stay below 4 GiB
image_size = struct.unpack_from("<Q", L, 16)[0]
pad = (image_size + 0x3fff) & ~0x3fff
if len(L) > pad:
	sys.exit("%s: larger than its header says" % loader)
P = L + bytes(pad - len(L))
P += b"RMOSPAY1" + struct.pack("<IIQQ", len(D), len(G), raw, 0)
P += D + bytes(-len(D) % 16) + G
if len(P) > UPLOAD_MAX:
	sys.exit("payload %.1f MiB: PongoOS takes at most 128 MiB" % (len(P) / 2**20))
open(out, "wb").write(P)
print("%s: %.1f MiB" % (out, len(P) / 2**20))
