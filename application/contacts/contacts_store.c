// Writing contacts. Nothing the user made is erased: a deleted friend and an
// archived profile are moved aside, to be restored by hand on a PC (as the
// old firmware). Every write survives a reset at any point (battery pulled,
// auto power-off): files go through a temporary copy, friend directories
// through a staging directory, and the next read finishes or undoes what
// a reset interrupted.
//
// FAT renames do not replace an existing target, so a replace is always
// "move the old one aside, move the new one in, drop the old one".

#include <dirent.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "cJSON.h"
#include "contacts.h"
#include "contacts_priv.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_rom_crc.h"

static const char *TAG = "contacts";

// snprintf into a PATH_LEN buffer; false if the path does not fit.
__attribute__((format(printf, 2, 3))) static bool make_path(char out[PATH_LEN], const char *fmt,
                                                             ...)
{
    va_list args;
    va_start(args, fmt);
    int n = vsnprintf(out, PATH_LEN, fmt, args);
    va_end(args);
    return n >= 0 && n < PATH_LEN;
}

bool contacts_path_exists(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0;
}

static esp_err_t ensure_dir(const char *path)
{
    if (mkdir(path, 0777) == 0 || errno == EEXIST || contacts_path_exists(path))
    {
        return ESP_OK;
    }
    ESP_LOGE(TAG, "mkdir %s failed (errno %d)", path, errno);
    return ESP_FAIL;
}

// Writes and syncs a whole file, so it is complete on the card on return.
static esp_err_t write_file(const char *path, const void *data, size_t len)
{
    FILE *f = fopen(path, "wb");
    if (!f)
    {
        ESP_LOGE(TAG, "Open %s for writing failed (errno %d)", path, errno);
        return ESP_FAIL;
    }
    bool ok = fwrite(data, 1, len, f) == len;
    ok = fflush(f) == 0 && ok;
    ok = fsync(fileno(f)) == 0 && ok;
    ok = fclose(f) == 0 && ok;
    if (!ok)
    {
        ESP_LOGE(TAG, "Write %s failed (errno %d)", path, errno);
        return ESP_FAIL;
    }
    return ESP_OK;
}

esp_err_t contacts_write_atomic(const char *path, const void *data, size_t len)
{
    char tmp[PATH_LEN];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    esp_err_t err = write_file(tmp, data, len);
    if (err != ESP_OK)
    {
        unlink(tmp);
        return err;
    }
    // From here the .tmp is complete: a reset before the rename leaves it for
    // contacts_recover_file().
    if (unlink(path) != 0 && errno != ENOENT)
    {
        ESP_LOGE(TAG, "Remove %s failed (errno %d)", path, errno);
        return ESP_FAIL;
    }
    if (rename(tmp, path) != 0)
    {
        ESP_LOGE(TAG, "Rename to %s failed (errno %d)", path, errno);
        return ESP_FAIL;
    }
    return ESP_OK;
}

// A .tmp next to an existing file may be cut short (the reset came while it
// was written) and is left for the next write to replace. Only without the
// file is it known to be complete.
void contacts_recover_file(const char *path)
{
    char tmp[PATH_LEN];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    if (!contacts_path_exists(path) && contacts_path_exists(tmp))
    {
        int r = rename(tmp, path);
        ESP_LOGW(TAG, "Recovered %s from its .tmp: %s", path, r == 0 ? "ok" : "failed");
    }
}

// Removes a directory and everything in it. Restarts the listing after each
// removal, rather than changing a directory while it is being read.
static esp_err_t remove_tree(const char *path)
{
    for (;;)
    {
        DIR *dir = opendir(path);
        if (!dir)
        {
            return errno == ENOENT ? ESP_OK : ESP_FAIL;
        }
        struct dirent *e;
        char           child[PATH_LEN];
        bool           is_dir = false;
        child[0] = '\0';
        while ((e = readdir(dir)) != NULL)
        {
            if (strcmp(e->d_name, ".") != 0 && strcmp(e->d_name, "..") != 0)
            {
                if (!make_path(child, "%s/%s", path, e->d_name))
                {
                    closedir(dir);
                    return ESP_ERR_INVALID_SIZE;
                }
                is_dir = e->d_type == DT_DIR;
                break;
            }
        }
        closedir(dir);
        if (!child[0])
        {
            break;
        }
        esp_err_t err = is_dir ? remove_tree(child) : (unlink(child) == 0 ? ESP_OK : ESP_FAIL);
        if (err != ESP_OK)
        {
            ESP_LOGE(TAG, "Remove %s failed (errno %d)", child, errno);
            return err;
        }
    }
    return rmdir(path) == 0 ? ESP_OK : ESP_FAIL;
}

