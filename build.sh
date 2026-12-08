#!/bin/bash
# RenkuMobileOS build: RenkuOS (Haiku) arm64 with 16K pages, Apple AIC and
# the m1n1 boot platform, packed for iPhone X (D221, A11/T8015).
#
# Runs the whole build in an Ubuntu 22.04 Docker container. Set DOCKER_HOST
# (e.g. ssh://user@macmini) to build on another machine.
#
# Output (out/):
#   haiku_loader.m1n1   Linux arm64 Image the m1n1 chainloads
#   renku.cpio.gz       system image wrapped as m1n1's initramfs
#   rmos-live.iso       the same image, bootable in QEMU (see qemu.sh)
#
# Env: SSH_PUBKEY (default: ~/.ssh/id_ed25519.pub or id_rsa.pub) is baked
#      into the image as the authorized key for SSH.
#
# Env: WIFI_CONF (default local/wifi.conf), a shell file setting WIFI_SSID
#      and WIFI_PASSWORD: that network is joined at boot. It stays local.
#
# Wi-Fi firmware in firmware/brcm (install.sh extracts it from the IPSW) goes
# into the image as /boot/system/non-packaged/data/firmware/brcm. It stays
# out of the sources: it is Apple's.
#
# Touch firmware: firmware/multitouch/d221.rmtf (made from the IPSW's
# Firmware/D221_Multitouch.im4p and the phone's device tree by
# tools/mtfw.py) goes in as .../firmware/multitouch for the apple_touch
# driver. Apple's as well.
#
# Env: RWORLDRADIO (default local/rworldradio), a checkout of
#      github.com/rainygirl/rworldradio (cloned there when missing;
#      NO_RADIO=1 leaves the radio out): its prebuilt arm64 RenkuMobileOS
#      edition (renkumobileos/dist/arm64, built with its
#      tools/cross-build.sh; else the desktop renkuos/ one) goes in as
#      /boot/system/non-packaged/apps/RWorldRadio, the station list as
#      ~/config/non-packaged/data/RWorldRadio.
set -euo pipefail

