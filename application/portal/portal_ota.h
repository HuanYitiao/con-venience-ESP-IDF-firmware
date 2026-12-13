#pragma once

#include "esp_http_server.h"

// Handlers of the firmware update, routed by portal.c.

// GET /version: this firmware and whether the battery allows an update, as
// JSON for the update page.
esp_err_t portal_ota_get_version(httpd_req_t *req);

// POST /ota: the body is the app image (con-venience.bin), written to the
// other OTA partition as it arrives and set to boot next. Replies JSON
// {"ok":true} or {"ok":false,"err":"..."}; the FSM restarts the device.
esp_err_t portal_ota_post(httpd_req_t *req);
