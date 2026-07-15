#ifndef ML307R_AT_H_
#define ML307R_AT_H_

#include <zephyr/kernel.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/smf.h>
#include <stddef.h>
#include <stdint.h>

#define ML307_LINE_BUF_SIZE 128

/* Strict Bitwise Event Declarations via Standard BIT Macro */
#define EVENT_URC_CLOSED   BIT(0)
#define EVENT_AT_OK        BIT(1)
#define EVENT_AT_ERROR     BIT(2)

/* Enforce explicit enum sizing for C17 memory alignment */
enum lte_state
{
    STATE_INIT = 0,
    STATE_CHECK_NET,
    STATE_CONNECT_TCP,
    STATE_COMMUNICATION,
    STATE_RECONNECT_SOCKET,
    STATE_RECONNECT_NETWORK,
    STATE_SOFTWARE_RESET,
    STATE_MAX
};

/* Context struct explicitly padded and sized for C17 alignment */
struct ml307_ctx
{
    struct smf_ctx ctx; /* Must be first for SMF casting safety */
    const struct device* uart_dev; /* Pointer to Zephyr UART engine */
    struct k_event event_group; /* Internal thread synchronization */
    struct k_timer hb_timer; /* Keep-alive tracker */
    uint32_t retry_count; /* Fault counters */
    size_t line_idx; /* Safe size_t for array bounds tracking */
    char line_buf[ML307_LINE_BUF_SIZE]; /* Rigidly bound line buffer */
};

/**
 * @brief Thread-safe instantiation of ML307R AT core.
 * @param ctx Valid, non-null pointer to instance object.
 * @return 0 on success, negative error code on device failure.
 */
int ml307r_init(struct ml307_ctx* restrict ctx);

/**
 * @brief Dispatches the current state iteration context.
 * @param ctx Valid, non-null pointer to instance object.
 * @return 0 on successful state pass, negative on fatal state anomaly.
 */
int ml307r_poll(struct ml307_ctx* restrict ctx);

#endif /* ML307R_AT_H_ */