HERE=$(cd "$(dirname "$0")" && pwd)
OUT=$HERE/out
CONTAINER=${CONTAINER:-renkumobile-builder}
RENKU_SOURCE=${RENKU_SOURCE:-https://github.com/RenkuOS/Source.git}
RENKU_COMMIT=${RENKU_COMMIT:-8484655099}
BUILDTOOLS_COMMIT=${BUILDTOOLS_COMMIT:-33d46bf5c3}
# Haiku packages the image is built from (HAIKU_NO_DOWNLOADS: HaikuPorts
# does not have the arm64 bootstrap packages): a release of this repository
PACKAGES_URL=${PACKAGES_URL:-https://github.com/rainygirl/RenkuMobileOS/releases/download/packages-1/renkumobile-packages-arm64.tar}
PACKAGES_SHA256=8031faf9c1a8bf07e9b31159439f401eba4cd38dd1e05705f3a49af97b7e247f
JOBS=${JOBS:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 8)}

key=${SSH_PUBKEY:-}
for k in ~/.ssh/id_ed25519.pub ~/.ssh/id_rsa.pub; do
	[ -z "$key" ] && [ -f "$k" ] && key=$k
done
[ -n "$key" ] || { echo "no SSH public key; set SSH_PUBKEY"; exit 1; }

mkdir -p "$OUT"
ctr() { docker exec -i "$CONTAINER" bash -c "$1"; }

if ! docker inspect "$CONTAINER" >/dev/null 2>&1; then
	docker run -d --name "$CONTAINER" ubuntu:22.04 sleep infinity
	ctr 'export DEBIAN_FRONTEND=noninteractive; apt-get update -q &&
		apt-get install -yq git nasm bc autoconf automake texinfo flex bison
		gawk build-essential unzip wget zip less zlib1g-dev libzstd-dev
		xorriso libtool python3 cpio u-boot-tools dash
		libisl-dev mtools' >/dev/null
fi

# sources: RenkuOS at a pinned commit, Haiku buildtools
ctr "set -e; mkdir -p /root/rmos && cd /root/rmos
	[ -d haiku ] || git clone -q $RENKU_SOURCE haiku
	[ -d buildtools ] || git clone -q https://github.com/haiku/buildtools.git buildtools
	cd buildtools && git checkout -q $BUILDTOOLS_COMMIT
	cd ../haiku && git reset -q --hard && git clean -qfd -e data/renkumobile
	git checkout -q $RENKU_COMMIT"

# patches, then the overlay (new files: m1n1 platform, AIC, bootramdisk,
# RenkuMobileLauncher), then the SSH key
for p in "$HERE"/patches/*.patch; do
	echo "apply $(basename "$p")"
	ctr 'cd /root/rmos/haiku && git apply --whitespace=nowarn' < "$p"
done
(cd "$HERE" && COPYFILE_DISABLE=1 tar czf - src headers data) \
	| ctr 'tar xzf - -C /root/rmos/haiku --no-same-owner'
ctr 'mkdir -p /root/rmos/haiku/data/renkumobile && cat > /root/rmos/haiku/data/renkumobile/authorized_keys' < "$key"
ctr 'rm -rf /root/rmos/firmware'
wifi=
if [ -f "$HERE/firmware/brcm/brcmfmac4357-pcie.bin" ]; then
	(cd "$HERE/firmware" && COPYFILE_DISABLE=1 tar czf - brcm) \
		| ctr 'mkdir -p /root/rmos/firmware && tar xzf - -C /root/rmos/firmware --no-same-owner'
	wifi=1
fi
touch=
if [ -f "$HERE/firmware/multitouch/d221.rmtf" ]; then
	(cd "$HERE/firmware" && COPYFILE_DISABLE=1 tar czf - multitouch) \
		| ctr 'mkdir -p /root/rmos/firmware && tar xzf - -C /root/rmos/firmware --no-same-owner'
	touch=1
fi
radio=
RWORLDRADIO=${RWORLDRADIO:-$HERE/local/rworldradio}
if [ -z "${NO_RADIO:-}" ] && [ ! -d "$RWORLDRADIO" ]; then
	echo "cloning rworldradio"
	git clone -q --depth 1 --filter=blob:none --sparse \
		https://github.com/rainygirl/rworldradio.git "$RWORLDRADIO"
	git -C "$RWORLDRADIO" sparse-checkout set renkumobileos shared/data
fi
ctr 'rm -rf /root/rmos/rworldradio'
radio_bin=
for edition in renkumobileos renkuos; do
	if [ -x "$RWORLDRADIO/$edition/dist/arm64/rworldradio" ]; then
		radio_bin=$edition/dist/arm64/rworldradio
		break
	fi
done
if [ -n "$radio_bin" ]; then
	(cd "$RWORLDRADIO" && COPYFILE_DISABLE=1 tar czf - \
			"$radio_bin" shared/data) \
		| ctr "mkdir -p /root/rmos/rworldradio && cd /root/rmos/rworldradio && tar xzf - --no-same-owner && mkdir apps && cp $radio_bin apps/RWorldRadio"
	radio=1
fi

# renku_supplicant (Wi-Fi joins, see src/bin/renkumobile) starts with the
# session; the network to join comes from a local file only
ctr 'rm -rf /root/rmos/renku-settings && mkdir -p /root/rmos/renku-settings/launch /root/rmos/renku-settings/network /root/rmos/renku-settings/drivers'
# the Wi-Fi driver only touches the hardware when this says so (see
# brcmfmac/driver.cpp)
printf 'enabled true\n' | ctr 'cat > /root/rmos/renku-settings/drivers/brcmfmac_apple'
# CPU clocks: states 1 to 3 (see arch_cpufreq_apple.cpp)
printf 'enabled true\nmax_state 3\n' | ctr 'cat > /root/rmos/renku-settings/drivers/apple_dvfs'
printf 'job x-vnd.malinen-wpa_supplicant {\n\tlaunch /boot/system/non-packaged/bin/renku_supplicant\n}\n' \
	| ctr 'cat > /root/rmos/renku-settings/launch/renku_supplicant'
# the side volume buttons (src/bin/renkumobile/volumekeys.cpp)
printf 'job x-vnd.renku-volumekeys {\n\tlaunch /boot/system/non-packaged/bin/volumekeys\n}\n' \
	| ctr 'cat > /root/rmos/renku-settings/launch/volumekeys'
wifiNetwork=
WIFI_CONF=${WIFI_CONF:-$HERE/local/wifi.conf}
if [ -f "$WIFI_CONF" ]; then
	WIFI_SSID= WIFI_PASSWORD=
	. "$WIFI_CONF"
	if [ -n "$WIFI_SSID" ]; then
		esc() { printf '%s' "$1" | sed 's/[\\"]/\\&/g'; }
		printf 'network {\n\tname "%s"\n\tpassword "%s"\n}\n' \
			"$(esc "$WIFI_SSID")" "$(esc "$WIFI_PASSWORD")" \
			| ctr 'umask 077; cat > /root/rmos/renku-settings/network/wireless_networks'
		wifiNetwork=1
	fi
fi

# the packages, into generated.arm64/download, once
ctr "set -e; mkdir -p /root/rmos/generated.arm64
	[ -f /root/rmos/.packages-$PACKAGES_SHA256 ] && exit 0
	echo 'downloading packages'
	wget -q -O /root/rmos/packages.tar '$PACKAGES_URL'
	echo '$PACKAGES_SHA256  /root/rmos/packages.tar' | sha256sum -c --quiet
	tar xf /root/rmos/packages.tar -C /root/rmos/generated.arm64 --no-same-owner
	rm /root/rmos/packages.tar
	touch /root/rmos/.packages-$PACKAGES_SHA256"

# configure once (builds the arm64 cross compiler), then the image
ctr "set -e; cd /root/rmos; mkdir -p generated.arm64; cd generated.arm64
	[ -f build/BuildConfig ] || ../haiku/configure -j$JOBS \
		--cross-tools-source ../buildtools --build-cross-tools arm64
	echo 'RENKU_MOBILE = 1 ;' > UserBuildConfig
	# system/bin is a packagefs view: loose files go to non-packaged
	echo 'AddFilesToHaikuImage system non-packaged bin : renku_supplicant ;' >> UserBuildConfig
	echo 'CopyDirectoryToHaikuImage home config settings kernel : /root/rmos/renku-settings/drivers : drivers ;' >> UserBuildConfig
	echo 'CopyDirectoryToHaikuImage home config settings : /root/rmos/renku-settings/launch : launch ;' >> UserBuildConfig
	# the phone speaker is the default audio output (bt_a2dp moves the
	# mixer to Bluetooth while it streams)
	echo 'CopyDirectoryToHaikuImage home config settings : /root/rmos/haiku/data/renkumobile/settings/Media : Media ;' >> UserBuildConfig
	# the default wallpaper (NASA/ESA/CSA Webb, CC BY 4.0: credit in CREDITS)
	echo 'CopyDirectoryToHaikuImage system non-packaged data : /root/rmos/haiku/data/renkumobile/backgrounds : backgrounds ;' >> UserBuildConfig
	if [ -n \"$wifiNetwork\" ]; then
		echo 'local renkuWifi = <renku-settings>wireless_networks ;' >> UserBuildConfig
		echo 'SEARCH on \$(renkuWifi) = /root/rmos/renku-settings/network ;' >> UserBuildConfig
		echo 'AddFilesToHaikuImage system settings network : \$(renkuWifi) ;' >> UserBuildConfig
	fi
	# touch screen driver, and the bring-up tools (root only)
	echo 'AddFilesToHaikuImage system non-packaged add-ons kernel drivers bin : apple_touch apple_speaker rmos_mmio ;' >> UserBuildConfig
	echo 'AddSymlinkToHaikuImage system non-packaged add-ons kernel drivers dev input : ../../bin/apple_touch ;' >> UserBuildConfig
	echo 'AddSymlinkToHaikuImage system non-packaged add-ons kernel drivers dev misc : ../../bin/rmos_mmio ;' >> UserBuildConfig
	echo 'AddSymlinkToHaikuImage system non-packaged add-ons kernel drivers dev audio hmulti : ../../../bin/apple_speaker ;' >> UserBuildConfig
	echo 'AddFilesToHaikuImage system non-packaged bin : physmem fbthumb dvfsctl touchprobe tabletdump volumekeys ;' >> UserBuildConfig
	echo 'AddFilesToHaikuImage system non-packaged add-ons input_server devices : <input>renku_keyboard ;' >> UserBuildConfig
	echo 'AddFilesToHaikuImage system non-packaged add-ons input_server filters : <filter>renku_gestures ;' >> UserBuildConfig
	if [ -n \"$radio\" ]; then
		echo 'CopyDirectoryToHaikuImage system non-packaged : /root/rmos/rworldradio/apps : apps ;' >> UserBuildConfig
		echo 'CopyDirectoryToHaikuImage home config non-packaged data : /root/rmos/rworldradio/shared/data : RWorldRadio ;' >> UserBuildConfig
	fi
	if [ -n \"$touch\" ]; then
		echo 'CopyDirectoryToHaikuImage system non-packaged data firmware : /root/rmos/firmware/multitouch : multitouch ;' >> UserBuildConfig
	fi
	if [ -d /root/rmos/firmware/brcm ]; then
		echo 'CopyDirectoryToHaikuImage system non-packaged data firmware : /root/rmos/firmware/brcm : brcm ;' >> UserBuildConfig
	fi
	# the HaikuPorts repository index is built from download/ (the arm64
	# package list names packages the HaikuPorts server does not have)
	export HAIKU_NO_DOWNLOADS=1
	J=\$(ls ../buildtools/jam/bin.*/jam 2>/dev/null || true)
	[ -n \"\$J\" ] || { make -C ../buildtools/jam >/dev/null; J=\$(ls ../buildtools/jam/bin.*/jam); }
	\$J -q -j$JOBS haiku_loader.m1n1 haiku-boot-cd
	\$J -q -j$JOBS @minimum-anyboot
	gzip -9n -c haiku-minimum-anyboot.iso > /root/rmos/renku.img.gz"

docker cp "$CONTAINER":/root/rmos/generated.arm64/objects/haiku/arm64/release/system/boot/m1n1/haiku_loader.m1n1 "$OUT"/
docker cp "$CONTAINER":/root/rmos/generated.arm64/haiku-minimum-anyboot.iso "$OUT"/rmos-live.iso
docker cp "$CONTAINER":/root/rmos/renku.img.gz "$OUT"/
if [ -n "$wifi" ]; then touch "$OUT/.wifi"; else rm -f "$OUT/.wifi"; fi
if [ -n "$touch" ]; then touch "$OUT/.touch"; else rm -f "$OUT/.touch"; fi
ls -l "$OUT"
