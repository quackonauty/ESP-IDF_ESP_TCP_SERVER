# ESP TCP Server

| Supported Targets | ESP32 | ESP32-S2 | ESP32-S3 | ESP32-C2 | ESP32-C3 | ESP32-C5 | ESP32-C6 | ESP32-C61 | ESP32-H2 |
| ----------------- | ----- | -------- | -------- | -------- | -------- | -------- | -------- | --------- | -------- |

![Version](https://img.shields.io/badge/version-1.0.0-blue)

An ESP-IDF component that manages a multi-client TCP server with line-delimited framing, per-client inactivity timeout, TCP keepalive, and an event-driven callback API.

## Requirements

- **ESP-IDF**: v5.0+
- **Flash**: no additional requirement beyond the base application
- **RAM**: ~2 KB static + `stack_size × (max_clients + 1)` at runtime

---

## How It Works

```
── SETUP ───────────────────────────────────────────────────────

tcp_server_start(&config)
    │ validates config
    │ allocates per-slot semaphores
    │ spawns accept_task
    │
    └─► accept_task
            │ socket() → bind() → listen()
            │ blocking accept() loop
            │
            ├─ connection arrives ──► find free slot
            │                         set slot->fd
            │                         TCP keepalive configured
            │                         notify CLIENT_CONNECTED
            │                         spawn client_task(id)
            │
            └─ stopping == true ────► close listen socket → exit

── PER-CLIENT ──────────────────────────────────────────────────

client_task(id)
    │ alloc rx_buf
    │ configure SO_RCVTIMEO (if inactivity_timeout_ms > 0)
    │
    └─► recv() loop
            │
            ├─ data ──────────────► parse bytes into '\n'-delimited lines
            │                        notify DATA_RECEIVED (line pointer)
            │
            ├─ EAGAIN/EWOULDBLOCK ► check inactivity elapsed → break if timeout
            │
            └─ len==0 / error ────► break

    close socket
    decrement active_count
    notify CLIENT_DISCONNECTED
    signal done_sem → vTaskDelete

── TEARDOWN ────────────────────────────────────────────────────

tcp_server_stop()
    │ stopping = true
    │ shutdown() all active client sockets   → unblocks recv()
    │ close() listen socket                  → unblocks accept()
    │ wait accept_done_sem  (STOP_TIMEOUT_MS)
    └─ wait done_sem[i]     (STOP_TIMEOUT_MS each)
       free all semaphores
```

**Key design decisions:**

- `fd_mutex` per slot serves dual purpose: it protects the `fd` field from races between `slot_take_fd()` and `send_to()`, and it serialises concurrent `broadcast()` calls so bytes from different callers never interleave on the wire.
- `slot_take_fd()` atomically reads and clears `fd` — the caller owns the socket after this call and is responsible for closing it. This prevents double-close between `client_task` and `tcp_server_stop()`.
- Line framing discards oversized lines (longer than `TCP_SERVER_MAX_LINE_LEN`) and logs a warning — the connection is kept alive.
- `tcp_server_stop()` uses `shutdown()` (not `close()`) to unblock `recv()` in client tasks, leaving the `fd` valid until `client_task` closes it via `slot_take_fd()`.
- `TCP_SERVER_MAX_CLIENTS` is a compile-time ceiling set via Kconfig. `config.max_clients` must not exceed it — validated at `tcp_server_start()`.

---

## Resource Footprint

Measured on **ESP32 rev 3.1** (160 MHz dual-core), ESP-IDF v5.5.3, Security 2 (SRP-6a), SoftAP transport, `max_clients=2`, `stack_size=4096`. Baseline includes the full application stack (OLED, NVS, STA Manager, PIR).

### Runtime Heap — Already Provisioned Boot

| Checkpoint | Used | Free | Min watermark | Tasks |
|---|---|---|---|---|
| `boot` | 21,296 B (6.8%) | 294,100 B | — | 6 |
| `post-oled-init` | 23,132 B (7.3%) | 292,264 B | — | 6 |
| `post-nvs-init` | 24,972 B (7.9%) | 290,424 B | 289,972 B | 6 |
| `post-wifi-prov` ← Wi-Fi stack | 75,872 B (24.1%) | 239,524 B | 236,872 B | 10 |
| `post-pir-init` | 76,212 B (24.2%) | 239,184 B | 236,872 B | 10 |
| `post-tcp-start` ← **TCP server** | **81,608 B (25.9%)** | 233,788 B | **233,544 B** | 11 |

```
boot           ██░░░░░░░░░░░░░░░░░░░   21 KB / 315 KB
post-nvs-init  ██░░░░░░░░░░░░░░░░░░░   25 KB / 315 KB
post-wifi-prov ████████░░░░░░░░░░░░░   76 KB / 315 KB  (+51 KB — Wi-Fi driver)
post-tcp-start █████████░░░░░░░░░░░░   82 KB / 315 KB  (+5.4 KB — TCP server + accept task)
```

The TCP server itself (accept task + semaphores + 2 client slots) adds **~5.4 KB** on top of whatever the rest of the application already uses.

> **Heap fragmentation is not a concern.** The largest contiguous free block stays at **110,592 B** throughout all phases.

### Stack (app_main HWM)

| Checkpoint | HWM remaining |
|---|---|
| `boot` | 2,088 B |
| `post-nvs-init` | 2,072 B |
| `post-tcp-start` | 1,512 B |

Each spawned task (accept + one per client) uses `stack_size` bytes independently. Default is 4,096 B per task — adjust based on how much work your event callback does.

---

## Installation

### Step 1: Add Component

```bash
idf.py add-dependency --git https://github.com/quackonauty/ESP-IDF_ESP_TCP_SERVER.git --git-ref 1.0.0 qck_esp_tcp_server
```

Or in `main/idf_component.yml`:

```yaml
dependencies:
  qck_esp_tcp_server:
    git: https://github.com/quackonauty/ESP-IDF_ESP_TCP_SERVER.git
    version: 1.0.0
```

### Step 2: Enable Network Interface

The TCP server requires the network interface to be up before calling `tcp_server_start()`. If you are using `esp_sta_manager`, start the server inside the `STA_MGR_EVENT_STA_GOT_IP` callback or after `sta_manager_wait_connected()` returns.

---

## `menuconfig` Options

```bash
idf.py menuconfig
```

Navigate to: **Component config → ESP TCP Server**

| Option | Default | Description |
|--------|---------|-------------|
| Max clients | 4 | Hard ceiling on simultaneous connections |
| Max line length | 256 | Max bytes per received line (longer lines are discarded) |
| Keepalive idle | 5 s | Seconds of inactivity before keepalive probes begin |
| Keepalive interval | 5 s | Seconds between keepalive probes |
| Keepalive count | 3 | Missed probes before the connection is dropped |
| Log level | Info | Component verbosity |

---

## Quick Start

### Minimal Echo Server

```c
#include "esp_tcp_server.h"

static void tcp_event_cb(int client_id, tcp_server_event_t event, const void *event_data)
{
    switch (event)
    {
    case TCP_SERVER_EVENT_CLIENT_CONNECTED:
        ESP_LOGI("app", "Client %d connected from %s", client_id, (const char *)event_data);
        break;

    case TCP_SERVER_EVENT_CLIENT_DISCONNECTED:
        ESP_LOGI("app", "Client %d disconnected", client_id);
        break;

    case TCP_SERVER_EVENT_DATA_RECEIVED:
    {
        const char *line = (const char *)event_data;
        ESP_LOGI("app", "Client %d: %s", client_id, line);

        /* Echo back */
        char reply[TCP_SERVER_MAX_LINE_LEN + 3];
        int  len = snprintf(reply, sizeof(reply), "%s\r\n", line);
        if (len > 0 && len < (int)sizeof(reply))
            tcp_server_send_to(client_id, reply, (size_t)len);
        break;
    }

    default:
        break;
    }
}

void app_main(void)
{
    /* ... network interface init ... */

    tcp_server_config_t cfg = TCP_SERVER_CONFIG_DEFAULT();
    cfg.port       = 3333;
    cfg.event_cb   = tcp_event_cb;

    ESP_ERROR_CHECK(tcp_server_start(&cfg));
}
```

### Broadcast to All Clients

```c
static const char k_msg[] = "EVENT\r\n";
tcp_server_broadcast(k_msg, sizeof(k_msg) - 1);
```

### Start / Stop on Wi-Fi Events

```c
static void sta_event_cb(void *user_data, sta_mgr_event_t event, void *event_data)
{
    switch (event)
    {
    case STA_MGR_EVENT_STA_GOT_IP:
        if (!tcp_server_is_running())
        {
            tcp_server_config_t cfg = TCP_SERVER_CONFIG_DEFAULT();
            cfg.port     = 3333;
            cfg.event_cb = tcp_event_cb;
            tcp_server_start(&cfg);
        }
        break;

    case STA_MGR_EVENT_STA_DISCONNECTED:
        tcp_server_stop();
        break;

    default:
        break;
    }
}
```

---

## API Reference

### Lifecycle

| Function | Description |
|----------|-------------|
| `tcp_server_start(config)` | Allocate resources and start the accept task |
| `tcp_server_stop()` | Shut down all connections and wait for tasks to exit |

### Sending

| Function | Description |
|----------|-------------|
| `tcp_server_send_to(client_id, data, len)` | Send to a specific client; handles partial sends |
| `tcp_server_broadcast(data, len)` | Send to every connected client |

### Status

| Function | Description |
|----------|-------------|
| `tcp_server_is_running()` | Returns `true` if the accept task is active |
| `tcp_server_get_client_count()` | Returns the number of currently connected clients |

### Configuration

```c
typedef struct
{
    uint16_t port;                   /* TCP port to listen on.                          */
    uint16_t rx_buf_size;            /* Per-client recv() buffer (bytes).               */
    uint32_t stack_size;             /* Stack size for every task spawned (bytes).      */
    uint8_t  priority;               /* FreeRTOS priority for every task spawned.       */
    uint8_t  max_clients;            /* Max simultaneous clients (1..TCP_SERVER_MAX_CLIENTS). */
    uint32_t inactivity_timeout_ms;  /* Disconnect idle clients after this many ms.
                                        0 = disabled (wait forever).                   */
    tcp_server_event_cb_t event_cb;  /* Event callback; may be NULL.                   */
} tcp_server_config_t;
```

Default macro — override only the fields you need:

```c
tcp_server_config_t cfg = TCP_SERVER_CONFIG_DEFAULT();
cfg.port                  = 3333;
cfg.max_clients           = 2;
cfg.inactivity_timeout_ms = 60000;
cfg.event_cb              = my_callback;
```

> **Note**: `tcp_server_start()` copies the config struct internally — the caller may free or reuse it after the call returns.

---

## Event Reference

| Event | Trigger | `event_data` type |
|-------|---------|-------------------|
| `TCP_SERVER_EVENT_CLIENT_CONNECTED` | New client accepted | `const char *` (null-terminated IP string) |
| `TCP_SERVER_EVENT_CLIENT_DISCONNECTED` | Client disconnected, reset, or timed out | `NULL` |
| `TCP_SERVER_EVENT_DATA_RECEIVED` | Complete `\n`-terminated line received | `const char *` (null-terminated, `\r`/`\n` stripped, valid only during callback) |

> **Important**: Callbacks run inside the client's FreeRTOS task — keep them short and non-blocking. Calling `tcp_server_send_to()` from inside the callback is safe.

---

## Troubleshooting

**`ESP_ERR_INVALID_STATE` from `tcp_server_start()`**: The server is already running. Call `tcp_server_stop()` first or guard with `tcp_server_is_running()`.

**`ESP_ERR_INVALID_ARG` from `tcp_server_start()`**: `max_clients` is 0 or exceeds `TCP_SERVER_MAX_CLIENTS` (set in menuconfig).

**`ESP_ERR_INVALID_STATE` from `tcp_server_send_to()`**: The client at that slot has already disconnected. Check for `TCP_SERVER_EVENT_CLIENT_DISCONNECTED` before sending.

**Lines silently discarded**: Incoming lines are longer than `TCP_SERVER_MAX_LINE_LEN`. Increase the value in menuconfig or break up the message on the sender side. A `LOGW` is emitted each time a line is discarded.

**Client disconnects after inactivity**: `inactivity_timeout_ms` is non-zero and the client went idle. Set it to `0` to disable the timeout or increase the value.

**Stack overflow in client task**: The event callback is doing too much work. Increase `stack_size` in the config or offload work to a dedicated task via a FreeRTOS queue.

**`LOG_LOCAL_LEVEL` redefined warning**: Remove the `#define LOG_LOCAL_LEVEL` line from `esp_tcp_server.h` — it must only appear in `esp_tcp_server.c`.

---

## Changelog

### 1.0.0

- **Initial release.**
- Multi-client accept loop with a dedicated task per connection.
- Line-delimited framing with overflow detection — oversized lines are discarded without dropping the connection.
- Per-client inactivity timeout via `SO_RCVTIMEO`.
- TCP keepalive configured per socket (idle, interval, count via Kconfig).
- `tcp_server_broadcast()` iterates only active slots and serialises sends per-slot via `fd_mutex`.
- `tcp_server_stop()` performs a clean two-phase shutdown: `shutdown()` unblocks `recv()`, `close()` unblocks `accept()`, then waits on semaphores with a per-task timeout.
- `fd_mutex` doubles as a send serialiser — concurrent `broadcast()` calls from different tasks never interleave bytes on the wire.

---

## License

Apache License 2.0. See [LICENSE](LICENSE) for details.

## Issues & Contributing

- **Issues**: [GitHub Issues](https://github.com/quackonauty/ESP-IDF_ESP_TCP_SERVER/issues)
- **Repository**: [https://github.com/quackonauty/ESP-IDF_ESP_TCP_SERVER](https://github.com/quackonauty/ESP-IDF_ESP_TCP_SERVER)

**Status**: Beta — production testing in progress.