static bool ends_with(const char *s, const char *suffix)
{
    size_t n = strlen(s), m = strlen(suffix);
    return n >= m && strcmp(s + n - m, suffix) == 0;
}

// A save writes <uuid>.new, moves <uuid> to <uuid>.old, moves <uuid>.new to
// <uuid>, and removes <uuid>.old. After a reset:
//   <uuid>.new: may be incomplete; removed (the save is lost, the old
//     friend stays).
//   <uuid>.old with <uuid>: the save finished; removed.
//   <uuid>.old without <uuid>: the reset came between the two moves; moved
//     back, so the friend stays as it was.
void contacts_recover_friends(void)
{
    // Leftovers are rare and few: collect some, fix them, look again.
    for (int pass = 0; pass < 8; pass++)
    {
        DIR *dir = opendir(FRIENDS_DIR);
        if (!dir)
        {
            return;
        }
        char           found[4][PATH_LEN / 2];
        int            n = 0;
        struct dirent *e;
        while (n < 4 && (e = readdir(dir)) != NULL)
        {
            if (e->d_type == DT_DIR && strlen(e->d_name) < sizeof(found[0])
                && (ends_with(e->d_name, STAGING_NEW) || ends_with(e->d_name, STAGING_OLD)))
            {
                strcpy(found[n++], e->d_name);
            }
        }
        closedir(dir);
        if (n == 0)
        {
            return;
        }

        for (int i = 0; i < n; i++)
        {
            char path[PATH_LEN];
            if (!make_path(path, "%s/%s", FRIENDS_DIR, found[i]))
            {
                continue;
            }
            char base[PATH_LEN];
            strcpy(base, path);
            base[strlen(base) - strlen(STAGING_OLD)] = '\0';  // both suffixes are 4 long

            if (ends_with(found[i], STAGING_OLD) && !contacts_path_exists(base))
            {
                int r = rename(path, base);
                ESP_LOGW(TAG, "Restored %s after an interrupted save: %s", base,
                         r == 0 ? "ok" : "failed");
                if (r != 0)
                {
                    return;
                }
            }
            else
            {
                esp_err_t err = remove_tree(path);
                ESP_LOGW(TAG, "Removed %s left by an interrupted save: %s", path,
                         err == ESP_OK ? "ok" : "failed");
                if (err != ESP_OK)
                {
                    return;
                }
            }
        }
    }
}

// The song is far larger than the rest and comes separately, so a new copy
// of a friend keeps the old song.mp3 if the new profile describes that same
// file (size and crc32): it moves into the staging directory. A reset right
// after the move loses only the song, which the next exchange sends again.
static void keep_song(const char *dir, const char *staged, const contact_song_t *song)
{
    char from[PATH_LEN], to[PATH_LEN], json_path[PATH_LEN];
    if (!song || !song->size || !make_path(from, "%s/" SONG_FILE, dir)
        || !make_path(to, "%s/" SONG_FILE, staged) || !make_path(json_path, "%s/profile.json", dir))
    {
        return;
    }
    static char      json[PROFILE_JSON_MAX + 1];
    static contact_t old;  // 4.8 KB: not on the stack
    memset(&old, 0, sizeof(old));
    struct stat st;
    if (contacts_read_text(json_path, json, sizeof(json)) < 0
        || contacts_parse_profile(json, &old) != ESP_OK || old.song.size != song->size
        || old.song.crc32 != song->crc32 || stat(from, &st) != 0
        || (uint32_t)st.st_size != song->size)
    {
        return;  // no song, or another one: it goes with the old directory
    }
    if (rename(from, to) == 0)
    {
        ESP_LOGI(TAG, "Kept the song of %s (%lu bytes)", dir, (unsigned long)song->size);
    }
    else
    {
        ESP_LOGW(TAG, "Keep the song of %s failed (errno %d)", dir, errno);
    }
}

