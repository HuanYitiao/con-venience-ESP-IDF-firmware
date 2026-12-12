// Experiment: file transfer between two boards over a BLE L2CAP CoC channel.
// Touch (ACOM swaps the addresses), then the higher address connects and
// sends a file in 8 KB SDUs in three rounds: 2M PHY into the void, 2M PHY
// onto the SD card, 1M PHY onto the SD card. Then the two swap: the lower
// address sends the same rounds back over the same link. Logs throughput and
// CRC of each round on the sending side, and the negotiated LE data length.
//
// 2 and 16 KB SDUs were measured too (2026-12-11, 2M PHY, discarded): 64 and
// 104-113 KB/s against 99-101 KB/s for 8 KB. 8 KB was kept: 16 KB needs twice
// the MSYS blocks for a few percent.
//
// Runs on the full device and on the test rig (DevKit, SD module, ACOM, no
// MCP23017): without the expander it mounts the card straight away.
#include "hw_tests_priv.h"

#if HW_TEST == HW_TEST_BLE_FILE

#include <stdio.h>
#include <string.h>

#include "acom.h"
#include "ble_link.h"
#include "board_spi.h"
#include "esp_log.h"
#include "esp_rom_crc.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"
#include "host/ble_hs.h"
#include "mcp23017.h"
#include "sdcard.h"

static const char *TAG = "hw_test";

// One channel per SDU size, each on its own PSM from the first dynamic one.
// The receiver hands out credits for one SDU (its channel MTU) at a time, so
// the larger, the fewer round trips; the sender needs MSYS blocks for every
// frame of one SDU at once (see sdkconfig.defaults). More sizes need more
// channels (CONFIG_BT_NIMBLE_L2CAP_COC_MAX_NUM) and, for larger ones, more
// MSYS blocks.
#define BF_PSM_BASE 0x0080
static const uint16_t mtus[] = {8192};
#define MTU_COUNT (sizeof(mtus) / sizeof(mtus[0]))
#define BF_MTU_MAX 8192
#define BF_POOL_BLOCK 512
#define BF_POOL_COUNT 24  // one 8 KB SDU (~17 blocks) plus a small one
#define BF_FILE SDCARD_MOUNT_POINT "/ble_test.mp3"
#define BF_RX_FILE SDCARD_MOUNT_POINT "/ble_rx.bin"
#define BF_GEN_BYTES (1024 * 1024)  // without BF_FILE
#define BF_STREAM_BYTES (3 * BF_MTU_MAX)
#define BF_WRITE_BYTES 4096
#define BF_CONNECT_TRIES 5
#define BF_CONNECT_TIMEOUT_MS 3000
#define BF_ADV_TIMEOUT_MS 20000
#define BF_ROUND_TIMEOUT_MS 120000
// Sender: longest wait for the receiver's credits before giving up.
#define BF_STALL_TIMEOUT_MS 30000

// First byte of every SDU.
#define MSG_HEADER 'H'  // round, mode, size (u32 LE)
#define MSG_DATA 'D'    // payload
#define MSG_RESULT 'R'  // bytes, crc, elapsed ms, write ms (u32 LE each)
#define MSG_SWAP 'S'    // the sender is done: the receiver's turn, or the end

typedef struct
{
    uint8_t     phy_mask;
    bool        to_card;  // receiver writes to the SD card, else discards
    uint8_t     mtu_idx;  // into mtus[]
    const char *name;
} round_t;

static const round_t rounds[] = {
    {BLE_GAP_LE_PHY_2M_MASK, false, 0, "2M PHY, discard"},
    {BLE_GAP_LE_PHY_2M_MASK, true, 0, "2M PHY, to card"},
    {BLE_GAP_LE_PHY_1M_MASK, true, 0, "1M PHY, to card"},
};
#define ROUND_COUNT (sizeof(rounds) / sizeof(rounds[0]))

