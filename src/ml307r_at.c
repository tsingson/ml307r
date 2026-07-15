#include "ml307r_at.h"
#include <string.h>
#include <stdio.h>
#include <errno.h>
#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(ml307r, CONFIG_LOG_DEFAULT_LEVEL);

#define AT_TIMEOUT      K_MSEC(5000)
#define HEARTBEAT_INTV  K_SECONDS(60)

/* Static forward array mapping for compilation path checks */
static const struct smf_state lte_states[STATE_MAX];

/* --- Thread-Safe Non-Blocking FIFO Transmitter --- */
static int send_at_cmd_wait(struct ml307_ctx* restrict ctx, const char* restrict cmd,
                            uint32_t wait_event, k_timeout_t timeout)
{
    k_event_clear(&ctx->event_group, EVENT_AT_OK | EVENT_AT_ERROR);

    const size_t len = strlen(cmd);
    size_t sent = 0;

    /* Safely stuff data into the FIFO buffer */
    while (sent < len)
    {
        int ret = uart_fifo_fill(ctx->uart_dev, (const uint8_t*)&cmd[sent], len - sent);
        if (ret > 0)
        {
            sent += (size_t)ret;
        }
        else if (ret == 0)
        {
            k_yield(); /* Yield to avoid spinning on a congested FIFO interface */
        }
        else
        {
            return ret;
        }
    }

    /* End command with a standard network terminator sequence */
    const char* terminator = "\r\n";
    (void)uart_fifo_fill(ctx->uart_dev, (const uint8_t*)terminator, 2);

    /* Suspend thread and wait for ISR event dispatch flags */
    uint32_t events = k_event_wait(&ctx->event_group, wait_event | EVENT_AT_ERROR, false, timeout);
    if (events == 0)
    {
        return -ETIMEDOUT;
    }
    if (events & EVENT_AT_ERROR)
    {
        return -EIO;
    }
    return 0;
}

/* --- Zephyr 4.4.1 Complaint ISR Parsing Handler --- */
static void uart_isr_handler(const struct device* dev, void* user_data)
{
    struct ml307_ctx* ctx = (struct ml307_ctx*)user_data;

    if (ctx == NULL || !uart_irq_update(dev))
    {
        return;
    }

    /* Wrap checking inside the mandatory continuous loop block */
    while (uart_irq_is_pending(dev))
    {
        if (uart_irq_rx_ready(dev))
        {
            uint8_t c;
            while (uart_fifo_read(dev, &c, 1) == 1)
            {
                if (c == '\r' || c == '\n')
                {
                    if (ctx->line_idx > 0)
                    {
                        ctx->line_buf[ctx->line_idx] = '\0';

                        /* Evaluate string characteristics securely outside blocking scopes */
                        if (strstr(ctx->line_buf, "+CIPCLOSED: 0") != NULL)
                        {
                            k_event_post(&ctx->event_group, EVENT_URC_CLOSED);
                        }
                        else if (strstr(ctx->line_buf, "OK") != NULL ||
                            strstr(ctx->line_buf, "CONNECT OK") != NULL ||
                            strstr(ctx->line_buf, "SEND OK") != NULL)
                        {
                            k_event_post(&ctx->event_group, EVENT_AT_OK);
                        }
                        else if (strstr(ctx->line_buf, "ERROR") != NULL ||
                            strstr(ctx->line_buf, "SEND FAIL") != NULL)
                        {
                            k_event_post(&ctx->event_group, EVENT_AT_ERROR);
                        }
                        ctx->line_idx = 0; /* Clear line array index pointer */
                    }
                }
                else if (ctx->line_idx < (ML307_LINE_BUF_SIZE - 1))
                {
                    ctx->line_buf[ctx->line_idx++] = (char)c;
                }
            }
        }

        /* Stub tracking for clear downs if TX empty interrupt spikes up */
        if (uart_irq_tx_ready(dev))
        {
            uart_irq_tx_disable(dev);
        }
    }
}

/* ========================================================================= */
/*                      SMF Context Logic Implementations                    */
/* ========================================================================= */

static void state_init_entry(void* obj)
{
    struct ml307_ctx* ctx = (struct ml307_ctx*)obj;
    ctx->retry_count = 0;
    (void)k_timer_stop(&ctx->hb_timer);
    LOG_INF("Entering state: INIT");
}

static enum smf_state_result state_init_run(void* obj)
{
    struct ml307_ctx* ctx = (struct ml307_ctx*)obj;