esp_err_t contacts_save_friend(const char *uuid, const char *json, size_t json_len,
                               const uint8_t *avatar, size_t avatar_len, const contact_song_t *song)
{
    char dir[PATH_LEN], staged[PATH_LEN], old[PATH_LEN], json_path[PATH_LEN], avatar_path[PATH_LEN];
    if (!make_path(dir, "%s/%s", FRIENDS_DIR, uuid)
        || !make_path(staged, "%s/%s" STAGING_NEW, FRIENDS_DIR, uuid)
        || !make_path(old, "%s/%s" STAGING_OLD, FRIENDS_DIR, uuid)
        || !make_path(json_path, "%s/profile.json", staged)
        || !make_path(avatar_path, "%s/avatar.bin", staged))
    {
        return ESP_ERR_INVALID_SIZE;
    }

    esp_err_t err = ensure_dir(FRIENDS_DIR);
    if (err == ESP_OK)
    {
        contacts_recover_friends();  // no stale .new or .old in the way
        err = ensure_dir(staged);
    }
    if (err == ESP_OK)
    {
        err = write_file(json_path, json, json_len);
    }
    if (err == ESP_OK && avatar_len)
    {
        err = write_file(avatar_path, avatar, avatar_len);
    }
    if (err != ESP_OK)
    {
        remove_tree(staged);
        return err;
    }

    bool replacing = contacts_path_exists(dir);
    if (replacing)
    {
        keep_song(dir, staged, song);
    }
    if (replacing && rename(dir, old) != 0)
    {
        ESP_LOGE(TAG, "Move %s aside failed (errno %d)", dir, errno);
        remove_tree(staged);
        return ESP_FAIL;
    }
    if (rename(staged, dir) != 0)
    {
        ESP_LOGE(TAG, "Move %s in failed (errno %d)", dir, errno);
        if (replacing)
        {
            rename(old, dir);
        }
        remove_tree(staged);
        return ESP_FAIL;
    }
    if (replacing && remove_tree(old) != ESP_OK)
    {
        ESP_LOGW(TAG, "Remove %s failed; the next scan retries", old);
    }
    ESP_LOGI(TAG, "%s friend %s", replacing ? "Updated" : "Saved", uuid);
    return ESP_OK;
}

// ── Delete and archive ───────────────────────────────────

esp_err_t contacts_delete_friend(int index)
{
    if (contacts_friends_fake)
    {
        return ESP_ERR_INVALID_STATE;
    }
    if (index < 0 || index >= contacts_friend_count)
    {
        return ESP_ERR_INVALID_ARG;
    }
    const char *uuid = contacts_friend_uuids[index];
    esp_err_t   err = ensure_dir(FRIENDS_DELETED_DIR);
    if (err != ESP_OK)
    {
        return err;
    }

    char src[PATH_LEN], dst[PATH_LEN];
    snprintf(src, sizeof(src), "%s/%s", FRIENDS_DIR, uuid);
    snprintf(dst, sizeof(dst), "%s/%s", FRIENDS_DELETED_DIR, uuid);
    for (int n = 1; contacts_path_exists(dst); n++)
    {
        if (n > SUFFIX_MAX)
        {
            ESP_LOGE(TAG, "Delete %s: no free name in " FRIENDS_DELETED_DIR, uuid);
            return ESP_ERR_NO_MEM;
        }
        snprintf(dst, sizeof(dst), "%s/%s_%d", FRIENDS_DELETED_DIR, uuid, n);
    }
    if (rename(src, dst) != 0)
    {
        ESP_LOGE(TAG, "Delete: move %s failed (errno %d)", src, errno);
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "Deleted %s to %s", src, dst);
    contacts_list_friends();
    return ESP_OK;
}

