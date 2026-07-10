#!/usr/bin/env bash
set -euo pipefail

ROOT="$(git rev-parse --show-toplevel)"
cd "$ROOT"

rm -rf build drivers/net dts/bindings/net dts/bindings/modem Kconfig

mkdir -p src dts/bindings/misc

cat > CMakeLists.txt <<'EOF'
cmake_minimum_required(VERSION 3.20.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(ml307r_modem_ppp_sample)

target_sources(app PRIVATE
  src/main.c
)
EOF

cat > prj.conf <<'EOF'
CONFIG_GPIO=y
CONFIG_SERIAL=y
CONFIG_UART_INTERRUPT_DRIVEN=y

CONFIG_NETWORKING=y
CONFIG_NET_DRIVERS=y
CONFIG_NET_L2_PPP=y
CONFIG_NET_PPP=y
CONFIG_NET_IPV4=y
CONFIG_NET_TCP=y
CONFIG_NET_SOCKETS=y

CONFIG_MODEM=y
CONFIG_MODEM_MODULES=y
CONFIG_MODEM_BACKEND_UART=y
CONFIG_MODEM_CHAT=y
CONFIG_MODEM_PPP=y

CONFIG_LOG=y
CONFIG_NET_LOG=y

CONFIG_SYSTEM_WORKQUEUE_STACK_SIZE=4096
CONFIG_MAIN_STACK_SIZE=4096
CONFIG_HEAP_MEM_POOL_SIZE=8192
CONFIG_NET_TX_STACK_SIZE=2048
CONFIG_NET_RX_STACK_SIZE=2048
CONFIG_NET_BUF_TX_COUNT=16
CONFIG_NET_BUF_RX_COUNT=16
EOF

cat > dts/bindings/misc/zephyr,ml307r-control.yaml <<'EOF'
description: ML307R control pins used by the sample application
compatible: "zephyr,ml307r-control"

properties:
  power-gpios:
    type: phandle-array
    required: true
    description: GPIO connected to the modem power key

  reset-gpios:
    type: phandle-array
    required: true
    description: GPIO connected to the modem reset pin
EOF

cat > app.overlay <<'EOF'
/ {
	aliases {
		ml307r-uart = &usart2;
	};

	ml307r_ctrl: ml307r-control {
		compatible = "zephyr,ml307r-control";
		power-gpios = <&gpioa 4 GPIO_ACTIVE_HIGH>;
		reset-gpios = <&gpioa 5 GPIO_ACTIVE_LOW>;
	};
};

&usart2 {
	status = "okay";
	current-speed = <115200>;
	pinctrl-0 = <&usart2_tx_pa2 &usart2_rx_pa3>;
	pinctrl-names = "default";
};
EOF

cat > src/main.c <<'EOF'
#include <errno.h>
#include <string.h>

#include <zephyr/devicetree.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/modem/backend/uart.h>
#include <zephyr/modem/chat.h>
#include <zephyr/modem/ppp.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/socket.h>

LOG_MODULE_REGISTER(ml307r_sample, LOG_LEVEL_INF);

#define ML307R_UART_NODE DT_ALIAS(ml307r_uart)
#define ML307R_CTRL_NODE DT_NODELABEL(ml307r_ctrl)

#if !DT_NODE_EXISTS(ML307R_UART_NODE)
#error "app.overlay must define alias ml307r-uart"
#endif

#if !DT_NODE_EXISTS(ML307R_CTRL_NODE)
#error "app.overlay must define node ml307r_ctrl"
#endif

#define CHAT_RECV_BUF_SIZE 256
#define CHAT_ARGV_SIZE      16
#define UART_RX_BUF_SIZE    512
#define UART_TX_BUF_SIZE    512
#define PPP_INIT_PRIO       80
#define PPP_BUF_SIZE        1600

#define TEST_SERVER_IP      "1.1.1.1"
#define TEST_SERVER_PORT    80
#define RAW_HTTP_GET        "GET / HTTP/1.1\r\nHost: 1.1.1.1\r\nConnection: close\r\n\r\n"

static const struct device *const uart_dev = DEVICE_DT_GET(ML307R_UART_NODE);
static const struct gpio_dt_spec power_gpio = GPIO_DT_SPEC_GET(ML307R_CTRL_NODE, power_gpios);
static const struct gpio_dt_spec reset_gpio = GPIO_DT_SPEC_GET(ML307R_CTRL_NODE, reset_gpios);

static const uint8_t delimiters[] = { '\r', '\n' };

struct ml307r_context {
	struct modem_backend_uart uart_backend;
	struct modem_pipe *uart_pipe;

	struct modem_chat chat;
	uint8_t chat_receive_buf[CHAT_RECV_BUF_SIZE];
	uint8_t *chat_argv_buf[CHAT_ARGV_SIZE];

	uint8_t uart_rx_buf[UART_RX_BUF_SIZE];
	uint8_t uart_tx_buf[UART_TX_BUF_SIZE];

	struct k_work_delayable init_work;
	bool chat_attached;
	bool ppp_attached;
};

static struct ml307r_context ctx;

static void ml307r_init_iface(struct net_if *iface);
static void ml307r_chat_callback(struct modem_chat *chat,
				 enum modem_chat_script_result result,
				 void *user_data);

MODEM_PPP_DEFINE(ml307r_ppp, ml307r_init_iface, PPP_INIT_PRIO, 1500, PPP_BUF_SIZE);

MODEM_CHAT_MATCH_DEFINE(ml307r_ok_match, "OK", "", NULL);
MODEM_CHAT_MATCH_DEFINE(ml307r_connect_match, "CONNECT", "", NULL);
MODEM_CHAT_MATCHES_DEFINE(ml307r_abort_matches,
	MODEM_CHAT_MATCH("ERROR", "", NULL));

MODEM_CHAT_SCRIPT_CMDS_DEFINE(ml307r_connect_cmds,
	MODEM_CHAT_SCRIPT_CMD_RESP("AT", ml307r_ok_match),
	MODEM_CHAT_SCRIPT_CMD_RESP("ATE0", ml307r_ok_match),
	MODEM_CHAT_SCRIPT_CMD_RESP("AT+CGDCONT=1,\"IP\",\"CMNET\"", ml307r_ok_match),
	MODEM_CHAT_SCRIPT_CMD_RESP("ATD*99#", ml307r_connect_match));

MODEM_CHAT_SCRIPT_DEFINE(ml307r_connect_script,
	ml307r_connect_cmds,
	ml307r_abort_matches,
	ml307r_chat_callback,
	30);

static void ml307r_power_cycle(void)
{
	if (reset_gpio.port != NULL) {
		(void)gpio_pin_set_dt(&reset_gpio, 1);
		k_msleep(100);
		(void)gpio_pin_set_dt(&reset_gpio, 0);
	}

	if (power_gpio.port != NULL) {
		(void)gpio_pin_set_dt(&power_gpio, 1);
		k_msleep(2000);
		(void)gpio_pin_set_dt(&power_gpio, 0);
		k_msleep(4000);
	}
}

static void ml307r_start_chat(void)
{
	int ret;

	if (!ctx.chat_attached) {
		ret = modem_chat_attach(&ctx.chat, ctx.uart_pipe);
		if (ret < 0) {
			LOG_ERR("modem_chat_attach failed: %d", ret);
			k_work_reschedule(&ctx.init_work, K_SECONDS(5));
			return;
		}
		ctx.chat_attached = true;
	}

	ret = modem_chat_run_script_async(&ctx.chat, &ml307r_connect_script);
	if (ret < 0) {
		LOG_ERR("modem_chat_run_script_async failed: %d", ret);
		k_work_reschedule(&ctx.init_work, K_SECONDS(5));
	}
}

static void ml307r_init_work_handler(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct ml307r_context *c = CONTAINER_OF(dwork, struct ml307r_context, init_work);
	int ret;

	ARG_UNUSED(c);

	ml307r_power_cycle();

	ret = modem_pipe_open(ctx.uart_pipe, K_SECONDS(1));
	if (ret < 0) {
		LOG_ERR("modem_pipe_open failed: %d", ret);
		k_work_reschedule(&ctx.init_work, K_SECONDS(5));
		return;
	}

	ml307r_start_chat();
}

static void ml307r_init_iface(struct net_if *iface)
{
	net_if_set_default(iface);
	net_if_up(iface);
	net_if_carrier_off(iface);
}

static void ml307r_chat_callback(struct modem_chat *chat,
				 enum modem_chat_script_result result,
				 void *user_data)
{
	struct ml307r_context *c = user_data;
	int ret;

	ARG_UNUSED(chat);

	if (result != MODEM_CHAT_SCRIPT_RESULT_SUCCESS) {
		LOG_ERR("AT negotiation failed, retrying");
		net_if_carrier_off(modem_ppp_get_iface(&ml307r_ppp));
		k_work_reschedule(&c->init_work, K_SECONDS(5));
		return;
	}

	LOG_INF("AT negotiation success, switching to PPP");
	modem_chat_release(&c->chat);
	c->chat_attached = false;

	ret = modem_ppp_attach(&ml307r_ppp, c->uart_pipe);
	if (ret < 0) {
		LOG_ERR("modem_ppp_attach failed: %d", ret);
		k_work_reschedule(&c->init_work, K_SECONDS(5));
		return;
	}

	c->ppp_attached = true;
	net_if_carrier_on(modem_ppp_get_iface(&ml307r_ppp));
}

static void init_gpio(const struct gpio_dt_spec *spec)
{
	if (spec->port != NULL) {
		int ret = gpio_pin_configure_dt(spec, GPIO_OUTPUT_INACTIVE);
		if (ret < 0) {
			LOG_ERR("GPIO configure failed: %d", ret);
		}
	}
}

static void wait_for_network(void)
{
	struct net_if *iface = net_if_get_default();

	if (iface == NULL) {
		LOG_ERR("default net_if not found");
		return;
	}

	while (!net_if_is_up(iface) || !net_if_is_carrier_ok(iface)) {
		k_msleep(200);
	}
}

static void socket_demo(void)
{
	int sock;
	int ret;
	struct sockaddr_in addr = {0};
	char rx_buf[256];

	sock = zsock_socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
	if (sock < 0) {
		LOG_ERR("socket failed: %d", errno);
		return;
	}

	addr.sin_family = AF_INET;
	addr.sin_port = htons(TEST_SERVER_PORT);
	ret = zsock_inet_pton(AF_INET, TEST_SERVER_IP, &addr.sin_addr);
	if (ret <= 0) {
		LOG_ERR("inet_pton failed");
		zsock_close(sock);
		return;
	}

	ret = zsock_connect(sock, (struct sockaddr *)&addr, sizeof(addr));
	if (ret < 0) {
		LOG_ERR("connect failed: %d", errno);
		zsock_close(sock);
		return;
	}

	ret = zsock_send(sock, RAW_HTTP_GET, strlen(RAW_HTTP_GET), 0);
	if (ret < 0) {
		LOG_ERR("send failed: %d", errno);
		zsock_close(sock);
		return;
	}

	while (1) {
		ret = zsock_recv(sock, rx_buf, sizeof(rx_buf) - 1, 0);
		if (ret < 0) {
			LOG_ERR("recv failed: %d", errno);
			break;
		}
		if (ret == 0) {
			LOG_INF("peer closed");
			break;
		}

		rx_buf[ret] = '\0';
		LOG_INF("recv %d bytes:\n%s", ret, rx_buf);
	}

	zsock_close(sock);
}

int main(void)
{
	int ret;

	LOG_INF("ML307R modem_ppp sample");

	if (!device_is_ready(uart_dev)) {
		LOG_ERR("UART device not ready");
		return -ENODEV;
	}

	if (power_gpio.port != NULL && !device_is_ready(power_gpio.port)) {
		LOG_ERR("power GPIO device not ready");
		return -ENODEV;
	}

	if (reset_gpio.port != NULL && !device_is_ready(reset_gpio.port)) {
		LOG_ERR("reset GPIO device not ready");
		return -ENODEV;
	}

	init_gpio(&power_gpio);
	init_gpio(&reset_gpio);

	ctx.uart_pipe = modem_backend_uart_init(&ctx.uart_backend, &(const struct modem_backend_uart_config) {
		.uart = uart_dev,
		.dtr_gpio = NULL,
		.receive_buf = ctx.uart_rx_buf,
		.receive_buf_size = sizeof(ctx.uart_rx_buf),
		.transmit_buf = ctx.uart_tx_buf,
		.transmit_buf_size = sizeof(ctx.uart_tx_buf),
	});

	if (ctx.uart_pipe == NULL) {
		LOG_ERR("modem_backend_uart_init failed");
		return -ENODEV;
	}

	ctx.chat_attached = false;
	ctx.ppp_attached = false;

	k_work_init_delayable(&ctx.init_work, ml307r_init_work_handler);

	ret = modem_chat_init(&ctx.chat, &(const struct modem_chat_config) {
		.user_data = &ctx,
		.receive_buf = ctx.chat_receive_buf,
		.receive_buf_size = sizeof(ctx.chat_receive_buf),
		.delimiter = (uint8_t *)delimiters,
		.delimiter_size = ARRAY_SIZE(delimiters),
		.filter = NULL,
		.filter_size = 0,
		.argv = ctx.chat_argv_buf,
		.argv_size = ARRAY_SIZE(ctx.chat_argv_buf),
		.unsol_matches = modem_chat_empty_matches,
		.unsol_matches_size = 0,
	});

	if (ret < 0) {
		LOG_ERR("modem_chat_init failed: %d", ret);
		return ret;
	}

	ret = modem_ppp_attach(&ml307r_ppp, ctx.uart_pipe);
	if (ret < 0) {
		/* attach happens after CONNECT; this is only to make the symbol visible */
		LOG_DBG("modem_ppp_attach not started yet: %d", ret);
	}

	k_work_reschedule(&ctx.init_work, K_NO_WAIT);

	wait_for_network();
	socket_demo();

	while (1) {
		k_sleep(K_FOREVER);
	}

	return 0;
}
EOF

cat > README.md <<'EOF'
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
