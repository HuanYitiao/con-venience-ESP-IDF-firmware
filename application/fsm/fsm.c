// The page flow, as the old firmware's fsm minus what LVGL now does (moving
// the focus in menus and lists). Every page change goes through enter():
// it leaves the old state (AP down, timers off), shows the new page and
// sets its keys. Pages with focus report choices through their callbacks;
// pages without take the buttons in page_keys().
//
// Pairing runs in the pairing component; its events come back through
// fsm_post, and the peer is saved here, in the task that owns the SD card.
//
// A contact's song plays from its links page and keeps playing on that
// contact's card, links and QR pages; leaving them stops it.

#include "fsm.h"

#include <stdio.h>
#include <string.h>

#include "battery.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "nvs.h"
#include "pairing.h"
#include "pcf85063a.h"
#include "player.h"
#include "portal.h"
#include "ui.h"
#include "wifi_ap.h"

static const char *TAG = "fsm";

// Times as the old firmware.
#define PEER_CARD_MS 10000
#define PAIRING_MS 30000
#define PAIRING_UNAVAILABLE_MS 2000
#define CONNECTING_MS 10000
#define DELETED_MS 800
#define DELETE_FAILED_MS 2000
#define RESET_MS 1000
#define RESET_FAILED_MS 3000
#define TICK_US (1000 * 1000)
// Idle shutdown: the old firmware's 60 s; on the Wi-Fi page the phone's
// requests count as use too, and editing a profile takes a while.
#define IDLE_MS (60 * 1000)
#define IDLE_WIFI_MS (5 * 60 * 1000)
#define LOW_BATTERY_MS 5000
// After a firmware update: time for the page's answer to reach the phone.
#define OTA_RESTART_MS 2000
#define QUEUE_LEN 16
#define SETTINGS_NVS_NAMESPACE "settings"
#define VOLUME_NVS_KEY "volume"
#define VOLUME_DEFAULT 50  // %, as the player's

static const char *const state_names[] = {
    [FSM_HOME] = "HOME",
    [FSM_MENU] = "MENU",
    [FSM_PROFILE] = "PROFILE",
    [FSM_LINKS] = "LINKS",
    [FSM_LINK_QR] = "LINK_QR",
    [FSM_FRIENDS] = "FRIENDS",
    [FSM_DELETE_CONFIRM] = "DELETE_CONFIRM",
    [FSM_DELETED] = "DELETED",
    [FSM_WIFI_SETUP] = "WIFI_SETUP",
    [FSM_CLOCK] = "CLOCK",
    [FSM_RESETTING] = "RESETTING",
    [FSM_PAIRING] = "PAIRING",
    [FSM_CONNECTING] = "CONNECTING",
    [FSM_TRANSFER] = "TRANSFER",
    [FSM_PEER_CARD] = "PEER_CARD",
    [FSM_NO_SD] = "NO_SD",
    [FSM_LOW_BATTERY] = "LOW_BATTERY",
    [FSM_STANDBY] = "STANDBY",
};

typedef struct
{
    fsm_event_t event;
    int         arg;
} queued_t;

static fsm_config_t  cfg;
static QueueHandle_t queue;
static fsm_state_t   state;
static bool          auto_sleep = true;
static uint8_t       volume = VOLUME_DEFAULT;  // Settings > Volume, kept in NVS

// The state's timeout: one-shot, tagged with a generation so a timeout that
// was already queued when the state changed is dropped.
static esp_timer_handle_t state_timer;
static int                generation;
static esp_timer_handle_t tick_timer;

static bool home_qr;  // home shows the own first link as a QR code

// Where a long PAIR came from: pairing returns there when it is cancelled,
// as the old firmware.
static fsm_state_t pair_back;

// The friend just saved while the songs go on (-1: the profile phase).
static int pair_friend = -1;

// The contact on the profile pages, and where LEFT on its card goes.
static const contact_t *profile;
static fsm_state_t      profile_back;
static int              link_focus;  // -1: the song row

// The profile's song, found when its links page opens. Each play gets a new
// generation, so the end of an older one does not touch the page.
static char song_path[CONTACTS_PATH_MAX];
static bool song_ok;
static int  song_gen;

