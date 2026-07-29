# Cane-panion firmware

Zephyr RTOS firmware for the Cane-panion smart cane, targeting the
**Waveshare ESP32-S3-A/SIM7670X-4G** board. Features:

- **Obstacle alert** — ultrasonic distance sensing with buzzer feedback (`app/src/obstacle_alert.c`)
- **Fall detection** — MPU6050 IMU-based fall detection (`app/src/fall_detection.c`)
- **SOS reporting** — WiFi station + TCP report to a caregiver server (`app/src/sos_report.c`, `app/src/wifi_net.c`)

## Wiring

| Peripheral | Signal | ESP32-S3 pin |
| --- | --- | --- |
| MPU-6050 (I2C0) | SDA / SCL | GPIO13 / GPIO14 |
| HC-SR04(P) sonar | TRIG / ECHO | GPIO11 / GPIO12 |
| Buzzer (active) | + | GPIO21 |
| INMP441 mic (I2S0, not yet driven) | SCK / WS / SD | GPIO39 / GPIO40 / GPIO41 |

The board is **rev 2.0**. Pins it already owns — and why the plan avoids them —
are documented at the top of
`app/boards/esp32s3_devkitc_esp32s3_procpu.overlay`. Note GPIO15/16 carry the
MAX17048 battery gauge on rev 2.0 (GPIO2/3 on rev 1.0); neither pair is used
here, so the overlay is valid on both revisions.

`tools/sos_server.py` is a small test server that receives SOS reports.

## Repo layout

This repo contains only the application (`app/`) and tools. The Zephyr tree,
HAL modules, build output, and Python venv are workspace artifacts and are not
committed — they are recreated by west (see below).

## Setup

Requires Zephyr **v4.4.1** and the ESP32 toolchain (Zephyr SDK).

```sh
# Create a west workspace with this repo as the application
mkdir cane-panion && cd cane-panion
python3 -m venv .venv && source .venv/bin/activate
pip install west
west init --mr v4.4.1
git clone git@github.com:Taiwan-2026-Hackathon-Team/Cane-panion-firmware.git tmp
mv tmp/app tmp/tools . && rm -rf tmp
west update
pip install -r zephyr/scripts/requirements.txt
west blobs fetch hal_espressif
```

## Build & flash

There is no in-tree Zephyr board definition for the Waveshare board, so the
app builds for the DevKitC target and carries everything board-specific in
`app/boards/`:

```sh
./tools/flash.sh        # build + flash
./tools/flash.sh -m     # ... and open the console afterwards
./tools/monitor.sh      # console only
```

These activate the venv and auto-detect the serial port; `-h` lists the
options. The equivalent by hand:

```sh
source .venv/bin/activate
west build -b esp32s3_devkitc/esp32s3/procpu app
west flash --esp-device /dev/cu.usbmodemXXXX
```

Port detection matters here because the board's onboard USB hub puts three
devices behind the single USB-C port: the CH343 UART bridge (the one to flash
through), the SIM7670G modem's four CDC ports (`cu.usbmodem0000000000NN` —
AT/NMEA/diag, for GNSS later), and the hub itself.

Console is UART0 (GPIO43/44) via the board's onboard CH34x USB-UART bridge —
plug into the USB-C port with the USB switch set to the ESP32:

```sh
west espressif monitor
```

## Configuration

WiFi credentials and the SOS server endpoint are set in `app/prj.conf`
(`CONFIG_CANE_WIFI_SSID`, `CONFIG_CANE_WIFI_PSK`). Change these to match
your network before flashing.
