#!/usr/bin/env bash
#
# Build, flash and view the camera stream in one go.
#
#   ./tools/camera.sh          build + flash, then open the viewer
#   ./tools/camera.sh -n       skip build/flash, just reset and view
#   ./tools/camera.sh -c       pristine rebuild first
#   ./tools/camera.sh -s       swap RGB565 byte order (if colours look wrong)
#   ./tools/camera.sh -p PORT  force a serial port
#
# The board is an OV5640 at SCCB address 0x3c. If the boot scan reports
# "nothing on the bus at all", the CAM DIP switch on the BACK of the board
# is off -- an unpowered camera clamps the bus and hides the fuel gauge too.

set -euo pipefail

# shellcheck source=tools/_common.sh
source "$(dirname "${BASH_SOURCE[0]}")/_common.sh"

CAM_DIR="$APP_DIR"
BUILD_DIR="$REPO_ROOT/build"

do_flash=true
pristine=""
swap=""

while getopts ":ncsp:h" opt; do
	case "$opt" in
	n) do_flash=false ;;
	c) pristine="--pristine always" ;;
	s) swap="--swap" ;;
	p) CANE_PORT="$OPTARG" ;;
	h)
		sed -n '3,14p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'
		exit 0
		;;
	\?) die "unknown option -$OPTARG (try -h)" ;;
	:) die "-$OPTARG needs an argument" ;;
	esac
done

activate_venv
warn_if_no_credentials
PORT=$(require_port)

if $do_flash; then
	echo "==> building for $BOARD"
	# shellcheck disable=SC2086
	west build -b "$BOARD" $pristine -d "$BUILD_DIR" "$CAM_DIR" $(overlay_args)

	echo "==> flashing via $PORT"
	west flash -d "$BUILD_DIR" --esp-device "$PORT"
fi

# Reset the board and read the console until it reports a DHCP lease. The
# camera and bus-scan lines are echoed so a wiring fault is visible here
# rather than showing up later as a viewer that never draws anything.
echo "==> waiting for the board to join WiFi (up to 60s)"
IP=$(python - "$PORT" <<'PY'
import re, sys, time
import serial

port = sys.argv[1]
s = serial.Serial(port, 115200, timeout=1)
s.setDTR(False)
s.setRTS(True)
time.sleep(0.1)
s.setRTS(False)

deadline = time.time() + 60
while time.time() < deadline:
    raw = s.readline()
    if not raw:
        continue
    line = raw.decode("utf-8", "replace").rstrip()
    if re.search(r"responds|nothing on the bus|Camera OK|not ready|Capture running", line):
        print(line, file=sys.stderr)
    m = re.search(r"Got IPv4 address:\s*([0-9.]+)", line)
    if m:
        print(m.group(1))
        sys.exit(0)

print("timed out waiting for an IPv4 address", file=sys.stderr)
sys.exit(1)
PY
) || die "board never got an IP -- check CONFIG_CANE_WIFI_SSID/PSK in app/prj.conf"

echo "==> board is at $IP, opening viewer"
exec python "$REPO_ROOT/tools/cam_view.py" "$IP" $swap
