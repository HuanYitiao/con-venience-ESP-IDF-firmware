#include <stdio.h>
#include <stdint.h>
#include <string.h>

#include "board_i2c.h"
#include "board_spi.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mcp23017.h"
#include "nvs_flash.h"
#include "pcf85063a.h"
#include "player.h"
#include "power.h"
#include "sdcard.h"
#include "st75256.h"

static const char *TAG = "bad_apple";

#define FRAMES_PATH "/sdcard/bad_apple/frames.bin"
#define AUDIO_PATH  "/sdcard/bad_apple/audio.mp3"

#define FRAME_W     256
#define FRAME_H     128
#define PAGE_H      4
#define PAGES       (FRAME_H / PAGE_H)
#define FRAME_BYTES (PAGES * FRAME_W)  // 8192

// frames.bin header: "BAPL" + uint16 frame_count + uint8 fps + uint8 reserved
#define MAGIC       "BAPL"
#define HEADER_SIZE 8

static uint8_t frame_buf[FRAME_BYTES];

static void play(void)
{
    FILE *f = fopen(FRAMES_PATH, "rb");
    if (!f)
    {
        ESP_LOGE(TAG, "Cannot open %s", FRAMES_PATH);
        return;
    }

    // Read and verify header.
    uint8_t header[HEADER_SIZE];
    if (fread(header, 1, HEADER_SIZE, f) != HEADER_SIZE
        || memcmp(header, MAGIC, 4) != 0)
    {
        ESP_LOGE(TAG, "Bad header");
        fclose(f);
        return;
    }
    uint16_t n_frames = (uint16_t)(header[4] | (header[5] << 8));
    uint8_t  fps      = header[6];
    if (fps == 0) fps = 15;
    ESP_LOGI(TAG, "%u frames at %u fps", n_frames, fps);

#ifdef TEST_FIRST_FRAME
    // Show only one frame and hold for 10 s, then restart.
    fseek(f, FRAME_BYTES * 100, SEEK_CUR);  // skip to frame 100
    if (fread(frame_buf, 1, FRAME_BYTES, f) == FRAME_BYTES)
    {
        for (int p = 0; p < PAGES; p++)
        {
            st75256_write(0, p, FRAME_W, 1, frame_buf + p * FRAME_W);
        }
        ESP_LOGI(TAG, "First frame displayed, holding 10 s");
        vTaskDelay(pdMS_TO_TICKS(10000));
    }
    fclose(f);
    return;
#endif

    int64_t frame_us = 1000000 / fps;

    // Start audio. player_play is async; video loop drives timing.
    esp_err_t err = player_init();
    if (err == ESP_OK)
    {
        err = player_play(AUDIO_PATH, NULL, NULL);
        if (err != ESP_OK)
        {
            ESP_LOGW(TAG, "Audio failed (%s), playing silent", esp_err_to_name(err));
        }
    }

    int64_t t_start = esp_timer_get_time();

    for (uint16_t i = 0; i < n_frames; i++)
    {
        if (fread(frame_buf, 1, FRAME_BYTES, f) != FRAME_BYTES)
        {
            ESP_LOGW(TAG, "Short read at frame %u", i);
            break;
        }

        // Write full screen: 32 pages of 256 bytes each.
        for (int p = 0; p < PAGES; p++)
        {
            st75256_write(0, p, FRAME_W, 1, frame_buf + p * FRAME_W);
        }

        // Wait until it is time for the next frame.
        int64_t now   = esp_timer_get_time();
        int64_t t_next = t_start + (int64_t)(i + 1) * frame_us;
        if (t_next > now)
        {
            vTaskDelay(pdMS_TO_TICKS((t_next - now) / 1000));
        }
    }

    fclose(f);
    player_stop();

    int64_t elapsed_ms = (esp_timer_get_time() - t_start) / 1000;
    ESP_LOGI(TAG, "Done in %lld ms", elapsed_ms);
}

void app_main(void)
{
    // Minimal boot: power, I2C, SPI, display, SD card.
    esp_err_t err = board_i2c_init();
    if (err == ESP_OK) err = mcp23017_init();
    pcf85063a_init();  // failure is non-fatal; power_early_init() tolerates it
    if (err == ESP_OK) err = power_early_init();
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Power init failed: %s", esp_err_to_name(err));
        goto restart;
    }

    err = power_periph_on();
    if (err == ESP_OK) err = board_spi_init();
    if (err == ESP_OK) err = st75256_init();
    if (err == ESP_OK) err = st75256_set_backlight(100);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Display init failed: %s", esp_err_to_name(err));
        goto restart;
    }

    // NVS needed by sdcard.
    err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND)
    {
        nvs_flash_erase();
        err = nvs_flash_init();
    }

    err = sdcard_mount();
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "SD mount failed: %s", esp_err_to_name(err));
        goto restart;
    }

    play();

    sdcard_unmount();
    st75256_sleep();
    power_periph_off();

restart:
    ESP_LOGI(TAG, "Restarting into main firmware");
    vTaskDelay(pdMS_TO_TICKS(500));
    esp_restart();
}
