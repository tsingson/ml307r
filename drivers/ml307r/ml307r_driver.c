#include <errno.h>

#include <zephyr/devicetree.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/modem/backend/uart.h>
#include <zephyr/modem/chat.h>
#include <zephyr/modem/pipe.h>
#include <zephyr/modem/ppp.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/net_mgmt.h>
#include <zephyr/net/ppp.h>

#include "ml307r_driver.h"

LOG_MODULE_REGISTER(ml307r_driver, LOG_LEVEL_INF);

#define DT_DRV_COMPAT tsingson_ml307r_ppp

#if DT_NUM_INST_STATUS_OKAY(DT_DRV_COMPAT) != 1
#error "Sample driver currently supports exactly one tsingson,ml307r-ppp instance"
#endif

#define CHAT_RECV_BUF_SIZE 256
#define CHAT_ARGV_SIZE     16
#define UART_RX_BUF_SIZE   512
#define UART_TX_BUF_SIZE   512
#define PPP_INIT_PRIO      80
#define PPP_BUF_SIZE       1600

#define ML307R_APN              "CMNET"
#define ML307R_DIAL_CMD_PRIMARY "ATD*99***1#"
#define ML307R_DIAL_CMD_ALT     "ATD*99#"
#define ML307R_DIAL_CMD_CGDATA  "AT+CGDATA=\"PPP\",1"

struct ml307r_driver_config
{
    const struct device* uart;
    struct gpio_dt_spec power_gpio;
    struct gpio_dt_spec reset_gpio;
};

struct ml307r_driver_data
{
    const struct device* self;
    struct modem_backend_uart uart_backend;
    struct modem_pipe* uart_pipe;
    struct modem_chat chat;
    uint8_t chat_receive_buf[CHAT_RECV_BUF_SIZE];
    uint8_t* chat_argv_buf[CHAT_ARGV_SIZE];
    uint8_t uart_rx_buf[UART_RX_BUF_SIZE];
    uint8_t uart_tx_buf[UART_TX_BUF_SIZE];
    struct k_work_delayable init_work;
    struct k_sem link_ready;
    struct net_mgmt_event_callback net_cb;
    bool started;
    bool chat_attached;
    bool ppp_attached;
    bool modem_power_cycled;
    uint8_t failure_count;
    uint8_t dial_mode;
    enum ml307r_modem_model model;
};

static struct ml307r_driver_data* active_data;
static const uint8_t delimiters[] = {'\r', '\n'};

static void ml307r_init_iface(struct net_if* iface);
static void ml307r_chat_callback(struct modem_chat* chat, enum modem_chat_script_result result,
                                 void* user_data);
static void ml307r_dial_fail_callback(struct modem_chat* chat, char** argv, uint16_t argc,
                                      void* user_data);
static void ml307r_not_attached_callback(struct modem_chat* chat, char** argv, uint16_t argc,
                                         void* user_data);
static bool ml307r_raw_at_probe(struct ml307r_driver_data* data);
static void ml307r_start_chat(struct ml307r_driver_data* data);
static void ml307r_log_iface_snapshot(struct net_if* iface);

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

MODEM_CHAT_MATCHES_DEFINE(ml307r_resp_cpin_ready, ml307r_cpin_ready_partial, ml307r_error_match,
                          MODEM_CHAT_MATCH("OK", "", NULL));
MODEM_CHAT_MATCHES_DEFINE(ml307r_resp_ok_or_error, ml307r_error_match,
                          MODEM_CHAT_MATCH("OK", "", NULL));
MODEM_CHAT_MATCHES_DEFINE(ml307r_resp_cgatt_status, ml307r_cgatt_attached_partial,
                          ml307r_cgatt_not_attached_partial, ml307r_error_match,
                          MODEM_CHAT_MATCH("OK", "", NULL));
MODEM_CHAT_MATCHES_DEFINE(ml307r_abort_matches, MODEM_CHAT_MATCH("NO CARRIER", "", NULL),
                          MODEM_CHAT_MATCH("NO DIALTONE", "", NULL),
                          MODEM_CHAT_MATCH("BUSY", "", NULL),
                          MODEM_CHAT_MATCH("NO ANSWER", "", NULL));
MODEM_CHAT_MATCHES_DEFINE(ml307r_resp_dial, ml307r_connect_match, ml307r_dial_error_partial,
                          ml307r_dial_no_carrier_partial, ml307r_dial_busy_partial,
                          ml307r_dial_no_answer_partial);
