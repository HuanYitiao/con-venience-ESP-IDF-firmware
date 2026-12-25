// MP3 playback, from tests/hw_tests/test_music.c: a reader task decodes the
// file into a stream buffer of mono PCM, a writer task feeds it to the amp.
// The two decouple card reads and decoding (bursty) from the I2S DMA (which
// holds only ~32 ms and plays silence when it runs dry).
//
// One song at a time. The idle semaphore is the state: given while no song
// is playing, taken by player_play() and given back by the writer as its
// very last step, after the reader has finished and everything is closed.

#include "player.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_audio_simple_dec.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_mp3_dec.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"
#include "max98357a.h"

static const char *TAG = "player";

// ~0.37 s of mono 16 bit at 32 kHz. One block: after a Wi-Fi setup the
// largest free one was down to exactly 32 KB, which the 32 KB buffer (plus
// its header) no longer fit in.
#define STREAM_BYTES (24 * 1024)
// Playing starts once the stream is this full (or the file is all decoded).
#define PREFILL_BYTES (STREAM_BYTES / 2)
#define READ_BYTES 4096
// One MP3 frame: 1152 samples x 2 channels x 16 bit. Grown if the decoder asks.
#define PCM_BYTES (1152 * 2 * 2)
#define WRITE_SAMPLES 512
// Measured: a whole song left 19152 of 20 KB never used (1.3 KB used, card
// reads and decoding included). 4 KB leaves room for an error log.
#define READER_STACK 4096
#define WRITER_STACK 3072
// The writer above the reader and the rest of the firmware's tasks (buttons,
// ACOM and BLE at 5): it only wakes to move a few hundred samples, but late
// it is heard. The reader below them: it decodes ahead, and a pairing or a
// button must not wait for a frame to finish.
#define WRITER_PRIO 6
#define READER_PRIO 4
#define VOLUME_DEFAULT 50  // %: a full-scale song on the small speaker may distort

static SemaphoreHandle_t lock;  // player_play/player_stop callers, one at a time
static SemaphoreHandle_t idle;
static volatile uint8_t  volume = VOLUME_DEFAULT;

// The song playing. Set by player_play() before the tasks start.
static FILE                *file;
static StreamBufferHandle_t stream;
static player_done_cb_t     done_cb;
static void                *done_arg;
static volatile bool        stop;  // player_stop(): both tasks finish

// Reader -> writer. The reader sets reader_done as its very last access.
static volatile bool               reader_done;
static volatile bool               info_ok;  // info is valid
static esp_audio_simple_dec_info_t info;
static int64_t                     read_us;    // time in fread
static int64_t                     decode_us;  // time in the decoder

// Mixes 16 bit PCM down to mono, in place. Returns the sample count.
static size_t to_mono(int16_t *pcm, size_t bytes, uint8_t channels)
{
    size_t count = bytes / sizeof(int16_t) / channels;
    if (channels == 2)
    {
        for (size_t i = 0; i < count; i++)
        {
            pcm[i] = (int16_t)(((int32_t)pcm[i * 2] + pcm[i * 2 + 1]) / 2);
        }
    }
    return count;
}

