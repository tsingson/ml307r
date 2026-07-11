#ifndef ML307R_DRIVER_H_
#define ML307R_DRIVER_H_

#include <zephyr/device.h>
#include <zephyr/kernel.h>

enum ml307r_modem_model
{
    ML307R_MODEM_MODEL_UNKNOWN = 0,
    ML307R_MODEM_MODEL_ML307R,
};

int ml307r_driver_start(const struct device* dev);
int ml307r_driver_stop(const struct device* dev, bool power_off);
int ml307r_driver_wait_ready(const struct device* dev, k_timeout_t timeout);
void ml307r_driver_log_status(const struct device* dev);
int ml307r_driver_get_model(const struct device* dev, enum ml307r_modem_model* model);
int ml307r_driver_cap_print_hello(const struct device* dev);

#endif
