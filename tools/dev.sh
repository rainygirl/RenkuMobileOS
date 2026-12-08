#!/bin/bash
# Live update of the RenkuMobileOS home screen on a running phone, no reboot
# and no DFU: rebuilds RenkuMobileLauncher in the build container and swaps it in over
# the USB SSH link (ssh baron@10.42.0.1).
#
#   tools/dev.sh            build and push once
#   tools/dev.sh --watch    push again whenever src/apps/renkushell changes
#
# The build goes to ~/config/non-packaged/apps/RenkuMobileLauncher on the phone; the
# shell job is restarted with launch_roster and /system/RenkuMobileLauncher hands over
# to the pushed build. The phone keeps it until it is rebooted (the
# system runs from RAM).
#
# Env: CONTAINER (renkumobile-builder), BUILDER=user@host for a build
#      container on another machine, PHONE (baron@10.42.0.1)
set -euo pipefail

HERE=$(cd "$(dirname "$0")/.." && pwd)
CONTAINER=${CONTAINER:-renkumobile-builder}
PHONE=${PHONE:-baron@10.42.0.1}
SRC=src/apps/renkushell
DEV=/boot/home/config/non-packaged/apps/RenkuMobileLauncher
OLD=/boot/home/config/non-packaged/apps/RenkuShell
SSHOPT=(-o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null
	-o LogLevel=ERROR -o ConnectTimeout=10)
BIN=$(mktemp -t renkushell.XXXXXX)
trap 'rm -f "$BIN"' EXIT

# BUILDER=user@host runs docker on that host over ssh (its non-interactive
# PATH often lacks Homebrew, so it is added here)
BUILDER=${BUILDER:-}
ctr() {
	if [ -n "$BUILDER" ]; then
		ssh -o BatchMode=yes "$BUILDER" \
			"PATH=/opt/homebrew/bin:/usr/local/bin:\$PATH docker exec -i $CONTAINER bash -c $(printf %q "$1")"
	else
		docker exec -i "$CONTAINER" bash -c "$1"
	fi
}

push() {
	echo "== building RenkuMobileLauncher"
	(cd "$HERE" && COPYFILE_DISABLE=1 tar czf - "$SRC") \
		| ctr 'tar xzf - -C /root/rmos/haiku --no-same-owner'
	ctr 'cd /root/rmos/generated.arm64
		J=$(ls ../buildtools/jam/bin.*/jam /root/*/buildtools/jam/bin.*/jam \
			2>/dev/null | head -1)
		$J -q RenkuMobileLauncher >&2
		cat objects/haiku/arm64/release/apps/renkushell/RenkuMobileLauncher' > "$BIN"
	[ -s "$BIN" ] || { echo "build failed"; return 1; }

	echo "== pushing to $PHONE"
	ssh "${SSHOPT[@]}" "$PHONE" "DEV=$DEV; OLD=$OLD; "'
		mkdir -p "${DEV%/*}"
		cat > "$DEV.new" && chmod +x "$DEV.new" && mv "$DEV.new" "$DEV"
		mimeset -f "$DEV" 2>/dev/null
		# the build of before the rename: /system/RenkuShell would hand over
		# to it
		rm -f "$OLD"
		shell() { ps | while read -r path team rest; do
			case "$path" in *RenkuShell|*RenkuMobileLauncher) echo "$path $team" ;; esac; done; }
		# quit the running shell (launch_daemon would bring it straight back
		# if it were only killed) and any pushed build left over
		launch_roster stop x-vnd.RenkuMobile-Shell 2>/dev/null
		sleep 1
		shell | while read -r path team; do kill -9 "$team"; done
		# /system/RenkuMobileLauncher hands over to $DEV; an image built before the
		# hand-over existed gets $DEV started directly
		launch_roster start x-vnd.RenkuMobile-Shell 2>/dev/null
		sleep 2
		case "$(shell)" in
		*"$DEV"*) ;;
		*)	launch_roster stop x-vnd.RenkuMobile-Shell 2>/dev/null
			sleep 1
			shell | while read -r path team; do kill -9 "$team"; done
			RENKUSHELL_DEV=1 nohup "$DEV" >/dev/null 2>&1 </dev/null &
			sleep 2 ;;
		esac
		shell' < "$BIN"
}

if [ "${1:-}" = "--watch" ]; then
	stamp() { find "$HERE/$SRC" -type f -exec ls -l {} + | cksum; }
	last=
	while true; do
		now=$(stamp)
		if [ "$now" != "$last" ]; then
			push || true
			last=$now
			echo "== watching $SRC (Ctrl-C to stop)"
		fi
		sleep 2
	done
else
	push
fi
