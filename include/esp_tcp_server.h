#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <esp_err.h>

/* ============================================================================
 * Compile-time limits (configured via menuconfig)
 * ========================================================================= */

/** Maximum number of bytes in a received line (excluding null terminator).
 *  Lines longer than this are discarded until the next '\n'. */
#define TCP_SERVER_MAX_LINE_LEN CONFIG_ESP_TCP_SERVER_MAX_LINE_LEN

/** Hard ceiling on simultaneous clients.  config.max_clients must not
 *  exceed this value. */
#define TCP_SERVER_MAX_CLIENTS  CONFIG_ESP_TCP_SERVER_MAX_CLIENTS

/* ============================================================================
 * Events
 * ========================================================================= */

/**
 * @brief Events delivered to the application via tcp_server_event_cb_t.
 */
typedef enum
{
    /** A new client connected.
     *  event_data → const char * (null-terminated IP address string). */
    TCP_SERVER_EVENT_CLIENT_CONNECTED,

    /** A client disconnected or the connection was reset / timed out.
     *  event_data → NULL. */
    TCP_SERVER_EVENT_CLIENT_DISCONNECTED,

    /** A complete newline-terminated message was received.
     *  event_data → const char * (null-terminated, '\r'/'\n' stripped,
     *  at most TCP_SERVER_MAX_LINE_LEN bytes).
     *  The pointer is only valid for the duration of the callback. */
    TCP_SERVER_EVENT_DATA_RECEIVED,
} tcp_server_event_t;

/**
 * @brief Application event callback.
 *
 * Called from within the client's FreeRTOS task — keep it short and
 * non-blocking.  Calling tcp_server_send_to() from inside the callback
 * is safe.
 *
 * @param client_id  Slot index of the client (0 … max_clients-1).
 *                   Stable for the lifetime of the connection.
 * @param event      Event type.
 * @param event_data See tcp_server_event_t for what each event carries.
 */
typedef void (*tcp_server_event_cb_t)(int client_id,
                                      tcp_server_event_t event,
                                      const void *event_data);

/* ============================================================================
 * Configuration
 * ========================================================================= */

/** @brief Full server configuration passed to tcp_server_start(). */
typedef struct
{
    uint16_t port;                   /**< TCP port to listen on.                         */
    uint16_t rx_buf_size;            /**< Per-client recv() buffer (bytes).              */
    uint32_t stack_size;             /**< Stack size for every task spawned (bytes).     */
    uint8_t  priority;               /**< FreeRTOS priority for every task spawned.      */
    uint8_t  max_clients;            /**< Max simultaneous clients (1..TCP_SERVER_MAX_CLIENTS). */
    uint32_t inactivity_timeout_ms;  /**< Disconnect idle clients after this many ms.
                                          0 = disabled (wait forever).                  */
    tcp_server_event_cb_t event_cb;  /**< Event callback; may be NULL.                  */
} tcp_server_config_t;

/** @brief Reasonable defaults — override only the fields you need. */
#define TCP_SERVER_CONFIG_DEFAULT()  \
{                                    \
    .port                  = 3333,  \
    .rx_buf_size           = 256,   \
    .stack_size            = 4096,  \
    .priority              = 5,     \
    .max_clients           = 2,     \
    .inactivity_timeout_ms = 0,     \
    .event_cb              = NULL,  \
}

/* ============================================================================
 * Public API
 * ========================================================================= */

/**
 * @brief Start the TCP server.
 *
 * Spawns an accept task that itself spawns one task per connected client.
 * Must be called after the network interface is up.
 *
 * @param config  Configuration (copied internally; caller may free afterwards).
 * @return
 *   - ESP_OK                 Server started.
 *   - ESP_ERR_INVALID_STATE  Already running.
 *   - ESP_ERR_INVALID_ARG    max_clients out of range.
 *   - ESP_ERR_NO_MEM         FreeRTOS resource allocation failed.
 *   - ESP_FAIL               Task creation failed.
 */
esp_err_t tcp_server_start(const tcp_server_config_t *config);

/**
 * @brief Stop the TCP server and wait for all tasks to exit.
 *
 * Shuts down every connected client socket (unblocking their recv() calls),
 * closes the listening socket (unblocking accept()), then waits up to
 * STOP_TIMEOUT_MS per task.  Safe to call when already stopped.
 * Calling tcp_server_start() immediately after this returns is safe.
 */
void tcp_server_stop(void);

/**
 * @brief Send data to a specific connected client.
 *
 * Thread-safe — may be called from any task or from within the event
 * callback.  Handles partial sends internally.
 *
 * @param client_id  Slot index received in TCP_SERVER_EVENT_CLIENT_CONNECTED.
 * @param data       Pointer to data to send.
 * @param len        Number of bytes to send.
 * @return
 *   - ESP_OK                 All bytes sent.
 *   - ESP_ERR_INVALID_ARG    client_id out of range.
 *   - ESP_ERR_INVALID_STATE  Client not connected.
 *   - ESP_FAIL               Socket error during send.
 */
esp_err_t tcp_server_send_to(int client_id, const void *data, size_t len);

/**
 * @brief Send data to every currently connected client.
 *
 * Iterates all slots and calls tcp_server_send_to() on each active one.
 * Thread-safe.
 *
 * @param data  Pointer to data to send.
 * @param len   Number of bytes to send.
 * @return
 *   - ESP_OK                At least one client received the data.
 *   - ESP_ERR_INVALID_STATE No clients connected.
 */
esp_err_t tcp_server_broadcast(const void *data, size_t len);

/**
 * @brief Return the number of currently connected clients.
 */
int tcp_server_get_client_count(void);

/**
 * @brief Return true if the server's accept task is running.
 */
bool tcp_server_is_running(void);