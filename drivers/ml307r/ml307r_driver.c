#define DT_DRV_COMPAT tsingson_ml307r_ppp

#include <errno.h>
#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/ppp.h>
#include <zephyr/logging/log.h>

/* Pairing strictly with your local header definition */
#include "ml307r_driver.h"

LOG_MODULE_REGISTER(ml307r_driver, LOG_LEVEL_INF);

#if DT_NUM_INST_STATUS_OKAY(DT_DRV_COMPAT) != 1
#error "Sample driver currently supports exactly one tsingson,ml307r-ppp instance"
#endif

/* Extract the parent UART bus strictly via your phandle 'uart' property mapping */
#define UART_BUS_NODE     DT_INST_PHANDLE(0, uart)

/* Driver Private Context */
struct ml307r_driver_data {
    const struct device *uart_dev;
    struct net_if *net_iface;
    uint8_t rx_byte; /* Single-byte ISR buffer */
};

static struct ml307r_driver_data private_data;

/* Helper: Polling string out to UART with trace logs */
static void trace_uart_tx_string(const struct device *uart, const char *str)
{
    LOG_INF("[PPP_TRACE] [UART_TX] -> Sending AT command: %s", str);
    while (*str) {
        uart_poll_out(uart, *str++);
    }
}

/* ==================================================================== */
/* 1. STRUCT PPP_API IMPLEMENTATION (The absolute truth of PPP)         */
/* ==================================================================== */

static int ml307r_ppp_start(const struct device *dev)
{
    LOG_INF("[PPP_TRACE] [PPP_API] -> start() invoked. Zephyr Core is spinning up PPP L2 Link!");
    return 0;
}

static int ml307r_ppp_stop(const struct device *dev)
{
    LOG_INF("[PPP_TRACE] [PPP_API] -> stop() invoked. Zephyr Core is shutting down PPP L2 Link!");
    return 0;
}

static int ml307r_ppp_send(const struct device *dev, struct net_pkt *pkt)
{
    struct ml307r_driver_data *data = &private_data;
    struct net_buf *buf = pkt->buffer;
    size_t frame_bytes = 0;

    LOG_INF("[PPP_TRACE] [SOCKET -> NET_STACK] -> Intercepting outgoing data package from user socket...");

    /* Drill into Zephyr's chained fragments and pipe them into UART */
    while (buf) {
        frame_bytes += buf->len;
        for (size_t i = 0; i < buf->len; i++) {
            LOG_DBG("[PPP_HEX_TX]: 0x%02X", buf->data[i]);
            uart_poll_out(data->uart_dev, buf->data[i]);
        }
        buf = buf->frags;
    }

    LOG_INF("[PPP_TRACE] [UART_TX] -> Streamed out %zu bytes of a complete PPP Frame to 4G Modem.", frame_bytes);
    return 0;
}

/* ==================================================================== */
/* 2. COUPLING PPP_API AND NET_IF_API VIA FIRST POSITION CAST          */
/* ==================================================================== */

static void ml307r_iface_init(struct net_if *iface)
{
    const struct device *dev = net_if_get_device(iface);
    struct ml307r_driver_data *data = dev->data;

    LOG_INF("[PPP_TRACE] [NET_IF] -> ml307r_iface_init() triggered by network core module.");
    data->net_iface = iface;
    LOG_INF("[PPP_TRACE] [NET_IF] -> Successfully hooked pointer 'struct net_if *' into driver memory.");
}

static const struct ppp_api ml307r_ppp_api_funcs = {
    .iface_api.init = ml307r_iface_init,
    .start = ml307r_ppp_start,
    .stop = ml307r_ppp_stop,
    .send = ml307r_ppp_send,
};

/* ==================================================================== */
/* 3. UART INTERRUPT SERVICE ROUTINE (Data Injection Loop)             */
/* ==================================================================== */

static void ml307r_uart_isr(const struct device *uart_dev, void *user_data)
{
    struct ml307r_driver_data *data = (struct ml307r_driver_data *)user_data;

    if (!uart_irq_update(uart_dev)) {
        return;
    }

    if (uart_irq_rx_ready(uart_dev)) {
        int rx_len = uart_fifo_read(uart_dev, &data->rx_byte, sizeof(data->rx_byte));
        if (rx_len > 0 && data->net_iface) {

            LOG_INF("[PPP_TRACE] [UART_RX -> SOCKET] -> Captured raw stream byte from 4G Base Station: 0x%02X", data->rx_byte);

            struct net_pkt *pkt = net_pkt_rx_alloc_with_buffer(
                data->net_iface, rx_len, AF_UNSPEC, 0, K_NO_WAIT);

            if (pkt) {
                net_pkt_write(pkt, &data->rx_byte, rx_len);
                if (net_recv_data(data->net_iface, pkt) < 0) {
                    LOG_ERR("[PPP_TRACE] [NET_STACK_ERR] -> Network Core rejected incoming PPP byte.");
                    net_pkt_unref(pkt);
                }
            } else {
                LOG_WRN("[PPP_TRACE] [MEMORY_ERR] -> Network packet buffer exhaustion.");
            }
        }
    }
}

