#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

// MP3 playback from a file through the MAX98357A, one song at a time. Any
// MP3 the decoder takes (8 to 48 kHz, mono or stereo); stereo is mixed down
// to the one speaker. Two tasks run while a song plays: one reads and
// decodes ahead into a buffer (~0.5 s of audio, so a slow card read is not
// heard), one feeds the amp. Between songs nothing runs and the amp is off.
//
// The file must stay readable while it plays: stop before unmounting the
// card or switching +3.3V_PERIPH off. No tones (max98357a_play) during a
// song.

typedef enum
{
    PLAYER_ENDED,    // played to the end
    PLAYER_STOPPED,  // player_stop(), or player_play() of another song
    PLAYER_FAILED,   // the file did not decode, or the amp failed
} player_result_t;

// Called once per song from the player's own task, after the amp is off.
// Must not call player_play() or player_stop() (they wait for that task):
// post an event and return.
typedef void (*player_done_cb_t)(player_result_t result, void *arg);

// Once, before anything else: registers the MP3 decoder.
esp_err_t player_init(void);

// Stops any song playing, then starts path. Returns once it is under way;
// how it ends comes through done (may be NULL). ESP_ERR_NOT_FOUND if the
// file does not open. Needs +3.3V_PERIPH on.
esp_err_t player_play(const char *path, player_done_cb_t done, void *arg);

// Stops the song, if any, and returns once the amp is off and the file
// closed. done is called (PLAYER_STOPPED) before this returns.
void player_stop(void);

bool player_is_playing(void);

// 0 to 100 %, applied to the samples on their way to the amp, so at once.
// Kept across songs.
void    player_set_volume(uint8_t percent);
uint8_t player_volume(void);
