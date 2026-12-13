// Firmware update from the portal's update page. The image goes to the OTA
// partition that is not running, as it arrives; only a complete, valid one
// is set to boot. If the new firmware does not come up, the bootloader goes
// back to this one (main.c, app_confirm()). Older versions are taken too, as
// a way back.

#include "portal_ota.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "battery.h"
#include "esp_app_desc.h"
#include "esp_app_format.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_timer.h"
#include "portal.h"
#include "power.h"
#include "sdkconfig.h"
#include "wifi_ap.h"

static const char *TAG = "portal_ota";

// Written to flash in pieces of this size.
#define OTA_CHUNK 4096
// Receive timeouts in a row (5 s each) before an upload is given up.
#define OTA_TIMEOUTS 3
// Image header, first segment header, app description: enough to tell what
// the file is before anything is erased.
#define OTA_HEAD_LEN \
    (sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t) + sizeof(esp_app_desc_t))
// Without USB the battery must show at least half: a cut during the write
// only costs the update, but a restart on weak cells may not come back up.
#define OTA_MIN_LEVEL (BATTERY_LEVELS / 2)

static volatile portal_ota_state_t ota_state;
static volatile int                ota_percent;

portal_ota_state_t portal_ota(int *percent)
{
    if (percent)
    {
        *percent = ota_percent;
    }
    return ota_state;
}

static bool power_ok(bool *usb)
{
    *usb = power_usb_present();
    return *usb || battery_level() >= OTA_MIN_LEVEL;
}

static esp_err_t reply_json(httpd_req_t *req, const char *status, const char *body)
{
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, body, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t reply_err(httpd_req_t *req, const char *status, const char *err)
{
    char body[64];
    snprintf(body, sizeof(body), "{\"ok\":false,\"err\":\"%s\"}", err);
    return reply_json(req, status, body);
}

esp_err_t portal_ota_get_version(httpd_req_t *req)
{
    wifi_ap_touch();
    const esp_app_desc_t  *app = esp_app_get_description();
    const esp_partition_t *running = esp_ota_get_running_partition();
    bool                   usb;
    bool                   ok = power_ok(&usb);
    char                   body[320];
    snprintf(body, sizeof(body),
             "{\"project\":\"%s\",\"version\":\"%s\",\"date\":\"%s %s\",\"chip\":%d,"
             "\"partition\":\"%s\",\"usb\":%s,\"battery\":%u,\"levels\":%d,\"power_ok\":%s}",
             app->project_name, app->version, app->date, app->time, CONFIG_IDF_FIRMWARE_CHIP_ID,
             running ? running->label : "?", usb ? "true" : "false", (unsigned)battery_level(),
             BATTERY_LEVELS, ok ? "true" : "false");
    return reply_json(req, "200 OK", body);
}

// NULL if the head is a con-venience app for this chip, else the error for
// the page.
static const char *check_head(const uint8_t *head)
{
    esp_image_header_t img;
    esp_app_desc_t     desc;
    memcpy(&img, head, sizeof(img));
    memcpy(&desc, head + sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t),
           sizeof(desc));
    if (img.magic != ESP_IMAGE_HEADER_MAGIC || desc.magic_word != ESP_APP_DESC_MAGIC_WORD)
    {
        return "not_firmware";
    }
    if (img.chip_id != CONFIG_IDF_FIRMWARE_CHIP_ID)
    {
        return "wrong_chip";
    }
    if (strncmp(desc.project_name, esp_app_get_description()->project_name,
                sizeof(desc.project_name))
        != 0)
    {
        return "wrong_project";
    }
    ESP_LOGI(TAG, "Image %.32s %.32s, built %.16s %.16s", desc.project_name, desc.version,
             desc.date, desc.time);
    return NULL;
}

