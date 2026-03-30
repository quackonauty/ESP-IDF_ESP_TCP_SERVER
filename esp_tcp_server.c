#define LOG_LOCAL_LEVEL CONFIG_ESP_TCP_SERVER_LOG_LEVEL

#include "esp_tcp_server.h"

#include <errno.h>
#include <string.h>
#include <inttypes.h>

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <lwip/sockets.h>
#include <lwip/err.h>
#include <lwip/sys.h>

static const char *TAG = "esp_tcp_server";

/* TCP keepalive — detects silently dead connections.
 * Configured via menuconfig (Component config → ESP TCP Server). */
#define KEEPALIVE_IDLE     CONFIG_ESP_TCP_SERVER_KEEPALIVE_IDLE
#define KEEPALIVE_INTERVAL CONFIG_ESP_TCP_SERVER_KEEPALIVE_INTERVAL
#define KEEPALIVE_COUNT    CONFIG_ESP_TCP_SERVER_KEEPALIVE_COUNT

/* How long tcp_server_stop() waits for each task to exit.
 * Internal — not worth exposing in menuconfig. */
#define STOP_TIMEOUT_MS 2000

/* ============================================================================
 * Per-client slot
 *
 * fd_mutex serves two purposes:
 *   1. Protects the fd field itself (so slot_take_fd and send_to are atomic).
 *   2. Serialises concurrent send_to / broadcast calls so bytes from
 *      different callers don't interleave on the wire.
 *
 * Only client_task ever calls recv() — no mutex needed for that direction.
 * ========================================================================= */
typedef struct
{
    SemaphoreHandle_t fd_mutex;      /* Guards fd + serialises sends.        */
    int               fd;            /* Socket fd; -1 = slot free.           */
    TaskHandle_t      task;          /* Client task handle.                  */
    SemaphoreHandle_t done_sem;      /* Task signals this just before exit.  */
    int64_t           last_rx_us;    /* esp_timer_get_time() at last recv.   */
    char              ip[INET_ADDRSTRLEN];
} client_slot_t;

/* ============================================================================
 * Server context (single static instance)
 * ========================================================================= */
typedef struct
{
    tcp_server_config_t cfg;
    volatile bool       stopping;

    /* Accept task */
    TaskHandle_t        accept_task;
    SemaphoreHandle_t   accept_done_sem;
    int                 listen_sock;

    /* Client slots */
    SemaphoreHandle_t   clients_mutex;  /* Protects active_count + slot search. */
    int                 active_count;
    client_slot_t       slots[TCP_SERVER_MAX_CLIENTS];
} tcp_server_ctx_t;

static tcp_server_ctx_t s_ctx;

/* ============================================================================
 * Internal helpers
 * ========================================================================= */

static void notify(int client_id, tcp_server_event_t event, const void *data)
{
    if (s_ctx.cfg.event_cb)
        s_ctx.cfg.event_cb(client_id, event, data);
}

/**
 * @brief Read fd under mutex without clearing it (used in recv loop and
 *        before keepalive/timeout setup).
 */
static int slot_peek_fd(client_slot_t *s)
{
    xSemaphoreTake(s->fd_mutex, portMAX_DELAY);
    int fd = s->fd;
    xSemaphoreGive(s->fd_mutex);
    return fd;
}

/**
 * @brief Atomically read and clear fd.  Returns the old value.
 *        The caller owns the fd after this call and must close it.
 */
static int slot_take_fd(client_slot_t *s)
{
    xSemaphoreTake(s->fd_mutex, portMAX_DELAY);
    int fd = s->fd;
    s->fd  = -1;
    xSemaphoreGive(s->fd_mutex);
    return fd;
}

/* ============================================================================
 * Client task (one spawned per accepted connection)
 * ========================================================================= */