MODEM_CHAT_MATCHES_DEFINE(ml307r_unsol_matches, MODEM_CHAT_MATCH("+MATREADY", "", NULL),
                          MODEM_CHAT_MATCH("RDY", "", NULL), MODEM_CHAT_MATCH("READY", "", NULL),
                          MODEM_CHAT_MATCH("+CPIN: READY", "", NULL),
                          MODEM_CHAT_MATCH_WILDCARD("+CEREG: ?,?", "", NULL),
                          MODEM_CHAT_MATCH_WILDCARD("+CGREG: ?,?", "", NULL));

MODEM_CHAT_SCRIPT_CMDS_DEFINE(ml307r_connect_cmds,
                              MODEM_CHAT_SCRIPT_CMD_RESP("AT", ml307r_ok_match),
                              MODEM_CHAT_SCRIPT_CMD_RESP_MULT("ATE0", ml307r_resp_ok_or_error),
                              MODEM_CHAT_SCRIPT_CMD_RESP_MULT("AT+CPIN?", ml307r_resp_cpin_ready),
                              MODEM_CHAT_SCRIPT_CMD_RESP_MULT(
				      "AT+CGDCONT=1,\"IP\",\"" ML307R_APN "\"",
                                  ml307r_resp_ok_or_error),
                              MODEM_CHAT_SCRIPT_CMD_RESP_MULT("AT+CGATT=1", ml307r_resp_ok_or_error),
                              MODEM_CHAT_SCRIPT_CMD_RESP_MULT("AT+CGATT?", ml307r_resp_cgatt_status),
                              MODEM_CHAT_SCRIPT_CMD_RESP_MULT(ML307R_DIAL_CMD_PRIMARY,
                                                              ml307r_resp_dial));
MODEM_CHAT_SCRIPT_CMDS_DEFINE(ml307r_connect_cmds_alt,
                              MODEM_CHAT_SCRIPT_CMD_RESP("AT", ml307r_ok_match),
                              MODEM_CHAT_SCRIPT_CMD_RESP_MULT("ATE0", ml307r_resp_ok_or_error),
                              MODEM_CHAT_SCRIPT_CMD_RESP_MULT("AT+CPIN?", ml307r_resp_cpin_ready),
                              MODEM_CHAT_SCRIPT_CMD_RESP_MULT(
				      "AT+CGDCONT=1,\"IP\",\"" ML307R_APN "\"",
                                  ml307r_resp_ok_or_error),
                              MODEM_CHAT_SCRIPT_CMD_RESP_MULT("AT+CGATT=1", ml307r_resp_ok_or_error),
                              MODEM_CHAT_SCRIPT_CMD_RESP_MULT("AT+CGATT?", ml307r_resp_cgatt_status),
                              MODEM_CHAT_SCRIPT_CMD_RESP_MULT(ML307R_DIAL_CMD_ALT, ml307r_resp_dial));
MODEM_CHAT_SCRIPT_CMDS_DEFINE(ml307r_connect_cmds_cgdata,
                              MODEM_CHAT_SCRIPT_CMD_RESP("AT", ml307r_ok_match),
                              MODEM_CHAT_SCRIPT_CMD_RESP_MULT("ATE0", ml307r_resp_ok_or_error),
                              MODEM_CHAT_SCRIPT_CMD_RESP_MULT("AT+CPIN?", ml307r_resp_cpin_ready),
                              MODEM_CHAT_SCRIPT_CMD_RESP_MULT(
				      "AT+CGDCONT=1,\"IP\",\"" ML307R_APN "\"",
                                  ml307r_resp_ok_or_error),
                              MODEM_CHAT_SCRIPT_CMD_RESP_MULT("AT+CGATT=1", ml307r_resp_ok_or_error),
                              MODEM_CHAT_SCRIPT_CMD_RESP_MULT("AT+CGATT?", ml307r_resp_cgatt_status),
                              MODEM_CHAT_SCRIPT_CMD_RESP_MULT(ML307R_DIAL_CMD_CGDATA,
                                                              ml307r_resp_dial));

MODEM_CHAT_SCRIPT_DEFINE(ml307r_connect_script, ml307r_connect_cmds, ml307r_abort_matches,
                         ml307r_chat_callback, 60);
MODEM_CHAT_SCRIPT_DEFINE(ml307r_connect_script_alt, ml307r_connect_cmds_alt, ml307r_abort_matches,
                         ml307r_chat_callback, 60);
MODEM_CHAT_SCRIPT_DEFINE(ml307r_connect_script_cgdata, ml307r_connect_cmds_cgdata,
                         ml307r_abort_matches, ml307r_chat_callback, 60);

