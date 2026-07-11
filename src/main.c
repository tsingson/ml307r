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
#include <zephyr/net/net_mgmt.h>
#include <zephyr/net/ppp.h>
#include <zephyr/net/socket.h>
#include <zephyr/posix/sys/socket.h>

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
#define ML307R_APN          "CMNET"
#define ML307R_DIAL_CMD_PRIMARY "ATD*99***1#"
#define ML307R_DIAL_CMD_ALT     "ATD*99#"
#define ML307R_DIAL_CMD_CGDATA  "AT+CGDATA=\"PPP\",1"

#define NETWORK_READY_TIMEOUT_SEC 180
#define SOCKET_TIMEOUT_SEC         5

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
	uint8_t dial_mode;
};

static struct ml307r_context ctx;

K_SEM_DEFINE(ml307r_link_ready, 0, 1);
static struct net_mgmt_event_callback ml307r_net_cb;

static void ml307r_init_iface(struct net_if *iface);
static void ml307r_chat_callback(struct modem_chat *chat,
				 enum modem_chat_script_result result,
				 void *user_data);
static void ml307r_dial_fail_callback(struct modem_chat *chat, char **argv, uint16_t argc,
				      void *user_data);
static void ml307r_not_attached_callback(struct modem_chat *chat, char **argv, uint16_t argc,
					 void *user_data);
static void ml307r_log_iface_snapshot(struct net_if *iface);
static void ml307r_net_mgmt_event_handler(struct net_mgmt_event_callback *cb,
					  uint64_t event,
					  struct net_if *iface);
static void ml307r_register_net_trace(struct net_if *iface);

MODEM_PPP_DEFINE(ml307r_ppp, ml307r_init_iface, PPP_INIT_PRIO, 1500, PPP_BUF_SIZE);

MODEM_CHAT_MATCH_DEFINE(ml307r_ok_match, "OK", "", NULL);
MODEM_CHAT_MATCH_DEFINE(ml307r_connect_match, "CONNECT", "", NULL);
MODEM_CHAT_MATCH_DEFINE(ml307r_error_match, "ERROR", "", NULL);
static const struct modem_chat_match ml307r_dial_error_partial =
	MODEM_CHAT_MATCH_INITIALIZER("ERROR", "", ml307r_dial_fail_callback, false, true);
static const struct modem_chat_match ml307r_dial_no_carrier_partial =
	MODEM_CHAT_MATCH_INITIALIZER("NO CARRIER", "", ml307r_dial_fail_callback, false, true);
static const struct modem_chat_match ml307r_dial_busy_partial =
	MODEM_CHAT_MATCH_INITIALIZER("BUSY", "", ml307r_dial_fail_callback, false, true);
static const struct modem_chat_match ml307r_dial_no_answer_partial =
	MODEM_CHAT_MATCH_INITIALIZER("NO ANSWER", "", ml307r_dial_fail_callback, false, true);
static const struct modem_chat_match ml307r_cpin_ready_partial =
	MODEM_CHAT_MATCH_INITIALIZER("+CPIN: READY", "", NULL, false, true);
static const struct modem_chat_match ml307r_cgatt_attached_partial =
	MODEM_CHAT_MATCH_INITIALIZER("+CGATT: 1", "", NULL, false, true);
static const struct modem_chat_match ml307r_cgatt_not_attached_partial =
	MODEM_CHAT_MATCH_INITIALIZER("+CGATT: 0", "", ml307r_not_attached_callback, false, true);

MODEM_CHAT_MATCHES_DEFINE(ml307r_resp_cpin_ready,
	ml307r_cpin_ready_partial,
	ml307r_error_match,
	MODEM_CHAT_MATCH("OK", "", NULL));

MODEM_CHAT_MATCHES_DEFINE(ml307r_resp_ok_or_error,
	ml307r_error_match,
	MODEM_CHAT_MATCH("OK", "", NULL));

