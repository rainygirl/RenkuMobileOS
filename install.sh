#!/bin/bash
# RenkuMobileOS one-shot installer for iPhone X (D221, A11/T8015).
#
#   ./install.sh            build (if needed) and boot RenkuMobileOS
#   ./install.sh --qemu     boot the same build in QEMU instead
#
# Boot chain (tethered, RAM only, iOS on the NAND is left untouched):
#   checkm8 (palera1n) -> PongoOS "bootr" -> haiku_loader.m1n1 -> kernel
# One upload (at most 128 MiB) carries the loader, the D221 device tree and
# the gzip compressed system image. The loader reads RAM and the frame
# buffer from iBoot's boot_args, unpacks the image and mounts it as the
# root volume.
#
# Wi-Fi: the BCM4357 firmware is Apple's and is not redistributed. The first
# run takes it out of the iPhone X IPSW (a ~5 GB download of the system
# volume, macOS hdiutil or Linux apfs-fuse to read it) into firmware/, and
# build.sh puts it into the image. NO_WIFI=1 skips that.
#
# SSH: the phone is a USB Ethernet (CDC-ECM) gadget at 10.42.0.1; this
# script gives the host side 10.42.0.2 (asks for sudo) once it shows up.
#
# Touch: the touch controller's firmware is Apple's too, and it needs this
# phone's own calibration, which iBoot puts in the device tree it boots
# with. The first run boots without touch, reads that device tree from the
# phone over SSH, makes firmware/multitouch/d221.rmtf from it and the IPSW's
# Firmware/D221_Multitouch.im4p (tools/mtfw.py) and builds it into the
# image: the next ./install.sh boots with touch. NO_TOUCH=1 skips that.
#
# Host needs: palera1n, python3 with pyusb, git, dtc, clang (as a C
# preprocessor), Docker (or DOCKER_HOST) for build.sh.
set -euo pipefail

