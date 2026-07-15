#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/logging/log.h>
#include "ml307r_at.h"

LOG_MODULE_REGISTER(main, CONFIG_LOG_DEFAULT_LEVEL);

/* Safely verify node tracking labels out of dts maps */
#define AT_UART_NODE DT_NODELABEL(uart2)

/* Static struct initializer compliant with ISO C17 storage specifiers */
static struct ml307_ctx g_ml307_instance = {
    .uart_dev = DEVICE_DT_GET(AT_UART_NODE),
    .retry_count = 0,
    .line_idx = 0
};

int main(void)
{
    LOG_INF("Bootstrapping Cell Modem Application Space...");

    int ret = ml307r_init(&g_ml307_instance);
    if (ret < 0)
    {
        LOG_ERR("Fatal: Unable to securely spin driver stack. Error: %d", ret);
        return ret;
    }

    LOG_INF("Driver interface attached. Beginning operational poll loop...");

    while (1)
    {
        ret = ml307r_poll(&g_ml307_instance);
        if (ret < 0)
        {
            LOG_ERR("SMF Core hit critical loop crash: %d. Forcing core stepdown retry...", ret);
            k_msleep(1000);
        }

        /* Explicit yielding constraint to balance scheduling queues nicely */
        k_msleep(20);
    }

    return 0;
}