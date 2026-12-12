#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "ble_link.h"

// Shared between the profile exchange (ble_link.c) and the file phase
// (ble_link_file.c).

extern volatile bool     ble_link_stop_requested;
extern volatile uint16_t ble_link_conn;  // BLE_HS_CONN_HANDLE_NONE when down

// Once, after the host is up: the L2CAP server and the buffers.
// The channel's server, and once its semaphores; again after ble_link_on().
int ble_file_init(void);

// Before a link that will do files: clears what an earlier one left.
// At each link with files: takes the buffer pool (12 KB, from the heap only
// while a link runs: the player needs it otherwise). False: no memory.
bool ble_file_reset(const char *send_path, const char *recv_path, uint32_t recv_max);
// When the link is down: gives the pool back.
void ble_file_release(void);

// The file phase on the open link, in the calling task: the client opens
// the channel, sends, then receives; the server waits for the channel,
// receives, then sends. Returns when done or when the link dropped; the
// caller then ends the link. Fills result.
void ble_file_run(bool client, ble_link_files_result_t *result);

// The link went down: wakes whatever the file phase waits for.
void ble_file_on_disconnect(void);

bool ble_file_progress(uint32_t *sent, uint32_t *received);
