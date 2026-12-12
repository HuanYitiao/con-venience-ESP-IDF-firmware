// The test rig as a pairing peer: pairs with the device in a loop, through
// the same pairing module (profile, then song), and logs each round. The
// rig (DevKit, SD module, ACOM, no MCP23017) has no display or buttons:
// every pairing just starts the next. On the full device it runs too.
//
// The rig's card needs /self_profile with profile.json (a name, no uuid:
// one is made), avatar.bin and, to send one, song.mp3 (its "song" entry is
// written at start).
#include "hw_tests_priv.h"

#if HW_TEST == HW_TEST_PAIR_PEER

#include <stdio.h>
#include <sys/stat.h>

#include "board_spi.h"
#include "contacts.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "mcp23017.h"
#include "pairing.h"
#include "sdcard.h"

static const char *TAG = "hw_test";

#define PP_WAIT_MS 30000  // one pairing start: ACOM waits this long for the peer
#define PP_PAUSE_MS 3000  // between rounds, to part the boards
#define PP_QUEUE_LEN 16

typedef struct
{
    pairing_event_t event;
    int             arg;
} pp_event_t;

static QueueHandle_t events;

static void on_pairing(pairing_event_t event, int arg)
{
    const pp_event_t e = {event, arg};
    if (xQueueSend(events, &e, 0) != pdTRUE && event != PAIRING_EV_PROGRESS
        && event != PAIRING_EV_SONG_PROGRESS)
    {
        ESP_LOGW(TAG, "Pair peer: event %d dropped", event);
    }
}

static bool card_start(bool display_ok)
{
    uint8_t   v;
    bool      rig = mcp23017_read_reg(MCP_IODIRA, &v) != ESP_OK;
    esp_err_t err;
    if (rig)
    {
        ESP_LOGI(TAG, "Pair peer: no MCP23017, running as the test rig");
        err = board_spi_init();
        if (err != ESP_OK)
        {
            ESP_LOGE(TAG, "Pair peer: SPI init failed: %s", esp_err_to_name(err));
            return false;
        }
    }
    else
    {
        bool present = false;
        if (!display_ok || sdcard_present(&present) != ESP_OK || !present)
        {
            ESP_LOGE(TAG, "Pair peer: no display or no card");
            return false;
        }
    }
    err = sdcard_mount();
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Pair peer: SD mount failed: %s", esp_err_to_name(err));
        return false;
    }
    return true;
}

static uint32_t ms_since(int64_t t0)
{
    return (uint32_t)((esp_timer_get_time() - t0) / 1000);
}

// The friend's song as now on the card.
static void log_friend_song(int index)
{
    static contact_t friend_contact;  // 4.8 KB
    char             path[CONTACTS_PATH_MAX];
    struct stat      st;
    if (index < 0 || contacts_load_friend(index, &friend_contact) != ESP_OK)
    {
        ESP_LOGW(TAG, "Pair peer: friend %d not loaded", index);
        return;
    }
    const contact_song_t *s = &friend_contact.song;
    bool on_card = contacts_song_path(&friend_contact, false, path) && stat(path, &st) == 0;
    ESP_LOGI(TAG, "Pair peer: friend \"%s\", song %u bytes crc %08lx \"%s\", file %s (%ld bytes)",
             friend_contact.name, (unsigned)s->size, (unsigned long)s->crc32, s->title,
             on_card ? "there" : "missing", on_card ? (long)st.st_size : 0L);
}

// One pairing, start to end. False if it did not start.
static bool one_round(int round, const char *own_song)
{
    esp_err_t err = pairing_start(own_song, on_pairing);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Pair peer: start failed: %s", esp_err_to_name(err));
        return false;
    }
    ESP_LOGI(TAG, "Pair peer %d: touch the device (in pairing mode)", round);
    int64_t    t_start = esp_timer_get_time();
    int64_t    t_contact = 0, t_profile = 0;
    int        friend_index = -1;
    int        last_song_log = -10;
    pp_event_t e;
    for (;;)
    {
        TickType_t wait = t_contact ? portMAX_DELAY : pdMS_TO_TICKS(PP_WAIT_MS);
        if (xQueueReceive(events, &e, wait) != pdTRUE)
        {
            ESP_LOGI(TAG, "Pair peer %d: no contact in %d s, again", round, PP_WAIT_MS / 1000);
            pairing_stop();
            return true;
        }
        switch (e.event)
        {
            case PAIRING_EV_CONTACT:
                t_contact = esp_timer_get_time();
                ESP_LOGI(TAG, "Pair peer %d: contact after %lu ms", round,
                         (unsigned long)ms_since(t_start));
                break;
            case PAIRING_EV_PROGRESS:
                break;
            case PAIRING_EV_DONE:
                t_profile = esp_timer_get_time();
                ESP_LOGI(TAG, "Pair peer %d: profile %s in %lu ms", round,
                         e.arg ? "received" : "failed", (unsigned long)ms_since(t_contact));
                if (!e.arg)
                {
                    pairing_stop();
                    return true;
                }
                friend_index = pairing_save();
                ESP_LOGI(TAG, "Pair peer %d: profile %s (saving took %lu ms)", round,
                         friend_index >= 0 ? "saved" : "not saved",
                         (unsigned long)((esp_timer_get_time() - t_profile) / 1000));
                break;
            case PAIRING_EV_SONG_PROGRESS:
                if (e.arg >= last_song_log + 10 || e.arg == 100)
                {
                    last_song_log = e.arg;
                    ESP_LOGI(TAG, "Pair peer %d: songs %d%%", round, e.arg);
                }
                break;
            case PAIRING_EV_SONG_DONE:
            {
                ESP_LOGI(TAG, "Pair peer %d: songs over in %lu ms, theirs %s", round,
                         (unsigned long)((esp_timer_get_time() - t_profile) / 1000),
                         e.arg ? "received" : "not received");
                int64_t t_save = esp_timer_get_time();
                bool    saved = pairing_save_song();
                ESP_LOGI(TAG, "Pair peer %d: song %s (%lu ms); contact to end %lu ms", round,
                         saved ? "saved" : "not saved", (unsigned long)ms_since(t_save),
                         (unsigned long)ms_since(t_contact));
                log_friend_song(friend_index);
                pairing_stop();
                return true;
            }
        }
    }
}

void test_pair_peer_run(bool display_ok)
{
    if (!card_start(display_ok))
    {
        return;
    }
    events = xQueueCreate(PP_QUEUE_LEN, sizeof(pp_event_t));
    if (!events)
    {
        ESP_LOGE(TAG, "Pair peer: out of memory");
        return;
    }
    char uuid[CONTACT_UUID_LEN];
    if (contacts_ensure_self_uuid(NULL, uuid) != ESP_OK)
    {
        ESP_LOGE(TAG, "Pair peer: no /self_profile/profile.json on the card");
        return;
    }
    contacts_sync_self_song();
    contacts_list_friends();

    static contact_t self;  // 4.8 KB
    char             song[CONTACTS_PATH_MAX];
    const char      *own_song = NULL;
    if (contacts_load_self(&self) == ESP_OK && contacts_song_path(&self, true, song))
    {
        own_song = song;
    }
    ESP_LOGI(TAG, "Pair peer: \"%s\" %s, song %u bytes crc %08lx", self.name, uuid,
             (unsigned)self.song.size, (unsigned long)self.song.crc32);

    esp_err_t err = pairing_init();
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Pair peer: pairing init failed: %s", esp_err_to_name(err));
        return;
    }
    for (int round = 1;; round++)
    {
        if (!one_round(round, own_song))
        {
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(PP_PAUSE_MS));
    }
}

#endif