static void init_gpio(const struct gpio_dt_spec* spec)
{
    if (spec->port != NULL)
    {
        (void)gpio_pin_configure_dt(spec, GPIO_OUTPUT_INACTIVE);
    }
}

static void ml307r_power_cycle(struct ml307r_driver_data* data)
{
    const struct ml307r_driver_config* cfg = data->self->config;

    if (cfg->reset_gpio.port != NULL)
    {
        (void)gpio_pin_set_dt(&cfg->reset_gpio, 1);
        k_msleep(100);
        (void)gpio_pin_set_dt(&cfg->reset_gpio, 0);
    }

    if (cfg->power_gpio.port != NULL)
    {
        (void)gpio_pin_set_dt(&cfg->power_gpio, 1);
        k_msleep(2000);
        (void)gpio_pin_set_dt(&cfg->power_gpio, 0);
        k_msleep(4000);
    }
}

static bool ml307r_raw_at_probe(struct ml307r_driver_data* data)
{
    static const uint8_t at_cmd[] = "AT\r\n";
    uint8_t buf[64];
    int ret;
    int64_t deadline = k_uptime_get() + 3000;

    ret = modem_pipe_transmit(data->uart_pipe, at_cmd, sizeof(at_cmd) - 1);
    if (ret < 0)
    {
        return false;
    }

    while (k_uptime_get() < deadline)
    {
        ret = modem_pipe_receive(data->uart_pipe, buf, sizeof(buf) - 1);
        if (ret > 0)
        {
            buf[ret] = '\0';
            LOG_INF("raw AT rx (%d): %s", ret, buf);
            return true;
        }
        k_msleep(20);
    }

    return false;
}

static void ml307r_start_chat(struct ml307r_driver_data* data)
{
    int ret;
    const struct modem_chat_script* script;
    const char* dial;

    if (!data->chat_attached)
    {
        ret = modem_chat_attach(&data->chat, data->uart_pipe);
        if (ret < 0)
        {
            k_work_reschedule(&data->init_work, K_SECONDS(5));
            return;
        }
        data->chat_attached = true;
    }

    if (data->dial_mode == 0U)
    {
        script = &ml307r_connect_script;
        dial = ML307R_DIAL_CMD_PRIMARY;
    }
    else if (data->dial_mode == 1U)
    {
        script = &ml307r_connect_script_alt;
        dial = ML307R_DIAL_CMD_ALT;
    }
    else
    {
        script = &ml307r_connect_script_cgdata;
        dial = ML307R_DIAL_CMD_CGDATA;
    }

    LOG_INF("dial script using: %s", dial);
    ret = modem_chat_run_script_async(&data->chat, script);
    if (ret < 0)
    {
        k_work_reschedule(&data->init_work, K_SECONDS(5));
    }
}

static void ml307r_init_work_handler(struct k_work* work)
{
    int ret;
    struct k_work_delayable* dwork = k_work_delayable_from_work(work);
    struct ml307r_driver_data* data = CONTAINER_OF(dwork, struct ml307r_driver_data, init_work);

    if (!data->modem_power_cycled)
    {
        ml307r_power_cycle(data);
        data->modem_power_cycled = true;
    }

    ret = modem_pipe_open(data->uart_pipe, K_SECONDS(1));
    if (ret < 0)
    {
        data->modem_power_cycled = false;
        k_work_reschedule(&data->init_work, K_SECONDS(5));
        return;
    }

    if (!ml307r_raw_at_probe(data))
    {
        (void)modem_pipe_close(data->uart_pipe, K_SECONDS(1));
        data->chat_attached = false;
        data->modem_power_cycled = false;
        k_work_reschedule(&data->init_work, K_SECONDS(5));
        return;
    }

    ml307r_start_chat(data);
}

static void ml307r_init_iface(struct net_if* iface)
{
    if (active_data != NULL)
    {
        net_if_set_default(iface);
        net_if_up(iface);
        net_if_carrier_off(iface);
    }
}

