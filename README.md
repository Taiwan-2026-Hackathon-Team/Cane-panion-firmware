# Cane-panion firmware

Zephyr RTOS firmware for the Cane-panion smart cane, targeting the
**Waveshare ESP32-S3-A/SIM7670X-4G** board.

**This branch is stripped back to the camera alone.** Obstacle alert, fall
detection, SOS reporting, telemetry, device auth and GNSS have all been removed
from the build so the camera can be got right on its own; the peripherals go
back one at a time from here. None of that work is lost — it is in git history
(`git show ceaecfd:app/src/fall_detection.c` and friends), and the wiring,
pin budget and bring-up notes below are kept for exactly that reason.

The camera has to leave room for what comes back, so internal RAM is a first-
class constraint, not an afterthought: frame and WiFi buffers live in external
PSRAM and internal DRAM sits at ~83%, not the 97% that squeezing the camera
alone would allow.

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

*(everything below except the camera is currently **not in the build** — the
state recorded is from before it was removed)*

| Peripheral | State |
| --- | --- |
| MPU-6050 | ✅ verified — 171 samples, 0 errors, magnitude 9.344 m/s² (gravity), stdev 0.060 |
| HC-SR04P sonar | ✅ verified — 171/171 valid readings, 49.3 cm ± 0.2 against a fixed target |
| Buzzer | ✅ verified — audible, beep rate rises with proximity |
| GNSS (via modem AT) | ✅ verified — fix in 35 s, 8 satellites, HDOP 1.0 |
| Fall detection | ✅ verified — free-fall → impact → motionless → SOS on a drop test |
| Camera (OV5640) | ✅ verified — 160x120 RGB565, sensor captures 43 fps, ~3-10 fps delivered (link-limited, see below). Internal DRAM 87%, system heap ~19 kB free |
| SOS → server | ⏳ built and compiling; never run. Needs the board, a server instance and a registered device UUID |
| GNSS driver | ⏳ modem never replies to any AT command over uart1 (GPIO17/18) -- power/wiring not yet resolved. Coordinate format and no-fix behaviour confirmed against the real SIM767XX AT manual |
| Mic / speaker | ⏳ pins allocated, nothing wired or coded yet |

The IMU reads about 4.8% below true gravity (9.344 vs 9.807 m/s²). That is an
uncalibrated scale error, not a wiring fault — worth correcting eventually,
since the fall-detection thresholds are expressed in g.

### Camera

