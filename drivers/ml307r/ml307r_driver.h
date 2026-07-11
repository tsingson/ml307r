#ifndef ML307R_DRIVER_H_
#define ML307R_DRIVER_H_

#include <zephyr/device.h>
#include <zephyr/kernel.h>

int ml307r_driver_start(const struct device *dev);
int ml307r_driver_wait_ready(const struct device *dev, k_timeout_t timeout);
void ml307r_driver_log_status(const struct device *dev);

#endif
