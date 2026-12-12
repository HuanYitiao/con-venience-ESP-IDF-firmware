// Pairing: ACOM until contact, then one BLE transfer each way (the profiles,
// then on the same link the songs). Runs in the
// driver tasks (ACOM, BLE) and an esp_timer for the progress; the caller
// hears about it through its callback and saves the result in its own task.
//
// pairing_stop() can race a driver callback that is about to start the next
// step. Both take the lock: a step starts only while the pairing is active,
// and stop clears that flag before it stops the drivers.

#include "pairing.h"

#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#include "acom.h"
#include "ble_link.h"
#include "contacts.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static const char *TAG = "pairing";

#define PROGRESS_US (100 * 1000)

static SemaphoreHandle_t  lock;
static esp_timer_handle_t progress_timer;
static bool               active;
static pairing_cb_t       notify;

static uint8_t own[6];
static uint8_t own_type;
static uint8_t peer[6];
static uint8_t peer_type;

static uint8_t        pack[CONTACTS_PACK_MAX];
static size_t         pack_len;
static const uint8_t *received;  // ble_link's memory, valid until its next start
static size_t         received_len;
static int            last_percent;

// Song phase: from the profile's DONE to SONG_DONE. song_total is both
// songs' bytes once pairing_save() knows the peer's (0 until then).
static uint32_t                own_song_size;
static volatile bool           song_phase;
static volatile uint32_t       song_total;
static ble_link_files_result_t song_result;
static bool                    song_ready;  // song_result is the peer's song, unsaved
static char                    saved_uuid[CONTACT_UUID_LEN];

static void on_ble(bool success, const uint8_t *data, size_t len);

static void on_acom(acom_result_t result, const uint8_t addr[6], uint8_t type)
{
    xSemaphoreTake(lock, portMAX_DELAY);
    if (!active)
    {
        xSemaphoreGive(lock);
        return;
    }
    if (result == ACOM_TIMEOUT)
    {
        // Nobody there yet: keep listening, as the old firmware. The caller's
        // own timeout ends the wait.
        esp_err_t err = acom_start(own, own_type, on_acom);
        xSemaphoreGive(lock);
        if (err != ESP_OK)
        {
            ESP_LOGE(TAG, "ACOM restart failed: %s", esp_err_to_name(err));
        }
        return;
    }

    memcpy(peer, addr, sizeof(peer));
    peer_type = type;
    // As the old firmware: the lower address is the server.
    ble_link_role_t role = memcmp(own, peer, sizeof(own)) < 0 ? BLE_LINK_SERVER : BLE_LINK_CLIENT;
    ESP_LOGI(TAG, "Contact (%s), BLE as %s, sending %u bytes",
             result == ACOM_DONE_ACKED ? "acked" : "no ack",
             role == BLE_LINK_SERVER ? "server" : "client", (unsigned)pack_len);
    last_percent = -2;  // nothing reported yet
    esp_err_t err = ble_link_start(peer, peer_type, role, pack, pack_len, on_ble);
    if (err == ESP_OK)
    {
        esp_timer_start_periodic(progress_timer, PROGRESS_US);
    }
    xSemaphoreGive(lock);

    notify(PAIRING_EV_CONTACT, 1);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "BLE start failed: %s", esp_err_to_name(err));
        notify(PAIRING_EV_DONE, 0);
    }
}

static void song_progress(void)
{
    uint32_t sent = 0, received = 0;
    if (!ble_link_files_progress(&sent, &received))
    {
        return;  // channel not up yet, or done
    }
    uint32_t total = song_total;
    int      percent = -1;
    if (total > 0)
    {
        uint32_t done = sent + received;
        percent = done >= total ? 100 : (int)((uint64_t)done * 100 / total);
    }
    if (percent != last_percent)
    {
        last_percent = percent;
        notify(PAIRING_EV_SONG_PROGRESS, percent);
    }
}

static void on_progress(void *arg)
{
    if (song_phase)
    {
        song_progress();
        return;
    }
    uint16_t        done = 0, total = 0;
    ble_link_prog_t p = ble_link_progress(&done, &total);
    int             percent;
    if (p == BLE_LINK_PROG_ACTIVE && total > 0)
    {
        percent = done >= total ? 100 : (int)((uint32_t)done * 100 / total);
    }
    else if (p == BLE_LINK_PROG_INDETERMINATE)
    {
        percent = -1;
    }
    else
    {
        return;  // still connecting
    }
    if (percent != last_percent)
    {
        last_percent = percent;
        notify(PAIRING_EV_PROGRESS, percent);
    }
}

static void on_ble(bool success, const uint8_t *data, size_t len)
{
    xSemaphoreTake(lock, portMAX_DELAY);
    bool report = active;
    if (report)
    {
        received = success ? data : NULL;
        received_len = success ? len : 0;
    }
    if (success && len > 0)
    {
        song_phase = true;  // the songs follow; the timer goes on for them
        last_percent = -2;
    }
    else
    {
        esp_timer_stop(progress_timer);
    }
    xSemaphoreGive(lock);
    ESP_LOGI(TAG, "BLE %s, %u bytes", success ? "done" : "failed", (unsigned)len);
    if (report)
    {
        notify(PAIRING_EV_DONE, success && len > 0);
    }
}

