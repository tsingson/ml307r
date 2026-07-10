#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/socket.h>
#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(main_app, LOG_LEVEL_INF);

/* 目标公开测试服务器，使用标准 HTTP 80 端口 */
#define SERVER_IP   "1.1.1.1"
#define SERVER_PORT 80
#define HTTP_REQ    "GET / HTTP/1.1\r\nHost: 1.1.1.1\r\nConnection: close\r\n\r\n"

/* 必须修正为带容量的本地接收缓冲区 */
static char rx_buffer[512];

static void tcp_network_test(void)
{
    int sock;
    int ret;
    struct sockaddr_in server_addr;

    sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (sock < 0) {
        LOG_ERR("Failed to create socket, errno: %d", errno);
        return;
    }
    LOG_INF("Socket created successfully.");

    server_addr.sin_family = AF_INET;
    server_addr.sin_port = htons(SERVER_PORT);
    ret = zsock_inet_pton(AF_INET, SERVER_IP, &server_addr.sin_addr);
    if (ret <= 0) {
        LOG_ERR("Invalid IP address format");
        close(sock);
        return;
    }

    LOG_INF("Connecting to server %s:%d via ML307R 4G...", SERVER_IP, SERVER_PORT);
    ret = connect(sock, (struct sockaddr *)&server_addr, sizeof(server_addr));
    if (ret < 0) {
        LOG_ERR("Connect failed, errno: %d", errno);
        close(sock);
        return;
    }
    LOG_INF("Connected to server successfully!");

    LOG_INF("Sending HTTP Request...");
    ret = send(sock, HTTP_REQ, strlen(HTTP_REQ), 0);
    if (ret < 0) {
        LOG_ERR("Send failed, errno: %d", errno);
        close(sock);
        return;
    }

    LOG_INF("Waiting for server response...");
    while (1) {
        /* 使用修正后的安全缓冲区接收 */
        ret = recv(sock, rx_buffer, sizeof(rx_buffer) - 1, 0);
        if (ret < 0) {
            LOG_ERR("Receive error, errno: %d", errno);
            break;
        } else if (ret == 0) {
            LOG_INF("Connection closed by remote server.");
            break;
        }

        rx_buffer[ret] = '\0';
        LOG_INF("Received %d bytes:\n[RESPONSE]\n%s", ret, rx_buffer);
    }

    close(sock);
    LOG_INF("Socket closed. Test finished.");
}

int main(void)
{
    LOG_INF("==============================================");
    LOG_INF(" Zephyr 4.4.1 ML307R 4G Network Demo Started  ");
    LOG_INF("==============================================");

    struct net_if *iface = net_if_get_default();
    if (!iface) {
        LOG_ERR("Critical: No default network interface found!");
        return -1;
    }

    LOG_INF("Waiting for 4G LTE Net-Interface to come UP...");
    while (!net_if_is_up(iface)) {
        k_msleep(500);
    }

    LOG_INF("4G Cellular Network is UP and Connected!");

    /* 执行标准的 BSD Socket 网络传输 */
    tcp_network_test();

    while (1) {
        k_msleep(K_FOREVER);
    }

    return 0;
}