static void ml307r_chat_callback(struct modem_chat* chat, enum modem_chat_script_result result,
                                 void* user_data)
{
    int ret;
    struct ml307r_driver_data* data = user_data;

    ARG_UNUSED(chat);

    if (result != MODEM_CHAT_SCRIPT_RESULT_SUCCESS)
    {
        data->dial_mode = (data->dial_mode + 1U) % 3U;
        if (data->failure_count < UINT8_MAX)
        {
            data->failure_count++;
        }

        if (data->failure_count >= 6U)
        {
            (void)modem_pipe_close(data->uart_pipe, K_SECONDS(1));
            data->chat_attached = false;
            data->modem_power_cycled = false;
            data->failure_count = 0U;
        }

        net_if_carrier_off(modem_ppp_get_iface(&ml307r_ppp));
        k_work_reschedule(&data->init_work, K_SECONDS(5));
        return;
    }

    data->failure_count = 0U;
    modem_chat_release(&data->chat);
    data->chat_attached = false;

    if (!data->ppp_attached)
    {
        ret = modem_ppp_attach(&ml307r_ppp, data->uart_pipe);
        if (ret < 0)
        {
            k_work_reschedule(&data->init_work, K_SECONDS(5));
            return;
        }
        data->ppp_attached = true;
    }

    net_if_carrier_on(modem_ppp_get_iface(&ml307r_ppp));
}

static void ml307r_dial_fail_callback(struct modem_chat* chat, char** argv, uint16_t argc,
                                      void* user_data)
{
    struct ml307r_driver_data* data = user_data;
    const char* reason = (argc > 0 && argv[0] != NULL) ? argv[0] : "unknown";
    const char* dial = (data->dial_mode == 0U)
                           ? ML307R_DIAL_CMD_PRIMARY
                           : (data->dial_mode == 1U)
                           ? ML307R_DIAL_CMD_ALT
                           : ML307R_DIAL_CMD_CGDATA;

    LOG_ERR("PPP dial failed on %s: %s", dial, reason);
    modem_chat_script_abort(chat);
}

static void ml307r_not_attached_callback(struct modem_chat* chat, char** argv, uint16_t argc,
                                         void* user_data)
{
    ARG_UNUSED(argv);
    ARG_UNUSED(argc);
    ARG_UNUSED(user_data);
    modem_chat_script_abort(chat);
}

static void ml307r_log_iface_snapshot(struct net_if* iface)
{
    char ifname[CONFIG_NET_INTERFACE_NAME_LEN] = {0};
    char ipv4[NET_IPV4_ADDR_LEN] = {0};
    struct net_in_addr* addr4;

    if (net_if_get_name(iface, ifname, sizeof(ifname)) < 0)
    {
        snprintk(ifname, sizeof(ifname), "ppp?");
    }

    LOG_INF("iface=%s up=%d carrier=%d", ifname, net_if_is_up(iface), net_if_is_carrier_ok(iface));
    addr4 = net_if_ipv4_get_global_addr(iface, NET_ADDR_PREFERRED);
    if (addr4 != NULL && net_addr_ntop(NET_AF_INET, addr4, ipv4, sizeof(ipv4)) != NULL)
    {
        LOG_INF("ipv4=%s", ipv4);
    }
}

static void ml307r_net_mgmt_event_handler(struct net_mgmt_event_callback* cb, uint64_t event,
                                          struct net_if* iface)
{
    struct ml307r_driver_data* data = CONTAINER_OF(cb, struct ml307r_driver_data, net_cb);

    if (iface != net_if_get_default())
    {
        return;
    }

    if (event == NET_EVENT_IPV4_ADDR_ADD)
    {
        ml307r_log_iface_snapshot(iface);
        k_sem_give(&data->link_ready);
    }
}

int ml307r_driver_start(const struct device* dev)
{
    int ret;
    struct ml307r_driver_data* data = dev->data;
    const struct ml307r_driver_config* cfg = dev->config;

    if (data->started)
    {
        return 0;
    }

    if (!device_is_ready(cfg->uart))
    {
        return -ENODEV;
    }
    if (cfg->power_gpio.port != NULL && !device_is_ready(cfg->power_gpio.port))
    {
        return -ENODEV;
    }
    if (cfg->reset_gpio.port != NULL && !device_is_ready(cfg->reset_gpio.port))
    {
        return -ENODEV;
    }

    init_gpio(&cfg->power_gpio);
    init_gpio(&cfg->reset_gpio);

    data->uart_pipe = modem_backend_uart_init(&data->uart_backend,
                                              &(const struct modem_backend_uart_config){
                                                  .uart = cfg->uart,
                                                  .dtr_gpio = NULL,
                                                  .receive_buf = data->uart_rx_buf,
                                                  .receive_buf_size = sizeof(data->uart_rx_buf),
                                                  .transmit_buf = data->uart_tx_buf,
                                                  .transmit_buf_size = sizeof(data->uart_tx_buf),
                                              });
    if (data->uart_pipe == NULL)
    {
        return -ENODEV;
    }

    ret = modem_chat_init(&data->chat, &(const struct modem_chat_config){
                              .user_data = data,
                              .receive_buf = data->chat_receive_buf,
                              .receive_buf_size = sizeof(data->chat_receive_buf),
                              .delimiter = (uint8_t*)delimiters,
                              .delimiter_size = ARRAY_SIZE(delimiters),
                              .filter = NULL,
                              .filter_size = 0,
                              .argv = data->chat_argv_buf,
                              .argv_size = ARRAY_SIZE(data->chat_argv_buf),
                              .unsol_matches = ml307r_unsol_matches,
                              .unsol_matches_size = ARRAY_SIZE(ml307r_unsol_matches),
                          });
    if (ret < 0)
    {
        return ret;
    }

    net_mgmt_init_event_callback(&data->net_cb, ml307r_net_mgmt_event_handler,
                                 NET_EVENT_PPP_CARRIER_ON | NET_EVENT_PPP_CARRIER_OFF |
                                 NET_EVENT_IPV4_ADDR_ADD);
    net_mgmt_add_event_callback(&data->net_cb);

    data->chat_attached = false;
    data->ppp_attached = false;
    data->modem_power_cycled = false;
    data->failure_count = 0U;
    data->dial_mode = 0U;
    data->model = ML307R_MODEM_MODEL_ML307R;
    data->started = true;
    active_data = data;

    k_work_reschedule(&data->init_work, K_NO_WAIT);
    return 0;
}

