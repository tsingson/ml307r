# todo list

完整实现 ml307r 的断电与上电, 结合业务实现功耗降低
```
ml307r_driver_start(modem);
ml307r_driver_wait_ready(modem, K_SECONDS(180));

socket_demo();   /* 你的 TCP 任务 */

ml307r_driver_stop(modem, true);   /* 断网 + 断电 */

k_sleep(K_MINUTES(10));            /* 下一个工作时间 */

ml307r_driver_start(modem);
ml307r_driver_wait_ready(modem, K_SECONDS(180));
socket_demo();
```
