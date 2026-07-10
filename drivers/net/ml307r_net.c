#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/net/ppp.h>
#include <zephyr/modem/backend/uart.h>
#include <zephyr/modem/chat.h>
#include <zephyr/logging/log.h>


LOG_MODULE_REGISTER(ml307r_net, LOG_LEVEL_INF);

#define DT_DRV_COMPAT zephyr_ml307r

#define CHAT_RECV_BUF_SIZE 256
#define CHAT_ARGV_SIZE      16
#define UART_TX_BUF_SIZE   512
#define NET_RX_BUF_SIZE     512

static const uint8_t ml307r_delimiters[] = {'\r', '\n'};

struct ml307r_net_context {
    struct net_if *iface;
    struct modem_chat chat;
    struct modem_backend_uart uart_backend;
    struct modem_pipe *pipe;

    struct gpio_dt_spec power_gpio;
    struct gpio_dt_spec reset_gpio;

    uint8_t chat_receive_buf[CHAT_RECV_BUF_SIZE];
    uint8_t *chat_argv_buf[CHAT_ARGV_SIZE];
    uint8_t uart_tx_buf[UART_TX_BUF_SIZE];
    uint8_t net_rx_buf[NET_RX_BUF_SIZE];  /* 接收网络原始数据的缓冲区 */

    struct k_work_delayable init_work;
    struct k_work_toggleable rx_work;     /* 解决缺陷5：用于从串口拉取数据的后台异步任务 */
    bool ppp_mode_active;                 /* 标记当前模块是否已经进入数据传输状态 */
};

MODEM_CHAT_MATCHES_DEFINE(ml307r_matches,
    MODEM_CHAT_MATCH("OK", MODEM_CHAT_MATCH_TYPE_TEXT),
    MODEM_CHAT_MATCH("ERROR", MODEM_CHAT_MATCH_TYPE_TEXT),
    MODEM_CHAT_MATCH("CONNECT", MODEM_CHAT_MATCH_TYPE_TEXT)
);

static const struct modem_chat_script_chat ml307r_chats[] = {
    {"AT", "OK"},
    {"ATE0", "OK"},
    {"CPIN?", "READY"},
    {"AT+CGDCONT=1,\"IP\",\"CMNET\"", "OK"},
    {"ATD*99#", "CONNECT"},
};

static const struct modem_chat_script ml307r_script = {
    .chats = ml307r_chats,
    .nmaps = ARRAY_SIZE(ml307r_chats),
    .retry_count = 3,
};

/* 解决缺陷5：串口接收任务。当进入 PPP 模式后，此任务不断提取串口字节并打包喂给网络层 */
static void ml307r_rx_work_handler(struct k_work *work)
{
    struct ml307r_net_context *context = CONTAINER_OF(work, struct ml307r_net_context, rx_work);

    while (context->ppp_mode_active) {
        int ret = modem_pipe_receive(context->pipe, context->net_rx_buf, sizeof(context->net_rx_buf));
        if (ret > 0) {
            /* 申请接收包内存并将原始串口 PPP 字符流推入协议栈的 PPP L2 处理器 */
            struct net_pkt *pkt = net_pkt_rx_alloc_with_buffer(context->iface, ret, AF_UNSPEC, 0, K_NO_WAIT);
            if (pkt) {
                if (net_pkt_write(pkt, context->net_rx_buf, ret) == 0) {
                    if (net_recv_data(context->iface, pkt) < 0) {
                        net_pkt_unref(pkt);
                    }
                } else {
                    net_pkt_unref(pkt);
                }
            }
        }
        k_msleep(10); /* 适当休眠，防止独占 ESP32 CPU */
    }
}

static void ml307r_chat_callback(struct modem_chat *chat,
                                 enum modem_chat_script_result result,
                                 void *user_data)
{
    struct ml307r_net_context *context = user_data;

    if (result == MODEM_CHAT_SCRIPT_RESULT_SUCCESS) {
        LOG_INF("AT Dialing success. Switching to PPP Data Mode.");
        modem_chat_release(&context->chat);

        context->ppp_mode_active = true;
        /* 启动接收线程 */
        k_work_submit(&context->rx_work);

        /* 告知 Zephyr 底层链路已打通（Carrier On 激活 PPP 状态机握手） */
        net_if_carrier_on(context->iface);
    } else {
        LOG_ERR("AT Negotiation failed. Retrying pulse in 5 seconds...");
        k_work_reschedule(&context->init_work, K_SECONDS(5));
    }
}