static contact_t   friend_contact;  // 4.8 KB: not on the stack
static int         friend_focus;
static const char *friend_names[CONTACTS_FRIENDS_MAX];

// Wi-Fi steps past the page's three: a firmware update is coming in (no
// keys), then it is in place and a restart follows.
#define WIFI_UPDATING 4
#define WIFI_RESTARTING 5
static int  wifi_step;  // 1 join the AP, 2 open the page, 3 saved; or the above
static char wifi_saved_id[CONTACT_UUID_LEN];
// First-time setup: no own profile on the card. Wi-Fi setup cannot be left
// until one is saved, as the old firmware (which then needed a reboot).
static bool provisioning;

static void enter(fsm_state_t next, int arg);

// ── Timers ───────────────────────────────────────────────

static void on_state_timer(void *arg)
{
    fsm_post(FSM_EV_TIMEOUT, (int)(intptr_t)arg);
}

static void on_tick(void *arg)
{
    fsm_post(FSM_EV_TICK, 0);
}

static void start_timeout(uint32_t ms)
{
    // The generation travels as the timer's argument: recreate it per state.
    if (state_timer)
    {
        esp_timer_stop(state_timer);
        esp_timer_delete(state_timer);
        state_timer = NULL;
    }
    const esp_timer_create_args_t args = {
        .callback = on_state_timer,
        .arg = (void *)(intptr_t)generation,
        .name = "fsm_state",
    };
    if (esp_timer_create(&args, &state_timer) == ESP_OK)
    {
        esp_timer_start_once(state_timer, (uint64_t)ms * 1000);
    }
}

static void stop_timers(void)
{
    generation++;
    if (state_timer)
    {
        esp_timer_stop(state_timer);
    }
    esp_timer_stop(tick_timer);
}

// ── Pages ────────────────────────────────────────────────

static void show_clock(bool update)
{
    pcf85063a_time_t t;
    bool             trusted = false;
    ui_clock_t       c = {.status = UI_CLOCK_RTC_ERROR};
    if (pcf85063a_read_time(&t, &trusted) == ESP_OK)
    {
        c.status = trusted ? UI_CLOCK_OK : UI_CLOCK_NOT_SET;
        c.year = t.year;
        c.month = t.month;
        c.day = t.day;
        c.hours = t.hours;
        c.minutes = t.minutes;
        c.seconds = t.seconds;
    }
    if (update)
    {
        ui_clock_update(&c);
    }
    else
    {
        ui_show_clock(&c);
    }
}

static void show_wifi_step(void)
{
    static char qr[96];
    snprintf(qr, sizeof(qr), "WIFI:T:WPA;S:%s;P:%s;;", wifi_ap_ssid(), wifi_ap_password());
    const ui_wifi_setup_t s = {
        .step = wifi_step,
        .wifi_qr = qr,
        .url = wifi_ap_url(),
        .self_id = wifi_saved_id,
    };
    ui_show_wifi_setup(&s);
}

// ── Callbacks of pages with focus (LVGL task) ────────────

static void menu_profile(void)
{
    profile = cfg.self;
    profile_back = FSM_MENU;
    enter(FSM_PROFILE, 0);
}

static void menu_friends(void)
{
    friend_focus = 0;
    enter(FSM_FRIENDS, 0);
}

static void menu_wifi(void)
{
    enter(FSM_WIFI_SETUP, 0);
}

static void menu_clock(void)
{
    enter(FSM_CLOCK, 0);
}

static void menu_auto_sleep(bool on)
{
    auto_sleep = on;
    ESP_LOGI(TAG, "Auto sleep %s", on ? "on" : "off");
}

static void menu_volume(uint8_t percent)
{
    volume = percent;
    player_set_volume(percent);
    nvs_handle_t nvs;
    esp_err_t    err = nvs_open(SETTINGS_NVS_NAMESPACE, NVS_READWRITE, &nvs);
    if (err == ESP_OK)
    {
        err = nvs_set_u8(nvs, VOLUME_NVS_KEY, percent);
        if (err == ESP_OK)
        {
            err = nvs_commit(nvs);
        }
        nvs_close(nvs);
    }
    ESP_LOGI(TAG, "Volume %u %%: %s", percent, esp_err_to_name(err));
}

