# ML307R modem PPP driver sample

这个工程现在是“驱动样板”结构，不再把全部逻辑堆在 `main.c`：

- `drivers/ml307r/ml307r_driver.c`：驱动实现（GPIO 上电时序、AT 脚本、PPP attach、重连状态机）
- `drivers/ml307r/ml307r_driver.h`：驱动对上层导出的 API（按驱动子目录内聚）
- `drivers/CMakeLists.txt` + `drivers/ml307r/CMakeLists.txt`：分层构建入口（可通过 `-DML307R_DRIVER_IMPL=<name>` 切换实现）
- `src/main.c`：应用层示例（启动驱动、等待网络、做 socket 探针）

驱动入口已按 Zephyr 4.4.1 设备模型实现：

- 使用 devicetree `compatible = "tsingson,ml307r-ppp"`
- 使用 `DEVICE_DT_INST_DEFINE()` 完成设备实例注册
- 应用通过 `DEVICE_DT_GET_ONE(tsingson_ml307r_ppp)` 获取驱动设备

## 目标板

- ESP32 DevKitC (`esp32_devkitc/esp32/procpu`)

## 构建

```bash
west build -b esp32_devkitc/esp32/procpu -d build
```

## 严格规范与约定（Zephyr 4.4.1）

### 1. net 驱动实现约定（`drivers/ml307r/`）

1. 驱动必须以 **Zephyr 设备模型**注册：`DT_DRV_COMPAT` + `DEVICE_DT_INST_DEFINE(...)`。  
2. 驱动实例配置必须来自 `devicetree` 属性（`uart/power-gpios/reset-gpios`），不要在 C 里写死节点名。  
3. 应用层只通过设备句柄调用驱动接口（`ml307r_driver_start/wait_ready/log_status`），不直接操作 `modem_chat/modem_ppp`。  
4. `main.c` 只能做业务流程（等待网络、socket 通信），不应回填驱动细节。

### 2. DTS 与 binding 约定

1. binding 放在 `dts/bindings/net/tsingson,ml307r-ppp.yaml`，`compatible` 必须与驱动 `DT_DRV_COMPAT` 对齐。  
2. overlay 中驱动节点使用：
   - `compatible = "tsingson,ml307r-ppp"`
   - `uart = <&uartX>`
   - `power-gpios/reset-gpios`（可选或必选取决于硬件）  
3. `chosen { zephyr,ppp-uart = &uartX; }` 必须与实际 PPP UART 一致，否则 PPP 底层不会按预期工作。  
4. 不依赖固定 alias（如 `ml307r-uart`）做驱动定位；驱动应靠 `compatible` 实例匹配。

### 3. 目录与构建约定

1. 驱动文件按子目录内聚：`drivers/ml307r/*.c/*.h`。  
2. `drivers/CMakeLists.txt` 只做分发，具体实现选择在 `drivers/ml307r/CMakeLists.txt`。  
3. 如需切换实现，通过 `-DML307R_DRIVER_IMPL=<name>`，不改 `app` 的 `target_sources`。

## 必须避免的错误

1. **把驱动逻辑写回 `src/main.c`**：会失去可复用性和可替换性。  
2. **硬编码 devicetree alias/节点名**：改 overlay 名称会直接失效。  
3. **重试时每轮强制 power cycle**：会打断附着/驻网，导致“同网络但一直拨号失败”。  
4. **`compatible` / `DT_DRV_COMPAT` / binding 文件不一致**：驱动不会实例化或实例化错误。  
5. **overlay UART 与 `zephyr,ppp-uart` 不一致**：AT 通路与 PPP 通路错配。  
6. **业务层直接依赖 modem 私有细节**：后续更换 4G 模组时业务代码改动会扩大。

## 换 4G 芯片时的最小改动目标

1. 保持 `src/main.c` 不变（继续用驱动 API + BSD socket）。  
2. 新增 `drivers/<new_modem>/` 实现，并在该子目录 CMake 中切换实现源。  
3. 改对应 binding/overlay 属性，不动业务 TCP 代码。  