MODEM_CHAT_MATCHES_DEFINE(ml307r_resp_cgatt_status,
	ml307r_cgatt_attached_partial,
	ml307r_cgatt_not_attached_partial,
	ml307r_error_match,
	MODEM_CHAT_MATCH("OK", "", NULL));

MODEM_CHAT_MATCHES_DEFINE(ml307r_abort_matches,
	MODEM_CHAT_MATCH("NO CARRIER", "", NULL),
	MODEM_CHAT_MATCH("NO DIALTONE", "", NULL),
	MODEM_CHAT_MATCH("BUSY", "", NULL),
	MODEM_CHAT_MATCH("NO ANSWER", "", NULL));

MODEM_CHAT_MATCHES_DEFINE(ml307r_resp_dial,
	ml307r_connect_match,
	ml307r_dial_error_partial,
	ml307r_dial_no_carrier_partial,
	ml307r_dial_busy_partial,
	ml307r_dial_no_answer_partial);

/* Common unsolicited lines seen on ML307R bring-up */
MODEM_CHAT_MATCHES_DEFINE(ml307r_unsol_matches,
	MODEM_CHAT_MATCH("+MATREADY", "", NULL),
	MODEM_CHAT_MATCH("RDY", "", NULL),
	MODEM_CHAT_MATCH("READY", "", NULL),
	MODEM_CHAT_MATCH("+CPIN: READY", "", NULL),
	MODEM_CHAT_MATCH_WILDCARD("+CEREG: ?,?", "", NULL),
	MODEM_CHAT_MATCH_WILDCARD("+CGREG: ?,?", "", NULL));

MODEM_CHAT_SCRIPT_CMDS_DEFINE(ml307r_connect_cmds,
	MODEM_CHAT_SCRIPT_CMD_RESP("AT", ml307r_ok_match),
	MODEM_CHAT_SCRIPT_CMD_RESP_MULT("ATE0", ml307r_resp_ok_or_error),
	MODEM_CHAT_SCRIPT_CMD_RESP_MULT("AT+CPIN?", ml307r_resp_cpin_ready),
	MODEM_CHAT_SCRIPT_CMD_RESP_MULT("AT+CGDCONT=1,\"IP\",\"" ML307R_APN "\"", ml307r_resp_ok_or_error),
	MODEM_CHAT_SCRIPT_CMD_RESP_MULT("AT+CGATT=1", ml307r_resp_ok_or_error),
	MODEM_CHAT_SCRIPT_CMD_RESP_MULT("AT+CGATT?", ml307r_resp_cgatt_status),
	MODEM_CHAT_SCRIPT_CMD_RESP_MULT(ML307R_DIAL_CMD_PRIMARY, ml307r_resp_dial));

MODEM_CHAT_SCRIPT_CMDS_DEFINE(ml307r_connect_cmds_alt,
	MODEM_CHAT_SCRIPT_CMD_RESP("AT", ml307r_ok_match),
	MODEM_CHAT_SCRIPT_CMD_RESP_MULT("ATE0", ml307r_resp_ok_or_error),
	MODEM_CHAT_SCRIPT_CMD_RESP_MULT("AT+CPIN?", ml307r_resp_cpin_ready),
	MODEM_CHAT_SCRIPT_CMD_RESP_MULT("AT+CGDCONT=1,\"IP\",\"" ML307R_APN "\"", ml307r_resp_ok_or_error),
	MODEM_CHAT_SCRIPT_CMD_RESP_MULT("AT+CGATT=1", ml307r_resp_ok_or_error),
	MODEM_CHAT_SCRIPT_CMD_RESP_MULT("AT+CGATT?", ml307r_resp_cgatt_status),
	MODEM_CHAT_SCRIPT_CMD_RESP_MULT(ML307R_DIAL_CMD_ALT, ml307r_resp_dial));

