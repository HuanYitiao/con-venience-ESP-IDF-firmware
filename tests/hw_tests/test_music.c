// Plays the own profile song (/self_profile/song.mp3) through the player
// module (middleware/player). UP/DOWN volume, PAIR/RIGHT stop: the same
// calls the UI will make.
#include "hw_tests_priv.h"

#if HW_TEST == HW_TEST_MUSIC

#include <stdio.h>
#include <sys/stat.h>

#include "contacts.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "player.h"
#include "sdcard.h"

static const char *TAG = "hw_test";

#define MUSIC_VOLUME_STEP 10

static SemaphoreHandle_t song_done;

static void on_done(player_result_t result, void *arg)
{
    static const char *const names[] = {"ended", "stopped", "failed"};
    ESP_LOGI(TAG, "Music: %s %s", (const char *)arg, names[result]);
    xSemaphoreGive(song_done);
}

void test_music_on_button(button_id_t id, button_action_t action)
{
    if (action != BUTTON_CLICK)
    {
        return;
    }
    switch (id)
    {
        case BUTTON_PAIR:
        case BUTTON_RIGHT:
            player_stop();  // the song reports "stopped"
            break;
        case BUTTON_UP:
        case BUTTON_DOWN:
        {
            int v = player_volume() + (id == BUTTON_UP ? MUSIC_VOLUME_STEP : -MUSIC_VOLUME_STEP);
            player_set_volume(v < 0 ? 0 : v > 100 ? 100 : v);
            ESP_LOGI(TAG, "Music: volume %u %%", player_volume());
            break;
        }
        default:
            break;
    }
}

// Needs +3.3V_PERIPH and the SPI bus, which display_start() brought up.
void test_music_run(bool display_ok)
{
    if (!display_ok)
    {
        ESP_LOGE(TAG, "Music: display/peripheral start failed, skipping");
        return;
    }
    bool present = false;
    if (sdcard_present(&present) != ESP_OK || !present)
    {
        ESP_LOGW(TAG, "Music: no card");
        return;
    }
    esp_err_t err = sdcard_mount();
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Music: SD mount failed: %s", esp_err_to_name(err));
        return;
    }

    struct stat st;
    if (stat(CONTACTS_SELF_SONG, &st) != 0)
    {
        ESP_LOGW(TAG, "Music: no %s", CONTACTS_SELF_SONG);
    }
    else if (!(song_done = xSemaphoreCreateBinary()) || (err = player_init()) != ESP_OK)
    {
        ESP_LOGE(TAG, "Music: player init failed: %s", esp_err_to_name(err));
    }
    else
    {
        ESP_LOGI(TAG, "Music: %ld bytes. UP/DOWN volume, PAIR/RIGHT stop.", (long)st.st_size);
        err = player_play(CONTACTS_SELF_SONG, on_done, CONTACTS_SELF_SONG);
        if (err == ESP_OK)
        {
            xSemaphoreTake(song_done, portMAX_DELAY);
        }
        else
        {
            ESP_LOGE(TAG, "Music: %s", esp_err_to_name(err));
        }
    }

    err = sdcard_unmount();
    ESP_LOGI(TAG, "Music: done, unmount %s", esp_err_to_name(err));
}

#endif