static void client_task(void *arg)
{
    int            id   = (int)(intptr_t)arg;
    client_slot_t *slot = &s_ctx.slots[id];

    /* ---- Allocate receive buffer ---- */
    char *rx_buf = malloc(s_ctx.cfg.rx_buf_size);
    if (!rx_buf)
    {
        ESP_LOGE(TAG, "[%d] rx buf alloc failed", id);
        goto done;
    }

    /* ---- Configure inactivity recv timeout ---- */
    if (s_ctx.cfg.inactivity_timeout_ms > 0)
    {
        struct timeval tv = {
            .tv_sec  = (long)(s_ctx.cfg.inactivity_timeout_ms / 1000),
            .tv_usec = (long)((s_ctx.cfg.inactivity_timeout_ms % 1000) * 1000),
        };
        int fd = slot_peek_fd(slot);
        if (fd >= 0)
            setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    }

    slot->last_rx_us = esp_timer_get_time();

    /* ---- Newline-delimited receive loop ---- */
    char   line[TCP_SERVER_MAX_LINE_LEN + 1];
    size_t line_pos = 0;
    bool   overflow = false;

    while (1)
    {
        int fd = slot_peek_fd(slot);
        if (fd < 0)
        {
            /* stop() already shut down the socket — exit cleanly. */
            break;
        }

        int len = recv(fd, rx_buf, (int)(s_ctx.cfg.rx_buf_size - 1), 0);

        if (len < 0)
        {
            if (errno == EAGAIN || errno == EWOULDBLOCK)
            {
                /* recv() timed out — check if inactivity threshold exceeded. */
                if (s_ctx.cfg.inactivity_timeout_ms > 0)
                {
                    int64_t elapsed_ms =
                        (esp_timer_get_time() - slot->last_rx_us) / 1000LL;
                    if (elapsed_ms >= (int64_t)s_ctx.cfg.inactivity_timeout_ms)
                    {
                        ESP_LOGW(TAG, "[%d] Inactivity timeout (%" PRId64 " ms)",
                                 id, elapsed_ms);
                        break;
                    }
                }
                continue; /* not yet — keep waiting */
            }

            if (errno == EBADF || errno == EINVAL)
                ESP_LOGI(TAG, "[%d] Socket closed externally", id);
            else if (errno == ECONNRESET)
                ESP_LOGW(TAG, "[%d] Connection reset by peer", id);
            else
                ESP_LOGE(TAG, "[%d] recv error errno=%d", id, errno);
            break;
        }

        if (len == 0)
        {
            ESP_LOGI(TAG, "[%d] Client disconnected gracefully", id);
            break;
        }

        slot->last_rx_us = esp_timer_get_time();

        /* Parse bytes into '\n'-delimited lines */
        for (int i = 0; i < len; i++)
        {
            char c = rx_buf[i];

            if (c == '\r')
                continue;

            if (c == '\n')
            {
                if (!overflow && line_pos > 0)
                {
                    line[line_pos] = '\0';
                    ESP_LOGI(TAG, "[%d] RX: %s", id, line);
                    notify(id, TCP_SERVER_EVENT_DATA_RECEIVED, line);
                }
                else if (overflow)
                {
                    ESP_LOGW(TAG, "[%d] Line exceeded %d bytes, discarded",
                             id, TCP_SERVER_MAX_LINE_LEN);
                }
                line_pos = 0;
                overflow = false;
                continue;
            }

            if (line_pos < TCP_SERVER_MAX_LINE_LEN)
                line[line_pos++] = c;
            else
                overflow = true;
        }
    }

    free(rx_buf);

done:
    /* ---- Close socket (once, even if stop() already shut it down) ---- */
    {
        int fd = slot_take_fd(slot);
        if (fd >= 0)
        {
            shutdown(fd, SHUT_RDWR);
            close(fd);
        }
    }

    /* ---- Update active count ---- */
    xSemaphoreTake(s_ctx.clients_mutex, portMAX_DELAY);
    if (s_ctx.active_count > 0)
        s_ctx.active_count--;
    xSemaphoreGive(s_ctx.clients_mutex);

    /* ---- Notify application BEFORE signalling stop() ---- */
    notify(id, TCP_SERVER_EVENT_CLIENT_DISCONNECTED, NULL);

    slot->task = NULL;
    xSemaphoreGive(slot->done_sem);
    vTaskDelete(NULL);
}

/* ============================================================================
 * Accept task
 * ========================================================================= */

