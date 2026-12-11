#pragma once

#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

// MAX98357A on I2S, mono, 16 bit. Tones generated on the fly, or raw PCM
// from the caller (pcm_*).

typedef enum
{
    MAX98357A_WAVE_SINE,
    MAX98357A_WAVE_SQUARE,
    MAX98357A_WAVE_PULSE,  // 25 % duty
} max98357a_waveform_t;

typedef struct
{
    uint32_t freq_hz;  // 0 = rest
    uint32_t duration_ms;
} max98357a_note_t;

// Starts I2S, sending silence; the amp stays off. Needs +3.3V_PERIPH:
// driving the I2S pins into the unpowered amp would back-power it.
esp_err_t max98357a_init(void);

// Stops I2S, switches the amp off and leaves the I2S pins floating. Call
// before power_periph_off(). The I2S channel itself is kept for the next
// init: deleting it breaks Wi-Fi's crypto (see max98357a.c).
esp_err_t max98357a_deinit(void);

void max98357a_set_waveform(max98357a_waveform_t wave);

// Plays the notes with gap_ms of silence after each. Switches the amp on
// and off around them. Blocks until the last note has left the speaker.
esp_err_t max98357a_play(const max98357a_note_t *notes, size_t count, uint32_t gap_ms);

// Raw PCM: mono, signed 16 bit. pcm_begin switches the I2S clock to
// sample_rate_hz (8000 to 48000, else ESP_ERR_NOT_SUPPORTED) and the amp on.
// pcm_write blocks until the samples are in the DMA buffers; write faster than
// they play out (~32 ms of buffer) or the gap is heard as silence. pcm_end
// lets the last samples play, switches the amp off and goes back to the tone
// rate. No tones in between: play returns ESP_ERR_INVALID_STATE.
esp_err_t max98357a_pcm_begin(uint32_t sample_rate_hz);
esp_err_t max98357a_pcm_write(const int16_t *samples, size_t count);
esp_err_t max98357a_pcm_end(void);