static void on_files(const ble_link_files_result_t *result)
{
    esp_timer_stop(progress_timer);
    xSemaphoreTake(lock, portMAX_DELAY);
    bool report = active && song_phase;
    song_phase = false;
    if (report)
    {
        song_result = *result;
        song_ready = result->received;
    }
    xSemaphoreGive(lock);
    ESP_LOGI(TAG, "Songs: peer %s, ours %s, theirs %s (%u bytes)",
             result->peer_files ? "new" : "old/none", result->sent ? "sent" : "not sent",
             result->received ? "received" : "not received", (unsigned)result->recv_size);
    if (report)
    {
        notify(PAIRING_EV_SONG_DONE, result->received);
    }
}

esp_err_t pairing_init(void)
{
    lock = xSemaphoreCreateMutex();
    const esp_timer_create_args_t args = {.callback = on_progress, .name = "pairing"};
    if (!lock || esp_timer_create(&args, &progress_timer) != ESP_OK)
    {
        return ESP_ERR_NO_MEM;
    }
    int64_t   t0 = esp_timer_get_time();
    esp_err_t err = ble_link_init();
    if (err == ESP_OK)
    {
        err = ble_link_own_addr(own, &own_type);
    }
    if (err == ESP_OK)
    {
        err = acom_init();
    }
    if (err == ESP_OK)
    {
        ESP_LOGI(TAG, "Ready in %lld ms, own %02X:%02X:%02X:%02X:%02X:%02X",
                 (esp_timer_get_time() - t0) / 1000, own[0], own[1], own[2], own[3], own[4],
                 own[5]);
    }
    return err;
}

esp_err_t pairing_start(const char *own_song, pairing_cb_t cb)
{
    if (!lock || !cb)
    {
        return ESP_FAIL;  // not initialised; INVALID_STATE means no profile
    }
    pairing_stop();  // anything left over

    esp_err_t err = contacts_pack_self(pack, sizeof(pack), &pack_len);
    if (err != ESP_OK)
    {
        return err == ESP_ERR_NOT_FOUND ? ESP_ERR_INVALID_STATE : err;
    }

    struct stat st;
    own_song_size = own_song && stat(own_song, &st) == 0 ? (uint32_t)st.st_size : 0;
    err = ble_link_set_files(own_song_size ? own_song : NULL, CONTACTS_SONG_RX_TMP,
                             CONTACT_SONG_MAX, on_files);
    if (err != ESP_OK)
    {
        return err;
    }

    xSemaphoreTake(lock, portMAX_DELAY);
    notify = cb;
    received = NULL;
    received_len = 0;
    song_phase = false;
    song_total = 0;
    song_ready = false;
    saved_uuid[0] = '\0';
    active = true;
    err = acom_start(own, own_type, on_acom);
    if (err != ESP_OK)
    {
        active = false;
    }
    xSemaphoreGive(lock);
    ESP_LOGI(TAG, "Waiting for contact");
    return err;
}

void pairing_stop(void)
{
    if (!lock)
    {
        return;
    }
    xSemaphoreTake(lock, portMAX_DELAY);
    bool was_active = active;
    active = false;
    song_phase = false;
    xSemaphoreGive(lock);
    if (!was_active)
    {
        return;
    }
    esp_timer_stop(progress_timer);
    acom_stop();
    ble_link_stop();
    ESP_LOGI(TAG, "Stopped");
}

esp_err_t pairing_ble_off(void)
{
    pairing_stop();
    return ble_link_off();
}

esp_err_t pairing_ble_on(void)
{
    return ble_link_on();
}

int pairing_save(void)
{
    xSemaphoreTake(lock, portMAX_DELAY);
    const uint8_t *data = received;
    size_t         len = received_len;
    received = NULL;
    xSemaphoreGive(lock);
    if (!data)
    {
        return -1;
    }
    // The peer's song size, for the song progress.
    static contact_song_t song;
    contacts_package_song(data, len, &song);
    char      uuid[CONTACT_UUID_LEN];
    esp_err_t err = contacts_unpack_friend(data, len, uuid);
    if (err != ESP_OK)
    {
        ESP_LOGW(TAG, "Peer profile not saved: %s", esp_err_to_name(err));
        return -1;
    }
    xSemaphoreTake(lock, portMAX_DELAY);
    memcpy(saved_uuid, uuid, sizeof(saved_uuid));
    song_total = own_song_size + (song.size <= CONTACT_SONG_MAX ? song.size : 0);
    xSemaphoreGive(lock);
    return contacts_find_friend(uuid);
}

bool pairing_save_song(void)
{
    xSemaphoreTake(lock, portMAX_DELAY);
    bool                    ready = song_ready && saved_uuid[0];
    ble_link_files_result_t r = song_result;
    char                    uuid[CONTACT_UUID_LEN];
    memcpy(uuid, saved_uuid, sizeof(uuid));
    song_ready = false;
    xSemaphoreGive(lock);
    if (!ready)
    {
        remove(CONTACTS_SONG_RX_TMP);  // nothing, or a song without its profile
        return false;
    }
    esp_err_t err =
        contacts_install_friend_song(uuid, CONTACTS_SONG_RX_TMP, r.recv_size, r.recv_crc);
    if (err != ESP_OK)
    {
        ESP_LOGW(TAG, "Peer song not saved: %s", esp_err_to_name(err));
        remove(CONTACTS_SONG_RX_TMP);
        return false;
    }
    ESP_LOGI(TAG, "Peer song saved, %u bytes", (unsigned)r.recv_size);
    return true;
}
