# Cane-panion firmware

Zephyr RTOS firmware for the Cane-panion smart cane, targeting the
**Waveshare ESP32-S3-A/SIM7670X-4G** board. Features:

- **Obstacle alert** — ultrasonic distance sensing with buzzer feedback (`app/src/obstacle_alert.c`)
- **Fall detection** — MPU6050 IMU-based fall detection (`app/src/fall_detection.c`)
- **SOS reporting** — WiFi station + TCP report to a caregiver server (`app/src/sos_report.c`, `app/src/wifi_net.c`)

## Wiring

| Peripheral | Signal | Pin | Header | Position from top |
| --- | --- | --- | --- | --- |
| MPU-6050 (I2C0) | SDA | GPIO1 | right | 10th |
| MPU-6050 (I2C0) | SCL | GPIO2 | right | 8th |
| HC-SR04(P) sonar | TRIG | GPIO3 | right | 12th |
| HC-SR04(P) sonar | ECHO | GPIO4 | **left** | 4th |
| Buzzer (active) | + | GPIO21 | right | 11th |
| Audio I2S0 (not yet driven) | BCK / WS | GPIO5 / GPIO6 | left | 5th / 6th |
| INMP441 mic (not yet driven) | SD in | GPIO19 | right | 13th |
| MAX98357A speaker (not yet driven) | SD out | GPIO20 | right | 14th |
| Push-to-talk (not yet driven) | button | GPIO0 | right | 15th (BOOT button) |

> **Do not confuse IO4 with IO40.** Sonar ECHO goes to **IO4 — left header,
> 4th pin from the top** (counting down past 3V3, 3V3, GND). **IO40** is a
> different pin on the *other* header, 5th from the top, and it is not usable
> (see below). This one has already cost a debugging session: ECHO on IO40
> still returns readings, but they are noise — values of 400–1700 cm that look
> like data until you notice an HC-SR04 cannot see past ~400 cm. Correctly
> wired to IO4, a fixed target reads steady to within a few millimetres.

Sensors are split across both headers, so check the header column as well as
the pin number. Only sonar ECHO and the mic's SCK/WS are on the left.

3V3 is only on the left header (top two pins); GND is on both. The board is
**rev 2.0** — the right header differs from rev 1.0, which has IO33–IO37 where
rev 2.0 has IO2, IO3, IO19, IO20 and IO0. Waveshare's published pinout diagram
is the rev 1.0 one; check the silkscreen, not the diagram.

### Bring-up status

| Peripheral | State |
| --- | --- |
| MPU-6050 | ✅ verified — 171 samples, 0 errors, magnitude 9.344 m/s² (gravity), stdev 0.060 |
| HC-SR04P sonar | ✅ verified — 171/171 valid readings, 49.3 cm ± 0.2 against a fixed target |
| Buzzer | ✅ verified — audible, beep rate rises with proximity |
| GNSS (via modem AT) | ✅ verified — fix in 35 s, 8 satellites, HDOP 1.0 |
| Fall detection | ✅ verified — free-fall → impact → motionless → SOS on a drop test |
| Camera (OV5640) | ✅ verified — 160x120 RGB565 streamed to the laptop, ~1.3 fps |
| SOS end-to-end | ⏳ server has not yet received a report |
| Mic / speaker | ⏳ pins allocated, nothing wired or coded yet |

The IMU reads about 4.8% below true gravity (9.344 vs 9.807 m/s²). That is an
uncalibrated scale error, not a wiring fault — worth correcting eventually,
since the fall-detection thresholds are expressed in g.

### Camera

The camera is a **OV5640 at SCCB address 0x3c** — *not* the OV2640 at 0x30 that
Waveshare's example code and most ESP32 tutorials assume. Nothing answers at
0x30; verify with the bus scan that `camtest` prints at boot.

**The camera has a hardware power switch.** `CAM`, position 1 of the DIP switch
on the *back* of the board, gates the whole `CV3V3` rail — the sensor's 2V8 and
1V5 regulators and the SCCB pull-ups all hang off it. The board ships with it
already on; leave it there.

An unpowered camera does not politely go quiet — it clamps the shared SCCB bus
low through its ESD diodes, which takes the MAX17048 fuel gauge at 0x36 down
with it. The tell is timing: transfers time out after ~1.5 s instead of NAKing
in ~15 ms, and the scan reports nothing on the bus at all. Read that as "the
CAM switch is off", not "the camera is missing".

To stream to the laptop:

```sh
./tools/camera.sh          # build + flash camtest, then open the viewer
./tools/camera.sh -n       # skip build/flash, just reset and view
./tools/camera.sh -h       # all options
```

It picks the serial port, waits for the board's DHCP lease, and starts the
viewer on whatever IP it reports — no need to copy an address by hand. The
bus-scan and camera lines are echoed while it waits, so a wiring fault shows up
there instead of as a viewer window that never draws. By hand:

```sh
west build -b esp32s3_devkitc/esp32s3/procpu camtest -d build-camtest
west flash -d build-camtest
west espressif monitor          # read the "Got IPv4 address" line
python3 tools/cam_view.py <board-ip>
```

Frames are 160x120 RGB565 over TCP port 5000, about 1 fps — enough to confirm
the sensor works, nowhere near enough for the app. The rate is limited by
pushing raw uncompressed frames; the real client will want the sensor's JPEG
output instead.

The viewer uses tkinter when it is available and otherwise serves a page on
`http://127.0.0.1:8080` and opens a browser. Homebrew's python3 is built
without `_tkinter`, so the browser backend is what runs on this machine —
`--web` forces it, `--port N` moves it. Either backend shows the same stream.