MODEM_CHAT_SCRIPT_CMDS_DEFINE(ml307r_connect_cmds_cgdata,
	MODEM_CHAT_SCRIPT_CMD_RESP("AT", ml307r_ok_match),
	MODEM_CHAT_SCRIPT_CMD_RESP_MULT("ATE0", ml307r_resp_ok_or_error),
	MODEM_CHAT_SCRIPT_CMD_RESP_MULT("AT+CPIN?", ml307r_resp_cpin_ready),
	MODEM_CHAT_SCRIPT_CMD_RESP_MULT("AT+CGDCONT=1,\"IP\",\"" ML307R_APN "\"", ml307r_resp_ok_or_error),
	MODEM_CHAT_SCRIPT_CMD_RESP_MULT("AT+CGATT=1", ml307r_resp_ok_or_error),
	MODEM_CHAT_SCRIPT_CMD_RESP_MULT("AT+CGATT?", ml307r_resp_cgatt_status),
	MODEM_CHAT_SCRIPT_CMD_RESP_MULT(ML307R_DIAL_CMD_CGDATA, ml307r_resp_dial));

MODEM_CHAT_SCRIPT_DEFINE(ml307r_connect_script, ml307r_connect_cmds, ml307r_abort_matches,
			 ml307r_chat_callback, 60);
MODEM_CHAT_SCRIPT_DEFINE(ml307r_connect_script_alt, ml307r_connect_cmds_alt, ml307r_abort_matches,
			 ml307r_chat_callback, 60);
MODEM_CHAT_SCRIPT_DEFINE(ml307r_connect_script_cgdata, ml307r_connect_cmds_cgdata,
			 ml307r_abort_matches, ml307r_chat_callback, 60);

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

static void ml307r_raw_at_probe(void)
{
	static const uint8_t at_cmd[] = "AT\r\n";
	uint8_t buf[64];
	int ret;
	int64_t deadline = k_uptime_get() + 3000;

	ret = modem_pipe_transmit(ctx.uart_pipe, at_cmd, sizeof(at_cmd) - 1);
	if (ret < 0) {
		LOG_ERR("raw AT tx failed: %d", ret);
		return;
	}

	while (k_uptime_get() < deadline) {
		ret = modem_pipe_receive(ctx.uart_pipe, buf, sizeof(buf) - 1);
		if (ret > 0) {
			buf[ret] = '\0';
			LOG_INF("raw AT rx (%d): %s", ret, buf);
			return;
		}
		k_msleep(20);
	}

	LOG_WRN("raw AT probe: no response");
}

static void ml307r_start_chat(void)
{
	int ret;
	const struct modem_chat_script *script;
	const char *dial;

	if (!ctx.chat_attached) {
		ret = modem_chat_attach(&ctx.chat, ctx.uart_pipe);
		if (ret < 0) {
			LOG_ERR("modem_chat_attach failed: %d", ret);
			k_work_reschedule(&ctx.init_work, K_SECONDS(5));
			return;
		}
		ctx.chat_attached = true;
	}

	if (ctx.dial_mode == 0U) {
		script = &ml307r_connect_script;
		dial = ML307R_DIAL_CMD_PRIMARY;
	} else if (ctx.dial_mode == 1U) {
		script = &ml307r_connect_script_alt;
		dial = ML307R_DIAL_CMD_ALT;
	} else {
		script = &ml307r_connect_script_cgdata;
		dial = ML307R_DIAL_CMD_CGDATA;
	}

	LOG_INF("dial script using: %s", dial);

	ret = modem_chat_run_script_async(&ctx.chat, script);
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

	ml307r_raw_at_probe();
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
		c->dial_mode = (c->dial_mode + 1U) % 3U;
		if (result == MODEM_CHAT_SCRIPT_RESULT_TIMEOUT) {
			LOG_ERR("AT negotiation timed out (dial did not reach CONNECT), retrying");
		} else {
			LOG_ERR("AT negotiation aborted by modem (e.g. NO CARRIER/BUSY), retrying");
		}
		net_if_carrier_off(modem_ppp_get_iface(&ml307r_ppp));
		k_work_reschedule(&c->init_work, K_SECONDS(5));
		return;
	}

	LOG_INF("AT negotiation success, switching to PPP");
	modem_chat_release(&c->chat);
	c->chat_attached = false;

	if (!c->ppp_attached) {
		ret = modem_ppp_attach(&ml307r_ppp, c->uart_pipe);
		if (ret < 0) {
			LOG_ERR("modem_ppp_attach failed: %d", ret);
			k_work_reschedule(&c->init_work, K_SECONDS(5));
			return;
		}
		c->ppp_attached = true;
	}

	net_if_carrier_on(modem_ppp_get_iface(&ml307r_ppp));
}

