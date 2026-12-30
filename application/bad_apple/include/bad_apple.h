#pragma once

// Returns true if UP+DOWN are both held at the time of the call.
// Call after button_init() so the Port B pull-ups are active.
bool bad_apple_triggered(void);

// Plays Bad Apple from the SD card (/bad_apple/frames.bin + audio.mp3).
// Blocks until playback ends or the user presses LEFT. The SD card must
// already be mounted and +3.3V_PERIPH must be on. Does not unmount the card
// or switch the display off; the caller handles teardown.
void bad_apple_play(void);
