#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/modem/backend/uart.h>
#include <zephyr/modem/chat.h>
#include <zephyr/modem/ppp.h>
#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(modem_ml307r, LOG_LEVEL_INF);

#define DT_DRV_COMPAT china_mobile_ml307r

/* 定义合理的缓冲区大小，防止 AT 参数解析溢出 */
#define ML307R_CHAT_RECV_BUF_SIZE 256
#define ML307R_CHAT_ARGV_SIZE      32

struct ml307r_modem_data {
    struct modem_chat chat;
    struct modem_backend_uart uart_backend;
    struct modem_ppp ppp_driver;

    struct gpio_dt_spec power_gpio;
    struct gpio_dt_spec reset_gpio;

    /* 必须定义为数组，而非单字节指针 */
    uint8_t chat_receive_buf[ML307R_CHAT_RECV_BUF_SIZE];
    uint8_t *chat_argv_buf[ML307R_CHAT_ARGV_SIZE];

    struct k_work_delayable init_work;
};

struct ml307r_modem_config {
    const struct device *uart_dev;
};

/* 标准 AT 拨号状态机交互脚本 */
static const struct modem_chat_script_chat ml307r_init_chats[] = {
    {"AT", "OK"},
    {"ATE0", "OK"},
    {"CPIN?", "READY"},
    {"AT+CGDCONT=1,\"IP\",\"CMNET\"", "OK"},
    {"ATD*99#", "CONNECT"},
};

static const struct modem_chat_script ml307r_init_script = {
    .chats = ml307r_init_chats,
    .nmaps = ARRAY_SIZE(ml307r_init_chats),
    .retry_count = 3,
};

static void ml307r_chat_callback(struct modem_chat *chat,
                                 enum modem_chat_script_result result,
                                 void *user_data)
{
    const struct device *dev = user_data;
    struct ml307r_modem_data *data = dev->data;

    if (result == MODEM_CHAT_SCRIPT_RESULT_SUCCESS) {
        LOG_INF("ML307R connection established. Switching to PPP mode.");
        modem_chat_release(&data->chat);
        /* 将 UART 后端的数据流直接接纳到 PPP 协议栈 */
        modem_ppp_attach(&data->ppp_driver, &data->uart_backend.backend);
    } else {
        LOG_ERR("ML307R AT script failed. Retrying in 5 seconds...");
        k_work_reschedule(&data->init_work, K_SECONDS(5));
    }
}

static void ml307r_init_work_handler(struct k_work *work)
{
    struct k_work_delayable *dwork = k_work_delayable_from_work(work);
    struct ml307r_modem_data *data = CONTAINER_OF(dwork, struct ml307r_modem_data, init_work);

    /* 通过 ppp_driver 的内嵌设备指针反查当前 context 归属的底层 device 实例 */
    const struct device *dev = data->ppp_driver.dev;

    LOG_INF("Power cycling ML307R hardware pins...");
    if (data->reset_gpio.port) {
        gpio_pin_set_dt(&data->reset_gpio, 1);
        k_msleep(100);
        gpio_pin_set_dt(&data->reset_gpio, 0);
    }

    if (data->power_gpio.port) {
        gpio_pin_set_dt(&data->power_gpio, 1);
        k_msleep(2000);
        gpio_pin_set_dt(&data->power_gpio, 0);
        k_msleep(4000); /* 给模组留出足够的射频初始化时间 */
    }

    modem_chat_attach(&data->chat, &data->uart_backend.backend);
    modem_chat_run_script_async(&data->chat, &ml307r_init_script, ml307r_chat_callback, (void *)dev);
}

static int ml307r_modem_init(const struct device *dev)
{
    struct ml307r_modem_data *data = dev->data;
    const struct ml307r_modem_config *config = dev->config;
    int ret;

    if (!device_is_ready(config->uart_dev)) {
        LOG_ERR("UART device not ready");
        return -ENODEV;
    }

    if (data->power_gpio.port && !device_is_ready(data->power_gpio.port)) {
        LOG_ERR("Power GPIO not ready");
        return -ENODEV;
    }

    if (data->power_gpio.port) {
        gpio_pin_configure_dt(&data->power_gpio, GPIO_OUTPUT_INACTIVE);
    }
    if (data->reset_gpio.port) {
        gpio_pin_configure_dt(&data->reset_gpio, GPIO_OUTPUT_INACTIVE);
    }

    /* 1. 初始化 UART 后端 */
    const struct modem_backend_uart_config uart_backend_config = {
        .uart = config->uart_dev,
        .receive_buf = data->chat_receive_buf,
        .receive_buf_size = sizeof(data->chat_receive_buf),
    };
    ret = modem_backend_uart_init(&data->uart_backend, &uart_backend_config);
    if (ret < 0) return ret;

    /* 2. 初始化 AT Chat 解析器 */
    const struct modem_chat_config chat_config = {
        .user_data = (void *)dev,
        .receive_buf = data->chat_receive_buf,
        .receive_buf_size = sizeof(data->chat_receive_buf),
        .argv = (void *)data->chat_argv_buf,
        .argv_size = ARRAY_SIZE(data->chat_argv_buf),
    };
    ret = modem_chat_init(&data->chat, &chat_config);
    if (ret < 0) return ret;

    /* 3. 初始化 PPP 套件并绑定网络设备抽象 */
    const struct modem_ppp_config ppp_config = {
        .nv_mux_enable = false,
    };
    ret = modem_ppp_init(&data->ppp_driver, &ppp_config);
    if (ret < 0) return ret;

    /* 4. 提交给工作队列异步处理开机逻辑 */
    k_work_init_delayable(&data->init_work, ml307r_init_work_handler);
    k_work_reschedule(&data->init_work, K_NO_WAIT);

    return 0;
}

#define ML307R_DEVICE_INIT(inst)                                                       \
    static struct ml307r_modem_data ml307r_modem_data_##inst = {                       \
        .power_gpio = GPIO_DT_SPEC_INST_GET_OR(inst, power_gpios, {0}),                \
        .reset_gpio = GPIO_DT_SPEC_INST_GET_OR(inst, reset_gpios, {0}),                \
    };                                                                                 \
    static const struct ml307r_modem_config ml307r_modem_config_##inst = {             \
        .uart_dev = DEVICE_DT_GET(DT_INST_BUS(inst)),                                  \
    };                                                                                 \
    DEVICE_DT_INST_DEFINE(inst,                                                        \
                          ml307r_modem_init,                                           \
                          NULL,                                                        \
                          &ml307r_modem_data_##inst,                                   \
                          &ml307r_modem_config_##inst,                                 \
                          POST_KERNEL,                                                 \
                          60,                                                          \
                          NULL);

DT_INST_FOREACH_STATUS_OKAY(ML307R_DEVICE_INIT)