static void load_volume(void)
{
    nvs_handle_t nvs;
    uint8_t      v = VOLUME_DEFAULT;
    if (nvs_open(SETTINGS_NVS_NAMESPACE, NVS_READONLY, &nvs) == ESP_OK)
    {
        nvs_get_u8(nvs, VOLUME_NVS_KEY, &v);  // unset: the default stays
        nvs_close(nvs);
    }
    volume = v > 100 ? 100 : v;
    player_set_volume(volume);
}

static void menu_reset(void)
{
    enter(FSM_RESETTING, 0);
}

static void menu_exit(void)
{
    enter(FSM_HOME, 0);
}

static const ui_menu_actions_t menu_actions = {
    .profile = menu_profile,
    .friends = menu_friends,
    .wifi_setup = menu_wifi,
    .clock = menu_clock,
    .auto_sleep = menu_auto_sleep,
    .volume = menu_volume,
    .reset_profile = menu_reset,
    .exit = menu_exit,
};

// A failed load still opens the card, empty, rather than an older friend's.
static void load_friend(int index)
{
    if (contacts_load_friend(index, &friend_contact) != ESP_OK)
    {
        ESP_LOGW(TAG, "Friend %d does not load", index);
        memset(&friend_contact, 0, sizeof(friend_contact));
    }
}

static void friend_open(int index)
{
    friend_focus = index;
    load_friend(index);
    profile = &friend_contact;
    profile_back = FSM_FRIENDS;
    enter(FSM_PROFILE, 0);
}

static void friend_remove(int index)
{
    friend_focus = index;
    load_friend(index);
    enter(FSM_DELETE_CONFIRM, 0);
}

static void back_to_menu(void)
{
    enter(FSM_MENU, 0);
}

// Kept on every move, so the list reopens there after pairing.
static void friend_focused(int index)
{
    friend_focus = index;
}

static const ui_friend_actions_t friend_actions = {
    .open = friend_open,
    .remove = friend_remove,
    .back = back_to_menu,
    .focus = friend_focused,
};

static void delete_cancel(void)
{
    enter(FSM_FRIENDS, 0);
}

static void delete_confirm(void)
{
    enter(FSM_DELETED, 0);
}

static void link_open(int index)
{
    link_focus = index;
    enter(FSM_LINK_QR, 0);
}

static void links_back(void)
{
    enter(FSM_PROFILE, 0);
}

// As friend_focused.
static void link_focused(int index)
{
    link_focus = index;
}

static ui_song_t song_row(void)
{
    if (!song_ok)
    {
        return UI_SONG_NONE;
    }
    if (volume == 0)
    {
        return UI_SONG_MUTED;
    }
    return player_is_playing() ? UI_SONG_PLAYING : UI_SONG_STOPPED;
}

// From the player's task: back to the LVGL task.
static void song_done(player_result_t result, void *arg)
{
    fsm_post(FSM_EV_SONG_DONE, (int)(intptr_t)arg);
}

// RIGHT on the song row: play, or stop.
static void link_song(void)
{
    if (!song_ok || volume == 0)
    {
        return;  // muted: Settings > Volume turns it on
    }
    if (player_is_playing())
    {
        player_stop();
    }
    else
    {
        song_gen++;
        esp_err_t err = player_play(song_path, song_done, (void *)(intptr_t)song_gen);
        if (err != ESP_OK)
        {
            ESP_LOGW(TAG, "Song %s: %s", song_path, esp_err_to_name(err));
        }
    }
    ui_links_song_update(song_row());
}

static const ui_links_actions_t links_actions = {
    .open = link_open,
    .song = link_song,
    .back = links_back,
    .focus = link_focused,
};

// ── Buttons on pages without focus (LVGL task) ───────────

