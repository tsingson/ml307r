# ML307R modem_ppp Zephyr sample

这是一个按 Zephyr 4.4.1 `modem_ppp` 方式组织的样板工程：

- `modem_backend_uart` 负责 UART pipe
- `modem_chat` 负责 AT 握手
- `modem_ppp` 负责 PPP 网络设备
- `app.overlay` 只负责板级 UART / GPIO 资源

## 板级资源

- `usart2` 作为 ML307R UART
- `PA4` 作为 power key
- `PA5` 作为 reset
- `usart1` 保留给 console

## 构建

```bash
west build -p always -b stm32f103_mini