esp_err_t contacts_archive(int *suffix)
{
    char self_dst[PATH_LEN], friends_dst[PATH_LEN];
    int  n = 1;
    for (; n <= SUFFIX_MAX; n++)
    {
        snprintf(self_dst, sizeof(self_dst), "%s_%d", SELF_DIR, n);
        snprintf(friends_dst, sizeof(friends_dst), "%s_%d", FRIENDS_DIR, n);
        if (!contacts_path_exists(self_dst) && !contacts_path_exists(friends_dst))
        {
            break;
        }
    }
    if (n > SUFFIX_MAX)
    {
        ESP_LOGE(TAG, "Archive: no free suffix");
        return ESP_ERR_NO_MEM;
    }
    // A reset between the two moves leaves self archived and the friends in
    // place: the next boot provisions a new profile that keeps the old
    // friends. Nothing is lost either way.
    if (contacts_path_exists(SELF_DIR) && rename(SELF_DIR, self_dst) != 0)
    {
        ESP_LOGE(TAG, "Archive: move " SELF_DIR " failed (errno %d)", errno);
        return ESP_FAIL;
    }
    if (contacts_path_exists(FRIENDS_DIR) && rename(FRIENDS_DIR, friends_dst) != 0)
    {
        ESP_LOGE(TAG, "Archive: move " FRIENDS_DIR " failed (errno %d)", errno);
        return ESP_FAIL;
    }
    esp_err_t err = ensure_dir(SELF_DIR);
    if (err == ESP_OK)
    {
        err = ensure_dir(FRIENDS_DIR);
    }
    if (err != ESP_OK)
    {
        return err;
    }
    ESP_LOGI(TAG, "Archived to %s, %s", self_dst, friends_dst);
    contacts_list_friends();
    if (suffix)
    {
        *suffix = n;
    }
    return ESP_OK;
}

// ── Own uuid ─────────────────────────────────────────────

esp_err_t contacts_ensure_self_uuid(const char *prefer, char out[CONTACT_UUID_LEN])
{
    if (out)
    {
        out[0] = '\0';
    }
    contacts_recover_file(SELF_JSON);
    static char json[PROFILE_JSON_MAX + 1];
    if (contacts_read_text(SELF_JSON, json, sizeof(json)) < 0)
    {
        return ESP_ERR_NOT_FOUND;
    }
    cJSON *root = cJSON_Parse(json);
    if (!cJSON_IsObject(root))
    {
        cJSON_Delete(root);
        return ESP_ERR_INVALID_RESPONSE;
    }

    // As the old firmware: the preferred id, else the file's, else a new one.
    const cJSON *cur = cJSON_GetObjectItemCaseSensitive(root, "uuid");
    const char  *cur_s = cJSON_IsString(cur) ? cur->valuestring : NULL;
    char         id[CONTACT_UUID_LEN];
    if (!contacts_uuid_normalize(prefer, id) && !contacts_uuid_normalize(cur_s, id))
    {
        uint8_t r[8];
        esp_fill_random(r, sizeof(r));
        snprintf(id, sizeof(id), "%02X%02X%02X%02X%02X%02X%02X%02X", r[0], r[1], r[2], r[3], r[4],
                 r[5], r[6], r[7]);
    }

    esp_err_t err = ESP_OK;
    if (!cur_s || strcmp(cur_s, id) != 0)
    {
        const bool had = cur_s != NULL;  // cur_s goes with the replaced item
        cJSON *value = cJSON_CreateString(id);
        if (cJSON_HasObjectItem(root, "uuid"))
        {
            cJSON_ReplaceItemInObjectCaseSensitive(root, "uuid", value);
        }
        else
        {
            cJSON_AddItemToObject(root, "uuid", value);
        }
        char *text = cJSON_PrintUnformatted(root);
        if (text && strlen(text) <= PROFILE_JSON_MAX)
        {
            err = contacts_write_atomic(SELF_JSON, text, strlen(text));
        }
        else
        {
            err = ESP_ERR_NO_MEM;
        }
        cJSON_free(text);
        ESP_LOGI(TAG, "Self uuid %s %s: %s", had ? "changed to" : "set to", id,
                 esp_err_to_name(err));
    }
    cJSON_Delete(root);
    if (err == ESP_OK && out)
    {
        memcpy(out, id, CONTACT_UUID_LEN);
    }
    return err;
}

// ── Own profile from the portal ──────────────────────────