static os_membuf_t         pool_mem[OS_MEMPOOL_SIZE(BF_POOL_COUNT, BF_POOL_BLOCK)];
static struct os_mempool   pool;
static struct os_mbuf_pool mbuf_pool;
static uint8_t             own_addr_type;
static ble_addr_t          peer_addr;
static volatile uint16_t   conn_handle = BLE_HS_CONN_HANDLE_NONE;
static struct ble_l2cap_chan *volatile chan;
static volatile uint16_t chan_psm;       // of chan
static volatile uint16_t chan_our_mtu;   // the largest SDU we take
static volatile uint16_t chan_peer_mtu;  // the largest SDU we may send
static SemaphoreHandle_t evt;            // connect, channel up, result, ...
static SemaphoreHandle_t unstalled;      // sender: the last SDU is out
static volatile int      evt_status;

// Receiver state, written by the host task, read by the test task.
static StreamBufferHandle_t rx_stream;
static volatile bool        rx_active;
static volatile bool        rx_to_card;
static volatile bool        rx_pending;  // recv_ready postponed: stream was full
static volatile uint32_t    rx_size;
static volatile uint32_t    rx_bytes;
static volatile uint32_t    rx_crc;
static volatile int64_t     rx_t0;
static volatile bool        rx_swap;    // the peer sent MSG_SWAP
static SemaphoreHandle_t    rx_header;  // a header or a swap arrived, or the link dropped

// Sender: the receiver's result.
static volatile uint32_t res_bytes;
static volatile uint32_t res_crc;
static volatile uint32_t res_ms;
static volatile uint32_t res_write_ms;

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

static int give_rx_buffer(struct ble_l2cap_chan *c)
{
    struct os_mbuf *om = os_mbuf_get_pkthdr(&mbuf_pool, 0);
    if (!om)
    {
        ESP_LOGE(TAG, "BLE file: no rx buffer");
        return BLE_HS_ENOMEM;
    }
    int rc = ble_l2cap_recv_ready(c, om);
    if (rc != 0)
    {
        os_mbuf_free_chain(om);
    }
    return rc;
}

// Sends one small SDU; small ones do not stall.
static int send_small(const uint8_t *data, size_t len)
{
    struct os_mbuf *om = os_mbuf_get_pkthdr(&mbuf_pool, 0);
    if (!om)
    {
        return BLE_HS_ENOMEM;
    }
    if (os_mbuf_append(om, data, len) != 0)
    {
        os_mbuf_free_chain(om);
        return BLE_HS_ENOMEM;
    }
    int rc;
    while ((rc = ble_l2cap_send(chan, om)) == BLE_HS_EBUSY)
    {
        xSemaphoreTake(unstalled, pdMS_TO_TICKS(100));
    }
    if (rc != 0 && rc != BLE_HS_ESTALLED)
    {
        os_mbuf_free_chain(om);
    }
    return rc == BLE_HS_ESTALLED ? 0 : rc;
}

// Receiver side of an SDU, in the host task. Data goes into the stream for
// the test task when it is written to the card; the next SDU is only allowed
// (recv_ready) once a whole SDU fits in the stream again.
static void on_sdu(struct ble_l2cap_chan *c, struct os_mbuf *om)
{
    static uint8_t buf[BF_MTU_MAX];
    uint16_t       len = OS_MBUF_PKTLEN(om);
    if (len > sizeof(buf))
    {
        len = sizeof(buf);
    }
    os_mbuf_copydata(om, 0, len, buf);

    if (len >= 7 && buf[0] == MSG_HEADER)
    {
        rx_to_card = buf[2];
        rx_size = get32(buf + 3);
        rx_bytes = 0;
        rx_crc = 0;
        rx_t0 = esp_timer_get_time();
        rx_active = true;
        xSemaphoreGive(rx_header);
    }
    else if (len >= 1 && buf[0] == MSG_DATA && rx_active)
    {
        rx_crc = esp_rom_crc32_le(rx_crc, buf + 1, len - 1);
        rx_bytes += len - 1;
        if (rx_to_card)
        {
            xStreamBufferSend(rx_stream, buf + 1, len - 1, 0);  // room checked before
            if (xStreamBufferSpacesAvailable(rx_stream) < chan_our_mtu)
            {
                rx_pending = true;
                return;  // the test task gives the buffer once it has written
            }
        }
    }
    else if (len >= 1 && buf[0] == MSG_SWAP)
    {
        rx_swap = true;
        xSemaphoreGive(rx_header);
    }
    else if (len >= 17 && buf[0] == MSG_RESULT)
    {
        res_bytes = get32(buf + 1);
        res_crc = get32(buf + 5);
        res_ms = get32(buf + 9);
        res_write_ms = get32(buf + 13);
        evt_status = 0;
        xSemaphoreGive(evt);
    }
    give_rx_buffer(c);
}

