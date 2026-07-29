#!/usr/bin/env bash
# Shared setup for the flash/monitor helpers. Source this, don't run it.

# BASH_SOURCE is unset when this is sourced from zsh; $0 is the sourced path there.
REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]:-$0}")/.." && pwd)"
BOARD="esp32s3_devkitc/esp32s3/procpu"
APP_DIR="$REPO_ROOT/app"

die() {
	echo "error: $*" >&2
	exit 1
}

# esptool has to be on PATH or the ESP32 CMake toolchain fails at configure,
# so the venv is not optional here.
activate_venv() {
	[ -f "$REPO_ROOT/.venv/bin/activate" ] ||
		die "no .venv in $REPO_ROOT -- see README setup steps"
	# shellcheck disable=SC1091
	source "$REPO_ROOT/.venv/bin/activate"
}

# The Waveshare ESP32-S3-A/SIM7670X-4G puts three devices behind one USB-C
# port via an onboard hub: the CH343 UART bridge (what we flash through), the
# SIM7670G modem's CDC ports, and the hub itself. Pick the CH343 by USB
# product name; fall back to excluding the modem's port naming pattern.
detect_port() {
	local port p

	if [ -n "${CANE_PORT:-}" ]; then
		echo "$CANE_PORT"
		return 0
	fi

	port=$(ioreg -l -w 0 2>/dev/null |
		grep -A400 '"USB Product Name" = "USB Single Serial"' |
		grep -m1 '"IOCalloutDevice"' |
		sed -E 's/.*= "([^"]+)".*/\1/')
	if [ -n "$port" ] && [ -e "$port" ]; then
		echo "$port"
		return 0
	fi

	# SIM7670G enumerates as cu.usbmodem0000000000NN -- never the flash port.
	for p in /dev/cu.usbmodem*; do
		[ -e "$p" ] || continue
		case "$p" in
		/dev/cu.usbmodem0000000000*) continue ;;
		esac
		echo "$p"
		return 0
	done

	return 1
}

require_port() {
	local port
	port=$(detect_port) || die "no board found -- check USB, or set CANE_PORT=/dev/cu.xxx"
	echo "$port"
}