static void page_keys(button_id_t id, button_action_t action)
{
    const bool click = action == BUTTON_CLICK;
    const bool left = id == BUTTON_LEFT && click;
    const bool right = id == BUTTON_RIGHT && click;

    switch (state)
    {
        case FSM_HOME:
            if (right)
            {
                ui_menu_rewind();  // the menu opens on its first entry from home
                enter(FSM_MENU, 0);
            }
            else if (id == BUTTON_PAIR && click)
            {
                home_qr = !home_qr && cfg.self->link_count > 0;
                enter(FSM_HOME, 0);
            }
            break;
        case FSM_PROFILE:
            if (left)
            {
                enter(profile_back, 0);
            }
            else if (right)
            {
                link_focus = -1;  // the song row, or the first link without one
                enter(FSM_LINKS, 0);
            }
            break;
        case FSM_LINK_QR:
            if (left)
            {
                enter(FSM_LINKS, 0);
            }
            break;
        case FSM_WIFI_SETUP:
            if (wifi_step >= WIFI_UPDATING)
            {
                break;  // leaving would stop the portal mid-update
            }
            if (left && provisioning && wifi_step == 3)
            {
                provisioning = false;
                enter(FSM_HOME, 0);
            }
            else if (left && !provisioning)
            {
                enter(FSM_MENU, 0);
            }
            break;
        case FSM_CLOCK:
            if (left)
            {
                enter(FSM_MENU, 0);
            }
            break;
        case FSM_PEER_CARD:
            if (left)
            {
                enter(FSM_HOME, 0);
            }
            break;
        default:
            break;  // connecting, transfer, messages, no SD: no keys
    }
}

// Long PAIR, on every page that can pair (the UI's global keys). Pages with
// focus never see PAIR otherwise, so it cannot live in page_keys.
static bool pair_keys(button_id_t id, button_action_t action)
{
    if (id != BUTTON_PAIR || action != BUTTON_LONG_PRESS)
    {
        return false;
    }
    switch (state)
    {
        case FSM_PAIRING:  // only waiting can be cancelled, as the old firmware
            enter(pair_back, 0);
            return true;
        case FSM_PEER_CARD:
            enter(FSM_HOME, 0);
            return true;
        case FSM_WIFI_SETUP:
            if (provisioning || wifi_step >= WIFI_UPDATING)
            {
                return false;  // first-time setup and an update cannot be left
            }
            // Not itself: coming back would start the portal (and a new
            // password) again.
            pair_back = FSM_MENU;
            enter(FSM_PAIRING, 0);
            return true;
        case FSM_HOME:
        case FSM_MENU:
        case FSM_PROFILE:
        case FSM_LINKS:
        case FSM_LINK_QR:
        case FSM_FRIENDS:
        case FSM_DELETE_CONFIRM:
        case FSM_CLOCK:
            pair_back = state;
            enter(FSM_PAIRING, 0);
            return true;
        default:
            return false;  // connecting, transfer, messages, no SD
    }
}

// ── State changes ────────────────────────────────────────

static bool is_pairing(fsm_state_t s)
{
    return s == FSM_PAIRING || s == FSM_CONNECTING || s == FSM_TRANSFER;
}

// Pairing events, from the driver tasks.
static void on_pairing(pairing_event_t event, int arg)
{
    switch (event)
    {
        case PAIRING_EV_CONTACT:
            fsm_post(FSM_EV_PAIR_CONTACT, arg);
            break;
        case PAIRING_EV_PROGRESS:
            fsm_post(FSM_EV_PAIR_PROGRESS, arg);
            break;
        case PAIRING_EV_DONE:
            fsm_post(FSM_EV_PAIR_DONE, arg);
            break;
        case PAIRING_EV_SONG_PROGRESS:
            fsm_post(FSM_EV_PAIR_SONG_PROGRESS, arg);
            break;
        case PAIRING_EV_SONG_DONE:
            fsm_post(FSM_EV_PAIR_SONG_DONE, arg);
            break;
    }
}

static bool is_profile_page(fsm_state_t s)
{
    return s == FSM_PROFILE || s == FSM_LINKS || s == FSM_LINK_QR;
}

static void leave(fsm_state_t next)
{
    stop_timers();
    if (!is_profile_page(next))
    {
        player_stop();  // the song belongs to the contact on these pages
    }
    if (is_pairing(state) && !is_pairing(next))
    {
        pairing_stop();  // a result after this is dropped, as the old firmware
    }
    if (state == FSM_WIFI_SETUP && next != FSM_WIFI_SETUP)
    {
        portal_stop();
        if (pairing_ble_on() != ESP_OK)
        {
            ESP_LOGE(TAG, "BLE did not come back: no pairing until a restart");
        }
    }
}