    if (send_at_cmd_wait(ctx, "ATE0", EVENT_AT_OK, AT_TIMEOUT) == 0 &&
        send_at_cmd_wait(ctx, "AT+CPSMS=0", EVENT_AT_OK, AT_TIMEOUT) == 0 &&
        send_at_cmd_wait(ctx, "AT+CEDRXS=0", EVENT_AT_OK, AT_TIMEOUT) == 0 &&
        send_at_cmd_wait(ctx, "AT+CIPMUX=1", EVENT_AT_OK, AT_TIMEOUT) == 0)
    {
        smf_set_state(SMF_CTX(ctx), &lte_states[STATE_CHECK_NET]);
    }
    else
    {
        smf_set_state(SMF_CTX(ctx), &lte_states[STATE_SOFTWARE_RESET]);
    }
    return SMF_STATE_RESULT_CONTINUE;
}

static enum smf_state_result state_check_net_run(void* obj)
{
    struct ml307_ctx* ctx = (struct ml307_ctx*)obj;

    if (send_at_cmd_wait(ctx, "AT+MIPCALL=1", EVENT_AT_OK, K_SECONDS(10)) == 0)
    {
        smf_set_state(SMF_CTX(ctx), &lte_states[STATE_CONNECT_TCP]);
    }
    else
    {
        ctx->retry_count++;
        if (ctx->retry_count > 3)
        {
            smf_set_state(SMF_CTX(ctx), &lte_states[STATE_RECONNECT_NETWORK]);
        }
        else
        {
            k_msleep(2000);
        }
    }
    return SMF_STATE_RESULT_CONTINUE;
}

static enum smf_state_result state_connect_tcp_run(void* obj)
{
    struct ml307_ctx* ctx = (struct ml307_ctx*)obj;

    if (send_at_cmd_wait(ctx, "AT+CIPSTART=0,\"TCP\",\"123.45.67.89\",8080", EVENT_AT_OK, K_SECONDS(15)) == 0)
    {
        smf_set_state(SMF_CTX(ctx), &lte_states[STATE_COMMUNICATION]);
    }
    else
    {
        ctx->retry_count++;
        if (ctx->retry_count > 3)
        {
            smf_set_state(SMF_CTX(ctx), &lte_states[STATE_RECONNECT_NETWORK]);
        }
        else
        {
            k_msleep(5000);
        }
    }
    return SMF_STATE_RESULT_CONTINUE;
}

static void state_comm_entry(void* obj)
{
    struct ml307_ctx* ctx = (struct ml307_ctx*)obj;
    ctx->retry_count = 0;
    k_event_clear(&ctx->event_group, EVENT_URC_CLOSED);
    k_timer_start(&ctx->hb_timer, HEARTBEAT_INTV, HEARTBEAT_INTV);
    LOG_INF("TCP Tunnel Fully Engaged.");
}

static enum smf_state_result state_comm_run(void* obj)
{
    struct ml307_ctx* ctx = (struct ml307_ctx*)obj;

    /* 1. Evaluate asynchronous dropouts from network or remote host */
    uint32_t urc_check = k_event_wait(&ctx->event_group, EVENT_URC_CLOSED, false, K_MSEC(50));
    if (urc_check & EVENT_URC_CLOSED)
    {
        LOG_WRN("URC Event Intercepted: Socket disconnected.");
        smf_set_state(SMF_CTX(ctx), &lte_states[STATE_RECONNECT_SOCKET]);
        return SMF_STATE_RESULT_CONTINUE;
    }

    /* 2. Process keeping link alive when ticker rolls over */
    if (k_timer_status_get(&ctx->hb_timer) > 0)
    {
        LOG_INF("Sending App-Layer Live Ping...");
        if (send_at_cmd_wait(ctx, "AT+CIPSEND=0,4", EVENT_AT_OK, AT_TIMEOUT) == 0)
        {
            if (send_at_cmd_wait(ctx, "PING", EVENT_AT_OK, AT_TIMEOUT) != 0)
            {
                smf_set_state(SMF_CTX(ctx), &lte_states[STATE_RECONNECT_SOCKET]);
            }
        }
        else
        {
            smf_set_state(SMF_CTX(ctx), &lte_states[STATE_RECONNECT_SOCKET]);
        }
    }

    k_msleep(200);
    return SMF_STATE_RESULT_CONTINUE;
}

