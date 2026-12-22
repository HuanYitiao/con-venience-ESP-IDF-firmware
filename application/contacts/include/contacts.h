#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

// Contacts on the SD card, in the old firmware's layout:
//   /self_profile/profile.json, /self_profile/avatar.bin
//   /friends_profiles/<uuid>/profile.json, avatar.bin
//   song.mp3 next to them, in either directory (new; the old firmware has
//   no songs and ignores the "song" field)
//   /friends_deleted/<uuid>[_N]/                   deleted friends
//   /self_profile_N/, /friends_profiles_N/          archived profiles
// Every write survives a reset at any point; see contacts_store.c.
// All calls need the SD card mounted, and come from one task at a time:
// they share buffers. (The portal saves from the HTTP task while the UI sits
// on the Wi-Fi page, which makes no contacts calls.)
// Field sizes as in the old firmware (bytes, including the terminator; text
// is UTF-8 and is cut on a character boundary).

#define CONTACT_UUID_LEN 17  // 16 hex digits
#define CONTACT_NAME_LEN 32
#define CONTACT_SPECIES_LEN 64
#define CONTACT_FROM_LEN 64
#define CONTACT_PLATFORM_LEN 16
#define CONTACT_URL_LEN 128
#define CONTACT_LINKS_MAX 5
#define CONTACT_AVATAR_RES_MAX 128
// 2bpp in the ST75256's own layout: pages of 4 rows, one byte per column.
#define CONTACT_AVATAR_LEN_MAX (CONTACT_AVATAR_RES_MAX * CONTACT_AVATAR_RES_MAX / 4)

typedef struct
{
    char platform[CONTACT_PLATFORM_LEN];
    char url[CONTACT_URL_LEN];
} contact_link_t;

// A profile's song: an MP3 file, song.mp3 in the profile's directory.
// profile.json describes it as
//   "song": {"size": 712345, "crc32": "1a2b3c4d", "duration": 118, "title": "..."}
// size and crc32 (of the whole file, as zlib's crc32) are required, the rest
// is optional. The title is what the owner typed on the portal page; without
// one the song goes by the owner's name (contacts_song_title). The description travels in the profile; the file goes
// separately, and a receiver that already has a file of that size and crc32
// keeps it.
// The portal page sends whole songs up to 6 min at 48 kbps mono (2.1 MB).
// Firmware up to v2.0.0 takes 1 MB: it keeps the profile and skips a
// larger song.
#define CONTACT_SONG_MAX (3 * 1024 * 1024)  // bytes
#define CONTACT_SONG_TITLE_LEN 64

typedef struct
{
    uint32_t size;  // bytes, 0 = no song
    uint32_t crc32;
    uint16_t duration;  // seconds, 0 = not given
    char     title[CONTACT_SONG_TITLE_LEN];
} contact_song_t;

typedef struct
{
    char           uuid[CONTACT_UUID_LEN];
    char           name[CONTACT_NAME_LEN];
    char           species[CONTACT_SPECIES_LEN];
    char           from[CONTACT_FROM_LEN];
    contact_link_t links[CONTACT_LINKS_MAX];
    uint8_t        link_count;
    uint8_t        avatar_res;   // side length in pixels, 0 = no avatar
    uint8_t        avatar_mode;  // as in profile.json; the data is 2bpp either way
    uint8_t        avatar[CONTACT_AVATAR_LEN_MAX];
    contact_song_t song;
} contact_t;

// The own profile's files, for serving them as they are.
#define CONTACTS_SELF_JSON "/sdcard/self_profile/profile.json"
#define CONTACTS_SELF_AVATAR "/sdcard/self_profile/avatar.bin"
#define CONTACTS_SELF_SONG "/sdcard/self_profile/song.mp3"

// Room for any song path, own or a friend's.
#define CONTACTS_PATH_MAX 64

// Where c's song is: the own one (self) or a friend's (by uuid). out gets
// the path whenever c lists a song; true only if the file is there with the
// size the profile gives (the crc32 is checked when a song arrives, not on
// every play).
bool contacts_song_path(const contact_t *c, bool self, char out[CONTACTS_PATH_MAX]);

// The name to show for c's song: its title, else c's name.
const char *contacts_song_title(const contact_t *c);

// Where a friend's song is received over BLE, before it is checked and
// moved into the friend's directory.
#define CONTACTS_SONG_RX_TMP "/sdcard/song_rx.tmp"

// A song received for friend uuid, in tmp_path: becomes the friend's
// song.mp3 if size and crc32 are what the friend's saved profile gives
// (an earlier song is replaced). Else tmp_path is removed and
// ESP_ERR_INVALID_CRC returned (ESP_ERR_NOT_FOUND: no such friend, or no
// song in its profile).
esp_err_t contacts_install_friend_song(const char *uuid, const char *tmp_path, uint32_t size,
                                       uint32_t crc);