static void enter(fsm_state_t next, int arg)
{
    if (next != state)
    {
        ESP_LOGI(TAG, "%s -> %s", state_names[state], state_names[next]);
    }
    leave(next);
    state = next;

    switch (next)
    {
        case FSM_HOME:
            if (home_qr)
            {
                ui_show_qr(cfg.self->links[0].url);
            }
            else
            {
                ui_show_home(cfg.self, battery_level());
            }
            break;
        case FSM_MENU:
            ui_show_menu(&menu_actions, cfg.battery_mv, auto_sleep, volume);
            return;
        case FSM_PROFILE:
            ui_show_contact_card(profile);
            break;
        case FSM_LINKS:
            song_ok = contacts_song_path(profile, profile == cfg.self, song_path);
            ui_show_links(profile, link_focus, contacts_song_title(profile), song_row(),
                          &links_actions);
            return;
        case FSM_LINK_QR:
            ui_show_qr(profile->links[link_focus].url);
            break;
        case FSM_FRIENDS:
        {
            int count = contacts_count_friends();
            for (int i = 0; i < count; i++)
            {
                friend_names[i] = contacts_friend_name(i);
            }
            if (friend_focus >= count)
            {
                friend_focus = count > 0 ? count - 1 : 0;
            }
            ui_show_friend_list(friend_names, count, friend_focus, contacts_load_friend,
                                &friend_actions);
            return;
        }
        case FSM_DELETE_CONFIRM:
            ui_show_delete_confirm(&friend_contact, delete_cancel, delete_confirm);
            return;
        case FSM_DELETED:
        {
            esp_err_t err = contacts_delete_friend(friend_focus);
            ui_show_message(err == ESP_OK ? "Friend deleted" : "Delete failed", NULL);
            start_timeout(err == ESP_OK ? DELETED_MS : DELETE_FAILED_MS);
            break;
        }
        case FSM_WIFI_SETUP:
        {
            // Starting takes a moment (the password needs the radio on).
            ui_show_message("Wi-Fi", "Starting...");
            ui_refresh_now();
            // BLE off meanwhile: with it, Wi-Fi had too little memory to
            // serve the page (down to 6 KB free).
            pairing_ble_off();
            esp_err_t err = portal_start();
            if (err != ESP_OK)
            {
                ui_show_message("Wi-Fi", "Failed to start");
                break;
            }
            wifi_step = 1;
            show_wifi_step();
            esp_timer_start_periodic(tick_timer, TICK_US);
            break;
        }
        case FSM_CLOCK:
            show_clock(false);
            esp_timer_start_periodic(tick_timer, TICK_US);
            break;
        case FSM_RESETTING:
        {
            // Old firmware: archive both profile directories, then reboot into
            // first-time setup.
            ui_show_message("Profile reset", "Rebooting...");
            ui_refresh_now();
            esp_err_t err = contacts_archive(NULL);
            if (err != ESP_OK)
            {
                ui_show_message("Reset failed", "Rebooting...");
            }
            start_timeout(err == ESP_OK ? RESET_MS : RESET_FAILED_MS);
            return;  // no keys: it reboots either way
        }
        case FSM_PAIRING:
        {
            char song[CONTACTS_PATH_MAX];
            pair_friend = -1;
            esp_err_t err =
                pairing_start(contacts_song_path(cfg.self, true, song) ? song : NULL, on_pairing);
            if (err != ESP_OK)
            {
                ESP_LOGW(TAG, "Pairing start failed: %s", esp_err_to_name(err));
                ui_show_message("Cannot pair", err == ESP_ERR_INVALID_STATE
                                                   ? "No profile to share"
                                                   : "Please try again");
                start_timeout(PAIRING_UNAVAILABLE_MS);
                break;
            }
            ui_show_pairing_wait(cfg.self);
            start_timeout(PAIRING_MS);
            break;
        }
        case FSM_CONNECTING:
            ui_show_pairing_connecting(cfg.self);
            start_timeout(CONNECTING_MS);
            return;  // once BLE runs it runs to the end, as the old firmware
        case FSM_TRANSFER:
            ui_show_pairing_transfer(pair_friend >= 0 ? "Song" : "Receiving", arg);
            return;
        case FSM_PEER_CARD:
            load_friend(arg);
            ui_show_contact_card(&friend_contact);
            start_timeout(PEER_CARD_MS);
            break;
        case FSM_NO_SD:
            ui_show_message("No SD Card", "Insert card to continue");
            return;  // a card going in reboots (supervisor)
        case FSM_LOW_BATTERY:
            ui_show_message("Low Battery", "Please charge");
            start_timeout(LOW_BATTERY_MS);
            return;  // locked, as the old firmware: no keys
        case FSM_STANDBY:
            ui_show_standby();
            ui_refresh_now();
            ESP_LOGI(TAG, "Switching off, RTC wake in %d s", FSM_WAKE_INTERVAL_S);
            cfg.shutdown(FSM_WAKE_INTERVAL_S);
            return;
    }
    ui_set_key_handler(page_keys);
}

