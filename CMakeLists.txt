cmake_minimum_required(VERSION 3.20.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(ml307r_modem_ppp_sample)

target_include_directories(app PRIVATE include)

target_sources(app PRIVATE
  src/main.c
  drivers/ml307r_driver.c
)