int ml307r_driver_wait_ready(const struct device* dev, k_timeout_t timeout)
{
    struct ml307r_driver_data* data = dev->data;

    return k_sem_take(&data->link_ready, timeout);
}

void ml307r_driver_log_status(const struct device* dev)
{
    ARG_UNUSED(dev);
    ml307r_log_iface_snapshot(net_if_get_default());
}

int ml307r_driver_get_model(const struct device* dev, enum ml307r_modem_model* model)
{
    struct ml307r_driver_data* data = dev->data;

    if (model == NULL)
    {
        return -EINVAL;
    }

    *model = data->model;
    return 0;
}

int ml307r_driver_cap_print_hello(const struct device* dev)
{
    struct ml307r_driver_data* data = dev->data;

    if (data->model != ML307R_MODEM_MODEL_ML307R)
    {
        return -ENOTSUP;
    }

    LOG_INF("hello, copilot");
    return 0;
}

static int ml307r_driver_stop_impl(struct ml307r_driver_data* data, bool power_off)
{
    const struct ml307r_driver_config* cfg = data->self->config;
    struct net_if* iface;

    if (!data->started)
    {
        return 0;
    }

    k_work_cancel_delayable(&data->init_work);
    //
    // iface = modem_ppp_get_iface(cfg->ppp);
    // if (iface != NULL)
    // {
    //     net_if_carrier_off(iface);
    // }

    if (data->ppp_attached)
    {
        modem_ppp_release(cfg->ppp);
        data->ppp_attached = false;
    }

    if (data->chat_attached)
    {
        modem_chat_release(&data->chat);
        data->chat_attached = false;
    }

    if (data->uart_pipe != NULL)
    {
        (void)modem_pipe_close(data->uart_pipe, K_SECONDS(1));
        data->uart_pipe = NULL;
    }

    if (power_off && cfg->power_gpio.port != NULL)
    {
        (void)gpio_pin_set_dt(&cfg->power_gpio, 1);
    }

    data->modem_power_cycled = false;
    data->failure_count = 0U;
    data->dial_mode = 0U;
    data->started = false;

    return 0;
}

int ml307r_driver_stop(const struct device* dev, bool power_off)
{
    struct ml307r_driver_data* data = dev->data;

    return ml307r_driver_stop_impl(data, power_off);
}

static int ml307r_driver_init(const struct device* dev)
{
    struct ml307r_driver_data* data = dev->data;

    data->self = dev;
    k_sem_init(&data->link_ready, 0, 1);
    k_work_init_delayable(&data->init_work, ml307r_init_work_handler);
    return 0;
}

static struct ml307r_driver_data ml307r_data_0;
static const struct ml307r_driver_config ml307r_cfg_0 = {
    .uart = DEVICE_DT_GET(DT_INST_PHANDLE(0, uart)),
    .power_gpio = GPIO_DT_SPEC_INST_GET_OR(0, power_gpios, {0}),
    .reset_gpio = GPIO_DT_SPEC_INST_GET_OR(0, reset_gpios, {0}),
};

DEVICE_DT_INST_DEFINE(0, ml307r_driver_init, NULL, &ml307r_data_0, &ml307r_cfg_0, POST_KERNEL,
                      CONFIG_APPLICATION_INIT_PRIORITY, NULL);