/* ==================================================================== */
/* 4. APPLICATION LIFE-CYCLE FUNCTIONS (AT Sequencing)                 */
/* ==================================================================== */

int ml307r_driver_start(const struct device *dev)
{
    struct ml307r_driver_data *data = &private_data;
    LOG_INF("[PPP_TRACE] [APP_CMD] -> ml307r_driver_start() requested by app main.");

    trace_uart_tx_string(data->uart_dev, "AT\r\n");
    k_sleep(K_MSEC(200));

    trace_uart_tx_string(data->uart_dev, "AT+CGDCONT=1,\"IP\",\"CMNET\"\r\n");
    k_sleep(K_MSEC(500));

    trace_uart_tx_string(data->uart_dev, "AT+DCONNECT=1,1\r\n");
    k_sleep(K_MSEC(1000));

    LOG_INF("[PPP_TRACE] [DRIVER] -> AT Bootstrapper done. Unleashing UART RX IRQ listeners...");
    uart_irq_rx_enable(data->uart_dev);

    return 0;
}

int ml307r_driver_wait_ready(const struct device *dev, k_timeout_t timeout)
{
    struct ml307r_driver_data *data = &private_data;
    LOG_INF("[PPP_TRACE] [APP_CMD] -> ml307r_driver_wait_ready() requested.");

    if (!data->net_iface) {
        LOG_ERR("[PPP_TRACE] [FATAL] -> PPP network interface pointer is NULL. Binding failed!");
        return -ENODEV;
    }

    LOG_INF("[PPP_TRACE] [CARRIER_ON] -> Forcing Carrier ON state. Initiating LCP/IPCP negotiation now.");
    net_if_carrier_on(data->net_iface);

    return 0;
}

int ml307r_driver_stop(const struct device *dev, bool power_off)
{
    struct ml307r_driver_data *data = &private_data;
    LOG_INF("[PPP_TRACE] [APP_CMD] -> ml307r_driver_stop() requested.");

    if (data->net_iface) {
        net_if_carrier_off(data->net_iface);
    }
    uart_irq_rx_disable(data->uart_dev);
    return 0;
}

void ml307r_driver_log_status(const struct device *dev) { LOG_INF("[PPP_TRACE] Driver heartbeat operational."); }
int ml307r_driver_get_model(const struct device *dev, enum ml307r_modem_model *model)
{
    *model = ML307R_MODEM_MODEL_ML307R;
    return 0;
}
int ml307r_driver_cap_print_hello(const struct device *dev) { return 0; }

/* ==================================================================== */
/* 5. HARDWARE PROBING AND LINK-TIME REGISTRATION                        */
/* ==================================================================== */

static int ml307r_driver_init(const struct device *dev)
{
    struct ml307r_driver_data *data = &private_data;
    LOG_INF("[PPP_TRACE] [SYS_INIT] -> Setting up ML307R modem hardware binding context...");

    data->uart_dev = DEVICE_DT_GET(UART_BUS_NODE);
    if (!device_is_ready(data->uart_dev)) {
        LOG_ERR("[PPP_TRACE] [FATAL] -> UART controller mapped via 'uart' property is missing or unready!");
        return -ENODEV;
    }

    /* Assign the Interrupt Vector routing */
    uart_irq_callback_user_data_set(data->uart_dev, ml307r_uart_isr, (void *)data);
    LOG_INF("[PPP_TRACE] [SYS_INIT] -> Driver fully instantiated. Successfully locked uart phandle property.");
    return 0;
}

/*
 * THE ONE AND ONLY SOVEREIGN REGISTRATION MACRO:
 * NET_DEVICE_DT_INST_DEFINE consolidates both device node tracking and net stack pairing.
 * It automatically exports the perfect '__device_dts_ord_14' signature for main.c.
 */
NET_DEVICE_DT_INST_DEFINE(0,
                          ml307r_driver_init,
                          NULL,
                          &private_data,
                          NULL,
                          CONFIG_KERNEL_INIT_PRIORITY_DEVICE,
                          &ml307r_ppp_api_funcs.iface_api,
                          PPP_L2,
                          NET_L2_GET_CTX_TYPE(PPP_L2),
                          1500);