esp_err_t contacts_save_self(const char *json, size_t json_len, const uint8_t *avatar,
                             size_t avatar_len, char out[CONTACT_UUID_LEN])
{
    if (out)
    {
        out[0] = '\0';
    }
    if (json_len == 0 || json_len > PROFILE_JSON_MAX)
    {
        return ESP_ERR_INVALID_ARG;
    }
    static char text[PROFILE_JSON_MAX + 1];
    memcpy(text, json, json_len);
    text[json_len] = '\0';

    static contact_t c;  // 4.8 KB: not on the stack
    memset(&c, 0, sizeof(c));
    if (contacts_parse_profile(text, &c) != ESP_OK || !c.name[0] || !c.avatar_res
        || avatar_len != (size_t)c.avatar_res * c.avatar_res / 4)
    {
        ESP_LOGW(TAG, "Own profile refused: %s, avatar %u bytes for %u px",
                 c.name[0] ? c.name : "no name", (unsigned)avatar_len, c.avatar_res);
        return ESP_ERR_INVALID_ARG;
    }

    // The uuid: the one on the card, else the upload's, else a new one.
    char        id[CONTACT_UUID_LEN];
    static char current[PROFILE_JSON_MAX + 1];
    contacts_recover_file(SELF_JSON);
    static contact_t old;
    memset(&old, 0, sizeof(old));
    const bool read = contacts_read_text(SELF_JSON, current, sizeof(current)) >= 0;
    bool       have = read && contacts_parse_profile(current, &old) == ESP_OK && old.uuid[0];
    if (have)
    {
        memcpy(id, old.uuid, CONTACT_UUID_LEN);
    }
    else if (c.uuid[0])
    {
        memcpy(id, c.uuid, CONTACT_UUID_LEN);
    }
    else
    {
        uint8_t r[8];
        esp_fill_random(r, sizeof(r));
        snprintf(id, sizeof(id), "%02X%02X%02X%02X%02X%02X%02X%02X", r[0], r[1], r[2], r[3], r[4],
                 r[5], r[6], r[7]);
    }

    cJSON *root = cJSON_Parse(text);
    if (!root)
    {
        return ESP_ERR_NO_MEM;
    }
    cJSON_DeleteItemFromObjectCaseSensitive(root, "uuid");
    cJSON_AddStringToObject(root, "uuid", id);
    // The song's size and crc32 are the card's (the file came by POST
    // /song or by hand); the page gives only its title and duration.
    cJSON *page_song = cJSON_DetachItemFromObjectCaseSensitive(root, "song");
    cJSON *prev = read ? cJSON_Parse(current) : NULL;
    cJSON *card_song = cJSON_GetObjectItemCaseSensitive(prev, "song");
    cJSON *song =
        cJSON_IsObject(card_song) ? cJSON_Duplicate(card_song, true) : cJSON_CreateObject();
    static const char *const page_keys[] = {"title", "duration"};
    for (size_t i = 0; song && cJSON_IsObject(page_song) && i < 2; i++)
    {
        const cJSON *item = cJSON_GetObjectItemCaseSensitive(page_song, page_keys[i]);
        if (item)
        {
            cJSON_DeleteItemFromObjectCaseSensitive(song, page_keys[i]);
            cJSON_AddItemToObject(song, page_keys[i], cJSON_Duplicate(item, true));
        }
    }
    if (song && cJSON_GetArraySize(song) > 0)
    {
        // Without size and crc32 (no file listed yet) it is no song until
        // contacts_sync_self_song() finds the file.
        cJSON_AddItemToObject(root, "song", song);
    }
    else
    {
        cJSON_Delete(song);
    }
    cJSON_Delete(prev);
    cJSON_Delete(page_song);
    char *final = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!final)
    {
        return ESP_ERR_NO_MEM;
    }
    if (strlen(final) > PROFILE_JSON_MAX)  // the kept song made it too long to read back
    {
        cJSON_free(final);
        return ESP_ERR_INVALID_ARG;
    }

    // The avatar first: profile.json decides what the avatar is, so it goes
    // last and a reset in between leaves the old profile with the new avatar
    // at worst, never a profile pointing at a missing one.
    esp_err_t err = ensure_dir(SELF_DIR);
    if (err == ESP_OK)
    {
        err = contacts_write_atomic(SELF_AVATAR, avatar, avatar_len);
    }
    if (err == ESP_OK)
    {
        err = contacts_write_atomic(SELF_JSON, final, strlen(final));
    }
    cJSON_free(final);
    if (err == ESP_OK)
    {
        ESP_LOGI(TAG, "Own profile saved: %s, %s, avatar %u px", c.name, id, c.avatar_res);
        if (out)
        {
            memcpy(out, id, CONTACT_UUID_LEN);
        }
        contacts_sync_self_song();  // a kept song is already right; this only checks
    }
    return err;
}