static void accept_task(void *pvParameters)
{
    struct sockaddr_in dest_addr = {
        .sin_addr.s_addr = htonl(INADDR_ANY),
        .sin_family      = AF_INET,
        .sin_port        = htons(s_ctx.cfg.port),
    };

    s_ctx.listen_sock = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
    if (s_ctx.listen_sock < 0)
    {
        ESP_LOGE(TAG, "socket() failed: errno %d", errno);
        goto task_exit;
    }

    {
        int opt = 1;
        setsockopt(s_ctx.listen_sock, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    }

    if (bind(s_ctx.listen_sock, (struct sockaddr *)&dest_addr, sizeof(dest_addr)) != 0)
    {
        ESP_LOGE(TAG, "bind() failed: errno %d", errno);
        goto cleanup;
    }

    if (listen(s_ctx.listen_sock, s_ctx.cfg.max_clients) != 0)
    {
        ESP_LOGE(TAG, "listen() failed: errno %d", errno);
        goto cleanup;
    }

    ESP_LOGI(TAG, "Listening on port %d (max_clients=%d)",
             s_ctx.cfg.port, s_ctx.cfg.max_clients);

    while (!s_ctx.stopping)
    {
        struct sockaddr_storage source_addr;
        socklen_t addr_len = sizeof(source_addr);

        int sock = accept(s_ctx.listen_sock,
                          (struct sockaddr *)&source_addr, &addr_len);
        if (sock < 0)
        {
            if (errno == EBADF || errno == EINVAL)
                ESP_LOGI(TAG, "Listen socket closed — accept task stopping");
            else
                ESP_LOGE(TAG, "accept() failed: errno %d", errno);
            break;
        }

        /* ---- Find a free slot ---- */
        xSemaphoreTake(s_ctx.clients_mutex, portMAX_DELAY);

        int id = -1;
        if (s_ctx.active_count < s_ctx.cfg.max_clients)
        {
            for (int i = 0; i < s_ctx.cfg.max_clients; i++)
            {
                if (slot_peek_fd(&s_ctx.slots[i]) < 0 &&
                    s_ctx.slots[i].task == NULL)
                {
                    id = i;
                    break;
                }
            }
        }

        if (id < 0)
        {
            xSemaphoreGive(s_ctx.clients_mutex);
            ESP_LOGW(TAG, "Max clients (%d) reached — connection rejected",
                     s_ctx.cfg.max_clients);
            shutdown(sock, SHUT_RDWR);
            close(sock);
            continue;
        }

        /* ---- Populate slot ---- */
        client_slot_t *slot = &s_ctx.slots[id];

        inet_ntop(AF_INET,
                  &((struct sockaddr_in *)&source_addr)->sin_addr,
                  slot->ip, sizeof(slot->ip));

        /* Publish fd BEFORE incrementing active_count so send_to is safe
         * the instant the client task or callback tries to use it. */
        xSemaphoreTake(slot->fd_mutex, portMAX_DELAY);
        slot->fd = sock;
        xSemaphoreGive(slot->fd_mutex);

        s_ctx.active_count++;
        xSemaphoreGive(s_ctx.clients_mutex);

        /* ---- TCP keepalive ---- */
        {
            int ka = 1;
            int ki = KEEPALIVE_IDLE;
            int kv = KEEPALIVE_INTERVAL;
            int kc = KEEPALIVE_COUNT;
            setsockopt(sock, SOL_SOCKET,  SO_KEEPALIVE,  &ka, sizeof(ka));
            setsockopt(sock, IPPROTO_TCP, TCP_KEEPIDLE,  &ki, sizeof(ki));
            setsockopt(sock, IPPROTO_TCP, TCP_KEEPINTVL, &kv, sizeof(kv));
            setsockopt(sock, IPPROTO_TCP, TCP_KEEPCNT,   &kc, sizeof(kc));
        }

        ESP_LOGI(TAG, "[%d] Client connected: %s", id, slot->ip);

        /* ---- Notify BEFORE spawning task so callback sees client_count++ ---- */
        notify(id, TCP_SERVER_EVENT_CLIENT_CONNECTED, slot->ip);

        /* ---- Spawn client task ---- */
        char task_name[16];
        snprintf(task_name, sizeof(task_name), "tcp_cli_%d", id);

        BaseType_t ret = xTaskCreate(client_task, task_name,
                                     s_ctx.cfg.stack_size,
                                     (void *)(intptr_t)id,
                                     s_ctx.cfg.priority,
                                     &slot->task);
        if (ret != pdPASS)
        {
            ESP_LOGE(TAG, "[%d] Failed to create client task", id);
            int fd = slot_take_fd(slot);
            if (fd >= 0) { shutdown(fd, SHUT_RDWR); close(fd); }
            xSemaphoreTake(s_ctx.clients_mutex, portMAX_DELAY);
            if (s_ctx.active_count > 0) s_ctx.active_count--;
            xSemaphoreGive(s_ctx.clients_mutex);
        }
    }

cleanup:
    if (s_ctx.listen_sock >= 0)
    {
        close(s_ctx.listen_sock);
        s_ctx.listen_sock = -1;
    }

task_exit:
    s_ctx.accept_task = NULL;
    xSemaphoreGive(s_ctx.accept_done_sem);
    vTaskDelete(NULL);
}

/* ============================================================================
 * Public API
 * ========================================================================= */

esp_err_t tcp_server_start(const tcp_server_config_t *config)
{
    if (s_ctx.accept_task != NULL)
    {
        ESP_LOGW(TAG, "Already running");
        return ESP_ERR_INVALID_STATE;
    }

    if (config->max_clients == 0 ||
        config->max_clients > TCP_SERVER_MAX_CLIENTS)
    {
        ESP_LOGE(TAG, "max_clients must be 1..%d", TCP_SERVER_MAX_CLIENTS);
        return ESP_ERR_INVALID_ARG;
    }

    memset(&s_ctx, 0, sizeof(s_ctx));
    s_ctx.cfg          = *config;
    s_ctx.listen_sock  = -1;
    s_ctx.stopping     = false;
    s_ctx.active_count = 0;

    /* Global mutex */
    s_ctx.clients_mutex = xSemaphoreCreateMutex();
    if (!s_ctx.clients_mutex)
        return ESP_ERR_NO_MEM;

    /* Accept-task done semaphore */
    s_ctx.accept_done_sem = xSemaphoreCreateBinary();
    if (!s_ctx.accept_done_sem)
    {
        vSemaphoreDelete(s_ctx.clients_mutex);
        return ESP_ERR_NO_MEM;
    }

    /* Per-slot semaphores */
    for (int i = 0; i < config->max_clients; i++)
    {
        client_slot_t *s = &s_ctx.slots[i];
        s->fd   = -1;
        s->task = NULL;

        s->fd_mutex = xSemaphoreCreateMutex();
        s->done_sem = xSemaphoreCreateBinary();

        if (!s->fd_mutex || !s->done_sem)
        {
            for (int j = 0; j <= i; j++)
            {
                if (s_ctx.slots[j].fd_mutex) vSemaphoreDelete(s_ctx.slots[j].fd_mutex);
                if (s_ctx.slots[j].done_sem) vSemaphoreDelete(s_ctx.slots[j].done_sem);
            }
            vSemaphoreDelete(s_ctx.clients_mutex);
            vSemaphoreDelete(s_ctx.accept_done_sem);
            return ESP_ERR_NO_MEM;
        }
    }

    /* Spawn accept task */
    BaseType_t ret = xTaskCreate(accept_task, "tcp_accept",
                                 config->stack_size, NULL,
                                 config->priority, &s_ctx.accept_task);
    if (ret != pdPASS)
    {
        for (int i = 0; i < config->max_clients; i++)
        {
            vSemaphoreDelete(s_ctx.slots[i].fd_mutex);
            vSemaphoreDelete(s_ctx.slots[i].done_sem);
        }
        vSemaphoreDelete(s_ctx.clients_mutex);
        vSemaphoreDelete(s_ctx.accept_done_sem);
        return ESP_FAIL;
    }

    return ESP_OK;
}

void tcp_server_stop(void)
{
    if (s_ctx.accept_task == NULL && s_ctx.active_count == 0)
        return;

    s_ctx.stopping = true;

    /* 1. Shutdown every client socket → unblocks recv() in client tasks.
     *    We use shutdown() (not close()) so the fd remains valid until
     *    the client task closes it via slot_take_fd(). */
    for (int i = 0; i < s_ctx.cfg.max_clients; i++)
    {
        int fd = slot_peek_fd(&s_ctx.slots[i]);
        if (fd >= 0)
            shutdown(fd, SHUT_RDWR);
    }

    /* 2. Close listen socket → unblocks accept(). */
    if (s_ctx.listen_sock >= 0)
    {
        close(s_ctx.listen_sock);
        s_ctx.listen_sock = -1;
    }

    /* 3. Wait for accept task. */
    if (s_ctx.accept_done_sem)
    {
        if (xSemaphoreTake(s_ctx.accept_done_sem,
                           pdMS_TO_TICKS(STOP_TIMEOUT_MS)) != pdTRUE)
            ESP_LOGW(TAG, "Accept task stop timeout (%d ms)", STOP_TIMEOUT_MS);

        vSemaphoreDelete(s_ctx.accept_done_sem);
        s_ctx.accept_done_sem = NULL;
    }

    /* 4. Wait for each active client task. */
    for (int i = 0; i < s_ctx.cfg.max_clients; i++)
    {
        client_slot_t *s = &s_ctx.slots[i];

        if (s->task != NULL && s->done_sem)
        {
            if (xSemaphoreTake(s->done_sem,
                               pdMS_TO_TICKS(STOP_TIMEOUT_MS)) != pdTRUE)
                ESP_LOGW(TAG, "[%d] Client task stop timeout", i);
        }

        if (s->done_sem) { vSemaphoreDelete(s->done_sem); s->done_sem = NULL; }
        if (s->fd_mutex) { vSemaphoreDelete(s->fd_mutex); s->fd_mutex = NULL; }
    }

    if (s_ctx.clients_mutex)
    {
        vSemaphoreDelete(s_ctx.clients_mutex);
        s_ctx.clients_mutex = NULL;
    }

    s_ctx.stopping = false;
    ESP_LOGI(TAG, "Server stopped");
}

esp_err_t tcp_server_send_to(int client_id, const void *data, size_t len)
{
    if (client_id < 0 || client_id >= TCP_SERVER_MAX_CLIENTS)
        return ESP_ERR_INVALID_ARG;

    client_slot_t *s = &s_ctx.slots[client_id];
    if (!s->fd_mutex)
        return ESP_ERR_INVALID_STATE;

    /* Hold fd_mutex for the entire send so:
     *   a) we don't race with slot_take_fd() closing the fd, and
     *   b) concurrent broadcast calls don't interleave bytes.     */
    xSemaphoreTake(s->fd_mutex, portMAX_DELAY);

    int sock = s->fd;
    if (sock < 0)
    {
        xSemaphoreGive(s->fd_mutex);
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t      result    = ESP_OK;
    const uint8_t *ptr       = (const uint8_t *)data;
    size_t         remaining = len;

    while (remaining > 0)
    {
        int written = send(sock, ptr, remaining, 0);
        if (written < 0)
        {
            ESP_LOGE(TAG, "[%d] send error errno=%d", client_id, errno);
            result = ESP_FAIL;
            break;
        }
        ptr       += written;
        remaining -= (size_t)written;
    }

    xSemaphoreGive(s->fd_mutex);
    return result;
}

esp_err_t tcp_server_broadcast(const void *data, size_t len)
{
    esp_err_t overall = ESP_ERR_INVALID_STATE; /* becomes OK on first success */

    for (int i = 0; i < s_ctx.cfg.max_clients; i++)
    {
        if (slot_peek_fd(&s_ctx.slots[i]) >= 0)
        {
            esp_err_t r = tcp_server_send_to(i, data, len);
            if (r == ESP_OK)
                overall = ESP_OK;
        }
    }
    return overall;
}

int tcp_server_get_client_count(void)
{
    if (!s_ctx.clients_mutex)
        return 0;

    xSemaphoreTake(s_ctx.clients_mutex, portMAX_DELAY);
    int count = s_ctx.active_count;
    xSemaphoreGive(s_ctx.clients_mutex);
    return count;
}

bool tcp_server_is_running(void)
{
    return s_ctx.accept_task != NULL;
}