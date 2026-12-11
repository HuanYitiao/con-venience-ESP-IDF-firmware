// Experiment: plays the MP3 files in the SD card root through the MAX98357A,
// decoded with espressif/esp_audio_codec.
#include "hw_tests_priv.h"

#if HW_TEST == HW_TEST_MUSIC

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "esp_audio_simple_dec.h"
#include "esp_log.h"
#include "esp_mp3_dec.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"
#include "max98357a.h"
#include "sdcard.h"

static const char *TAG = "hw_test";

#define MUSIC_MAX_FILES 32
// ~370 ms at 44.1 kHz mono, to ride over slow card reads and slow frames.
#define MUSIC_STREAM_BYTES (32 * 1024)
// Played only once the stream is this full (or the file is all decoded).
#define MUSIC_PREFILL_BYTES (MUSIC_STREAM_BYTES / 2)
#define MUSIC_READ_BYTES 4096
// One MP3 frame: 1152 samples x 2 channels x 16 bit. Grown if the decoder asks.
#define MUSIC_PCM_BYTES (1152 * 2 * 2)
#define MUSIC_PLAY_SAMPLES 512
// The decoder needs a deep stack (esp_audio_codec's tests use ~20 KB).
#define MUSIC_READER_STACK (20 * 1024)
#define MUSIC_VOLUME_DEFAULT 50  // %: a full-scale song on the small speaker may distort
#define MUSIC_VOLUME_STEP 10

// Set by the buttons, read by the player and the reader.
static volatile int  volume = MUSIC_VOLUME_DEFAULT;
static volatile bool skip;

// Reader task -> player. The reader sets done as its very last access.
static StreamBufferHandle_t        stream;
static volatile bool               reader_stop;
static volatile bool               reader_done;
static volatile bool               reader_info_ok;  // reader_info is valid
static esp_audio_simple_dec_info_t reader_info;
static FILE                       *reader_file;
static uint32_t                    reader_bytes;
static uint64_t                    reader_samples;    // decoded, per channel
static int64_t                     reader_read_us;    // time in fread
static int64_t                     reader_decode_us;  // time in the decoder

// Mixes 16 bit PCM down to mono at the current volume, in place.
static size_t to_mono(int16_t *pcm, size_t bytes, uint8_t channels)
{
    const int vol = volume;
    size_t    count = bytes / sizeof(int16_t) / channels;
    for (size_t i = 0; i < count; i++)
    {
        int32_t s = pcm[i * channels];
        if (channels == 2)
        {
            s = (s + pcm[i * 2 + 1]) / 2;
        }
        pcm[i] = (int16_t)(s * vol / 100);
    }
    return count;
}

static void send_pcm(const int16_t *pcm, size_t samples)
{
    const uint8_t *p = (const uint8_t *)pcm;
    size_t         bytes = samples * sizeof(int16_t);  // even: the player never gets half a sample
    while (bytes > 0 && !reader_stop)
    {
        size_t sent = xStreamBufferSend(stream, p, bytes, pdMS_TO_TICKS(100));
        p += sent;
        bytes -= sent;
    }
}

