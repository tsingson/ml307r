# zephyr gps demo

这是一个基于 Zephyr RTOS 的 GPS 示例工程，用于驱动 `Linq N10 / DX-GP21` 模块，并将 NMEA 数据打印到串口。

## 支持的开发板

- `esp32_devkitc/esp32/procpu`
  - 兼容旧别名：`esp32_devkitc_wroom/esp32/procpu`（Zephyr 已提示 deprecated，不建议新项目继续使用）
- `beetle_esp32c6/esp32c6/hpcore`

项目通过 board-specific overlay 自动选择 GPS UART 与 `W` 引脚，因此同一套驱动可同时支持这两块板。

## 接线说明

### ESP32 常规开发板

| GPS 模块 | ESP32 DevKitC |
| --- | --- |
| `W` | `GPIO21` |
| `RX` | `GPIO17` |
| `TX` | `GPIO16` |
| `GND` | `GND` |
| `VCC` | `3.3V` |

### Beetle ESP32-C6

| GPS 模块 | Beetle ESP32-C6 |
| --- | --- |
| `W` | `GPIO21` |
| `RX` | `GPIO4` |
| `TX` | `GPIO5` |
| `GND` | `GND` |
| `VCC` | `3.3V` |

## 构建

```bash
# ESP32 常规开发板（推荐使用 canonical 名称）
west build -p always -b esp32_devkitc/esp32/procpu

# Beetle ESP32-C6
west build -p always -b beetle_esp32c6/esp32c6/hpcore
```

## 烧录与串口监视

```bash
# 默认当前 build 目录
west flash
west espressif monitor

# 推荐显式指定 ESP32-C6 build 目录
west flash -d build-beetle-test
west espressif monitor -d build-beetle-test
```

## ESP32-C6 串口日志说明

- `beetle_esp32c6` overlay 已将 `zephyr,console` / `zephyr,shell-uart` 路由到 `usb_serial`。
- 因此应用 `printk` 日志与 GPS 输出可直接在 `west espressif monitor` 的 USB 口看到。
- `UART1(GPIO4/GPIO5)` 专用于 GPS 模块通信，不再承担控制台日志。
- 若仅看到 ROM/boot 日志而无应用日志，请确认使用的是 `beetle_esp32c6/esp32c6/hpcore` 构建，并执行 `west build -p always ...` 后重新烧录。

## 说明

- `CMakeLists.txt` 已根据 `BOARD` 自动选择对应 overlay。
- `src/main.c`、`src/linq_n10_gps.c`、`src/nmea.c` 是应用入口与 GPS/NMEA 处理核心。
- 如果要切换板子，只需要在 `west build -b ...` 里指定不同的 board。


## boards and layout

esp32-dev-module

![esp32-dev](./dev.png)

esp32-c3 suppermini 

![esp32-c3 suppermini](./c3-suppermini.png)


esp32-c6 beetle

![esp32-c6 beetle](./c6.png)

![gps](./1.png)

![connect 01](./2.png)

![connect 02](./3.png)