static int on_l2cap(struct ble_l2cap_event *event, void *arg)
{
    struct ble_l2cap_chan_info info;
    switch (event->type)
    {
        case BLE_L2CAP_EVENT_COC_ACCEPT:
            chan = event->accept.chan;  // receiver; CONNECTED follows
            return give_rx_buffer(event->accept.chan);
        case BLE_L2CAP_EVENT_COC_CONNECTED:
            evt_status = event->connect.status;
            if (evt_status == 0)
            {
                if (ble_l2cap_get_chan_info(event->connect.chan, &info) == 0)
                {
                    chan_psm = info.psm;
                    chan_our_mtu = info.our_coc_mtu;
                    chan_peer_mtu = info.peer_coc_mtu;
                    ESP_LOGI(TAG,
                             "BLE file: channel up, PSM 0x%02x, our MTU %u MPS %u, peer MTU %u "
                             "MPS %u",
                             info.psm, info.our_coc_mtu, info.our_l2cap_mtu, info.peer_coc_mtu,
                             info.peer_l2cap_mtu);
                }
                chan = event->connect.chan;
            }
            xSemaphoreGive(evt);
            return 0;
        case BLE_L2CAP_EVENT_COC_DISCONNECTED:
            if (event->disconnect.chan == chan)
            {
                chan = NULL;
            }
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

static int on_gap(struct ble_gap_event *event, void *arg)
{
    struct ble_gap_conn_desc desc;
    switch (event->type)
    {
        case BLE_GAP_EVENT_CONNECT:
            evt_status = event->connect.status;
            if (evt_status == 0)
            {
                // Only the peer from ACOM.
                if (ble_gap_conn_find(event->connect.conn_handle, &desc) != 0
                    || memcmp(desc.peer_id_addr.val, peer_addr.val, 6) != 0)
                {
                    ble_gap_terminate(event->connect.conn_handle, BLE_ERR_REM_USER_CONN_TERM);
                    return 0;
                }
                conn_handle = event->connect.conn_handle;
                ble_gap_set_data_len(conn_handle, 251, 2120);
            }
            xSemaphoreGive(evt);
            return 0;
        case BLE_GAP_EVENT_DISCONNECT:
            ESP_LOGI(TAG, "BLE file: disconnected, reason 0x%x", event->disconnect.reason);
            conn_handle = BLE_HS_CONN_HANDLE_NONE;
            chan = NULL;
            rx_active = false;
            evt_status = BLE_HS_ENOTCONN;
            xSemaphoreGive(evt);
            xSemaphoreGive(unstalled);
            xSemaphoreGive(rx_header);
            return 0;
        case BLE_GAP_EVENT_PHY_UPDATE_COMPLETE:
            ESP_LOGI(TAG, "BLE file: PHY tx %u rx %u", event->phy_updated.tx_phy,
                     event->phy_updated.rx_phy);
            return 0;
        case BLE_GAP_EVENT_DATA_LEN_CHG:
            ESP_LOGI(TAG, "BLE file: data length tx %u bytes / %u us, rx %u bytes / %u us",
                     event->data_len_chg.max_tx_octets, event->data_len_chg.max_tx_time,
                     event->data_len_chg.max_rx_octets, event->data_len_chg.max_rx_time);
            return 0;
        case BLE_GAP_EVENT_CONN_UPDATE:
            if (ble_gap_conn_find(event->conn_update.conn_handle, &desc) == 0)
            {
                ESP_LOGI(TAG, "BLE file: interval %u.%02u ms", desc.conn_itvl * 125 / 100,
                         desc.conn_itvl * 125 % 100);
            }
            return 0;
        default:
            return 0;
    }
}

static void log_link(void)
{
    struct ble_gap_conn_desc desc;
    uint8_t                  tx_phy = 0;
    uint8_t                  rx_phy = 0;
    ble_gap_read_le_phy(conn_handle, &tx_phy, &rx_phy);
    if (ble_gap_conn_find(conn_handle, &desc) == 0)
    {
        ESP_LOGI(TAG, "BLE file: link: PHY tx %u rx %u (1 = 1M, 2 = 2M), interval %u.%02u ms",
                 tx_phy, rx_phy, desc.conn_itvl * 125 / 100, desc.conn_itvl * 125 % 100);
    }
}

// Nothing left over from an earlier run: a stale header signal would end
// this one before it starts, stale data would land in its file.
static void rx_reset(void)
{
    xSemaphoreTake(rx_header, 0);
    xStreamBufferReset(rx_stream);
    rx_active = false;
    rx_pending = false;
    rx_swap = false;
}

// ── The lower address advertises and takes the channel. ──

static bool advertise(void)
{
    struct ble_hs_adv_fields fields = {
        .flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP,
    };
    struct ble_gap_adv_params params = {
        .conn_mode = BLE_GAP_CONN_MODE_UND,
        .disc_mode = BLE_GAP_DISC_MODE_GEN,
    };
    xSemaphoreTake(evt, 0);
    int rc = ble_gap_adv_set_fields(&fields);
    if (rc == 0)
    {
        rc = ble_gap_adv_start(own_addr_type, NULL, BF_ADV_TIMEOUT_MS, &params, on_gap, NULL);
    }
    if (rc != 0)
    {
        ESP_LOGE(TAG, "BLE file: advertising failed: %d", rc);
        return false;
    }
    ESP_LOGI(TAG, "BLE file: lower address, advertising");
    if (xSemaphoreTake(evt, pdMS_TO_TICKS(BF_ADV_TIMEOUT_MS + 1000)) != pdTRUE
        || conn_handle == BLE_HS_CONN_HANDLE_NONE)
    {
        ble_gap_adv_stop();
        ESP_LOGW(TAG, "BLE file: the peer did not connect");
        return false;
    }
    return true;
}

// ── Receiving: rounds until the sender says it is done. ──

// True once the peer sent MSG_SWAP; false if the link dropped or went quiet.
static bool receive_rounds(void)
{
    ESP_LOGI(TAG, "BLE file: receiving");
    static uint8_t wbuf[BF_WRITE_BYTES];
    while (conn_handle != BLE_HS_CONN_HANDLE_NONE)
    {
        // One round: header, data, result.
        if (xSemaphoreTake(rx_header, pdMS_TO_TICKS(BF_ROUND_TIMEOUT_MS)) != pdTRUE)
        {
            return false;
        }
        if (rx_swap)
        {
            return true;
        }
        if (!rx_active)
        {
            return false;
        }
        bool  to_card = rx_to_card;
        FILE *f = to_card ? fopen(BF_RX_FILE, "wb") : NULL;
        if (to_card && !f)
        {
            ESP_LOGE(TAG, "BLE file: cannot open %s", BF_RX_FILE);
        }
        ESP_LOGI(TAG, "BLE file: receiving %lu bytes, %s", (unsigned long)rx_size,
                 to_card ? "to card" : "discarding");

        int64_t  write_us = 0;
        uint32_t written = 0;
        while (conn_handle != BLE_HS_CONN_HANDLE_NONE)
        {
            size_t n = to_card
                           ? xStreamBufferReceive(rx_stream, wbuf, sizeof(wbuf), pdMS_TO_TICKS(20))
                           : 0;
            if (n > 0)
            {
                int64_t t0 = esp_timer_get_time();
                if (f && fwrite(wbuf, 1, n, f) != n)
                {
                    ESP_LOGE(TAG, "BLE file: write failed");
                    fclose(f);
                    f = NULL;
                }
                write_us += esp_timer_get_time() - t0;
                written += n;
            }
            else if (!to_card)
            {
                vTaskDelay(pdMS_TO_TICKS(20));
            }
            if (rx_pending && xStreamBufferSpacesAvailable(rx_stream) >= chan_our_mtu && chan)
            {
                rx_pending = false;
                give_rx_buffer(chan);
            }
            bool all_in = rx_bytes >= rx_size;
            if (all_in && (!to_card || (written >= rx_bytes && xStreamBufferIsEmpty(rx_stream))))
            {
                break;
            }
        }
        if (f)
        {
            int64_t t0 = esp_timer_get_time();
            fclose(f);  // flushes the last cluster
            write_us += esp_timer_get_time() - t0;
            remove(BF_RX_FILE);
        }
        rx_active = false;
        uint32_t ms = (uint32_t)((esp_timer_get_time() - rx_t0) / 1000);

        uint8_t res[17] = {MSG_RESULT};
        put32(res + 1, rx_bytes);
        put32(res + 5, rx_crc);
        put32(res + 9, ms);
        put32(res + 13, (uint32_t)(write_us / 1000));
        ESP_LOGI(TAG, "BLE file: received %lu bytes in %lu ms, crc %08lx, card writes %lld ms",
                 (unsigned long)rx_bytes, (unsigned long)ms, (unsigned long)rx_crc,
                 write_us / 1000);
        if (chan)
        {
            send_small(res, sizeof(res));
        }
    }
    return false;
}

// ── Sending ──

static uint32_t gen_state;

static void gen_fill(uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; i++)
    {
        gen_state ^= gen_state << 13;
        gen_state ^= gen_state >> 17;
        gen_state ^= gen_state << 5;
        p[i] = (uint8_t)gen_state;
    }
}

static bool connect_to_peer(void)
{
    // 7.5 ms (asked as 7.5 to 15 ms, the controller took 15); supervision
    // timeout 4 s.
    const struct ble_gap_conn_params params = {
        .scan_itvl = 0x0010,
        .scan_window = 0x0010,
        .itvl_min = 6,
        .itvl_max = 6,
        .latency = 0,
        .supervision_timeout = 400,
        .min_ce_len = 0x0010,
        .max_ce_len = 0x0300,
    };
    for (int i = 0; i < BF_CONNECT_TRIES; i++)
    {
        xSemaphoreTake(evt, 0);
        int rc = ble_gap_connect(own_addr_type, &peer_addr, BF_CONNECT_TIMEOUT_MS, &params, on_gap,
                                 NULL);
        if (rc == 0 && xSemaphoreTake(evt, pdMS_TO_TICKS(BF_CONNECT_TIMEOUT_MS + 1000)) == pdTRUE
            && conn_handle != BLE_HS_CONN_HANDLE_NONE)
        {
            return true;
        }
        ble_gap_conn_cancel();
        ESP_LOGW(TAG, "BLE file: connect try %d failed (%d, %d)", i + 1, rc, evt_status);
        vTaskDelay(pdMS_TO_TICKS(500));
    }
    return false;
}

// Opens the channel for mtus[idx] unless it is the open one. Either side may
// open it; the other accepts on that PSM.
static bool use_channel(int idx)
{
    uint16_t psm = BF_PSM_BASE + idx;
    if (chan && chan_psm == psm)
    {
        return true;
    }
    if (chan)
    {
        ble_l2cap_disconnect(chan);
        for (int i = 0; i < 200 && chan; i++)
        {
            vTaskDelay(pdMS_TO_TICKS(10));
        }
        if (chan)
        {
            ESP_LOGE(TAG, "BLE file: old channel did not close");
            return false;
        }
    }
    struct os_mbuf *om = os_mbuf_get_pkthdr(&mbuf_pool, 0);
    xSemaphoreTake(evt, 0);
    int rc = om && conn_handle != BLE_HS_CONN_HANDLE_NONE
                 ? ble_l2cap_connect(conn_handle, psm, mtus[idx], om, on_l2cap, NULL)
                 : BLE_HS_ENOMEM;
    if (rc != 0 || xSemaphoreTake(evt, pdMS_TO_TICKS(5000)) != pdTRUE || !chan)
    {
        ESP_LOGE(TAG, "BLE file: channel for %u bytes failed: %d, %d", mtus[idx], rc, evt_status);
        if (rc != 0 && om)
        {
            os_mbuf_free_chain(om);
        }
        return false;
    }
    return true;
}

// Sends the whole file (or generated data) as one round. Returns false if
// the link broke.
static bool send_round(const round_t *r, int index)
{
    if (!use_channel(r->mtu_idx))
    {
        return false;
    }
    ble_gap_set_prefered_le_phy(conn_handle, r->phy_mask, r->phy_mask, BLE_GAP_LE_PHY_CODED_ANY);
    vTaskDelay(pdMS_TO_TICKS(500));
    log_link();

    FILE    *f = fopen(BF_FILE, "rb");
    uint32_t size = BF_GEN_BYTES;
    if (f)
    {
        fseek(f, 0, SEEK_END);
        size = (uint32_t)ftell(f);
        fseek(f, 0, SEEK_SET);
    }
    gen_state = 0x12345678;
    ESP_LOGI(TAG, "BLE file: round %d (%s): %lu bytes from %s", index + 1, r->name,
             (unsigned long)size, f ? BF_FILE : "generator");

    uint8_t hdr[7] = {MSG_HEADER, (uint8_t)index, r->to_card};
    put32(hdr + 3, size);
    xSemaphoreTake(evt, 0);
    int64_t t0 = esp_timer_get_time();
    int     rc = send_small(hdr, sizeof(hdr));

    static uint8_t buf[BF_MTU_MAX];
    const size_t   max_n = chan_peer_mtu - 1;  // one byte for the type
    uint32_t       sent = 0;
    uint32_t       crc = 0;
    int64_t        read_us = 0;
    while (rc == 0 && sent < size)
    {
        size_t  n = size - sent < max_n ? size - sent : max_n;
        int64_t tr = esp_timer_get_time();
        if (f)
        {
            n = fread(buf + 1, 1, n, f);
            if (n == 0)
            {
                ESP_LOGE(TAG, "BLE file: read failed");
                rc = BLE_HS_EUNKNOWN;
                break;
            }
        }
        else
        {
            gen_fill(buf + 1, n);
        }
        read_us += esp_timer_get_time() - tr;
        buf[0] = MSG_DATA;
        crc = esp_rom_crc32_le(crc, buf + 1, n);

        struct os_mbuf *om = os_mbuf_get_pkthdr(&mbuf_pool, 0);
        if (!om || os_mbuf_append(om, buf, n + 1) != 0)
        {
            ESP_LOGE(TAG, "BLE file: no tx buffer");
            if (om)
            {
                os_mbuf_free_chain(om);
            }
            rc = BLE_HS_ENOMEM;
            break;
        }
        // One SDU at a time: stalled means it is queued and waits for
        // credits; busy means the last one is still going.
        xSemaphoreTake(unstalled, 0);
        while ((rc = ble_l2cap_send(chan, om)) == BLE_HS_EBUSY && chan)
        {
            xSemaphoreTake(unstalled, pdMS_TO_TICKS(100));
        }
        if (rc == BLE_HS_ESTALLED)
        {
            // Queued; wait until it is all out. A receiver that is slow to
            // give credits (busy card) is waited for, not overrun: the next
            // SDU would not fit in the pool next to this one.
            int64_t t_wait = esp_timer_get_time();
            while (xSemaphoreTake(unstalled, pdMS_TO_TICKS(100)) != pdTRUE)
            {
                if (!chan || esp_timer_get_time() - t_wait > BF_STALL_TIMEOUT_MS * 1000LL)
                {
                    break;
                }
            }
            if (!chan)
            {
                rc = BLE_HS_ENOTCONN;
            }
            else if (esp_timer_get_time() - t_wait > BF_STALL_TIMEOUT_MS * 1000LL)
            {
                ESP_LOGE(TAG, "BLE file: no credits from the receiver for %d s",
                         BF_STALL_TIMEOUT_MS / 1000);
                rc = BLE_HS_ETIMEOUT;
                break;
            }
            else
            {
                rc = 0;
            }
        }
        else if (rc != 0)
        {
            os_mbuf_free_chain(om);
            ESP_LOGE(TAG, "BLE file: send failed: %d", rc);
            break;
        }
        sent += n;
    }
    if (f)
    {
        fclose(f);
    }
    if (rc != 0)
    {
        return false;
    }

    // The result comes once the receiver has everything on its card.
    if (xSemaphoreTake(evt, pdMS_TO_TICKS(BF_ROUND_TIMEOUT_MS)) != pdTRUE || evt_status != 0)
    {
        ESP_LOGE(TAG, "BLE file: no result from the receiver");
        return false;
    }
    int64_t  us = esp_timer_get_time() - t0;
    uint32_t kbs = us > 0 ? (uint32_t)((uint64_t)size * 1000000 / us / 1024) : 0;
    ESP_LOGI(TAG,
             "BLE file: round %d (%s): %lu KB in %lld ms = %lu KB/s, crc %s; sender reads %lld ms, "
             "receiver card writes %lu ms",
             index + 1, r->name, (unsigned long)(size / 1024), us / 1000, (unsigned long)kbs,
             res_bytes == size && res_crc == crc ? "OK" : "MISMATCH", read_us / 1000,
             (unsigned long)res_write_ms);
    return true;
}

// ── The higher address connects and opens the channel. ──

static bool open_channel(void)
{
    ESP_LOGI(TAG, "BLE file: higher address, connecting");
    if (!connect_to_peer())
    {
        return false;
    }
    if (!use_channel(rounds[0].mtu_idx))
    {
        ble_gap_terminate(conn_handle, BLE_ERR_REM_USER_CONN_TERM);
        return false;
    }
    return true;
}

// All rounds, then MSG_SWAP. False if the link broke on the way.
static bool send_rounds(void)
{
    ESP_LOGI(TAG, "BLE file: sending");
    for (int i = 0; i < (int)ROUND_COUNT; i++)
    {
        if (!send_round(&rounds[i], i))
        {
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    // The last round asked for 1M only. Left like that, this side would turn
    // down the peer's request for 2M when it sends next.
    ble_gap_set_prefered_le_phy(conn_handle, BLE_GAP_LE_PHY_1M_MASK | BLE_GAP_LE_PHY_2M_MASK,
                                BLE_GAP_LE_PHY_1M_MASK | BLE_GAP_LE_PHY_2M_MASK,
                                BLE_GAP_LE_PHY_CODED_ANY);
    const uint8_t swap = MSG_SWAP;
    return chan && send_small(&swap, 1) == 0;
}

// ── Setup and the ACOM loop ──

static SemaphoreHandle_t acom_done;
static uint8_t           acom_peer[6];
static uint8_t           acom_peer_type;
static bool              acom_ok;

static void on_acom(acom_result_t result, const uint8_t addr[6], uint8_t type)
{
    acom_ok = result != ACOM_TIMEOUT;
    if (acom_ok)
    {
        memcpy(acom_peer, addr, 6);
        acom_peer_type = type;
    }
    xSemaphoreGive(acom_done);
}

// The full device needs +3.3V_PERIPH and the SPI bus from display_start();
// the rig has neither the expander nor the rails and powers the card itself.
static bool card_start(bool display_ok)
{
    uint8_t   v;
    bool      rig = mcp23017_read_reg(MCP_IODIRA, &v) != ESP_OK;
    esp_err_t err;
    if (rig)
    {
        ESP_LOGI(TAG, "BLE file: no MCP23017, running as the test rig");
        err = board_spi_init();
        if (err != ESP_OK)
        {
            ESP_LOGE(TAG, "BLE file: SPI init failed: %s", esp_err_to_name(err));
            return false;
        }
    }
    else
    {
        bool present = false;
        if (!display_ok)
        {
            ESP_LOGE(TAG, "BLE file: display/peripheral start failed");
            return false;
        }
        if (sdcard_present(&present) != ESP_OK || !present)
        {
            ESP_LOGE(TAG, "BLE file: no card");
            return false;
        }
    }
    err = sdcard_mount();
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "BLE file: SD mount failed: %s", esp_err_to_name(err));
        return false;
    }
    return true;
}

void test_ble_file_run(bool display_ok)
{
    if (!card_start(display_ok))
    {
        return;
    }
    evt = xSemaphoreCreateBinary();
    unstalled = xSemaphoreCreateBinary();
    rx_header = xSemaphoreCreateBinary();
    acom_done = xSemaphoreCreateBinary();
    rx_stream = xStreamBufferCreate(BF_STREAM_BYTES, 1);
    if (!evt || !unstalled || !rx_header || !acom_done || !rx_stream
        || os_mempool_init(&pool, BF_POOL_COUNT, BF_POOL_BLOCK, pool_mem, "bf_pool") != 0
        || os_mbuf_pool_init(&mbuf_pool, &pool, BF_POOL_BLOCK, BF_POOL_COUNT) != 0)
    {
        ESP_LOGE(TAG, "BLE file: out of memory");
        return;
    }

    uint8_t   own[6];
    esp_err_t err = ble_link_init();  // starts the NimBLE host
    if (err == ESP_OK)
    {
        err = ble_link_own_addr(own, &own_addr_type);
    }
    if (err == ESP_OK)
    {
        err = acom_init();
    }
    int rc = 0;
    for (int i = 0; err == ESP_OK && rc == 0 && i < (int)MTU_COUNT; i++)
    {
        rc = ble_l2cap_create_server(BF_PSM_BASE + i, mtus[i], on_l2cap, NULL);
    }
    if (err != ESP_OK || rc != 0)
    {
        ESP_LOGE(TAG, "BLE file: setup failed: %s, %d", esp_err_to_name(err), rc);
        return;
    }
    ESP_LOGI(TAG, "BLE file: own %02X:%02X:%02X:%02X:%02X:%02X. Touch the other board.", own[0],
             own[1], own[2], own[3], own[4], own[5]);

    for (;;)
    {
        if (acom_start(own, own_addr_type, on_acom) != ESP_OK)
        {
            return;
        }
        xSemaphoreTake(acom_done, portMAX_DELAY);
        if (!acom_ok)
        {
            continue;
        }
        peer_addr.type = acom_peer_type;
        for (int i = 0; i < 6; i++)
        {
            peer_addr.val[i] = acom_peer[5 - i];  // ACOM sends MSB first
        }
        // The higher address connects and sends first; then the two swap.
        // The lower one waits for the end (the higher one disconnects).
        rx_reset();
        if (memcmp(own, acom_peer, 6) < 0)
        {
            if (advertise() && receive_rounds())
            {
                send_rounds();
            }
        }
        else
        {
            vTaskDelay(pdMS_TO_TICKS(300));  // let the peer start advertising
            if (open_channel())
            {
                if (send_rounds())
                {
                    receive_rounds();
                }
                if (conn_handle != BLE_HS_CONN_HANDLE_NONE)
                {
                    ble_gap_terminate(conn_handle, BLE_ERR_REM_USER_CONN_TERM);
                }
            }
        }
        // Wait for the link to be gone before the next touch.
        while (conn_handle != BLE_HS_CONN_HANDLE_NONE)
        {
            vTaskDelay(pdMS_TO_TICKS(100));
        }
        ESP_LOGI(TAG, "BLE file: done, touch again for another run");
        vTaskDelay(pdMS_TO_TICKS(3000));
    }
}

#endif
