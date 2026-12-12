// The file phase: one file each way over an L2CAP CoC channel, on the link
// the profiles went over. From tests/hw_tests/test_ble_file.c, where the
// settings were measured (~100 KB/s at 2M PHY, also onto the card).
//
// Receiving: SDUs arrive in the host task, which puts the data into a
// stream buffer and hands the next receive buffer (the credits for one
// more SDU) to the stack only while a whole SDU fits in the stream; the
// file task writes the stream to the card. Sending: one SDU at a time,
// waiting for the last one to be out before the next (the pool holds one).

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "ble_link_priv.h"
#include "esp_log.h"
#include "esp_rom_crc.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"
#include "host/ble_hs.h"

static const char *TAG = "ble_link";

#define SDU_MTU 8192
#define POOL_BLOCK 512
#define POOL_COUNT 24  // one 8 KB SDU (~17 blocks) plus a small one
#define STREAM_BYTES (3 * SDU_MTU)
#define WRITE_BYTES 4096
#define READ_BYTES 1024
#define PATH_MAX_LEN 64
// The channel: the client opens it at once after the profiles; an old
// client disconnects instead.
#define CHANNEL_TIMEOUT_MS 5000
// A message, credits or data that do not come for this long: the peer is
// gone or stuck.
#define STEP_TIMEOUT_MS 10000
// The server waits this long for the client to end the link.
#define END_TIMEOUT_MS 3000

#define MSG_OFFER 'O'
#define MSG_ANSWER 'A'
#define MSG_DATA 'D'
#define MSG_RESULT 'R'

static os_membuf_t        *pool_mem;  // only while a link runs (ble_file_reset/release)
static struct os_mempool   pool;
static struct os_mbuf_pool mbuf_pool;

static struct ble_l2cap_chan *volatile chan;
static volatile uint16_t peer_mtu;  // the largest SDU we may send

static SemaphoreHandle_t chan_up;    // channel connected, or failed (chan NULL)
static SemaphoreHandle_t got_offer;  // the peer's 'O'
static SemaphoreHandle_t got_answer;
static SemaphoreHandle_t got_result;
static SemaphoreHandle_t got_data;  // data went into the stream
static SemaphoreHandle_t unstalled;

static char     send_path[PATH_MAX_LEN];
static char     recv_path[PATH_MAX_LEN];
static uint32_t recv_max;

// Messages, written by the host task before their semaphore is given.
static volatile uint32_t offer_size;
static volatile bool     answer_want;
static volatile bool     result_ok;

// Receiving.
static StreamBufferHandle_t volatile stream;  // only during ble_file_run()
static volatile bool     rx_active;
static volatile bool     rx_pending;  // a receive buffer held back: the stream was full
static volatile uint32_t rx_bytes;
static volatile uint32_t rx_crc;

// From ble_file_reset() to the end of ble_file_run(): the peer's channel
// is taken. The server's may come before its file task runs.
static volatile bool     in_phase;
static volatile uint32_t tx_bytes;

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = v;
    p[1] = v >> 8;
    p[2] = v >> 16;
    p[3] = v >> 24;
}

static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static bool link_up(void)
{
    return ble_link_conn != BLE_HS_CONN_HANDLE_NONE && chan && !ble_link_stop_requested;
}

static int give_rx_buffer(struct ble_l2cap_chan *c)
{
    struct os_mbuf *om = os_mbuf_get_pkthdr(&mbuf_pool, 0);
    if (!om)
    {
        ESP_LOGE(TAG, "Files: no receive buffer");
        return BLE_HS_ENOMEM;
    }
    int rc = ble_l2cap_recv_ready(c, om);
    if (rc != 0)
    {
        os_mbuf_free_chain(om);
    }
    return rc;
}

// ── Host task ────────────────────────────────────────────

// Data into the stream, straight from the mbuf chain; the first byte of
// the SDU is the type.
static void take_data(struct os_mbuf *om)
{
    size_t skip = 1;
    for (; om; om = SLIST_NEXT(om, om_next))
    {
        const uint8_t *p = om->om_data;
        size_t         n = om->om_len;
        if (skip)
        {
            size_t s = n < skip ? n : skip;
            p += s;
            n -= s;
            skip -= s;
        }
        if (n)
        {
            rx_crc = esp_rom_crc32_le(rx_crc, p, n);
            rx_bytes += n;
            xStreamBufferSend(stream, p, n, 0);  // room checked before the credits went out
        }
    }
}