static void ml307r_dial_fail_callback(struct modem_chat *chat, char **argv, uint16_t argc,
				      void *user_data)
{
	struct ml307r_context *c = user_data;
	const char *reason = (argc > 0 && argv[0] != NULL) ? argv[0] : "unknown";
	const char *dial;

	if (c->dial_mode == 0U) {
		dial = ML307R_DIAL_CMD_PRIMARY;
	} else if (c->dial_mode == 1U) {
		dial = ML307R_DIAL_CMD_ALT;
	} else {
		dial = ML307R_DIAL_CMD_CGDATA;
	}

	LOG_ERR("PPP dial failed on %s: %s", dial, reason);
	modem_chat_script_abort(chat);
}

static void ml307r_not_attached_callback(struct modem_chat *chat, char **argv, uint16_t argc,
					 void *user_data)
{
	ARG_UNUSED(argv);
	ARG_UNUSED(argc);
	ARG_UNUSED(user_data);

	LOG_WRN("network not attached yet (+CGATT: 0), retrying");
	modem_chat_script_abort(chat);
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

static void ml307r_log_iface_snapshot(struct net_if *iface)
{
	char ifname[CONFIG_NET_INTERFACE_NAME_LEN] = {0};
	char ipv4[NET_IPV4_ADDR_LEN] = {0};
	char gw[NET_IPV4_ADDR_LEN] = {0};
	struct net_in_addr *addr4;
	struct net_in_addr gw4;

	if (net_if_get_name(iface, ifname, sizeof(ifname)) < 0) {
		snprintk(ifname, sizeof(ifname), "ppp?");
	}

	LOG_INF("iface=%s up=%d carrier=%d",
		ifname, net_if_is_up(iface), net_if_is_carrier_ok(iface));

	addr4 = net_if_ipv4_get_global_addr(iface, NET_ADDR_PREFERRED);
	if (addr4 != NULL && net_addr_ntop(NET_AF_INET, addr4, ipv4, sizeof(ipv4)) != NULL) {
		gw4 = net_if_ipv4_get_gw(iface);
		if (net_addr_ntop(NET_AF_INET, &gw4, gw, sizeof(gw)) == NULL) {
			snprintk(gw, sizeof(gw), "?");
		}
		LOG_INF("ipv4=%s gw=%s", ipv4, gw);
	} else {
		LOG_INF("ipv4 not ready yet");
	}
}

static void ml307r_net_mgmt_event_handler(struct net_mgmt_event_callback *cb,
					  uint64_t event,
					  struct net_if *iface)
{
	ARG_UNUSED(cb);

	if (iface != net_if_get_default()) {
		return;
	}

	if (event == NET_EVENT_IF_UP) {
		LOG_INF("NET_EVENT_IF_UP");
	} else if (event == NET_EVENT_IF_DOWN) {
		LOG_WRN("NET_EVENT_IF_DOWN");
	} else if (event == NET_EVENT_PPP_CARRIER_ON) {
		LOG_INF("NET_EVENT_PPP_CARRIER_ON");
	} else if (event == NET_EVENT_PPP_CARRIER_OFF) {
		LOG_WRN("NET_EVENT_PPP_CARRIER_OFF");
	} else if (event == NET_EVENT_IPV4_ADDR_ADD) {
		LOG_INF("NET_EVENT_IPV4_ADDR_ADD");
		ml307r_log_iface_snapshot(iface);
		k_sem_give(&ml307r_link_ready);
	} else if (event == NET_EVENT_IPV6_ADDR_ADD) {
		LOG_INF("NET_EVENT_IPV6_ADDR_ADD");
	}
}

static void ml307r_register_net_trace(struct net_if *iface)
{
	net_mgmt_init_event_callback(&ml307r_net_cb, ml307r_net_mgmt_event_handler,
				     NET_EVENT_IF_UP |
				     NET_EVENT_IF_DOWN |
				     NET_EVENT_PPP_CARRIER_ON |
				     NET_EVENT_PPP_CARRIER_OFF |
				     NET_EVENT_IPV4_ADDR_ADD |
				     NET_EVENT_IPV6_ADDR_ADD);
	net_mgmt_add_event_callback(&ml307r_net_cb);

	if (net_if_is_up(iface) &&
	    net_if_is_carrier_ok(iface) &&
	    net_if_ipv4_get_global_addr(iface, NET_ADDR_PREFERRED) != NULL) {
		k_sem_give(&ml307r_link_ready);
	}
}

static int wait_for_network(void)
{
	int ret = k_sem_take(&ml307r_link_ready, K_SECONDS(NETWORK_READY_TIMEOUT_SEC));

	if (ret < 0) {
		LOG_ERR("network did not become ready in time");
		return ret;
	}

	return 0;
}

static void socket_demo(void)
{
	int sock;
	int ret;
	struct sockaddr_in addr = {0};
	char rx_buf[256];
	const struct timeval tv = { .tv_sec = SOCKET_TIMEOUT_SEC };

	sock = zsock_socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
	if (sock < 0) {
		LOG_ERR("socket failed: %d", errno);
		return;
	}

	(void)zsock_setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	(void)zsock_setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

	addr.sin_family = AF_INET;
	addr.sin_port = htons(TEST_SERVER_PORT);
	ret = zsock_inet_pton(AF_INET, TEST_SERVER_IP, &addr.sin_addr);
	if (ret <= 0) {
		LOG_ERR("inet_pton failed");
		zsock_close(sock);
		return;
	}

	LOG_INF("PPP probe: connect %s:%d", TEST_SERVER_IP, TEST_SERVER_PORT);
	ret = zsock_connect(sock, (struct sockaddr *)&addr, sizeof(addr));
	if (ret < 0) {
		LOG_ERR("probe connect failed: %d", errno);
		zsock_close(sock);
		return;
	}

	LOG_INF("PPP probe: connected, sending HTTP GET");
	ret = zsock_send(sock, RAW_HTTP_GET, strlen(RAW_HTTP_GET), 0);
	if (ret < 0) {
		LOG_ERR("probe send failed: %d", errno);
		zsock_close(sock);
		return;
	}

	ret = zsock_recv(sock, rx_buf, sizeof(rx_buf) - 1, 0);
	if (ret > 0) {
		rx_buf[ret] = '\0';
		LOG_INF("PPP probe recv %d bytes:\n%s", ret, rx_buf);
	} else {
		LOG_WRN("PPP probe recv failed/timeout: %d errno=%d", ret, errno);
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

	ctx.uart_pipe = modem_backend_uart_init(&ctx.uart_backend,
		&(const struct modem_backend_uart_config) {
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
	ctx.dial_mode = 0U;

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
		.unsol_matches = ml307r_unsol_matches,
		.unsol_matches_size = ARRAY_SIZE(ml307r_unsol_matches),
	});
	if (ret < 0) {
		LOG_ERR("modem_chat_init failed: %d", ret);
		return ret;
	}

	ml307r_register_net_trace(net_if_get_default());
	k_work_reschedule(&ctx.init_work, K_NO_WAIT);

	ret = wait_for_network();
	if (ret < 0) {
		return ret;
	}

	ml307r_log_iface_snapshot(net_if_get_default());
	socket_demo();

	while (1) {
		k_sleep(K_FOREVER);
	}

	return 0;
}