// Reads the file, decodes it and feeds mono PCM into the stream. The simple
// decoder takes any slice of the file and finds the frames itself (and skips
// ID3 tags); it may consume only part of what it is given.
static void reader_task(void *arg)
{
    static uint8_t                in[MUSIC_READ_BYTES];
    size_t                        have = 0;
    bool                          eof = false;
    esp_audio_simple_dec_handle_t dec = NULL;
    uint32_t                      pcm_len = MUSIC_PCM_BYTES;
    uint8_t                      *pcm = malloc(pcm_len);

    esp_audio_simple_dec_cfg_t cfg = {.dec_type = ESP_AUDIO_SIMPLE_DEC_TYPE_MP3};
    esp_audio_err_t ret = pcm ? esp_audio_simple_dec_open(&cfg, &dec) : ESP_AUDIO_ERR_MEM_LACK;
    if (ret != ESP_AUDIO_ERR_OK)
    {
        ESP_LOGE(TAG, "Music: decoder open failed: %d", ret);
    }

    while (ret == ESP_AUDIO_ERR_OK && !reader_stop)
    {
        if (!eof && have < sizeof(in))
        {
            int64_t t0 = esp_timer_get_time();
            size_t  got = fread(in + have, 1, sizeof(in) - have, reader_file);
            reader_read_us += esp_timer_get_time() - t0;
            eof = got == 0;
            have += got;
            reader_bytes += got;
        }
        if (have == 0 && eof)
        {
            break;
        }

        esp_audio_simple_dec_raw_t raw = {.buffer = in, .len = have, .eos = eof};
        esp_audio_simple_dec_out_t out = {.buffer = pcm, .len = pcm_len};
        int64_t                    t0 = esp_timer_get_time();
        ret = esp_audio_simple_dec_process(dec, &raw, &out);
        reader_decode_us += esp_timer_get_time() - t0;
        if (ret == ESP_AUDIO_ERR_BUFF_NOT_ENOUGH)
        {
            uint8_t *bigger = realloc(pcm, out.needed_size);
            if (!bigger)
            {
                ret = ESP_AUDIO_ERR_MEM_LACK;
                break;
            }
            pcm = bigger;
            pcm_len = out.needed_size;
            ret = ESP_AUDIO_ERR_OK;
            continue;  // the input was not used: same again
        }
        if (ret != ESP_AUDIO_ERR_OK)
        {
            ESP_LOGE(TAG, "Music: decode failed: %d", ret);
            break;
        }

        if (out.decoded_size > 0)
        {
            if (!reader_info_ok)
            {
                esp_audio_simple_dec_get_info(dec, &reader_info);
                if (reader_info.bits_per_sample != 16 || reader_info.channel < 1
                    || reader_info.channel > 2)
                {
                    ESP_LOGE(TAG, "Music: %u bit, %u ch: want 16 bit mono or stereo",
                             reader_info.bits_per_sample, reader_info.channel);
                    break;
                }
                reader_info_ok = true;
            }
            size_t samples = to_mono((int16_t *)pcm, out.decoded_size, reader_info.channel);
            reader_samples += samples;
            send_pcm((const int16_t *)pcm, samples);
        }

        memmove(in, in + raw.consumed, have - raw.consumed);
        have -= raw.consumed;
        // No progress: wait for more input, unless there is none to come or
        // no room for it.
        if (raw.consumed == 0 && out.decoded_size == 0 && (eof || have == sizeof(in)))
        {
            if (!eof)
            {
                ESP_LOGE(TAG, "Music: decoder stuck on %u bytes", (unsigned)have);
            }
            break;
        }
    }

    if (dec)
    {
        esp_audio_simple_dec_close(dec);
    }
    free(pcm);
    reader_done = true;
    vTaskDelete(NULL);
}

