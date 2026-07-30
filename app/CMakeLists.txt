cmake_minimum_required(VERSION 3.20.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(cane_panion)

target_sources(app PRIVATE
  src/main.c
  src/fall_detection.c
  src/wifi_net.c
  src/sos_report.c
  src/obstacle_alert.c
  src/device_auth.c
  src/event_queue.c
  src/gnss.c
  src/http_client.c
  src/ids.c
  src/jsonlite.c
  src/telemetry.c
  src/wall_clock.c
)