HERE=$(cd "$(dirname "$0")" && pwd)
OUT=$HERE/out
WORK=$HERE/work
LINUX_REPO=${LINUX_REPO:-https://github.com/HoolockLinux/linux.git}
LINUX_COMMIT=${LINUX_COMMIT:-6831bc701a6ce059e71e5aaa9488c9195bea6927}
IPSW_DEVICE=${IPSW_DEVICE:-iPhone10,6}
WIFI_NVRAM=${WIFI_NVRAM:-P-herculesk_M-GINS_V-m__m-5.3.txt}
DTB_NAME=${DTB_NAME:-t8015-d221}
PALERA1N=${PALERA1N:-palera1n}

say() { printf '\n== %s\n' "$*"; }

mkdir -p "$WORK"

# Wi-Fi firmware, from the device's own iOS (C-4357__s-B1, "herculesk")
FW=$HERE/firmware/brcm
if [ -z "${NO_WIFI:-}" ] && [ ! -f "$FW/brcmfmac4357-pcie.bin" ]; then
	say "extracting the Wi-Fi firmware from the $IPSW_DEVICE IPSW"
	url=${IPSW_URL:-$(python3 "$HERE/tools/ipsw.py" url "$IPSW_DEVICE")}
	dmg=$WORK/rootfs.dmg
	[ -f "$dmg" ] || python3 "$HERE/tools/ipsw.py" get "$url" \
		"$(python3 "$HERE/tools/ipsw.py" rootfs "$url")" "$dmg.part"
	[ -f "$dmg" ] || mv "$dmg.part" "$dmg"
	mnt=$WORK/rootfs
	mkdir -p "$mnt"
	if command -v hdiutil >/dev/null; then
		hdiutil attach -readonly -nobrowse -noverify -mountpoint "$mnt" "$dmg" >/dev/null
		unmount() { hdiutil detach "$mnt" >/dev/null; }
	elif command -v apfs-fuse >/dev/null; then
		apfs-fuse "$dmg" "$mnt"
		mnt=$mnt/root
		unmount() { fusermount -u "$WORK/rootfs"; }
	else
		echo "need hdiutil (macOS) or apfs-fuse to read $dmg (or NO_WIFI=1)"
		exit 1
	fi
	src=$mnt/System/Library/DriverExtensions/com.apple.DriverKit-AppleBCMWLAN.dext/Firmware/C-4357__s-B1
	mkdir -p "$FW/nvram"
	cp "$src/herculesk.trx" "$FW/brcmfmac4357-pcie.bin"
	cp "$src/herculesk.clmb" "$FW/brcmfmac4357-pcie.clm_blob"
	cp "$src/$WIFI_NVRAM" "$FW/brcmfmac4357-pcie.txt"
	cp "$src"/P-herculesk_*.txt "$FW/nvram/"
	# the Bluetooth controller's patch, from BlueTool (the iPhone X has a
	# USI module: the device tree's model-config says wifi_module_vendor=USI)
	python3 "$HERE/tools/bthcd.py" "$mnt/usr/sbin/BlueTool" \
		"${BT_PATCH_NAME:-BCM4357B1 Olympic Hercules-E USI}" "$FW/bcm4357-bt.hcd"
	unmount
	[ -n "${KEEP_ROOTFS:-}" ] || rm -f "$dmg"
	ls -l "$FW"
fi

# the image has to carry the firmware once there is one
if [ ! -f "$OUT/haiku_loader.m1n1" ] || [ ! -f "$OUT/renku.img.gz" ] \
	|| { [ -f "$FW/brcmfmac4357-pcie.bin" ] && [ ! -f "$OUT/.wifi" ]; } \
	|| { [ -f "$HERE/firmware/multitouch/d221.rmtf" ] \
		&& [ ! -f "$OUT/.touch" ]; }; then
	say "building RenkuMobileOS"
	"$HERE/build.sh"
fi

if [ "${1:-}" = "--qemu" ]; then
	exec qemu-system-aarch64 -M virt -cpu max -smp 1 -m 2048 \
		-kernel "$OUT/haiku_loader.m1n1" -initrd "$OUT/rmos-live.iso" \
		-device ramfb -device virtio-keyboard-pci -device virtio-tablet-pci \
		-netdev user,id=n0,hostfwd=tcp::2222-:22 \
		-device virtio-net-pci,netdev=n0 -serial stdio
fi

# the D221 device tree, from the mainline Apple dts
DTB=${DTB:-$WORK/$DTB_NAME.dtb}
if [ ! -f "$DTB" ]; then
	say "building $DTB_NAME.dtb"
	L=$WORK/linux
	if [ ! -d "$L" ]; then
		git init -q "$L"
		git -C "$L" remote add origin "$LINUX_REPO"
		git -C "$L" sparse-checkout set arch/arm64/boot/dts/apple \
			include/dt-bindings scripts/dtc/include-prefixes
		git -C "$L" fetch -q --depth 1 --filter=blob:none origin \
			"$LINUX_COMMIT"
		git -C "$L" checkout -q FETCH_HEAD
	fi
	src=$L/arch/arm64/boot/dts/apple/$DTB_NAME.dts
	[ -f "$src" ] || { echo "$src missing: set DTB=/path/to/$DTB_NAME.dtb"; exit 1; }
	${CPP:-clang -E -P} -nostdinc -undef -x assembler-with-cpp -D__DTS__ \
		-I "$L/arch/arm64/boot/dts/apple" -I "$L/include" "$src" \
		| dtc -q -I dts -O dtb -o "$DTB" -
fi

say "assembling payload"
P=$WORK/renkumobile-pongo.bin
python3 "$HERE/tools/pongo_payload.py" "$OUT/haiku_loader.m1n1" "$DTB" \
	"$OUT/renku.img.gz" "$P"

say "put the iPhone X in DFU mode (side + volume down), then press enter"
read -r _
"$PALERA1N" --pongo-shell

say "sending payload to PongoOS"
python3 - "$P" <<'PY'
import struct, sys, time
import usb.core

# PongoOS may re-enumerate right after it comes up: retry until it settles
for _ in range(60):
	dev = usb.core.find(idVendor=0x05ac, idProduct=0x4141)
	if dev:
		try:
			dev.set_configuration()
			break
		except usb.core.USBError:
			pass
	time.sleep(1)
else:
	sys.exit("PongoOS did not show up on USB")

def cmd(text):
	dev.ctrl_transfer(0x21, 4, 0, 0, 0)
	dev.ctrl_transfer(0x21, 3, 0, 0, text.encode() + b"\n")

data = open(sys.argv[1], "rb").read()
dev.ctrl_transfer(0x21, 2, 0, 0, 0)
dev.ctrl_transfer(0x21, 1, 0, 0, struct.pack("<I", len(data)))
dev.write(2, data, 1000000)
print("sent %d bytes" % len(data))
try:
	cmd("bootr")
except usb.core.USBError:
	pass	# PongoOS leaves USB as it jumps
PY

say "booting: the 7 boot icons, then the RenkuMobileOS home screen"

# USB networking: find the phone's CDC-ECM interface (1209:0001) and give
# the host end 10.42.0.2
say "waiting for the USB network (up to 3 minutes)"
iface=
for _ in $(seq 180); do
	if [ "$(uname)" = Darwin ]; then
		iface=$(ioreg -r -c IOUSBHostDevice -l 2>/dev/null | awk '
			/"idVendor" = 4617/ { v = 1 }
			v && /"BSD Name" = "en/ {
				match($0, /"en[0-9]+"/)
				print substr($0, RSTART + 1, RLENGTH - 2); exit }')
	else
		for n in /sys/class/net/*; do
			d=$(readlink -f "$n/device/.." 2>/dev/null) || continue
			[ "$(cat "$d/idVendor" 2>/dev/null)" = 1209 ] \
				&& [ "$(cat "$d/idProduct" 2>/dev/null)" = 0001 ] \
				&& iface=$(basename "$n")
		done
	fi
	[ -n "$iface" ] && break
	sleep 1
done
if [ -z "$iface" ]; then
	echo "no USB network interface showed up: give the phone's USB Ethernet"
	echo "interface 10.42.0.2/24 by hand, then: ssh baron@10.42.0.1"
	exit 1
fi
echo "host interface: $iface"
if [ "$(uname)" = Darwin ]; then
	sudo ifconfig "$iface" inet 10.42.0.2 netmask 255.255.255.0 up
else
	sudo ip addr replace 10.42.0.2/24 dev "$iface"
	sudo ip link set "$iface" up
fi
for _ in $(seq 60); do
	nc -z -w 1 10.42.0.1 22 2>/dev/null && break
	sleep 1
done
say "ready: ssh baron@10.42.0.1"

# touch firmware, once: needs this phone's device tree (see the top)
TOUCH_FW=$HERE/firmware/multitouch/d221.rmtf
if [ -z "${NO_TOUCH:-}" ] && [ ! -f "$TOUCH_FW" ]; then
	say "making the touch firmware from this phone's device tree"
	mt=$WORK/D221_Multitouch.im4p
	if [ ! -f "$mt" ]; then
		url=${IPSW_URL:-$(python3 "$HERE/tools/ipsw.py" url "$IPSW_DEVICE")}
		python3 "$HERE/tools/ipsw.py" get "$url" \
			Firmware/D221_Multitouch.im4p "$mt"
	fi
	# the phone's host key is new on every boot
	phone() { ssh -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null \
		-o LogLevel=ERROR baron@10.42.0.1 "$@"; }
	# the loader logs where iBoot's device tree is and keeps it
	read -r adt size < <(phone 'grep -m1 "ADT at" /boot/system/var/log/syslog' \
		| sed -n 's/.*ADT at \(0x[0-9a-f]*\) (\([0-9]*\) bytes).*/\1 \2/p')
	[ -n "${adt:-}" ] || { echo "the phone's log has no device tree address"; exit 1; }
	phone /boot/system/non-packaged/bin/physmem read "$adt" "$size" \
		> "$WORK/d221.adt"
	mkdir -p "$(dirname "$TOUCH_FW")"
	python3 "$HERE/tools/mtfw.py" "$mt" "$WORK/d221.adt" "$TOUCH_FW"
	say "building the touch firmware into the image"
	"$HERE/build.sh"
	say "done: run ./install.sh again to boot with touch"
fi