/* 解决缺陷1 & 缺陷4：遵循标准的 Zephyr 网络设备发送 API */
static int ml307r_net_send(const struct device *dev, struct net_pkt *pkt)
{
    struct ml307r_net_context *context = dev->data;
    struct net_buf *frag;

    if (!context->ppp_mode_active) {
        return -ENETDOWN;
    }

    /* 解决缺陷4：遍历已经经过 Zephyr PPP L2 引擎进行格式化包装（带 0x7E 校验码）后的数据分片 */
    for (frag = pkt->frags; frag; frag = frag->frags) {
        int ret = modem_pipe_transmit(context->pipe, frag->data, frag->len);
        if (ret < 0) {
            return -EIO;
        }
    }
    return 0;
}

/* 解决缺陷1：必须是传统的纯 net_if_api 结构体，绝对不能包裹在 ppp_api 内 */
static const struct net_if_api ml307r_net_if_api = {
    .init = NULL,
    .send = ml307r_net_send,
};

static void ml307r_init_work_handler(struct k_work *work)
{
    struct k_work_delayable *dwork = k_work_delayable_from_work(work);
    struct ml307r_net_context *context = CONTAINER_OF(dwork, struct ml307r_net_context, init_work);

    LOG_INF("Resetting ML307R cellular module hardware...");
    if (context->reset_gpio.port) {
        gpio_pin_set_dt(&context->reset_gpio, 1);
        k_msleep(100);
        gpio_pin_set_dt(&context->reset_gpio, 0);
    }
    if (context->power_gpio.port) {
        gpio_pin_set_dt(&context->power_gpio, 1);
        k_msleep(2000);
        gpio_pin_set_dt(&context->power_gpio, 0);
        k_msleep(4000);
    }

    modem_chat_attach(&context->chat, context->pipe);
    modem_chat_run_script_async(&context->chat, &ml307r_script, ml307r_chat_callback, context);
}

static int ml307r_net_init(const struct device *dev)
{
    struct ml307r_net_context *context = dev->data;
    /* 解决缺陷2：直接采用设备树宏安全提取硬件实例句柄 */
    const struct device *uart_dev = DEVICE_DT_GET(DT_INST_BUS(0));
    int ret;

    if (!device_is_ready(uart_dev)) return -ENODEV;
    if (context->power_gpio.port && !device_is_ready(context->power_gpio.port)) return -ENODEV;

    if (context->power_gpio.port) gpio_pin_configure_dt(&context->power_gpio, GPIO_OUTPUT_INACTIVE);
    if (context->reset_gpio.port) gpio_pin_configure_dt(&context->reset_gpio, GPIO_OUTPUT_INACTIVE);

    const struct modem_backend_uart_config uart_cfg = {
        .uart = uart_dev,
        .receive_buf = context->chat_receive_buf,
        .receive_buf_size = sizeof(context->chat_receive_buf),
        .transmit_buf = context->uart_tx_buf,
        .transmit_buf_size = sizeof(context->uart_tx_buf),
    };
    ret = modem_backend_uart_init(&context->uart_backend, &uart_cfg);
    if (ret < 0) return ret;

    context->pipe = modem_backend_uart_get_pipe(&context->uart_backend);

    const struct modem_chat_config chat_cfg = {
        .user_data = context,
        .receive_buf = context->chat_receive_buf,
        .receive_buf_size = sizeof(context->chat_receive_buf),
        .argv = (void *)context->chat_argv_buf,
        .argv_size = ARRAY_SIZE(context->chat_argv_buf),
        .delimiters = ml307r_delimiters,
        .delimiters_len = ARRAY_SIZE(ml307r_delimiters),
        .matches = ml307r_matches,
        .matches_len = ARRAY_SIZE(ml307r_matches),
    };
    ret = modem_chat_init(&context->chat, &chat_cfg);
    if (ret < 0) return ret;

    context->ppp_mode_active = false;
    k_work_init(&context->rx_work, ml307r_rx_work_handler);
    k_work_init_delayable(&context->init_work, ml307r_init_work_handler);
    k_work_reschedule(&context->init_work, K_NO_WAIT);

    return 0;
}

static void ml307r_iface_init(struct net_if *iface)
{
    const struct device *dev = net_if_get_device(iface);
    struct ml307r_net_context *context = dev->data;
    context->iface = iface;
}

static struct ml307r_net_context ml307r_context_0 = {
    .power_gpio = GPIO_DT_SPEC_INST_GET_OR(0, power_gpios, {0}),
    .reset_gpio = GPIO_DT_SPEC_INST_GET_OR(0, reset_gpios, {0}),
};

/* 解决缺陷1：第三个参数使用绑定的标准的 ml307r_net_if_api */
NET_DEVICE_INIT(ml307r_net_0,
                "ML307R_NET",
                ml307r_net_init,
                NULL,
                &ml307r_context_0,
                NULL,
                CONFIG_NET_CONFIG_INIT_PRIORITY,
                &ml307r_net_if_api,
                PPP_L2,
                NET_L2_GET_CTX_TYPE(PPP_L2),
                1500);