// ── Events from other tasks ──────────────────────────────

static void on_timeout(void)
{
    switch (state)
    {
        case FSM_DELETED:
            enter(FSM_FRIENDS, 0);
            break;
        case FSM_RESETTING:
            esp_restart();
            break;
        case FSM_WIFI_SETUP:
            if (wifi_step == WIFI_RESTARTING)
            {
                ESP_LOGI(TAG, "Restarting into the new firmware");
                esp_restart();
            }
            break;
        case FSM_LOW_BATTERY:
            // No timer wake: a button wake only shows the warning again.
            ESP_LOGI(TAG, "Switching off, battery low");
            cfg.shutdown(0);
            break;
        case FSM_PAIRING:
            enter(pair_back, 0);  // back where the long PAIR came from
            break;
        case FSM_CONNECTING:
        case FSM_PEER_CARD:
            enter(FSM_HOME, 0);
            break;
        default:
            break;
    }
}

static void on_tick_event(void)
{
    if (state == FSM_CLOCK)
    {
        show_clock(true);
    }
    else if (state == FSM_WIFI_SETUP)
    {
        int                percent;
        portal_ota_state_t ota = portal_ota(&percent);
        if (wifi_step == WIFI_RESTARTING)
        {
            return;
        }
        if (ota == PORTAL_OTA_DONE)
        {
            wifi_step = WIFI_RESTARTING;
            ui_show_message("Update done", "Restarting...");
            start_timeout(OTA_RESTART_MS);
            return;
        }
        if (ota == PORTAL_OTA_RUNNING)
        {
            if (wifi_step != WIFI_UPDATING)
            {
                wifi_step = WIFI_UPDATING;
                ui_show_pairing_transfer("Updating", percent);
            }
            else
            {
                ui_pairing_transfer_update(percent);
            }
            return;
        }
        if (wifi_step == WIFI_UPDATING)
        {
            wifi_step = 0;  // failed: back to the step it is at
        }
        if (wifi_step == 3)
        {
            return;  // saved: stays until LEFT
        }
        int step = portal_saved(wifi_saved_id) ? 3 : wifi_ap_client_connected() ? 2 : 1;
        if (step == 3)
        {
            // The new profile at once, instead of the old firmware's reboot.
            // The HTTP task may still serve files; it makes no contacts calls.
            static contact_t fresh;  // 4.8 KB: not on the stack
            if (contacts_load_self(&fresh) == ESP_OK)
            {
                *cfg.self = fresh;
                home_qr = false;
            }
            else
            {
                ESP_LOGE(TAG, "Saved profile does not load");
            }
        }
        if (step != wifi_step)
        {
            wifi_step = step;
            show_wifi_step();
            ui_set_key_handler(page_keys);
        }
    }
}