static void on_sdu(struct ble_l2cap_chan *c, struct os_mbuf *om)
{
    uint8_t  msg[5] = {0};
    uint16_t len = OS_MBUF_PKTLEN(om);
    os_mbuf_copydata(om, 0, len < sizeof(msg) ? len : sizeof(msg), msg);

    switch (len ? msg[0] : 0)
    {
        case MSG_OFFER:
            if (len >= 5)
            {
                offer_size = get32(msg + 1);
                xSemaphoreGive(got_offer);
            }
            break;
        case MSG_ANSWER:
            if (len >= 2)
            {
                answer_want = msg[1];
                xSemaphoreGive(got_answer);
            }
            break;
        case MSG_RESULT:
            if (len >= 2)
            {
                result_ok = msg[1];
                xSemaphoreGive(got_result);
            }
            break;
        case MSG_DATA:
            if (rx_active)
            {
                take_data(om);
                xSemaphoreGive(got_data);
                if (xStreamBufferSpacesAvailable(stream) < SDU_MTU)
                {
                    rx_pending = true;
                    return;  // the file task gives the buffer once it has written
                }
            }
            break;
        default:
            break;
    }
    give_rx_buffer(c);
}

static int on_l2cap(struct ble_l2cap_event *event, void *arg)
{
    struct ble_l2cap_chan_info info;
    switch (event->type)
    {
        case BLE_L2CAP_EVENT_COC_ACCEPT:
            // Only the peer of this link, during its file phase.
            if (!in_phase || event->accept.conn_handle != ble_link_conn)
            {
                return BLE_HS_EREJECT;
            }
            return give_rx_buffer(event->accept.chan);
        case BLE_L2CAP_EVENT_COC_CONNECTED:
            if (event->connect.status == 0)
            {
                if (ble_l2cap_get_chan_info(event->connect.chan, &info) == 0)
                {
                    peer_mtu = info.peer_coc_mtu;
                    ESP_LOGI(TAG, "Files: channel up, our MTU %u MPS %u, peer MTU %u MPS %u",
                             info.our_coc_mtu, info.our_l2cap_mtu, info.peer_coc_mtu,
                             info.peer_l2cap_mtu);
                }
                chan = event->connect.chan;
            }
            else
            {
                ESP_LOGI(TAG, "Files: no channel (%d): the peer has none", event->connect.status);
            }
            xSemaphoreGive(chan_up);
            return 0;
        case BLE_L2CAP_EVENT_COC_DISCONNECTED:
            if (event->disconnect.chan == chan)
            {
                chan = NULL;
            }
            ble_file_on_disconnect();
            return 0;
        case BLE_L2CAP_EVENT_COC_DATA_RECEIVED:
            if (event->receive.sdu_rx)
            {
                on_sdu(event->receive.chan, event->receive.sdu_rx);
                os_mbuf_free_chain(event->receive.sdu_rx);
            }
            return 0;
        case BLE_L2CAP_EVENT_COC_TX_UNSTALLED:
            xSemaphoreGive(unstalled);
            return 0;
        default:
            return 0;
    }
}

void ble_file_on_disconnect(void)
{
    // Every wait checks the link when it wakes.
    xSemaphoreGive(chan_up);
    xSemaphoreGive(got_offer);
    xSemaphoreGive(got_answer);
    xSemaphoreGive(got_result);
    xSemaphoreGive(got_data);
    xSemaphoreGive(unstalled);
}

// ── File task ────────────────────────────────────────────

// Waits for sem while the link is up; false on timeout or a dropped link.
static bool wait_for(SemaphoreHandle_t sem, uint32_t ms)
{
    return xSemaphoreTake(sem, pdMS_TO_TICKS(ms)) == pdTRUE && link_up();
}

// Sends one SDU; after ESTALLED it waits until it is all out, so the pool
// is free for the next one.
static int send_sdu(struct os_mbuf *om)
{
    int rc;
    xSemaphoreTake(unstalled, 0);
    while ((rc = ble_l2cap_send(chan, om)) == BLE_HS_EBUSY)
    {
        if (!wait_for(unstalled, STEP_TIMEOUT_MS))
        {
            os_mbuf_free_chain(om);
            return BLE_HS_ETIMEOUT;
        }
    }
    if (rc == BLE_HS_ESTALLED)
    {
        return wait_for(unstalled, STEP_TIMEOUT_MS) ? 0 : BLE_HS_ETIMEOUT;
    }
    if (rc != 0)
    {
        os_mbuf_free_chain(om);
    }
    return rc;
}

