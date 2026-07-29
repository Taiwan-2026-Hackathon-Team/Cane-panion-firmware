cmake_minimum_required(VERSION 3.20.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(cane_camtest)

target_sources(app PRIVATE
  src/main.c
  ../app/src/wifi_net.c
)
target_include_directories(app PRIVATE ../app/src)