esp_err_t portal_ota_post(httpd_req_t *req)
{
    wifi_ap_touch();
    const size_t           len = req->content_len;
    const esp_partition_t *part = esp_ota_get_next_update_partition(NULL);
    if (!part)
    {
        return reply_err(req, "500 Internal Server Error", "no_partition");
    }
    if (len < OTA_HEAD_LEN || len > part->size)
    {
        ESP_LOGW(TAG, "Image of %u bytes refused (room for %u)", (unsigned)len,
                 (unsigned)part->size);
        return reply_err(req, len > part->size ? "413 Payload Too Large" : "400 Bad Request",
                         "size");
    }
    bool usb;
    if (!power_ok(&usb))
    {
        ESP_LOGW(TAG, "Refused: battery level %u of %d, no USB", (unsigned)battery_level(),
                 BATTERY_LEVELS);
        return reply_err(req, "403 Forbidden", "battery");
    }
    // From the heap, only now: Wi-Fi and the display leave little.
    uint8_t *buf = malloc(OTA_CHUNK);
    if (!buf)
    {
        return reply_err(req, "500 Internal Server Error", "memory");
    }

    ESP_LOGI(TAG, "Update: %u bytes to %s, %s", (unsigned)len, part->label,
             usb ? "on USB" : "on battery");
    ota_percent = 0;
    ota_state = PORTAL_OTA_RUNNING;
    esp_ota_handle_t handle = 0;
    bool             begun = false;
    size_t           got = 0;   // received
    size_t           have = 0;  // in buf, not yet written
    int              timeouts = 0;
    const char      *fail = NULL;
    bool             gone = false;  // the client: no one to answer
    esp_err_t        err = ESP_OK;
    int64_t          t0 = esp_timer_get_time();
    while (got < len && !fail)
    {
        size_t want = OTA_CHUNK - have;
        want = len - got < want ? len - got : want;
        int n = httpd_req_recv(req, (char *)buf + have, want);
        if (n == HTTPD_SOCK_ERR_TIMEOUT && ++timeouts < OTA_TIMEOUTS)
        {
            continue;
        }
        if (n <= 0)
        {
            fail = "broke_off";
            gone = true;
            break;
        }
        got += n;
        have += n;
        timeouts = 0;
        wifi_ap_touch();
        if (!begun)
        {
            if (have < OTA_HEAD_LEN)
            {
                continue;
            }
            fail = check_head(buf);
            if (fail)
            {
                break;
            }
            // Erases sector by sector as the writes come, not all at once.
            err = esp_ota_begin(part, OTA_WITH_SEQUENTIAL_WRITES, &handle);
            if (err != ESP_OK)
            {
                fail = "flash";
                break;
            }
            begun = true;
        }
        if (have == OTA_CHUNK || got == len)
        {
            err = esp_ota_write(handle, buf, have);
            if (err != ESP_OK)
            {
                fail = "flash";
                break;
            }
            have = 0;
        }
        ota_percent = (int)((uint64_t)got * 100 / len);
    }
    free(buf);
    int64_t ms = (esp_timer_get_time() - t0) / 1000;

    if (!fail)
    {
        // Checks the whole image (segments, checksum, SHA-256) first.
        err = esp_ota_end(handle);
        begun = false;
        fail = err == ESP_ERR_OTA_VALIDATE_FAILED ? "corrupt" : err != ESP_OK ? "flash" : NULL;
    }
    if (!fail)
    {
        err = esp_ota_set_boot_partition(part);
        fail = err != ESP_OK ? "flash" : NULL;
    }
    if (fail)
    {
        if (begun)
        {
            esp_ota_abort(handle);
        }
        ESP_LOGW(TAG, "Update %s after %u of %u bytes (%s)", fail, (unsigned)got, (unsigned)len,
                 esp_err_to_name(err));
        ota_state = PORTAL_OTA_IDLE;
        return gone ? ESP_FAIL : reply_err(req, "400 Bad Request", fail);
    }

    ESP_LOGI(TAG, "Update: %u bytes in %lld ms (%lld KB/s), checked in %lld ms, boots from %s",
             (unsigned)len, ms, ms ? (long long)len * 1000 / ms / 1024 : 0,
             (esp_timer_get_time() - t0) / 1000 - ms, part->label);
    ota_percent = 100;
    err = reply_json(req, "200 OK", "{\"ok\":true}");
    // After the answer is out: the FSM restarts the device on this.
    ota_state = PORTAL_OTA_DONE;
    return err;
}
