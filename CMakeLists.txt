cmake_minimum_required(VERSION 3.20.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(ml307r_modem_ppp_sample)

zephyr_include_directories(drivers)

target_sources(app PRIVATE
  src/main.c
  src/ml307r_at.c
)

add_subdirectory(drivers)