// ── A friend's song from BLE ─────────────────────────────

esp_err_t contacts_install_friend_song(const char *uuid, const char *tmp_path, uint32_t size,
                                       uint32_t crc)
{
    char dir[PATH_LEN], json_path[PATH_LEN], song[PATH_LEN];
    char id[CONTACT_UUID_LEN];
    if (!contacts_uuid_normalize(uuid, id) || !make_path(dir, "%s/%s", FRIENDS_DIR, id)
        || !make_path(json_path, "%s/profile.json", dir) || !make_path(song, "%s/" SONG_FILE, dir))
    {
        remove(tmp_path);
        return ESP_ERR_INVALID_ARG;
    }
    static char      json[PROFILE_JSON_MAX + 1];
    static contact_t c;  // 4.8 KB: not on the stack
    memset(&c, 0, sizeof(c));
    if (contacts_read_text(json_path, json, sizeof(json)) < 0
        || contacts_parse_profile(json, &c) != ESP_OK || !c.song.size)
    {
        ESP_LOGW(TAG, "Song for %s: no such friend, or no song in its profile", id);
        remove(tmp_path);
        return ESP_ERR_NOT_FOUND;
    }
    if (c.song.size != size || c.song.crc32 != crc)
    {
        ESP_LOGW(TAG, "Song for %s: got %lu bytes crc32 %08lx, profile says %lu, %08lx", id,
                 (unsigned long)size, (unsigned long)crc, (unsigned long)c.song.size,
                 (unsigned long)c.song.crc32);
        remove(tmp_path);
        return ESP_ERR_INVALID_CRC;
    }
    // FAT renames do not replace: the old song goes first. A reset in
    // between loses the song (the next exchange sends it again), never the
    // friend.
    if (unlink(song) != 0 && errno != ENOENT)
    {
        ESP_LOGE(TAG, "Remove %s failed (errno %d)", song, errno);
        remove(tmp_path);
        return ESP_FAIL;
    }
    if (rename(tmp_path, song) != 0)
    {
        ESP_LOGE(TAG, "Move the song to %s failed (errno %d)", song, errno);
        remove(tmp_path);
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "Song of %s saved, %lu bytes", id, (unsigned long)size);
    return ESP_OK;
}

// ── Own song ─────────────────────────────────────────────

// crc32 of a whole file, which must be size bytes long.
static esp_err_t file_crc32(const char *path, uint32_t size, uint32_t *crc)
{
    FILE *f = fopen(path, "rb");
    if (!f)
    {
        return ESP_ERR_NOT_FOUND;
    }
    static uint8_t buf[4096];
    uint32_t       c = 0;
    size_t         total = 0;
    size_t         n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0)
    {
        c = esp_rom_crc32_le(c, buf, n);
        total += n;
    }
    fclose(f);
    if (total != size)
    {
        ESP_LOGE(TAG, "%s: read %u of %lu bytes", path, (unsigned)total, (unsigned long)size);
        return ESP_FAIL;
    }
    *crc = c;
    return ESP_OK;
}