**The ESP32 DVP driver stops for good if it ever runs out of buffers.** In
`video_esp32_dma_rx_done()` a frame completing with nothing queued logs
`Frame dropped. No buffer available` and returns *without reloading the DMA*,
and a later `video_enqueue()` does not revive it. Three consequences shaped
`camtest/src/main.c`, and any future streaming code needs the same defences:

- capture is (re)started when a viewer connects, not at boot — otherwise it
  dies during the seconds spent joining WiFi with nobody draining frames
- each frame is copied out and its buffer requeued *before* the send, so
  network latency never starves the driver
- a `video_dequeue` timeout is treated as "pipeline died", and rebuilt in
  place rather than dropping the viewer

Rebuilding means stop, flush, then **dequeue everything the driver still
holds** before re-enqueueing. Re-enqueueing a buffer that is still linked into
a driver FIFO corrupts the list; the symptom is a second viewer that connects
successfully and then receives nothing at all.

Sends use `zsock_poll(POLLOUT)` before each chunk. `SO_SNDTIMEO` does *not*
bound `zsock_send()` here — a viewer that vanished mid-frame would park the
thread forever, and the board would silently stop accepting connections.

Two devicetree quirks cost time here, both in
`camtest/boards/esp32s3_devkitc_esp32s3_procpu.overlay`: the `ovti,ov5640`
binding requires `remote-endpoint-label` (a string) rather than a
`remote-endpoint` phandle, and the `espressif,esp32-lcd-cam-dvp` node has no
port/endpoint child at all — it takes `source` and `data-width` directly. XCLK
must also be a whole divisor of 160 MHz, so the OV5640's nominal 24 MHz is
unreachable; we run 20 MHz (160/8).

### Pins that are not available

Full reasoning is at the top of
`app/boards/esp32s3_devkitc_esp32s3_procpu.overlay`. The two traps:

- **GPIO7–16, 39, 41, 42, 46 belong to the camera.** Left-header pins IO7–IO14
  are the *same nets* as the camera FPC's data lines Y2–Y9 (connector U13),
  with no series resistors between them — the schematic literally brackets
  those header pins "Camera". Anything wired there fights the image sensor's
  push-pull outputs while it streams. GPIO15/16 are its SCCB bus, shared with
  the MAX17048 battery gauge at 0x36.
- **GPIO40 and GPIO45 are not free either**, despite looking free on the
  silkscreen and on the module symbol. They run to the modem's UART_RI and
  UART_DTR through U14, a TXB0104 level shifter whose output-enable is tied
  permanently active, so it is always driving. Measured driven on hardware.
  GPIO17/18 (RX1/TX1) pass through the same part. A sensor wired to GPIO40
  fights the level shifter and yields noise, not silence.

Before claiming a pin, find *every* place its net label appears in the
schematic — not just the header and the module symbol — and look at each one:

```sh
pdftotext -bbox -f 1 -l 1 ESP32-S3-A-SIM7670X-4G-V2.pdf - | grep 'GPIO40<'
# then render each hit (x,y are PDF points; multiply by 8.33 for 600 dpi):
pdftoppm -r 600 -f 1 -l 1 -png -x <x*8.33> -y <y*8.33> -W 1200 -H 600 \
    ESP32-S3-A-SIM7670X-4G-V2.pdf out
```

Do not just count the hits. A pin normally appears three or four times without
being claimed: twice at the ESP32 module symbol (once as the net label, once as
the module's own pin name), once at the header, and the SIM7670 symbol
separately has pins of its own called GPIO1/2/3 that are unrelated to the
ESP32. Only opening each location shows whether a hit is a real connection.
GPIO40's fourth hit was the U14 level shifter — found only after wiring to it
and getting bad data.

### Diagnosing wiring

`pinsweep/` is a bare GPIO-shell firmware in which no driver claims any pin, so
every header pin can be probed for whether a sensor is physically attached:

```sh
west build -b esp32s3_devkitc/esp32s3/procpu pinsweep -d build-pinsweep
west flash -d build-pinsweep
# then, per pin: gpio conf gpio@60004000 <pin> iu / id, and gpio get
```

Read each pin twice, once with the internal pull-up and once with the pull-down:

- flips with the resistor (1 then 0) → **floating, nothing attached**
- stays high → a pull-up or a powered device is on the pin
- stays low → something is actively driving it

Note GPIO0–31 are on `gpio@60004000`; GPIO32–48 are on `gpio@60004800` at
pin number minus 32 (so GPIO40 is pin 8 there).

### Pin budget

After the camera, the modem and the sensors, exactly five pins remain — GPIO5,
6, 19, 20 and 0 — and all five are allocated above, with nothing spare.

Audio fits only because the mic and speaker share one **full-duplex I2S0**
port: BCK and WS are common to both, so the pair costs four pins rather than
six. Zephyr's ESP32 I2S driver supports this — it calls `i2s_ll_share_bck_ws()`
automatically once both RX and TX are configured — and `i2s0` has both DMA
channels. The ESP32 is I2S master, so BCK/WS are outputs and the RX unit takes
the clocks internally; that is why only `I2S0_O_BCK`/`I2S0_O_WS` are routed.
The cost is that mic and speaker are locked to a common sample rate and frame
size, which is fine for 16 kHz voice.

Two consequences worth knowing:

- Using GPIO19/20 gives up the ESP32's native USB (USB-Serial-JTAG), including
  USB-JTAG debugging. Acceptable only because console and flashing run over the
  separate CH34x bridge.
- GPIO0 carries the push-to-talk button and nothing else. It is a strapping
  pin, so a signal held low there at reset drops the chip into download mode —
  a button, which idles open, is safe; an I2S data line would not be.

Haptics (DRV2605L) are I2C and join the IMU's bus, costing no extra pins.

None of the audio path is built or tested yet — the `i2s0` node is present but
disabled.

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
