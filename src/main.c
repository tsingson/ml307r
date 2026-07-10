#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/socket.h>
#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(main_app, LOG_LEVEL_INF);

#define TEST_SERVER_IP   "1.1.1.1"
#define TEST_SERVER_PORT 80
#define RAW_HTTP_GET     "GET / HTTP/1.1\r\nHost: 1.1.1.1\r\nConnection: close\r\n\r\n"

/* 解决缺陷3：将其真正修补为足够空间的 char 数组，防止内存越界导致芯片无限重启 */
static char rx_frame_buffer[256];

static void execute_socket_transmission(void)
{
    int network_socket;
    int status;
    struct sockaddr_in remote_host;

    network_socket = zsock_socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (network_socket < 0) {
        LOG_ERR("Network socket creation failed, errno: %d", errno);
        return;
    }
    LOG_INF("Socket initialized.");

    remote_host.sin_family = AF_INET;
    remote_host.sin_port = htons(TEST_SERVER_PORT);
    status = zsock_inet_pton(AF_INET, TEST_SERVER_IP, &remote_host.sin_addr);
    if (status <= 0) {
        LOG_ERR("IP text transformation failure.");
        zsock_close(network_socket);
        return;
    }

    LOG_INF("Connecting to target %s:%d via 4G Module...", TEST_SERVER_IP, TEST_SERVER_PORT);
    status = zsock_connect(network_socket, (struct sockaddr *)&remote_host, sizeof(remote_host));
    if (status < 0) {
        LOG_ERR("Socket connection failed, errno: %d", errno);
        zsock_close(network_socket);
        return;
    }
    LOG_INF("TCP Connected via PPP layer.");

    status = zsock_send(network_socket, RAW_HTTP_GET, strlen(RAW_HTTP_GET), 0);
    if (status < 0) {
        LOG_ERR("Data sending burst failed.");
        zsock_close(network_socket);
        return;
    }

    LOG_INF("Reading network buffer replies:");
    while (1) {
        /* 传入正确的安全长度 */
        status = zsock_recv(network_socket, rx_frame_buffer, sizeof(rx_frame_buffer) - 1, 0);
        if (status < 0) {
            LOG_ERR("Receive loop broke with error.");
            break;
        } else if (status == 0) {
            LOG_INF("Remote target gracefully closed the socket link.");
            break;
        }

        rx_frame_buffer[status] = '\0';
        LOG_INF("Payload received (%d bytes):\n%s", status, rx_frame_buffer);
    }

    zsock_close(network_socket);
}

int main(void)
{
    LOG_INF("--- Zephyr 4.4.1 Native Network Driver Testing Ground ---");

    struct net_if *default_interface = net_if_get_default();
    if (!default_interface) {
        LOG_ERR("Fatal: Network interface not found!");
        return -1;
    }

    LOG_INF("Awaiting ML307R driver signaling network interface UP state...");
    while (!net_if_is_up(default_interface)) {
        k_msleep(200);
    }

    LOG_INF("Link verified. Execution sequence starting.");
    execute_socket_transmission();

    while (1) {
        k_sleep(K_FOREVER);
    }
    return 0;
}