static void play_file(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f)
    {
        ESP_LOGE(TAG, "Music: cannot open %s", path);
        return;
    }
    stream = xStreamBufferCreate(MUSIC_STREAM_BYTES, 1);
    if (!stream)
    {
        ESP_LOGE(TAG, "Music: no memory for the stream");
        fclose(f);
        return;
    }
    reader_file = f;
    reader_stop = false;
    reader_done = false;
    reader_info_ok = false;
    reader_bytes = 0;
    reader_samples = 0;
    reader_read_us = 0;
    reader_decode_us = 0;
    skip = false;
    // Above the player (main task, priority 1), so reading and decoding run
    // whenever there is room in the stream.
    if (xTaskCreate(reader_task, "music_rd", MUSIC_READER_STACK, NULL, 5, NULL) != pdPASS)
    {
        ESP_LOGE(TAG, "Music: no reader task");
        vStreamBufferDelete(stream);
        fclose(f);
        return;
    }

    while (!reader_done && xStreamBufferBytesAvailable(stream) < MUSIC_PREFILL_BYTES)
    {
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    esp_err_t err = ESP_FAIL;
    if (reader_info_ok)
    {
        // The decoder leaves bitrate at 0 here: worked out at the end instead.
        ESP_LOGI(TAG, "Music: %s, %lu Hz, %u ch", path, (unsigned long)reader_info.sample_rate,
                 reader_info.channel);
        err = max98357a_pcm_begin(reader_info.sample_rate);
        if (err != ESP_OK)
        {
            ESP_LOGE(TAG, "Music: pcm_begin failed: %s", esp_err_to_name(err));
        }
    }
    else
    {
        ESP_LOGE(TAG, "Music: %s: nothing decoded", path);
    }

    int     underruns = 0;
    int64_t t_start = esp_timer_get_time();
    while (err == ESP_OK && !skip)
    {
        static int16_t buf[MUSIC_PLAY_SAMPLES];
        size_t         n = xStreamBufferReceive(stream, buf, sizeof(buf), 0);
        if (n == 0)
        {
            // done is set after the last send: done and empty means finished.
            if (reader_done && xStreamBufferIsEmpty(stream))
            {
                break;
            }
            underruns++;  // the reader fell behind; the DMA plays zeros meanwhile
            n = xStreamBufferReceive(stream, buf, sizeof(buf), pdMS_TO_TICKS(100));
            if (n == 0)
            {
                continue;
            }
        }
        err = max98357a_pcm_write(buf, n / sizeof(int16_t));
    }
    int64_t t_play = esp_timer_get_time() - t_start;
    if (reader_info_ok)
    {
        esp_err_t end_err = max98357a_pcm_end();
        if (err == ESP_OK)
        {
            err = end_err;
        }
    }

    reader_stop = true;
    while (!reader_done)
    {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    vStreamBufferDelete(stream);
    stream = NULL;
    fclose(f);

    // Average bitrate: bytes read over the audio decoded from them. Counts
    // tags (cover art) too, and on a skip up to one read ahead.
    uint64_t kbps =
        reader_info_ok && reader_samples
            ? (uint64_t)reader_bytes * 8 * reader_info.sample_rate / reader_samples / 1000
            : 0;
    // Shares of the playing time: under 100 % together, or it cannot keep up.
    ESP_LOGI(TAG,
             "Music: %s after %lld ms, %s; %lu KB read, ~%llu kbps, card %lld%%, decoder %lld%%, "
             "%d underruns",
             skip ? "skipped" : "ended", t_play / 1000, esp_err_to_name(err),
             (unsigned long)(reader_bytes / 1024), kbps, t_play ? reader_read_us * 100 / t_play : 0,
             t_play ? reader_decode_us * 100 / t_play : 0, underruns);
}

// By extension. Not hidden files: also skips macOS's "._" files.
static bool is_mp3(const char *name)
{
    size_t len = strlen(name);
    return len > 4 && name[0] != '.' && strcasecmp(name + len - 4, ".mp3") == 0;
}

static int by_name(const void *a, const void *b)
{
    return strcasecmp(*(const char *const *)a, *(const char *const *)b);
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
            skip = true;
            break;
        case BUTTON_UP:
            volume = volume + MUSIC_VOLUME_STEP > 100 ? 100 : volume + MUSIC_VOLUME_STEP;
            ESP_LOGI(TAG, "Music: volume %d %%", volume);
            break;
        case BUTTON_DOWN:
            volume = volume - MUSIC_VOLUME_STEP < 0 ? 0 : volume - MUSIC_VOLUME_STEP;
            ESP_LOGI(TAG, "Music: volume %d %%", volume);
            break;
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

    static char names[MUSIC_MAX_FILES][64];
    const char *sorted[MUSIC_MAX_FILES];
    int         count = 0;
    DIR        *dir = opendir(SDCARD_MOUNT_POINT);
    if (dir)
    {
        struct dirent *e;
        while ((e = readdir(dir)) != NULL && count < MUSIC_MAX_FILES)
        {
            if (e->d_type != DT_DIR && is_mp3(e->d_name) && strlen(e->d_name) < sizeof(names[0]))
            {
                strcpy(names[count], e->d_name);
                sorted[count] = names[count];
                count++;
            }
        }
        closedir(dir);
    }
    qsort(sorted, count, sizeof(sorted[0]), by_name);
    ESP_LOGI(TAG, "Music: %d MP3 file(s) in the card root. UP/DOWN volume, PAIR/RIGHT next.",
             count);

    // Only the MP3 decoder, not the default set: keeps the image small.
    if (count > 0 && esp_mp3_dec_register() != ESP_AUDIO_ERR_OK)
    {
        ESP_LOGE(TAG, "Music: decoder registration failed");
        count = 0;
    }
    if (count > 0 && (err = max98357a_init()) == ESP_OK)
    {
        for (int i = 0; i < count; i++)
        {
            char path[sizeof(SDCARD_MOUNT_POINT) + 1 + sizeof(names[0])];
            snprintf(path, sizeof(path), "%s/%s", SDCARD_MOUNT_POINT, sorted[i]);
            play_file(path);
        }
        max98357a_deinit();
    }
    else if (count > 0)
    {
        ESP_LOGE(TAG, "Music: audio init failed: %s", esp_err_to_name(err));
    }

    err = sdcard_unmount();
    ESP_LOGI(TAG, "Music: done, unmount %s", esp_err_to_name(err));
}

#endif
