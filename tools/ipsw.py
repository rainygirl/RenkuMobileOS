#!/usr/bin/env python3
"""RenkuMobileOS: fetch single members of an Apple IPSW over HTTP ranges.

    ipsw.py url DEVICE                 print the newest signed IPSW URL
    ipsw.py list URL [PATTERN]         list members
    ipsw.py get URL MEMBER OUT         extract one member (stored or deflate)
    ipsw.py rootfs URL                 print the root file system DMG's name

Only the zip directory and the wanted member are downloaded.
"""
import json
import struct
import sys
import urllib.request
import zlib


def http_range(url, start, length):
	request = urllib.request.Request(url, headers={
		"Range": "bytes=%d-%d" % (start, start + length - 1),
		"User-Agent": "renkumobile-ipsw/1"})
	with urllib.request.urlopen(request) as response:
		return response.read()


def http_size(url):
	request = urllib.request.Request(url, method="HEAD",
		headers={"User-Agent": "renkumobile-ipsw/1"})
	with urllib.request.urlopen(request) as response:
		return int(response.headers["Content-Length"])


def central_directory(url):
	size = http_size(url)
	tail = http_range(url, max(0, size - 65536 - 22), min(size, 65536 + 22))
	eocd = tail.rfind(b"PK\x05\x06")
	if eocd < 0:
		sys.exit("no zip directory")
	(_, _, _, _, count, cd_size, cd_offset, _) = struct.unpack_from(
		"<IHHHHIIH", tail, eocd)
	locator = tail.rfind(b"PK\x06\x07", 0, eocd)
	if locator >= 0:
		(eocd64_offset,) = struct.unpack_from("<Q", tail, locator + 8)
		record = http_range(url, eocd64_offset, 56)
		(count, cd_size, cd_offset) = struct.unpack_from("<QQQ", record, 32)
	data = http_range(url, cd_offset, cd_size)
	entries = {}
	pos = 0
	while pos < len(data) and data[pos:pos + 4] == b"PK\x01\x02":
		(method, csize, usize, nlen, xlen, clen, offset) = (
			struct.unpack_from("<H", data, pos + 10)[0],
			*struct.unpack_from("<II", data, pos + 20),
			*struct.unpack_from("<HHH", data, pos + 28),
			struct.unpack_from("<I", data, pos + 42)[0])
		name = data[pos + 46:pos + 46 + nlen].decode()
		extra = data[pos + 46 + nlen:pos + 46 + nlen + xlen]
		# zip64 extra field
		e = 0
		while e + 4 <= len(extra):
			(tag, length) = struct.unpack_from("<HH", extra, e)
			if tag == 1:
				values = list(struct.unpack_from("<%dQ" % (length // 8),
					extra, e + 4))
				if usize == 0xffffffff:
					usize = values.pop(0)
				if csize == 0xffffffff:
					csize = values.pop(0)
				if offset == 0xffffffff:
					offset = values.pop(0)
			e += 4 + length
		entries[name] = (method, csize, usize, offset)
		pos += 46 + nlen + xlen + clen
	return entries


def extract(url, entries, member, out):
	(method, csize, usize, offset) = entries[member]
	header = http_range(url, offset, 30)
	(nlen, xlen) = struct.unpack_from("<HH", header, 26)
	start = offset + 30 + nlen + xlen
	inflater = zlib.decompressobj(-15) if method == 8 else None
	with open(out, "wb") as f:
		done = 0
		chunk = 64 << 20
		while done < csize:
			data = http_range(url, start + done, min(chunk, csize - done))
			done += len(data)
			f.write(inflater.decompress(data) if inflater else data)
			if csize > chunk:
				sys.stderr.write("\r%s: %d%%" % (member, done * 100 // csize))
		if inflater:
			f.write(inflater.flush())
	if csize > chunk:
		sys.stderr.write("\n")


def main():
	if len(sys.argv) >= 3 and sys.argv[1] == "url":
		with urllib.request.urlopen(urllib.request.Request(
				"https://api.ipsw.me/v4/device/%s?type=ipsw" % sys.argv[2],
				headers={"User-Agent": "renkumobile-ipsw/1"})) as r:
			firmwares = json.load(r)["firmwares"]
		signed = [f for f in firmwares if f["signed"]] or firmwares
		print(signed[0]["url"])
	elif len(sys.argv) >= 3 and sys.argv[1] == "list":
		for name, (m, c, u, o) in sorted(central_directory(sys.argv[2]).items()):
			if len(sys.argv) < 4 or sys.argv[3] in name:
				print("%12d %s" % (u, name))
	elif len(sys.argv) == 3 and sys.argv[1] == "rootfs":
		# the largest disk image is the system volume
		dmgs = [(u, n) for n, (m, c, u, o) in central_directory(
			sys.argv[2]).items() if n.endswith(".dmg") and "/" not in n]
		print(max(dmgs)[1])
	elif len(sys.argv) == 5 and sys.argv[1] == "get":
		extract(sys.argv[2], central_directory(sys.argv[2]), sys.argv[3],
			sys.argv[4])
	else:
		sys.exit(__doc__)


if __name__ == "__main__":
	main()
