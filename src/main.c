#include <errno.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/socket.h>
#include <zephyr/posix/sys/socket.h>

#include "ml307r/ml307r_driver.h"

LOG_MODULE_REGISTER(ml307r_sample, LOG_LEVEL_INF);

#define TEST_SERVER_IP "1.1.1.1"
#define TEST_SERVER_PORT 80
#define RAW_HTTP_GET "GET / HTTP/1.1\r\nHost: 1.1.1.1\r\nConnection: close\r\n\r\n"
#define NETWORK_READY_TIMEOUT_SEC 180
#define SOCKET_TIMEOUT_SEC 5


enum ml307r_modem_model model = ML307R_MODEM_MODEL_UNKNOWN;
const struct device* modem = DEVICE_DT_GET_ONE(tsingson_ml307r_ppp);


int init_ml307r(void)
{
    int ret;


    LOG_INF("ML307R modem_ppp sample");
    if (!device_is_ready(modem))
    {
        LOG_ERR("ML307R driver device is not ready");
        return -ENODEV;
    }

    ret = ml307r_driver_start(modem);
    if (ret < 0)
    {
        LOG_ERR("ml307r_driver_start failed: %d", ret);
        return ret;
    }

    ret = ml307r_driver_get_model(modem, &model);
    if (ret == 0 && model == ML307R_MODEM_MODEL_ML307R)
    {
        (void)ml307r_driver_cap_print_hello(modem);
    }

    ret = ml307r_driver_wait_ready(modem, K_SECONDS(NETWORK_READY_TIMEOUT_SEC));
    if (ret < 0)
    {
        LOG_ERR("network did not become ready in time");
        return ret;
    }

    ml307r_driver_log_status(modem);
    return 0;
}

static int  socket_demo(void)
{
    int sock;
    int ret;
    char rx_buf[256];
    struct sockaddr_in addr = {0};
    const struct timeval tv = {.tv_sec = SOCKET_TIMEOUT_SEC};

    sock = zsock_socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (sock < 0)
    {
        LOG_ERR("socket failed: %d", errno);
        return -1;
    }

    (void)zsock_setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    (void)zsock_setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    addr.sin_family = AF_INET;
    addr.sin_port = htons(TEST_SERVER_PORT);
    ret = zsock_inet_pton(AF_INET, TEST_SERVER_IP, &addr.sin_addr);
    if (ret <= 0)
    {
        LOG_ERR("inet_pton failed");
        zsock_close(sock);
        return ret ;
    }

    LOG_INF("PPP probe: connect %s:%d", TEST_SERVER_IP, TEST_SERVER_PORT);
    ret = zsock_connect(sock, (struct sockaddr*)&addr, sizeof(addr));
    if (ret < 0)
    {
        LOG_ERR("probe connect failed: %d", errno);
        zsock_close(sock);
        return ret;
    }

    LOG_INF("PPP probe: connected, sending HTTP GET");
    ret = zsock_send(sock, RAW_HTTP_GET, strlen(RAW_HTTP_GET), 0);
    if (ret < 0)
    {
        LOG_ERR("probe send failed: %d", errno);
        zsock_close(sock);
        return ret;
    }

    ret = zsock_recv(sock, rx_buf, sizeof(rx_buf) - 1, 0);
    if (ret > 0)
    {
        rx_buf[ret] = '\0';
        LOG_INF("PPP probe recv %d bytes:\n%s", ret, rx_buf);
    }
    else
    {
        LOG_WRN("PPP probe recv failed/timeout: %d errno=%d", ret, errno);
    }

    zsock_close(sock);
    return 0;
}


int main(void)
{
    k_sleep(K_SECONDS(3));

    int ret = init_ml307r();
    if (ret < 0)
    {
        LOG_ERR("Failed to initialize ML307R modem: %d", ret);
        return ret;
    }

    ret = ml307r_driver_start(modem);
    if (ret < 0)
    {
        return ret;
    }

    ret = ml307r_driver_wait_ready(modem, K_SECONDS(NETWORK_READY_TIMEOUT_SEC));
    if (ret < 0)
    {
        return ret;
    }

    ret = socket_demo();
    if (ret < 0 )
    {
        printk("[FAIL] Socket demo failed: %d\n", ret);
    }

    (void)ml307r_driver_stop(modem, true);



    while (1)
    {
        k_sleep(K_FOREVER);
    }

    return 0;
}