static void send_pcm(const int16_t *pcm, size_t samples)
{
    const uint8_t *p = (const uint8_t *)pcm;
    size_t         bytes = samples * sizeof(int16_t);  // even: the writer never gets half a sample
    while (bytes > 0 && !stop)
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
    static uint8_t                in[READ_BYTES];
    size_t                        have = 0;
    bool                          eof = false;
    esp_audio_simple_dec_handle_t dec = NULL;
    uint32_t                      pcm_len = PCM_BYTES;
    uint8_t                      *pcm = malloc(pcm_len);

    esp_audio_simple_dec_cfg_t cfg = {.dec_type = ESP_AUDIO_SIMPLE_DEC_TYPE_MP3};
    esp_audio_err_t ret = pcm ? esp_audio_simple_dec_open(&cfg, &dec) : ESP_AUDIO_ERR_MEM_LACK;
    if (ret != ESP_AUDIO_ERR_OK)
    {
        ESP_LOGE(TAG, "Decoder open failed: %d", ret);
    }

    while (ret == ESP_AUDIO_ERR_OK && !stop)
    {
        if (!eof && have < sizeof(in))
        {
            int64_t t0 = esp_timer_get_time();
            size_t  got = fread(in + have, 1, sizeof(in) - have, file);
            read_us += esp_timer_get_time() - t0;
            eof = got == 0;
            have += got;
        }
        if (have == 0 && eof)
        {
            break;
        }

        esp_audio_simple_dec_raw_t raw = {.buffer = in, .len = have, .eos = eof};
        esp_audio_simple_dec_out_t out = {.buffer = pcm, .len = pcm_len};
        int64_t                    t0 = esp_timer_get_time();
        ret = esp_audio_simple_dec_process(dec, &raw, &out);
        decode_us += esp_timer_get_time() - t0;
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
            ESP_LOGE(TAG, "Decode failed: %d", ret);
            break;
        }

        if (out.decoded_size > 0)
        {
            if (!info_ok)
            {
                esp_audio_simple_dec_get_info(dec, &info);
                if (info.bits_per_sample != 16 || info.channel < 1 || info.channel > 2)
                {
                    ESP_LOGE(TAG, "%u bit, %u ch: want 16 bit mono or stereo", info.bits_per_sample,
                             info.channel);
                    break;
                }
                info_ok = true;
            }
            size_t samples = to_mono((int16_t *)pcm, out.decoded_size, info.channel);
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
                ESP_LOGE(TAG, "Decoder stuck on %u bytes", (unsigned)have);
            }
            break;
        }
    }

    if (dec)
    {
        esp_audio_simple_dec_close(dec);
    }
    free(pcm);
    // How much of READER_STACK the decoder really needs.
    ESP_LOGI(TAG, "Reader stack: %u of %u bytes never used",
             (unsigned)uxTaskGetStackHighWaterMark(NULL), (unsigned)READER_STACK);
    reader_done = true;
    vTaskDelete(NULL);
}

static void scale(int16_t *pcm, size_t count, int vol)
{
    for (size_t i = 0; i < count; i++)
    {
        pcm[i] = (int16_t)(pcm[i] * vol / 100);
    }
}