static void handle(fsm_event_t event, int arg)
{
    switch (event)
    {
        case FSM_EV_IDLE:
            if (fsm_idle_limit_ms())  // still a page that may time out
            {
                enter(FSM_STANDBY, 0);
            }
            break;
        case FSM_EV_BATTERY_LOW:
            // As the old firmware: not in the middle of pairing, a delete or
            // the reset; the next reading catches it after.
            if (!is_pairing(state) && state != FSM_DELETED && state != FSM_RESETTING
                && state != FSM_LOW_BATTERY && state != FSM_STANDBY
                && !(state == FSM_WIFI_SETUP && wifi_step >= WIFI_UPDATING))
            {
                enter(FSM_LOW_BATTERY, 0);
            }
            break;
        case FSM_EV_TIMEOUT:
            if (arg == generation)
            {
                on_timeout();
            }
            break;
        case FSM_EV_TICK:
            on_tick_event();
            break;
        case FSM_EV_SONG_DONE:
            // The player gives itself free just after: it may still count
            // as playing, so the row is set from the event.
            if (arg == song_gen && state == FSM_LINKS && song_ok)
            {
                ui_links_song_update(volume ? UI_SONG_STOPPED : UI_SONG_MUTED);
            }
            break;
        case FSM_EV_PAIR_CONTACT:
            if (state == FSM_PAIRING)
            {
                enter(FSM_CONNECTING, 0);
            }
            break;
        case FSM_EV_PAIR_PROGRESS:
            if (state == FSM_CONNECTING)
            {
                enter(FSM_TRANSFER, arg);
            }
            else if (state == FSM_TRANSFER && pair_friend < 0)
            {
                ui_pairing_transfer_update(arg);
            }
            break;
        case FSM_EV_PAIR_DONE:
            // A fast exchange may end before any progress: from connecting too.
            if (state == FSM_CONNECTING || state == FSM_TRANSFER)
            {
                int index = arg ? pairing_save() : -1;
                if (index < 0)
                {
                    ESP_LOGW(TAG, "Pairing failed");
                    enter(FSM_HOME, 0);
                    break;
                }
                // Saved; the songs follow on the same link (SONG_DONE).
                pair_friend = index;
                enter(FSM_TRANSFER, -1);
            }
            break;
        case FSM_EV_PAIR_SONG_PROGRESS:
            if (state == FSM_TRANSFER && pair_friend >= 0)
            {
                ui_pairing_transfer_update(arg);
            }
            break;
        case FSM_EV_PAIR_SONG_DONE:
            if (state == FSM_TRANSFER && pair_friend >= 0)
            {
                pairing_save_song();  // also clears a partial one
                int index = pair_friend;
                pair_friend = -1;
                enter(FSM_PEER_CARD, index);
            }
            break;
    }
}

static bool drain_events(void)
{
    queued_t q;
    bool     any = false;
    while (xQueueReceive(queue, &q, 0) == pdTRUE)
    {
        handle(q.event, q.arg);
        any = true;
    }
    return any;
}

void fsm_post(fsm_event_t event, int arg)
{
    const queued_t q = {.event = event, .arg = arg};
    if (!queue || xQueueSend(queue, &q, 0) != pdTRUE)
    {
        ESP_LOGW(TAG, "Event %d dropped", event);
        return;
    }
    ui_wake();
}

fsm_state_t fsm_state(void)
{
    return state;
}

uint32_t fsm_idle_limit_ms(void)
{
    switch (state)
    {
        case FSM_HOME:
        case FSM_MENU:
        case FSM_PROFILE:
        case FSM_LINKS:
        case FSM_LINK_QR:
        case FSM_FRIENDS:
        case FSM_DELETE_CONFIRM:
        case FSM_CLOCK:
        case FSM_NO_SD:
            return IDLE_MS;
        case FSM_WIFI_SETUP:
            return wifi_step >= WIFI_UPDATING ? 0 : IDLE_WIFI_MS;
        default:
            return 0;  // pairing and the peer's card time out by themselves
    }
}

bool fsm_auto_sleep(void)
{
    return auto_sleep;
}

void fsm_start(const fsm_config_t *config)
{
    cfg = *config;
    queue = xQueueCreate(QUEUE_LEN, sizeof(queued_t));
    const esp_timer_create_args_t tick_args = {.callback = on_tick, .name = "fsm_tick"};
    if (!queue || esp_timer_create(&tick_args, &tick_timer) != ESP_OK)
    {
        ESP_LOGE(TAG, "Out of memory");
        return;
    }
    load_volume();
    ui_set_poll(drain_events);
    ui_set_global_key_handler(pair_keys);
    pair_back = FSM_HOME;
    state = FSM_HOME;
    provisioning = cfg.sd_ok && cfg.provisioning;
    // Low battery first, as the old firmware: it wins over the SD prompt.
    enter(cfg.battery_low ? FSM_LOW_BATTERY
          : !cfg.sd_ok    ? FSM_NO_SD
          : provisioning  ? FSM_WIFI_SETUP
                          : FSM_HOME,
          0);
}
