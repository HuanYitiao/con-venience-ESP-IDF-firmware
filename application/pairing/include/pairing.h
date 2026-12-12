#pragma once

#include <stdbool.h>

#include "esp_err.h"

// Pairing, as the old firmware: touch two devices (ACOM swaps their BLE
// addresses), then BLE swaps the profiles (the lower address is the
// server), and the peer's profile is saved as a friend. New: then, on the
// same link, the profile songs, one each way (none with an old-firmware
// peer); the peer's is saved with the friend.
//
// Events in order: CONTACT, PROGRESS..., DONE; after a DONE with 1,
// SONG_PROGRESS..., SONG_DONE.

typedef enum
{
    PAIRING_EV_CONTACT,        // ACOM got the peer's address; BLE starts
    PAIRING_EV_PROGRESS,       // arg: percent, -1 while transferring without a total
    PAIRING_EV_DONE,           // arg: 1 the peer's profile arrived, 0 failed
    PAIRING_EV_SONG_PROGRESS,  // arg: percent of both songs, -1 without a total
    PAIRING_EV_SONG_DONE,      // arg: 1 the peer's song arrived (pairing_save_song next)
} pairing_event_t;

// Called from the ACOM, BLE and timer tasks: post it on, keep it short.
typedef void (*pairing_cb_t)(pairing_event_t event, int arg);

// The BLE host and ACOM. At boot; needs NVS.
esp_err_t pairing_init(void);

// Packs the own profile and waits for contact; ACOM tries again until
// pairing_stop(). own_song: the own song.mp3 to send (NULL: none). From the
// task that owns the SD card.
// ESP_ERR_INVALID_STATE: no own profile to send (no uuid or avatar).
esp_err_t pairing_start(const char *own_song, pairing_cb_t cb);

// Ends whatever runs, without further events. Not from inside cb.
void pairing_stop(void);

// BLE off (after pairing_stop()) for the memory it holds, and on again.
// pairing_start() fails while off.
esp_err_t pairing_ble_off(void);
esp_err_t pairing_ble_on(void);

// After PAIRING_EV_DONE with 1: saves the peer as a friend. From the task
// that owns the SD card. Returns the friend's index in the new list, -1 if
// the profile is malformed or does not save.
int pairing_save(void);

// After PAIRING_EV_SONG_DONE with 1, and pairing_save(): saves the peer's
// song with the friend, if it is the one its profile describes. From the
// task that owns the SD card.
bool pairing_save_song(void);