// force: the crc32 even of a file of the listed size (a new upload; at a
// fixed bitrate, songs of one length have one size).
static esp_err_t sync_song(bool force)
{
    contacts_recover_file(SELF_JSON);
    static char json[PROFILE_JSON_MAX + 1];
    if (contacts_read_text(SELF_JSON, json, sizeof(json)) < 0)
    {
        return ESP_ERR_NOT_FOUND;
    }
    static contact_t c;  // 4.8 KB: not on the stack
    memset(&c, 0, sizeof(c));
    cJSON *root = cJSON_Parse(json);
    if (!cJSON_IsObject(root) || contacts_parse_profile(json, &c) != ESP_OK)
    {
        cJSON_Delete(root);
        return ESP_ERR_INVALID_RESPONSE;
    }

    struct stat st;
    const bool  file = stat(SELF_SONG, &st) == 0 && st.st_size > 0;
    const bool  listed = cJSON_HasObjectItem(root, "song");
    bool        change = false;
    bool        added = false;
    esp_err_t   err = ESP_OK;
    if (!file || st.st_size > CONTACT_SONG_MAX)
    {
        if (file)
        {
            ESP_LOGW(TAG, "Own song.mp3 is %ld bytes, over %d: not in the profile",
                     (long)st.st_size, CONTACT_SONG_MAX);
        }
        if (listed)
        {
            cJSON_DeleteItemFromObjectCaseSensitive(root, "song");
            change = true;
        }
    }
    else if (force || c.song.size != (uint32_t)st.st_size)
    {
        // A new file. Else one of the same size is taken as the same song:
        // the crc32 of every boot would cost seconds.
        uint32_t crc = 0;
        err = file_crc32(SELF_SONG, (uint32_t)st.st_size, &crc);
        if (err == ESP_OK)
        {
            char hex[9];
            snprintf(hex, sizeof(hex), "%08lx", (unsigned long)crc);
            cJSON *song = cJSON_CreateObject();
            cJSON_AddNumberToObject(song, "size", (double)st.st_size);
            cJSON_AddStringToObject(song, "crc32", hex);
            // Title and duration stay: the page sends them with the profile,
            // which may come before or after the file.
            cJSON                   *old = cJSON_GetObjectItemCaseSensitive(root, "song");
            static const char *const kept[] = {"title", "duration"};
            for (size_t i = 0; i < 2; i++)
            {
                const cJSON *item = cJSON_GetObjectItemCaseSensitive(old, kept[i]);
                if (item)
                {
                    cJSON_AddItemToObject(song, kept[i], cJSON_Duplicate(item, true));
                }
            }
            cJSON_DeleteItemFromObjectCaseSensitive(root, "song");
            cJSON_AddItemToObject(root, "song", song);
            change = added = true;
            ESP_LOGI(TAG, "Own song: %ld bytes, crc32 %s", (long)st.st_size, hex);
        }
    }

    if (err == ESP_OK && change)
    {
        char *text = cJSON_PrintUnformatted(root);
        if (text && strlen(text) <= PROFILE_JSON_MAX)
        {
            err = contacts_write_atomic(SELF_JSON, text, strlen(text));
        }
        else
        {
            err = ESP_ERR_NO_MEM;
        }
        cJSON_free(text);
        ESP_LOGI(TAG, "Own profile song %s: %s", added ? "updated" : "removed",
                 esp_err_to_name(err));
    }
    cJSON_Delete(root);
    return err;
}

esp_err_t contacts_sync_self_song(void)
{
    return sync_song(false);
}

esp_err_t contacts_set_self_song(const char *tmp_path)
{
    struct stat st;
    if (tmp_path && (stat(tmp_path, &st) != 0 || st.st_size <= 0 || st.st_size > CONTACT_SONG_MAX))
    {
        remove(tmp_path);
        return ESP_ERR_INVALID_SIZE;
    }
    // FAT renames do not replace: the old song goes first.
    if (unlink(SELF_SONG) != 0 && errno != ENOENT)
    {
        ESP_LOGE(TAG, "Remove %s failed (errno %d)", SELF_SONG, errno);
        if (tmp_path)
        {
            remove(tmp_path);
        }
        return ESP_FAIL;
    }
    if (tmp_path && rename(tmp_path, SELF_SONG) != 0)
    {
        ESP_LOGE(TAG, "Move the song to %s failed (errno %d)", SELF_SONG, errno);
        remove(tmp_path);
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "Own song %s", tmp_path ? "replaced" : "removed");
    esp_err_t err = sync_song(true);
    // No profile.json yet (first setup): the profile upload lists it.
    return err == ESP_ERR_NOT_FOUND ? ESP_OK : err;
}