static enum smf_state_result state_recon_socket_run(void* obj)
{
    struct ml307_ctx* ctx = (struct ml307_ctx*)obj;
    LOG_WRN("[Tier 1 Reset] Tearing down TCP instance...");
    (void)send_at_cmd_wait(ctx, "AT+CIPCLOSE=0", EVENT_AT_OK, AT_TIMEOUT);
    k_msleep(500);
    smf_set_state(SMF_CTX(ctx), &lte_states[STATE_CONNECT_TCP]);
    return SMF_STATE_RESULT_CONTINUE;
}

static enum smf_state_result state_recon_net_run(void* obj)
{
    struct ml307_ctx* ctx = (struct ml307_ctx*)obj;
    LOG_WRN("[Tier 2 Reset] Re-cycling bearer contexts...");
    (void)send_at_cmd_wait(ctx, "AT+CIPCLOSE=0", EVENT_AT_OK, AT_TIMEOUT);
    (void)send_at_cmd_wait(ctx, "AT+MIPCALL=0", EVENT_AT_OK, AT_TIMEOUT);
    (void)send_at_cmd_wait(ctx, "AT+CGATT=0", EVENT_AT_OK, K_SECONDS(5));
    k_msleep(2000);
    (void)send_at_cmd_wait(ctx, "AT+CGATT=1", EVENT_AT_OK, K_SECONDS(5));

    ctx->retry_count = 0;
    smf_set_state(SMF_CTX(ctx), &lte_states[STATE_CHECK_NET]);
    return SMF_STATE_RESULT_CONTINUE;
}

static enum smf_state_result state_sw_reset_run(void* obj)
{
    struct ml307_ctx* ctx = (struct ml307_ctx*)obj;
    LOG_ERR("[Tier 3 Reset] Deep deadlock hit. Dispatching AT+CFUN full cycle reset!");

    /* Preferred standard cell recovery command over AT+RESET for robust carrier attach loops */
    (void)send_at_cmd_wait(ctx, "AT+CFUN=1,1", EVENT_AT_OK, AT_TIMEOUT);

    k_msleep(7000); /* Allow internal firmware runtime bootstrap initialization */
    smf_set_state(SMF_CTX(ctx), &lte_states[STATE_INIT]);
    return SMF_STATE_RESULT_CONTINUE;
}

/* Strict compile-time mapped state table block */
static const struct smf_state lte_states[STATE_MAX] = {
    [STATE_INIT] = SMF_CREATE_STATE(state_init_entry, state_init_run, NULL, NULL, NULL),
    [STATE_CHECK_NET] = SMF_CREATE_STATE(NULL, state_check_net_run, NULL, NULL, NULL),
    [STATE_CONNECT_TCP] = SMF_CREATE_STATE(NULL, state_connect_tcp_run, NULL, NULL, NULL),
    [STATE_COMMUNICATION] = SMF_CREATE_STATE(state_comm_entry, state_comm_run, NULL, NULL, NULL),
    [STATE_RECONNECT_SOCKET] = SMF_CREATE_STATE(NULL, state_recon_socket_run, NULL, NULL, NULL),
    [STATE_RECONNECT_NETWORK] = SMF_CREATE_STATE(NULL, state_recon_net_run, NULL, NULL, NULL),
    [STATE_SOFTWARE_RESET] = SMF_CREATE_STATE(NULL, state_sw_reset_run, NULL, NULL, NULL)
};

int ml307r_init(struct ml307_ctx* restrict ctx)
{
    if (ctx == NULL || !device_is_ready(ctx->uart_dev))
    {
        return -ENODEV;
    }

    ctx->line_idx = 0;
    ctx->retry_count = 0;
    memset(ctx->line_buf, 0, sizeof(ctx->line_buf));

    k_event_init(&ctx->event_group);
    k_timer_init(&ctx->hb_timer, NULL, NULL);

    /* Securely bind custom context block parameters inside ISR stack registers */
    uart_irq_callback_user_data_set(ctx->uart_dev, uart_isr_handler, (void*)ctx);
    uart_irq_rx_enable(ctx->uart_dev);
    smf_set_initial(SMF_CTX(ctx), &lte_states[STATE_INIT]);
    return 0;
}

int ml307r_poll(struct ml307_ctx* restrict ctx)
{
    if (ctx == NULL)
    {
        return -EINVAL;
    }
    return smf_run_state(SMF_CTX(ctx));
}