// Waits for a head start, plays the stream out, then cleans up after both
// tasks and reports.
static void writer_task(void *arg)
{
    while (!reader_done && !stop && xStreamBufferBytesAvailable(stream) < PREFILL_BYTES)
    {
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    esp_err_t err = ESP_FAIL;
    bool      began = false;
    if (info_ok && !stop)
    {
        err = max98357a_pcm_begin(info.sample_rate);
        began = err == ESP_OK;
        if (began)
        {
            ESP_LOGI(TAG, "%lu Hz, %u ch", (unsigned long)info.sample_rate, info.channel);
        }
        else
        {
            ESP_LOGE(TAG, "pcm_begin at %lu Hz failed: %s", (unsigned long)info.sample_rate,
                     esp_err_to_name(err));
        }
    }
    else if (!stop)
    {
        // Mostly memory: the decoder takes its buffers at the first frame.
        ESP_LOGE(TAG, "Nothing decoded; heap %u free, largest block %u",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    }

    int     underruns = 0;
    int64_t t_start = esp_timer_get_time();
    while (began && err == ESP_OK && !stop)
    {
        static int16_t buf[WRITE_SAMPLES];
        size_t         n = xStreamBufferReceive(stream, buf, sizeof(buf), 0);
        if (n == 0)
        {
            // reader_done is set after the last send: done and empty is the end.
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
        scale(buf, n / sizeof(int16_t), volume);
        err = max98357a_pcm_write(buf, n / sizeof(int16_t));
    }
    int64_t t_play = esp_timer_get_time() - t_start;
    if (began)
    {
        esp_err_t end_err = max98357a_pcm_end();
        if (err == ESP_OK)
        {
            err = end_err;
        }
    }
    max98357a_deinit();

    const bool stopped = stop;
    stop = true;  // the reader too, if the writer ended first
    while (!reader_done)
    {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    vStreamBufferDelete(stream);
    stream = NULL;
    fclose(file);
    file = NULL;

    player_result_t result = stopped                  ? PLAYER_STOPPED
                             : err == ESP_OK && began ? PLAYER_ENDED
                                                      : PLAYER_FAILED;
    // Shares of the playing time: under 100 % together, or it cannot keep up.
    ESP_LOGI(TAG, "%s after %lld ms (%s): card %lld%%, decoder %lld%%, %d underruns",
             result == PLAYER_ENDED     ? "Ended"
             : result == PLAYER_STOPPED ? "Stopped"
                                        : "Failed",
             t_play / 1000, esp_err_to_name(err),
             t_play >= 1000000 ? read_us * 100 / t_play : 0,  // shares of nothing: 0
             t_play >= 1000000 ? decode_us * 100 / t_play : 0, underruns);
    if (done_cb)
    {
        done_cb(result, done_arg);
    }
    xSemaphoreGive(idle);  // last: a new song may start from here on
    vTaskDelete(NULL);
}

esp_err_t player_init(void)
{
    if (lock)
    {
        return ESP_OK;
    }
    // Only the MP3 decoder, not the default set: keeps the image small.
    if (esp_mp3_dec_register() != ESP_AUDIO_ERR_OK)
    {
        ESP_LOGE(TAG, "MP3 decoder registration failed");
        return ESP_FAIL;
    }
    idle = xSemaphoreCreateBinary();
    lock = xSemaphoreCreateMutex();
    if (!idle || !lock)
    {
        return ESP_ERR_NO_MEM;
    }
    xSemaphoreGive(idle);
    return ESP_OK;
}

// With lock held.
static void stop_locked(void)
{
    if (xSemaphoreTake(idle, 0) == pdTRUE)
    {
        xSemaphoreGive(idle);  // nothing playing
        return;
    }
    stop = true;
    xSemaphoreTake(idle, portMAX_DELAY);  // the writer gives it as its last step
    xSemaphoreGive(idle);
}

void player_stop(void)
{
    if (!lock)
    {
        return;
    }
    xSemaphoreTake(lock, portMAX_DELAY);
    stop_locked();
    xSemaphoreGive(lock);
}

bool player_is_playing(void)
{
    return idle && uxSemaphoreGetCount(idle) == 0;
}

esp_err_t player_play(const char *path, player_done_cb_t done, void *arg)
{
    if (!lock)
    {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(lock, portMAX_DELAY);
    stop_locked();

    esp_err_t   err = ESP_OK;
    const char *step = "open";
    // Before anything is taken: what a failure below had to work with.
    const unsigned heap_free = heap_caps_get_free_size(MALLOC_CAP_8BIT);
    const unsigned heap_block = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
    file = fopen(path, "rb");
    if (!file)
    {
        ESP_LOGE(TAG, "Cannot open %s", path);
        err = ESP_ERR_NOT_FOUND;
    }
    if (err == ESP_OK && !(stream = xStreamBufferCreate(STREAM_BYTES, 1)))
    {
        step = "stream buffer";
        err = ESP_ERR_NO_MEM;
    }
    if (err == ESP_OK)
    {
        step = "I2S";
        err = max98357a_init();
    }
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Start failed at %s: %s; heap %u free, largest block %u", step,
                 esp_err_to_name(err), heap_free, heap_block);
        if (stream)
        {
            vStreamBufferDelete(stream);
            stream = NULL;
        }
        if (file)
        {
            fclose(file);
            file = NULL;
        }
        xSemaphoreGive(lock);
        return err;
    }

    done_cb = done;
    done_arg = arg;
    stop = false;
    reader_done = false;
    info_ok = false;
    read_us = 0;
    decode_us = 0;
    xSemaphoreTake(idle, 0);  // given: stop_locked() left it so

    if (xTaskCreate(reader_task, "player_rd", READER_STACK, NULL, READER_PRIO, NULL) != pdPASS)
    {
        step = "reader task";
        err = ESP_ERR_NO_MEM;
    }
    else if (xTaskCreate(writer_task, "player_wr", WRITER_STACK, NULL, WRITER_PRIO, NULL) != pdPASS)
    {
        // The reader stops at once and is waited for, as the writer would.
        stop = true;
        while (!reader_done)
        {
            vTaskDelay(pdMS_TO_TICKS(10));
        }
        step = "writer task";
        err = ESP_ERR_NO_MEM;
    }
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Start failed at %s; heap %u free, largest block %u", step, heap_free,
                 heap_block);
        max98357a_deinit();
        vStreamBufferDelete(stream);
        stream = NULL;
        fclose(file);
        file = NULL;
        xSemaphoreGive(idle);
    }
    else
    {
        ESP_LOGI(TAG, "Playing %s; heap %u free, largest block %u before", path, heap_free,
                 heap_block);
    }
    xSemaphoreGive(lock);
    return err;
}

void player_set_volume(uint8_t percent)
{
    volume = percent > 100 ? 100 : percent;
}

uint8_t player_volume(void)
{
    return volume;
}
