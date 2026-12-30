#include "bad_apple.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "board_pins.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mcp23017.h"
#include "player.h"
#include "st75256.h"

static const char *TAG = "bad_apple";

#define FRAMES_PATH  "/sdcard/bad_apple/frames.bin"
#define AUDIO_PATH   "/sdcard/bad_apple/audio.mp3"
#define MAGIC        "BAPL"
#define HEADER_SIZE  8
#define FRAME_W      256
#define FRAME_H      128
#define PAGE_H       4
#define PAGES        (FRAME_H / PAGE_H)
#define FRAME_BYTES  (PAGES * FRAME_W)

static uint8_t frame_buf[FRAME_BYTES];

static bool left_pressed(void)
{
    uint8_t gpiob = 0;
    if (mcp23017_read_reg(MCP_GPIOB, &gpiob) != ESP_OK)
    {
        return false;
    }
    return !((gpiob >> PIN_MCP_BTN_LEFT) & 1);  // active low
}

bool bad_apple_triggered(void)
{
    uint8_t gpiob = 0;
    if (mcp23017_read_reg(MCP_GPIOB, &gpiob) != ESP_OK)
    {
        return false;
    }
    bool up   = !((gpiob >> PIN_MCP_BTN_UP)   & 1);
    bool down = !((gpiob >> PIN_MCP_BTN_DOWN)  & 1);
    return up && down;
}

void bad_apple_play(void)
{
    FILE *f = fopen(FRAMES_PATH, "rb");
    if (!f)
    {
        ESP_LOGE(TAG, "Cannot open %s", FRAMES_PATH);
        return;
    }

    uint8_t header[HEADER_SIZE];
    if (fread(header, 1, HEADER_SIZE, f) != HEADER_SIZE
        || memcmp(header, MAGIC, 4) != 0)
    {
        ESP_LOGE(TAG, "Bad header in %s", FRAMES_PATH);
        fclose(f);
        return;
    }

    uint16_t n_frames = (uint16_t)(header[4] | (header[5] << 8));
    uint8_t  fps      = header[6];
    if (fps == 0) fps = 15;
    int64_t  frame_us = 1000000 / fps;
    ESP_LOGI(TAG, "%u frames at %u fps", n_frames, fps);

    player_init();
    esp_err_t audio_err = player_play(AUDIO_PATH, NULL, NULL);
    if (audio_err != ESP_OK)
    {
        ESP_LOGW(TAG, "Audio unavailable (%s), playing silent", esp_err_to_name(audio_err));
    }

    int64_t t_start = esp_timer_get_time();

    for (uint16_t i = 0; i < n_frames; i++)
    {
        if (left_pressed())
        {
            ESP_LOGI(TAG, "LEFT pressed, stopping at frame %u", i);
            break;
        }

        if (fread(frame_buf, 1, FRAME_BYTES, f) != FRAME_BYTES)
        {
            ESP_LOGW(TAG, "Short read at frame %u", i);
            break;
        }

        for (int p = 0; p < PAGES; p++)
        {
            st75256_write(0, p, FRAME_W, 1, frame_buf + p * FRAME_W);
        }

        int64_t t_next = t_start + (int64_t)(i + 1) * frame_us;
        int64_t now    = esp_timer_get_time();
        if (t_next > now)
        {
            vTaskDelay(pdMS_TO_TICKS((t_next - now) / 1000));
        }
    }

    fclose(f);
    player_stop();
    ESP_LOGI(TAG, "Done");
}
