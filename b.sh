 rm -rf ./build && clear
west build -p always -b esp32_devkitc/esp32/procpu
west flash --erase
west espressif monitor