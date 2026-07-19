# Cane-panion firmware

Zephyr RTOS firmware for the Cane-panion smart cane (ESP32-S3). Features:

- **Obstacle alert** — ultrasonic distance sensing with buzzer/LCD feedback (`app/src/obstacle_alert.c`)
- **Fall detection** — MPU6050 IMU-based fall detection (`app/src/fall_detection.c`)
- **SOS reporting** — WiFi station + TCP report to a caregiver server (`app/src/sos_report.c`, `app/src/wifi_net.c`)
- **LCD UI** — ST7789V over the ESP32-S3 LCD_CAM 8080 parallel bus, rendered with LVGL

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

## Build & flash (dev board: ESP32-S3-DevKitC)

```sh
source .venv/bin/activate
west build -b esp32s3_devkitc/esp32s3/procpu app
west flash
```

Console is on the USB-Serial-JTAG port:

```sh
west espressif monitor
```

## Configuration

WiFi credentials and the SOS server endpoint are set in `app/prj.conf`
(`CONFIG_CANE_WIFI_SSID`, `CONFIG_CANE_WIFI_PSK`). Change these to match
your network before flashing.