static int send_msg(uint8_t type, const uint8_t *data, size_t len)
{
    struct os_mbuf *om = os_mbuf_get_pkthdr(&mbuf_pool, 0);
    if (!om || os_mbuf_append(om, &type, 1) != 0 || (len && os_mbuf_append(om, data, len) != 0))
    {
        if (om)
        {
            os_mbuf_free_chain(om);
        }
        return BLE_HS_ENOMEM;
    }
    return link_up() ? send_sdu(om) : BLE_HS_ENOTCONN;
}

static uint32_t file_size(const char *path)
{
    struct stat st;
    return path[0] && stat(path, &st) == 0 && st.st_size > 0 ? (uint32_t)st.st_size : 0;
}

// Our file to the peer. False if the link broke.
static bool send_turn(ble_link_files_result_t *result)
{
    uint32_t size = file_size(send_path);
    uint8_t  offer[4];
    put32(offer, size);
    xSemaphoreTake(got_answer, 0);
    xSemaphoreTake(got_result, 0);
    if (send_msg(MSG_OFFER, offer, sizeof(offer)) != 0)
    {
        return false;
    }
    if (size == 0)
    {
        ESP_LOGI(TAG, "Files: nothing to send");
        return true;
    }
    if (!wait_for(got_answer, STEP_TIMEOUT_MS))
    {
        ESP_LOGW(TAG, "Files: no answer to our offer");
        return false;
    }
    if (!answer_want)
    {
        ESP_LOGI(TAG, "Files: the peer does not want ours");
        return true;
    }

    FILE *f = fopen(send_path, "rb");
    if (!f)
    {
        ESP_LOGE(TAG, "Files: cannot open %s", send_path);
        return false;  // the peer waits for data that will not come
    }
    int64_t        t0 = esp_timer_get_time();
    static uint8_t buf[READ_BYTES];
    const uint32_t max_n = peer_mtu - 1;  // one byte for the type
    int            rc = 0;
    tx_bytes = 0;
    while (rc == 0 && tx_bytes < size)
    {
        uint32_t        n = size - tx_bytes < max_n ? size - tx_bytes : max_n;
        struct os_mbuf *om = os_mbuf_get_pkthdr(&mbuf_pool, 0);
        const uint8_t   type = MSG_DATA;
        rc = om && os_mbuf_append(om, &type, 1) == 0 ? 0 : BLE_HS_ENOMEM;
        for (uint32_t put = 0; rc == 0 && put < n;)
        {
            size_t want = n - put < sizeof(buf) ? n - put : sizeof(buf);
            size_t got = fread(buf, 1, want, f);
            if (got == 0)
            {
                ESP_LOGE(TAG, "Files: read failed");
                rc = BLE_HS_EUNKNOWN;
            }
            else if (os_mbuf_append(om, buf, got) != 0)
            {
                rc = BLE_HS_ENOMEM;
            }
            put += got;
        }
        if (rc != 0)
        {
            if (om)
            {
                os_mbuf_free_chain(om);
            }
            break;
        }
        rc = link_up() ? send_sdu(om) : BLE_HS_ENOTCONN;
        if (rc == 0)
        {
            tx_bytes += n;
        }
    }
    fclose(f);
    if (rc != 0)
    {
        ESP_LOGW(TAG, "Files: sending stopped after %lu of %lu bytes: %d", (unsigned long)tx_bytes,
                 (unsigned long)size, rc);
        return false;
    }
    // The result comes once the file is on the peer's card.
    if (!wait_for(got_result, STEP_TIMEOUT_MS))
    {
        ESP_LOGW(TAG, "Files: no result from the peer");
        return false;
    }
    result->sent = result_ok;
    int64_t ms = (esp_timer_get_time() - t0) / 1000;
    ESP_LOGI(TAG, "Files: sent %lu bytes in %lld ms (%lu KB/s), peer says %s", (unsigned long)size,
             ms, (unsigned long)(ms ? size * 1000ULL / ms / 1024 : 0), result_ok ? "OK" : "failed");
    return true;
}

