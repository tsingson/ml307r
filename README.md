# ML307R modem PPP driver sample

这个工程现在是“驱动样板”结构，不再把全部逻辑堆在 `main.c`：

- `drivers/ml307r_driver.c`：驱动实现（GPIO 上电时序、AT 脚本、PPP attach、重连状态机）
- `include/ml307r_driver.h`：驱动对上层导出的 API
- `src/main.c`：应用层示例（启动驱动、等待网络、做 socket 探针）

## 目标板

- ESP32 DevKitC (`esp32_devkitc/esp32/procpu`)

## 构建

```bash
west build -b esp32_devkitc/esp32/procpu -d build
```
