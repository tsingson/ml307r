#ifndef ML307R_DRIVER_H_
#define ML307R_DRIVER_H_

#include <zephyr/kernel.h>

int ml307r_driver_start(void);
int ml307r_driver_wait_ready(k_timeout_t timeout);
void ml307r_driver_log_status(void);

#endif