// Makes our profile.json describe the song.mp3 next to it, so a song copied
// there (by hand, or later by the portal) needs nothing else: adds or
// updates "song" when the file is new or its size changed (reads the whole
// file for the crc32, about 3 s per MB), and removes it when the file is
// gone, empty or over CONTACT_SONG_MAX. Keeps the title and duration.
// Rewrites the file only on a change. ESP_ERR_NOT_FOUND without a
// profile.json.
esp_err_t contacts_sync_self_song(void);

// Where the portal receives a new own song before contacts_set_self_song().
#define CONTACTS_SELF_SONG_TMP "/sdcard/self_profile/song.tmp"

// A new own song from tmp_path (removed if refused: empty or over
// CONTACT_SONG_MAX, ESP_ERR_INVALID_SIZE), or none (tmp_path NULL), and
// profile.json to match, with a fresh crc32.
esp_err_t contacts_set_self_song(const char *tmp_path);

// Our own profile. ESP_ERR_NOT_FOUND without a
// profile.json, ESP_ERR_INVALID_RESPONSE if it does not parse. A missing or
// short avatar.bin only leaves avatar_res at 0.
esp_err_t contacts_load_self(contact_t *out);

// Makes sure our profile.json has a uuid, as the old firmware: prefer if it
// is valid (the portal keeps the old id across a new upload), else the one
// in the file, else a new random one. Rewrites the file only on a change.
// out (may be NULL) gets the uuid. ESP_ERR_NOT_FOUND without a profile.json.
esp_err_t contacts_ensure_self_uuid(const char *prefer, char out[CONTACT_UUID_LEN]);

// A new own profile from the portal: profile.json text and avatar.bin as
// the page made them. Checked first (it parses, has a name, the avatar
// fits avatar_res); ESP_ERR_INVALID_ARG if not, and nothing is written.
// Keeps the uuid already on the card, as the old firmware, else the one in
// json, else a new one; out (may be NULL) gets it. The song's size and
// crc32 are the card's; json's "song" gives only title and duration (no
// "song": the card's stay).
esp_err_t contacts_save_self(const char *json, size_t json_len, const uint8_t *avatar,
                             size_t avatar_len, char out[CONTACT_UUID_LEN]);

// Friends, in /friends_profiles/<uuid>/ (old firmware layout).
#define CONTACTS_FRIENDS_MAX 64  // as the old firmware

// Scans the friends' directories and keeps each uuid and name. Returns the
// number of friends. Saves, deletes and archives scan again by themselves,
// so indexes change after them.
int contacts_list_friends(void);

// Index in the last list, or -1.
int contacts_find_friend(const char *uuid);

// Size of the last list.
int contacts_count_friends(void);

// From the last list; "" out of range.
const char *contacts_friend_name(int index);

// Loads friend index of the last list.
esp_err_t contacts_load_friend(int index, contact_t *out);

// Moves friend index to /friends_deleted, where it can be restored by hand.
esp_err_t contacts_delete_friend(int index);

// Demo reset, as the old firmware: moves /self_profile and /friends_profiles
// to the first free _N (same N for both) and makes them again, empty, so the
// next boot provisions a new profile. suffix (may be NULL) gets N.
esp_err_t contacts_archive(int *suffix);

// ── Packing ──────────────────────────────────────────────
// The old firmware's BLE format: JSON length (4 bytes, big endian), our
// profile.json as on the card, avatar.bin.

#define CONTACTS_PACK_MAX 5000  // as the old PACKING_BUF_MAX

// ESP_ERR_INVALID_STATE without a uuid or avatar (the peer would reject it).
esp_err_t contacts_pack_self(uint8_t *out, size_t size, size_t *len);

// Checks a peer's package and saves it as a friend, replacing an earlier
// copy of the same uuid. uuid (may be NULL) gets the peer's.
esp_err_t contacts_unpack_friend(const uint8_t *data, size_t len, char uuid[CONTACT_UUID_LEN]);

// The song a package describes, without saving anything; size 0 if none or
// the package does not parse.
void contacts_package_song(const uint8_t *data, size_t len, contact_song_t *out);

// ── Without a card ───────────────────────────────────────

// A made-up contact for UI work without an SD card.
void contacts_fake(contact_t *out);

// Replaces the list with up to count made-up friends (accented names,
// varied avatars, some without). Returns the number. Writes refuse a fake
// list (ESP_ERR_INVALID_STATE).
int contacts_fake_friends(int count);
