#!/usr/bin/env bash
#
# Build and flash the cane firmware to the Waveshare ESP32-S3-A/SIM7670X-4G.
#
#   ./tools/flash.sh          build (incremental) + flash
#   ./tools/flash.sh -m       ... then open the serial monitor
#   ./tools/flash.sh -c       pristine rebuild first
#   ./tools/flash.sh -p PORT  force a serial port
#
# If flashing fails to grab the port: hold BOOT, tap RESET, release BOOT,
# and run it again.

set -euo pipefail

# shellcheck source=tools/_common.sh
source "$(dirname "${BASH_SOURCE[0]}")/_common.sh"

monitor_after=false
pristine=""

while getopts ":mcp:h" opt; do
	case "$opt" in
	m) monitor_after=true ;;
	c) pristine="--pristine always" ;;
	p) CANE_PORT="$OPTARG" ;;
	h)
		sed -n '3,12p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'
		exit 0
		;;
	\?) die "unknown option -$OPTARG (try -h)" ;;
	:) die "-$OPTARG needs an argument" ;;
	esac
done

activate_venv
warn_if_no_credentials
PORT=$(require_port)

echo "==> building for $BOARD"
# shellcheck disable=SC2086
west build -b "$BOARD" $pristine -d "$REPO_ROOT/build" "$APP_DIR" $(overlay_args)

echo "==> flashing via $PORT"
west flash -d "$REPO_ROOT/build" --esp-device "$PORT"

if $monitor_after; then
	echo "==> monitor ($PORT) -- ctrl-] to quit"
	exec west espressif monitor -p "$PORT"
fi