The camera is a **OV5640 at SCCB address 0x3c** — *not* the OV2640 at 0x30 that
Waveshare's example code and most ESP32 tutorials assume. Nothing answers at
0x30; verify with the bus scan the app prints at boot.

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
./tools/camera.sh          # build + flash, then open the viewer
./tools/camera.sh -n       # skip build/flash, just reset and view
./tools/camera.sh -h       # all options
```

It picks the serial port, waits for the board's DHCP lease, and starts the
viewer on whatever IP it reports — no need to copy an address by hand. The
bus-scan and camera lines are echoed while it waits, so a wiring fault shows up
there instead of as a viewer window that never draws. By hand:

```sh
west build -b esp32s3_devkitc/esp32s3/procpu app -d build
west flash -d build
west espressif monitor          # read the "Got IPv4 address" line
python3 tools/cam_view.py <board-ip>
```

#### How the stream works, and where the frames actually go

The sensor is not, and never was, the bottleneck. It captures **43 fps** at
160x120 RGB565 and the console prints that alongside the send rate every five
seconds, which is the whole diagnosis in one line: if `captured` is low the
sensor or XCLK is at fault, if `captured` is high and `sent` is low it is the
network.

Three things were wrong, and they had to be fixed in order:

1. **Capture and transmit took turns.** One thread grabbed a frame, sent it,
   then grabbed the next, so the sensor idled through every send. There are now
   two threads and three buffers — the capture thread owns every call into the
   video driver, main owns the socket, and buffers pass between them on two
   queues. Three buffers is the floor: the ESP32 DVP driver stops its DMA
   permanently if a frame ever completes with no free buffer queued, so exactly
   one buffer is ever allowed outside the driver.
2. **TCP.** Frames are 38 kB against a 4 kB send window, which turned each one
   into ten stop-and-wait round trips against the laptop's ACKs and capped the
   stream at ~5 fps. Streaming is now **UDP on port 5000**: the viewer announces
   itself with any packet and repeats once a second, and the board streams to
   whoever spoke last. A lost slice costs one frame, which is the right trade
   for a viewfinder. This alone took the board from 5 to 33-38 fps sent.
3. **RAM.** At that rate the WiFi driver could not get TX buffers out of the
   64 kB system heap and logged `esp32_wifi_adapter: memory allocation failed`
   by the thousand while silently dropping most of the stream. Fixed by
   declaring the 8 MB octal PSRAM the module actually has (the board target
   assumes none) and moving the WiFi and net pools into it, with static rather
   than malloc'd TX buffers. Internal DRAM fell from 93% to 83%.

A frame is larger than a datagram, so it goes out as ~28 slices, each carrying
the full descriptor (`"CAMU" | frame | w | h | fourcc | offset | total | len`)
so the viewer can reassemble without having seen any particular earlier packet.

**Two things that sound like improvements and measurably are not.** Spacing the
slices out to be gentle on the radio dropped delivery from 5.1 to 1.4 fps —
802.11 aggregates consecutive packets into one AMPDU and a gap defeats it, so
the burst is what makes it efficient. Widening the aggregation window to the
9-12 Espressif suggest was worse again. Both are reverted; don't re-add them
without measuring.

**The send rate tunes itself, and the loop is the interesting part.** Delivery
is capped by the radio, not the firmware — the board hands over ~400 slices/s
with *zero* refused by the driver, and between 22% and 78% of them arrive
depending on the minute. No fixed rate is right for a link that moves that
much, so the viewer reports what it actually received once a second
(`"CAMR" | slices | frames`, riding on the keepalive) and the board hill-climbs
its send rate on that.

It climbs on **whole frames delivered per second**, deliberately not on
delivery ratio, because the two disagree and the ratio is the wrong master. A
first version optimised the ratio, backed off to 3 fps, achieved a healthy 81%
success rate — and delivered 2.4 fps, worse than the fixed 15 fps it replaced.
Losses here behave like a roughly fixed per-packet probability rather than a
cliff at some rate, so pushing harder keeps winning until it stops. Measured
end to end: **1.3 fps originally → 5.8-10.7 fps now**, settling around 17-21
fps sent. Two details that matter if you touch this:

- Compare each report with the **previous** one, not an all-time best. A
  high-water mark never decays, so one lucky second makes every later sample
  look like a regression and the rate oscillates instead of settling.
- **Reset the controller when a viewer connects.** Inheriting state from the
  previous viewer measured 1.04 fps against 10.7 on a clean start.

Slices also go out **interleaved** (every 4th, in 4 passes) rather than in
address order. Same packets, same timing, so aggregation is unaffected — but
the survivors spread evenly over the picture instead of landing in one
contiguous band, which is the difference between an image that refreshes as a
whole and one that visibly wipes top to bottom. The viewer paints slices into
a persistent canvas as they land rather than discarding any frame with a hole
in it, so a lost slice is a stale patch, not a missing frame.

**Do not move the frame buffers to PSRAM.** Tried and reverted, and worth
knowing why before someone tries it again for the 120 kB it appears to save.
`VIDEO_BUFFER_USE_SHARED_MULTI_HEAP` + `VIDEO_BUFFER_SMH_ATTRIBUTE=2`
(`SMH_REG_ATTR_EXTERNAL`) does take internal DRAM from 83% to 60% and costs
nothing measurable in frame rate — but GDMA writes external RAM behind the
CPU's cache, and the picture becomes rainbow noise. What makes this dangerous
is that **every counter stays perfectly healthy**: 43 fps captured, slices
sent and delivered, no errors anywhere. Only the image is wrong.

Adding `sys_cache_data_invd_range()` after each dequeue looked like the fix
and passed a short sample cleanly — then broke again under sustained viewing.
So it masks the problem rather than solving it, and the buffers stay in
internal DRAM.

Two lessons worth keeping. **Never judge this pipeline by its counters**;
check an actual frame. `tools/` has no automated check for this, but the
roughness heuristic used to verify the revert is easy to recreate: mean
absolute difference between horizontally adjacent pixels, which sits at
1.4-1.6 on a real scene and an order of magnitude higher on noise. A clean
60-second run is 195 frames with zero above threshold.

**Where the remaining headroom is.** The sensor gives 43 fps and the link
carries about a tenth of that, so it is all bytes-per-frame from here. The
ESP32-S3 is **2.4 GHz only** — there is no 5 GHz to escape to, so a clearer
channel or a closer AP is the free option. In the firmware, the big one is the
OV5640's JPEG output (~10x fewer bytes), which needs work in Zephyr's driver:
only RGB565 is exposed over DVP today, and the ESP32 DVP driver would need to
handle variable-length frames. Halving to 8 bits per pixel (grayscale, or
RGB332 to keep coarse colour) is the cheap version of the same idea.

The viewer uses tkinter when it is available and otherwise serves a page on
`http://127.0.0.1:8080` and opens a browser. Homebrew's python3 is built
without `_tkinter`, so the browser backend is what runs on this machine —
`--web` forces it, `--port N` moves it. Either backend shows the same stream.

**The ESP32 DVP driver stops for good if it ever runs out of buffers.** In
`video_esp32_dma_rx_done()` a frame completing with nothing queued logs
`Frame dropped. No buffer available` and returns *without reloading the DMA*,
and a later `video_enqueue()` does not revive it. Three consequences shaped
`app/src/main.c`, and any future streaming code needs the same defences:

- capture runs continuously from boot and simply drops frames while nobody is
  watching, so there is no dead pipeline to rebuild when a viewer connects.
  (This replaced an earlier "start capture on connect" arrangement; the point
  is that the DMA must never be left stopped, not when it is started)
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
`app/boards/esp32s3_devkitc_esp32s3_procpu.overlay`: the `ovti,ov5640`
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

All five audio/button pins were re-audited against the schematic with the
camera fitted — every occurrence of each net label opened, not just the header
and the module symbol. None collides with the camera, and every hit is
accounted for. Three caveats came out of it:

- **GPIO5/6 are the microSD socket's CLK and D0.** Their pull-ups R39/R41 are
  NC, so the pins are electrically clean — but **do not insert a card**, it
  would load the shared I2S clocks. No loss: the slot is already unusable
  because its chip-select is GPIO46, which the camera takes as PCLK.
- **GPIO19/20 reach the USB mux U12 through 0 Ω links R56/R57** (nets
  UUSB2_N/UUSB2_P). That is the removable-jumper pattern, not the hardwired
  one that made GPIO40/45 unusable — if the mux disturbs audio, lift R56/R57.
- **GPIO0 is in the auto-program circuit**, not just the BOOT button: Q7 pulls
  it low from the bridge's RTS/DTR, alongside a 4.7 kΩ pull-up (R17) and a
  100 nF debounce cap (C51). Usable as push-to-talk, but a serial host
  toggling RTS/DTR is indistinguishable from a press — debounce it and ignore
  presses for the first second after boot.

None of the audio path is built or tested yet — the `i2s0` node is present but
disabled.

### Reporting a fall to the server

A fall becomes one `FALL_DETECTED` sensor event posted to
`POST /api/v1/firmware/devices/{deviceId}/telemetry`.

**The firmware never creates alerts.** It reports the event and the server
decides — its `newAlertForEvent()` raises the caregiver-visible `FALL` alert
only for `FALL_DETECTED` at `CRITICAL` severity. Those two strings are therefore
hardcoded constants in `sos_report.c`, not parameters: the detector has exactly
one outcome, and any other pair would store the event and silently create no
alert.

Setup before this can work:

1. Register a device with `POST /api/v1/devices` using a logged-in user's token.
2. Put the returned UUID in `CONFIG_CANE_DEVICE_UUID` and the server's LAN
   address in `CONFIG_CANE_API_HOST` (both in `app/prj.conf`). There is no DNS
   resolver in this build, so it must be an IPv4 address.

Activation only issues credentials for a device that already exists, so a
missing row shows up as a 404 rather than as anything more helpful.

Four properties of the delivery path, and why each exists:

- **Events are persisted to flash before the first send attempt**
  (`event_queue.c`, 8 slots in `storage_partition`). A hard impact can brown out
  or reset the board, which is precisely when the report matters most.
- **The activation credential is persisted too** (`device_auth.c`). The server
  stores only a bcrypt hash of it and returns it exactly once, so losing it means
  re-activating the device.
- **Location falls back to a hardcoded point while GNSS is being debugged**
  (`sos_report.c`, `GNSS_FALLBACK_LATITUDE`/`LONGITUDE`). GNSS-over-uart1 has
  never gotten a single reply from the modem, so until that link works, a
  fall report uses `24.987028, 121.542333` instead of omitting location. This
  is a real place (roughly where the board is tested), not a placeholder --
  but it is not the user's actual position either, so it **must** come out
  before this ships. `accuracyMeters` is set to 50000 specifically so it's
  obvious in the data that a reading isn't a genuine fix.
- **Timestamps are derived, not read.** There is no battery-backed RTC, but
  `sentAt` and `recordedAt` are mandatory. `wall_clock.c` learns the time from
  the server's `serverTime` (or from GNSS) and holds it as an offset against
  uptime; events are queued as uptime and converted when sent, so an event that
  happened before the clock was known still gets a correct timestamp.
- **Retries reuse the same identifiers.** Message and event IDs come from a
  persisted boot counter (`ids.c`) rather than being random or time-based,
  because the server's dedupe only recognises a replay if the key matches.

Two dedupe layers cover different failures: the batch `messageId` protects
retries within one boot, and the per-event `eventId` (unique-indexed server-side)
protects a retry that happens after a reset, when the batch has been rebuilt
under a new `messageId`.

Delivery gives up only when the server says the payload is permanently bad
(`4xx`). A `401` triggers re-authentication and one more attempt — expected
behaviour, since the device token lives 15 minutes and a cane can idle for hours.
Transient failures back off 2s, 5s, 15s, 60s, then every 5 minutes.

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

Set these in `app/prj.conf` before flashing:

| Option | Purpose |
| --- | --- |
| `CONFIG_CANE_WIFI_SSID` / `CONFIG_CANE_WIFI_PSK` | network to join |
| `CONFIG_CANE_CAM_TARGET_FPS` | frames per second put on the wire (default 15). The sensor runs at 43 regardless; this caps only how many are transmitted |
| `CONFIG_CANE_CAM_QQVGA` / `CONFIG_CANE_CAM_QVGA` | 160x120 (default) or 320x240 |