// The peer's file onto the card. False if the link broke.
static bool receive_turn(ble_link_files_result_t *result)
{
    if (!wait_for(got_offer, STEP_TIMEOUT_MS))
    {
        ESP_LOGW(TAG, "Files: no offer from the peer");
        return false;
    }
    uint32_t size = offer_size;
    if (size == 0)
    {
        ESP_LOGI(TAG, "Files: the peer has nothing to send");
        return true;
    }
    FILE *f = NULL;
    if (recv_path[0] && size <= recv_max)
    {
        f = fopen(recv_path, "wb");
        if (!f)
        {
            ESP_LOGE(TAG, "Files: cannot open %s", recv_path);
        }
    }
    else
    {
        ESP_LOGW(TAG, "Files: refusing %lu bytes (max %lu)", (unsigned long)size,
                 (unsigned long)recv_max);
    }
    // Ready before the answer: data may follow at once.
    xStreamBufferReset(stream);
    rx_bytes = 0;
    rx_crc = 0;
    rx_pending = false;
    xSemaphoreTake(got_data, 0);
    rx_active = f != NULL;
    const uint8_t want = f != NULL;
    if (send_msg(MSG_ANSWER, &want, 1) != 0)
    {
        rx_active = false;
        if (f)
        {
            fclose(f);
            remove(recv_path);
        }
        return false;
    }
    if (!f)
    {
        return true;
    }

    ESP_LOGI(TAG, "Files: receiving %lu bytes", (unsigned long)size);
    int64_t        t0 = esp_timer_get_time();
    static uint8_t wbuf[WRITE_BYTES];
    uint32_t       written = 0;
    bool           ok = true;
    while (written < size)
    {
        size_t n = xStreamBufferReceive(stream, wbuf, sizeof(wbuf), 0);
        if (n == 0)
        {
            if (!wait_for(got_data, STEP_TIMEOUT_MS))
            {
                ESP_LOGW(TAG, "Files: data stopped at %lu of %lu bytes", (unsigned long)written,
                         (unsigned long)size);
                ok = false;
                break;
            }
            continue;
        }
        if (fwrite(wbuf, 1, n, f) != n)
        {
            ESP_LOGE(TAG, "Files: card write failed");
            ok = false;
            break;
        }
        written += n;
        if (rx_pending && xStreamBufferSpacesAvailable(stream) >= SDU_MTU && chan)
        {
            rx_pending = false;
            give_rx_buffer(chan);
        }
        if (rx_bytes > size)
        {
            ESP_LOGW(TAG, "Files: more data than offered");
            ok = false;
            break;
        }
    }
    rx_active = false;
    ok = fclose(f) == 0 && ok;  // flushes the last cluster
    if (!ok)
    {
        remove(recv_path);
    }
    result->received = ok;
    result->recv_size = written;
    result->recv_crc = rx_crc;
    int64_t ms = (esp_timer_get_time() - t0) / 1000;
    ESP_LOGI(TAG, "Files: received %lu bytes in %lld ms (%lu KB/s), crc32 %08lx",
             (unsigned long)written, ms, (unsigned long)(ms ? written * 1000ULL / ms / 1024 : 0),
             (unsigned long)rx_crc);
    const uint8_t res = ok;
    return send_msg(MSG_RESULT, &res, 1) == 0 && ok;
}

static bool open_channel(bool client)
{
    if (client)
    {
        struct os_mbuf *om = os_mbuf_get_pkthdr(&mbuf_pool, 0);
        int             rc =
            om ? ble_l2cap_connect(ble_link_conn, BLE_LINK_FILE_PSM, SDU_MTU, om, on_l2cap, NULL)
                           : BLE_HS_ENOMEM;
        if (rc != 0)
        {
            ESP_LOGW(TAG, "Files: channel not opened: %d", rc);
            if (om)
            {
                os_mbuf_free_chain(om);
            }
            return false;
        }
    }
    return wait_for(chan_up, CHANNEL_TIMEOUT_MS);
}

