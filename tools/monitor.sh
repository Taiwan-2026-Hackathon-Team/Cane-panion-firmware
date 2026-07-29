#!/usr/bin/env bash
#
# Open the serial console on the Waveshare board (UART0 via its CH343
# bridge). Ctrl-] quits.
#
#   ./tools/monitor.sh          auto-detect the port
#   ./tools/monitor.sh -p PORT  force a serial port

set -euo pipefail

# shellcheck source=tools/_common.sh
source "$(dirname "${BASH_SOURCE[0]}")/_common.sh"

while getopts ":p:h" opt; do
	case "$opt" in
	p) CANE_PORT="$OPTARG" ;;
	h)
		sed -n '3,8p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'
		exit 0
		;;
	\?) die "unknown option -$OPTARG (try -h)" ;;
	:) die "-$OPTARG needs an argument" ;;
	esac
done

activate_venv
PORT=$(require_port)

echo "==> monitor ($PORT) -- ctrl-] to quit"
exec west espressif monitor -p "$PORT"