void ble_file_run(bool client, ble_link_files_result_t *result)
{
    memset(result, 0, sizeof(*result));
    stream = xStreamBufferCreate(STREAM_BYTES, 1);
    if (!stream)
    {
        ESP_LOGE(TAG, "Files: no memory");
        return;
    }
    // Files go fast at 2M PHY and a short interval (see test_ble_file.c).
    struct ble_gap_upd_params params = {
        .itvl_min = 6,
        .itvl_max = 12,
        .latency = 0,
        .supervision_timeout = 400,
        .min_ce_len = 0x0010,
        .max_ce_len = 0x0300,
    };
    if (client)
    {
        ble_gap_update_params(ble_link_conn, &params);
    }
    ble_gap_set_prefered_le_phy(ble_link_conn, BLE_GAP_LE_PHY_2M_MASK, BLE_GAP_LE_PHY_2M_MASK,
                                BLE_GAP_LE_PHY_CODED_ANY);

    int64_t t0 = esp_timer_get_time();
    if (open_channel(client))
    {
        result->peer_files = true;
        bool ok = client ? send_turn(result) && receive_turn(result)
                         : receive_turn(result) && send_turn(result);
        ESP_LOGI(TAG, "Files: %s in %lld ms", ok ? "done" : "broken off",
                 (esp_timer_get_time() - t0) / 1000);
    }
    else
    {
        ESP_LOGI(TAG, "Files: none, the peer has no channel");
    }
    if (!client)
    {
        // The client ends the link once it has the last result.
        for (int i = 0; i < END_TIMEOUT_MS / 50 && ble_link_conn != BLE_HS_CONN_HANDLE_NONE; i++)
        {
            vTaskDelay(pdMS_TO_TICKS(50));
        }
    }
    in_phase = false;
    rx_active = false;
    vStreamBufferDelete(stream);
    stream = NULL;
}

bool ble_file_reset(const char *send, const char *recv, uint32_t max)
{
    if (!pool_mem)
    {
        pool_mem = malloc(OS_MEMPOOL_BYTES(POOL_COUNT, POOL_BLOCK));
        if (!pool_mem || os_mempool_init(&pool, POOL_COUNT, POOL_BLOCK, pool_mem, "ble_file") != 0
            || os_mbuf_pool_init(&mbuf_pool, &pool, POOL_BLOCK, POOL_COUNT) != 0)
        {
            ESP_LOGE(TAG, "Files: no memory for the buffers");
            free(pool_mem);
            pool_mem = NULL;
            return false;
        }
    }
    snprintf(send_path, sizeof(send_path), "%s", send ? send : "");
    snprintf(recv_path, sizeof(recv_path), "%s", recv ? recv : "");
    recv_max = max;
    chan = NULL;
    tx_bytes = 0;
    rx_bytes = 0;
    rx_active = false;
    xSemaphoreTake(chan_up, 0);
    xSemaphoreTake(got_offer, 0);
    xSemaphoreTake(got_answer, 0);
    xSemaphoreTake(got_result, 0);
    xSemaphoreTake(got_data, 0);
    xSemaphoreTake(unstalled, 0);
    in_phase = true;  // the server may get the channel before its task runs
    return true;
}

void ble_file_release(void)
{
    in_phase = false;
    if (!pool_mem)
    {
        return;
    }
    // Every block back means the stack holds none: else keep it for the next.
    if (pool.mp_num_free != pool.mp_num_blocks)
    {
        ESP_LOGW(TAG, "Files: %u buffers still out, pool kept",
                 (unsigned)(pool.mp_num_blocks - pool.mp_num_free));
        return;
    }
    os_mempool_unregister(&pool);
    free(pool_mem);
    pool_mem = NULL;
}

bool ble_file_progress(uint32_t *sent, uint32_t *received)
{
    if (sent)
    {
        *sent = tx_bytes;
    }
    if (received)
    {
        *received = rx_bytes;
    }
    return stream != NULL;  // ble_file_run() under way
}

int ble_file_init(void)
{
    chan_up = xSemaphoreCreateBinary();
    got_offer = xSemaphoreCreateBinary();
    got_answer = xSemaphoreCreateBinary();
    got_result = xSemaphoreCreateBinary();
    got_data = xSemaphoreCreateBinary();
    unstalled = xSemaphoreCreateBinary();
    if (!chan_up || !got_offer || !got_answer || !got_result || !got_data || !unstalled)
    {
        return BLE_HS_ENOMEM;
    }
    return ble_l2cap_create_server(BLE_LINK_FILE_PSM, SDU_MTU, on_l2cap, NULL);
}
