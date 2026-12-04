/**
 * @file backup_settings_app.c
 * @brief Back up and restore saved_struct settings between NVS and the SD card.
 *
 * Adapted on 2026-11-14 from ElicoftZ/Momuntum_Flipper_For_T_Embed,
 * applications/settings/backup_settings (revision cddaca59bce98af5b66686726e86dc1409c5e7c9).
 * The upstream repository is distributed under GPL version 3; see LICENSE.
 *
 * Most settings are saved_struct blobs in the NVS namespace "saved_struct",
 * not files on the SD card. The backup therefore sweeps that namespace and
 * stores one bounded blob per key under SD:/backup/nvs. The few real files
 * (Momentum settings, main-menu layout, nRF24 jam config) are copied too.
 *
 * Restore follows the upstream conflict rules:
 *  - Dolphin progress is merged monotonically, never rolled backwards.
 *  - Other existing opaque settings are preserved; a backup only fills keys
 *    that are absent on the device.
 *  - Existing real files are preserved; a backup only fills missing files.
 *
 * SD writes use a temporary file, read-back verification and rename, so a
 * failed backup run cannot destroy an older valid backup. NVS is written only
 * after every backup entry passed size preflight.
 */

#include <furi.h>
#include <gui/gui.h>
#include <gui/elements.h>
#include <input/input.h>
#include <storage/storage.h>
#include <dolphin/dolphin.h>
#include <power/power_service/power.h>

#include <esp_system.h>
#include <nvs.h>
#include <nvs_flash.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TAG "BackupSettings"

#define BACKUP_DIR     EXT_PATH("backup")
#define BACKUP_NVS_DIR EXT_PATH("backup/nvs")

#define BACKUP_SAVED_STRUCT_NAMESPACE "saved_struct"
#define BACKUP_NVS_PARTITION         "nvs"
#define BACKUP_NVS_KEY_MAX           15U
#define BACKUP_MAX_NVS_BLOB          4096U
#define BACKUP_COPY_CHUNK            256U
#define BACKUP_PATH_LEN              192U
#define BACKUP_MSG_LEN               96U

/* Real files only. Everything reached through saved_struct lives in NVS and
 * is handled by the namespace sweep below. */
static const char* const backup_files[] = {
    ".momentum_settings.txt",
    ".mainmenu_apps.txt",
    ".nrf24jam.cfg",
};
#define BACKUP_FILE_COUNT (sizeof(backup_files) / sizeof(backup_files[0]))

typedef enum {
    BackupStateMenu,
    BackupStateBusy,
    BackupStateResult,
} BackupState;

typedef enum {
    BackupMenuBackup = 0,
    BackupMenuRestore,
    BackupMenuCount,
} BackupMenuItem;

typedef enum {
    BackupNvsWritten,
    BackupNvsMissing,
    BackupNvsTooLarge,
    BackupNvsError,
} BackupNvsResult;

typedef enum {
    BackupNvsReadOk,
    BackupNvsReadMissing,
    BackupNvsReadError,
} BackupNvsReadResult;

typedef struct {
    FuriMutex* mutex;
    FuriMessageQueue* queue;
    ViewPort* view_port;

    BackupState state;
    uint8_t idx;
    uint8_t pending;
    bool reboot;

    char message[BACKUP_MSG_LEN];
    bool needs_reboot;
    bool ok;
} Backup;

typedef struct {
    InputEvent input;
} BackupEvent;

/* ------------------------------------------------------------------ */
/* Errors and paths                                                    */
/* ------------------------------------------------------------------ */

static void backup_note_error(FS_Error* first_error, FS_Error error) {
    if(*first_error == FSE_OK && error != FSE_OK) *first_error = error;
}

static FS_Error backup_file_error(File* file) {
    FS_Error error = storage_file_get_error(file);
    return error == FSE_OK ? FSE_INTERNAL : error;
}

static void backup_temp_path(const char* path, const char* suffix, char* out, size_t out_size) {
    if(out_size == 0) return;

    size_t path_len = strnlen(path, out_size - 1);
    size_t suffix_len = strlen(suffix);
    size_t used = path_len;

    memcpy(out, path, path_len);
    if(used + 1 < out_size) out[used++] = '.';
    if(suffix_len > out_size - 1 - used) suffix_len = out_size - 1 - used;
    memcpy(out + used, suffix, suffix_len);
    used += suffix_len;
    out[used] = '\0';
}

/* Fetch the NVS key from a backup/NVS/<key>.bin file name. Leftover temp and
 * old files are ignored because they do not end in exactly ".bin". */
static bool backup_nvs_name_to_key(const char* name, char* key, size_t key_size) {
    const size_t name_len = strlen(name);
    if(name_len <= 4U || strcmp(name + name_len - 4U, ".bin") != 0) return false;

    const size_t key_len = name_len - 4U;
    if(key_len == 0U || key_len >= key_size || key_len > BACKUP_NVS_KEY_MAX) return false;

    for(size_t i = 0; i < key_len; ++i) {
        if(name[i] == '/' || name[i] == '\\') return false;
    }

    memcpy(key, name, key_len);
    key[key_len] = '\0';
    return true;
}

/* ------------------------------------------------------------------ */
/* Atomic SD writes                                                    */
/* ------------------------------------------------------------------ */

/** Read back a byte buffer and compare it with the file contents. */
static bool backup_file_equals(
    Storage* storage,
    const char* path,
    const uint8_t* data,
    size_t len,
    FS_Error* first_error) {
    File* file = storage_file_alloc(storage);
    bool equal = false;

    if(storage_file_open(file, path, FSAM_READ, FSOM_OPEN_EXISTING)) {
        if(storage_file_size(file) == (uint64_t)len) {
            uint8_t chunk[BACKUP_COPY_CHUNK];
            size_t offset = 0;
            equal = true;

            while(offset < len) {
                const size_t want =
                    (len - offset) < sizeof(chunk) ? (len - offset) : sizeof(chunk);
                if(storage_file_read(file, chunk, want) != want ||
                   memcmp(chunk, data + offset, want) != 0) {
                    equal = false;
                    break;
                }
                offset += want;
            }
        }
    } else {
        backup_note_error(first_error, backup_file_error(file));
    }

    storage_file_close(file);
    storage_file_free(file);
    return equal;
}

/** Compare two files without loading either one fully into RAM. */
static bool backup_files_equal(
    Storage* storage,
    const char* left,
    const char* right,
    FS_Error* first_error) {
    File* first = storage_file_alloc(storage);
    File* second = storage_file_alloc(storage);
    bool equal = false;

    if(!storage_file_open(first, left, FSAM_READ, FSOM_OPEN_EXISTING)) {
        backup_note_error(first_error, backup_file_error(first));
    } else if(!storage_file_open(second, right, FSAM_READ, FSOM_OPEN_EXISTING)) {
        backup_note_error(first_error, backup_file_error(second));
    } else if(storage_file_size(first) == storage_file_size(second)) {
        uint8_t chunk_a[BACKUP_COPY_CHUNK];
        uint8_t chunk_b[BACKUP_COPY_CHUNK];
        uint64_t remaining = storage_file_size(first);
        equal = true;

        while(remaining > 0) {
            const size_t want =
                remaining < sizeof(chunk_a) ? (size_t)remaining : sizeof(chunk_a);
            if(storage_file_read(first, chunk_a, want) != want ||
               storage_file_read(second, chunk_b, want) != want ||
               memcmp(chunk_a, chunk_b, want) != 0) {
                equal = false;
                break;
            }
            remaining -= want;
        }
    }

    storage_file_close(first);
    storage_file_close(second);
    storage_file_free(first);
    storage_file_free(second);
    return equal;
}

/** Replace path with temp only after temp has been verified.
 * The previous file is kept as .old until the new file is in place. If the
 * final rename fails, the old file is restored. A valid old backup is never
 * deleted before a verified replacement exists. */
static bool backup_commit_temp(
    Storage* storage,
    const char* path,
    const char* temp,
    FS_Error* first_error) {
    char old_path[BACKUP_PATH_LEN];
    backup_temp_path(path, "old", old_path, sizeof(old_path));

    /* Recover a previous interrupted rotation if it left only .old behind. */
    if(!storage_file_exists(storage, path) && storage_file_exists(storage, old_path)) {
        const FS_Error error = storage_common_rename(storage, old_path, path);
        if(error != FSE_OK) {
            backup_note_error(first_error, error);
            return false;
        }
    }

    const bool had_target = storage_file_exists(storage, path);
    if(had_target) {
        if(storage_file_exists(storage, old_path)) {
            const FS_Error error = storage_common_remove(storage, old_path);
            if(error != FSE_OK && error != FSE_NOT_EXIST) {
                backup_note_error(first_error, error);
                return false;
            }
        }

        const FS_Error error = storage_common_rename(storage, path, old_path);
        if(error != FSE_OK) {
            backup_note_error(first_error, error);
            return false;
        }
    }

    const FS_Error error = storage_common_rename(storage, temp, path);
    if(error != FSE_OK) {
        backup_note_error(first_error, error);
        if(had_target) storage_common_rename(storage, old_path, path);
        return false;
    }

    if(had_target) storage_common_remove(storage, old_path);
    return true;
}

/** Write a bounded memory buffer through temp + verify + rename. */
static bool backup_write_bytes_atomic(
    Storage* storage,
    const char* path,
    const uint8_t* data,
    size_t len,
    FS_Error* first_error) {
    char temp[BACKUP_PATH_LEN];
    backup_temp_path(path, "tmp", temp, sizeof(temp));

    if(storage_file_exists(storage, temp)) storage_common_remove(storage, temp);

    File* file = storage_file_alloc(storage);
    bool ok = storage_file_open(file, temp, FSAM_WRITE, FSOM_CREATE_ALWAYS);
    if(!ok) {
        backup_note_error(first_error, backup_file_error(file));
    } else {
        size_t offset = 0;
        while(offset < len) {
            const size_t written = storage_file_write(file, data + offset, len - offset);
            if(written == 0) {
                backup_note_error(first_error, backup_file_error(file));
                ok = false;
                break;
            }
            offset += written;
        }
        if(ok && !storage_file_sync(file)) {
            backup_note_error(first_error, FSE_INTERNAL);
            ok = false;
        }
    }
    storage_file_close(file);
    storage_file_free(file);

    if(!ok) {
        storage_common_remove(storage, temp);
        return false;
    }

    if(!backup_file_equals(storage, temp, data, len, first_error)) {
        backup_note_error(first_error, FSE_INTERNAL);
        storage_common_remove(storage, temp);
        return false;
    }

    if(!backup_commit_temp(storage, path, temp, first_error)) {
        storage_common_remove(storage, temp);
        return false;
    }

    return true;
}

/** Copy a real file through temp + verify + rename, using fixed RAM. */
static bool backup_copy_file_atomic(
    Storage* storage,
    const char* from,
    const char* to,
    FS_Error* first_error) {
    char temp[BACKUP_PATH_LEN];
    backup_temp_path(to, "tmp", temp, sizeof(temp));

    if(storage_file_exists(storage, temp)) storage_common_remove(storage, temp);

    File* source = storage_file_alloc(storage);
    File* destination = storage_file_alloc(storage);
    bool ok = false;

    if(!storage_file_open(source, from, FSAM_READ, FSOM_OPEN_EXISTING)) {
        backup_note_error(first_error, backup_file_error(source));
    } else if(!storage_file_open(destination, temp, FSAM_WRITE, FSOM_CREATE_ALWAYS)) {
        backup_note_error(first_error, backup_file_error(destination));
    } else {
        uint64_t remaining = storage_file_size(source);
        uint8_t chunk[BACKUP_COPY_CHUNK];
        ok = true;

        while(remaining > 0) {
            const size_t want =
                remaining < sizeof(chunk) ? (size_t)remaining : sizeof(chunk);
            const size_t got = storage_file_read(source, chunk, want);
            if(got != want) {
                backup_note_error(first_error, backup_file_error(source));
                ok = false;
                break;
            }

            size_t offset = 0;
            while(offset < got) {
                const size_t written =
                    storage_file_write(destination, chunk + offset, got - offset);
                if(written == 0) {
                    backup_note_error(first_error, backup_file_error(destination));
                    ok = false;
                    break;
                }
                offset += written;
            }
            if(!ok) break;
            remaining -= got;
        }

        if(ok && !storage_file_sync(destination)) {
            backup_note_error(first_error, FSE_INTERNAL);
            ok = false;
        }
    }

    storage_file_close(source);
    storage_file_close(destination);
    storage_file_free(source);
    storage_file_free(destination);

    if(!ok) {
        storage_common_remove(storage, temp);
        return false;
    }

    if(!backup_files_equal(storage, from, temp, first_error)) {
        backup_note_error(first_error, FSE_INTERNAL);
        storage_common_remove(storage, temp);
        return false;
    }

    if(!backup_commit_temp(storage, to, temp, first_error)) {
        storage_common_remove(storage, temp);
        return false;
    }

    return true;
}

/* ------------------------------------------------------------------ */
/* Dolphin blob merge                                                  */
/* ------------------------------------------------------------------ */

/* saved_struct's on-flash header. Kept local because the public API exposes
 * payloads, while a conflict-aware restore has to merge raw NVS blobs. */
typedef struct {
    uint8_t magic;
    uint8_t version;
    uint8_t checksum;
    uint8_t flags;
    uint32_t timestamp;
} BackupSavedStructHeader;

_Static_assert(sizeof(BackupSavedStructHeader) == 8, "saved_struct header layout changed");

#define BACKUP_DOLPHIN_KEY       "dolphin_state"
#define BACKUP_DOLPHIN_MAGIC     0xD0
#define BACKUP_DOLPHIN_VERSION_1 0x01
#define BACKUP_DOLPHIN_VERSION_2 0x02

static uint8_t backup_blob_checksum(const uint8_t* payload, size_t size) {
    uint8_t checksum = 0;
    for(size_t i = 0; i < size; ++i) checksum += payload[i];
    return checksum;
}

static bool backup_dolphin_blob_valid(const uint8_t* blob, size_t len) {
    if(!blob || len != sizeof(BackupSavedStructHeader) + sizeof(DolphinStoreData)) return false;

    BackupSavedStructHeader header;
    memcpy(&header, blob, sizeof(header));
    if(header.magic != BACKUP_DOLPHIN_MAGIC ||
       (header.version != BACKUP_DOLPHIN_VERSION_1 &&
        header.version != BACKUP_DOLPHIN_VERSION_2)) {
        return false;
    }

    return header.checksum ==
           backup_blob_checksum(blob + sizeof(header), sizeof(DolphinStoreData));
}

/** Normalise a missing Dolphin blob to the version this firmware loads. */
static bool backup_dolphin_prepare_new(uint8_t* blob, size_t len) {
    if(!backup_dolphin_blob_valid(blob, len)) return false;

    BackupSavedStructHeader header;
    memcpy(&header, blob, sizeof(header));
    header.version = BACKUP_DOLPHIN_VERSION_1;
    header.checksum =
        backup_blob_checksum(blob + sizeof(header), sizeof(DolphinStoreData));
    memcpy(blob, &header, sizeof(header));
    return true;
}

/** Merge monotonic Dolphin progress without rolling the device backwards.
 * XP and daily counters take the larger value. Mood and other preferences stay
 * local; the newest activity timestamp is retained. */
static bool backup_merge_dolphin_blob(
    uint8_t* current_blob,
    size_t current_len,
    const uint8_t* backup_blob,
    size_t backup_len,
    bool* changed) {
    if(!backup_dolphin_blob_valid(current_blob, current_len) ||
       !backup_dolphin_blob_valid(backup_blob, backup_len)) {
        return false;
    }

    BackupSavedStructHeader current_header;
    DolphinStoreData current;
    DolphinStoreData backup;
    memcpy(&current_header, current_blob, sizeof(current_header));
    memcpy(&current, current_blob + sizeof(current_header), sizeof(current));
    memcpy(&backup, backup_blob + sizeof(BackupSavedStructHeader), sizeof(backup));

    bool did_change = false;
    if(backup.icounter > current.icounter) {
        current.icounter = backup.icounter;
        did_change = true;
    }
    for(size_t i = 0; i < DolphinAppMAX; ++i) {
        if(backup.icounter_daily_limit[i] > current.icounter_daily_limit[i]) {
            current.icounter_daily_limit[i] = backup.icounter_daily_limit[i];
            did_change = true;
        }
    }
    if(backup.butthurt_daily_limit > current.butthurt_daily_limit) {
        current.butthurt_daily_limit = backup.butthurt_daily_limit;
        did_change = true;
    }
    if(backup.timestamp > current.timestamp) {
        current.timestamp = backup.timestamp;
        did_change = true;
    }

    /* This firmware only loads version 1. The payload is identical in the
     * upstream version 2 blob, so normalise while merging. */
    if(current_header.version != BACKUP_DOLPHIN_VERSION_1) {
        current_header.version = BACKUP_DOLPHIN_VERSION_1;
        did_change = true;
    }

    memcpy(current_blob + sizeof(current_header), &current, sizeof(current));
    current_header.checksum =
        backup_blob_checksum(current_blob + sizeof(current_header), sizeof(DolphinStoreData));
    memcpy(current_blob, &current_header, sizeof(current_header));

    *changed = did_change;
    return true;
}

/* ------------------------------------------------------------------ */
/* NVS helpers                                                         */
/* ------------------------------------------------------------------ */

static BackupNvsReadResult backup_nvs_read_alloc(
    nvs_handle_t nvs,
    const char* key,
    uint8_t** blob,
    size_t* len) {
    *blob = NULL;
    *len = 0;

    size_t size = 0;
    const esp_err_t error = nvs_get_blob(nvs, key, NULL, &size);
    if(error == ESP_ERR_NVS_NOT_FOUND) return BackupNvsReadMissing;
    if(error != ESP_OK || size == 0 || size > BACKUP_MAX_NVS_BLOB) return BackupNvsReadError;

    uint8_t* data = malloc(size);
    if(!data) return BackupNvsReadError;

    if(nvs_get_blob(nvs, key, data, &size) != ESP_OK) {
        free(data);
        return BackupNvsReadError;
    }

    *blob = data;
    *len = size;
    return BackupNvsReadOk;
}

static bool backup_nvs_write(
    nvs_handle_t nvs,
    const char* key,
    const uint8_t* blob,
    size_t len,
    FS_Error* first_error) {
    if(nvs_set_blob(nvs, key, blob, len) != ESP_OK) {
        FURI_LOG_E(TAG, "NVS write failed for key %s", key);
        backup_note_error(first_error, FSE_INTERNAL);
        return false;
    }
    return true;
}

static BackupNvsResult backup_nvs_blob_to_sd(
    Storage* storage,
    nvs_handle_t nvs,
    const char* key,
    FS_Error* first_error) {
    size_t len = 0;
    esp_err_t error = nvs_get_blob(nvs, key, NULL, &len);
    if(error == ESP_ERR_NVS_NOT_FOUND) return BackupNvsMissing;
    if(error != ESP_OK || len == 0) {
        FURI_LOG_E(TAG, "NVS size read failed for key %s", key);
        backup_note_error(first_error, FSE_INTERNAL);
        return BackupNvsError;
    }

    if(len > BACKUP_MAX_NVS_BLOB) {
        FURI_LOG_E(
            TAG, "NVS key %s is %u bytes (limit %u), reporting skipped", key, (unsigned)len,
            (unsigned)BACKUP_MAX_NVS_BLOB);
        return BackupNvsTooLarge;
    }

    uint8_t* blob = malloc(len);
    if(!blob) {
        FURI_LOG_E(TAG, "Out of memory reading NVS key %s", key);
        backup_note_error(first_error, FSE_INTERNAL);
        return BackupNvsError;
    }

    if(nvs_get_blob(nvs, key, blob, &len) != ESP_OK) {
        FURI_LOG_E(TAG, "NVS read failed for key %s", key);
        backup_note_error(first_error, FSE_INTERNAL);
        free(blob);
        return BackupNvsError;
    }

    char path[BACKUP_PATH_LEN];
    snprintf(path, sizeof(path), "%s/%s.bin", BACKUP_NVS_DIR, key);
    const bool written = backup_write_bytes_atomic(storage, path, blob, len, first_error);
    free(blob);

    return written ? BackupNvsWritten : BackupNvsError;
}

static size_t backup_nvs_all(
    Storage* storage,
    FS_Error* first_error,
    size_t* skipped) {
    nvs_handle_t nvs;
    const esp_err_t open_error =
        nvs_open(BACKUP_SAVED_STRUCT_NAMESPACE, NVS_READONLY, &nvs);
    if(open_error == ESP_ERR_NVS_NOT_FOUND) {
        FURI_LOG_W(TAG, "No saved_struct namespace yet");
        return 0;
    }
    if(open_error != ESP_OK) {
        FURI_LOG_E(TAG, "NVS namespace open failed: %s", esp_err_to_name(open_error));
        backup_note_error(first_error, FSE_INTERNAL);
        return 0;
    }

    size_t count = 0;
    nvs_iterator_t iterator = NULL;
    esp_err_t error = nvs_entry_find(
        BACKUP_NVS_PARTITION, BACKUP_SAVED_STRUCT_NAMESPACE, NVS_TYPE_BLOB, &iterator);

    while(error == ESP_OK && iterator != NULL) {
        nvs_entry_info_t info;
        nvs_entry_info(iterator, &info);

        const BackupNvsResult result =
            backup_nvs_blob_to_sd(storage, nvs, info.key, first_error);
        if(result == BackupNvsWritten) {
            ++count;
        } else if(result == BackupNvsTooLarge) {
            ++(*skipped);
        }

        error = nvs_entry_next(&iterator);
    }

    if(error != ESP_OK && error != ESP_ERR_NVS_NOT_FOUND) {
        FURI_LOG_E(TAG, "NVS iteration failed: %s", esp_err_to_name(error));
        backup_note_error(first_error, FSE_INTERNAL);
    }
    if(iterator) nvs_release_iterator(iterator);
    nvs_close(nvs);
    return count;
}

static size_t backup_restore_nvs_all(
    Storage* storage,
    FS_Error* first_error,
    size_t* skipped,
    bool* changed,
    bool* dolphin_changed) {
    File* directory = storage_file_alloc(storage);
    if(!storage_dir_open(directory, BACKUP_NVS_DIR)) {
        backup_note_error(first_error, backup_file_error(directory));
        storage_file_free(directory);
        return 0;
    }

    /* Preflight every .bin entry before touching NVS. An oversized or
     * unreadable entry aborts the whole NVS restore rather than leaving a
     * partially restored namespace. */
    size_t invalid = 0;
    char name[64];
    FileInfo info;
    while(storage_dir_read(directory, &info, name, sizeof(name))) {
        if(info.flags & FSF_DIRECTORY) continue;

        char key[BACKUP_NVS_KEY_MAX + 1U];
        if(!backup_nvs_name_to_key(name, key, sizeof(key))) {
            if(strlen(name) > 4U && strcmp(name + strlen(name) - 4U, ".bin") == 0) {
                FURI_LOG_E(TAG, "Invalid NVS backup file name: %s", name);
                ++invalid;
            }
            continue;
        }

        if(info.size == 0 || info.size > BACKUP_MAX_NVS_BLOB) {
            FURI_LOG_E(
                TAG, "NVS backup %s is %llu bytes (limit %u)", name,
                (unsigned long long)info.size, (unsigned)BACKUP_MAX_NVS_BLOB);
            ++invalid;
        }
    }

    if(invalid > 0) {
        *skipped += invalid;
        storage_dir_close(directory);
        storage_file_free(directory);
        return 0;
    }

    if(!storage_dir_rewind(directory)) {
        backup_note_error(first_error, backup_file_error(directory));
        storage_dir_close(directory);
        storage_file_free(directory);
        return 0;
    }

    nvs_handle_t nvs;
    const esp_err_t open_error =
        nvs_open(BACKUP_SAVED_STRUCT_NAMESPACE, NVS_READWRITE, &nvs);
    if(open_error != ESP_OK) {
        FURI_LOG_E(TAG, "NVS namespace open for restore failed: %s", esp_err_to_name(open_error));
        backup_note_error(first_error, FSE_INTERNAL);
        storage_dir_close(directory);
        storage_file_free(directory);
        return 0;
    }

    size_t count = 0;
    size_t written = 0;
    size_t merged = 0;
    size_t preserved = 0;
    size_t unchanged = 0;
    bool wrote_any = false;
    bool dolphin_did_change = false;

    while(storage_dir_read(directory, &info, name, sizeof(name))) {
        if(info.flags & FSF_DIRECTORY) continue;

        char key[BACKUP_NVS_KEY_MAX + 1U];
        if(!backup_nvs_name_to_key(name, key, sizeof(key))) continue;

        char path[BACKUP_PATH_LEN];
        snprintf(path, sizeof(path), "%s/%s", BACKUP_NVS_DIR, name);

        File* file = storage_file_alloc(storage);
        if(!storage_file_open(file, path, FSAM_READ, FSOM_OPEN_EXISTING)) {
            backup_note_error(first_error, backup_file_error(file));
            storage_file_free(file);
            continue;
        }

        const uint64_t file_size = storage_file_size(file);
        if(file_size == 0 || file_size > BACKUP_MAX_NVS_BLOB) {
            backup_note_error(first_error, FSE_INTERNAL);
            ++(*skipped);
            storage_file_close(file);
            storage_file_free(file);
            continue;
        }

        uint8_t* blob = malloc((size_t)file_size);
        if(!blob) {
            backup_note_error(first_error, FSE_INTERNAL);
            storage_file_close(file);
            storage_file_free(file);
            continue;
        }

        const size_t got = storage_file_read(file, blob, (size_t)file_size);
        storage_file_close(file);
        storage_file_free(file);

        if(got != (size_t)file_size) {
            FURI_LOG_E(TAG, "Short read for NVS backup %s", name);
            backup_note_error(first_error, FSE_INTERNAL);
            ++(*skipped);
            free(blob);
            continue;
        }

        ++count;

        size_t current_len = 0;
        const esp_err_t get_error = nvs_get_blob(nvs, key, NULL, &current_len);
        if(get_error == ESP_ERR_NVS_NOT_FOUND) {
            if(strcmp(key, BACKUP_DOLPHIN_KEY) == 0) {
                if(!backup_dolphin_prepare_new(blob, (size_t)file_size)) {
                    FURI_LOG_E(TAG, "Invalid Dolphin backup blob");
                    ++(*skipped);
                } else if(backup_nvs_write(nvs, key, blob, (size_t)file_size, first_error)) {
                    wrote_any = true;
                    dolphin_did_change = true;
                    ++written;
                }
            } else if(backup_nvs_write(nvs, key, blob, (size_t)file_size, first_error)) {
                wrote_any = true;
                ++written;
            }
        } else if(get_error != ESP_OK) {
            backup_note_error(first_error, FSE_INTERNAL);
        } else if(strcmp(key, BACKUP_DOLPHIN_KEY) == 0) {
            uint8_t* current = NULL;
            size_t current_blob_len = 0;
            const BackupNvsReadResult read_result =
                backup_nvs_read_alloc(nvs, key, &current, &current_blob_len);

            if(read_result == BackupNvsReadOk) {
                bool did_change = false;
                if(backup_merge_dolphin_blob(
                       current,
                       current_blob_len,
                       blob,
                       (size_t)file_size,
                       &did_change)) {
                    if(did_change) {
                        if(backup_nvs_write(nvs, key, current, current_blob_len, first_error)) {
                            wrote_any = true;
                            dolphin_did_change = true;
                            ++merged;
                        }
                    } else {
                        ++unchanged;
                    }
                } else {
                    /* Unknown/corrupt versions cannot be merged safely. Keep the
                     * live copy instead of risking a progress rollback. */
                    FURI_LOG_W(TAG, "Dolphin backup blob cannot be merged; keeping current");
                    ++preserved;
                }
                free(current);
            } else {
                backup_note_error(first_error, FSE_INTERNAL);
                ++preserved;
            }
        } else {
            /* Opaque settings have no safe field-level conflict rule. Preserve
             * the current copy; the backup still fills keys that are missing. */
            ++preserved;
        }

        free(blob);
    }

    if(wrote_any && nvs_commit(nvs) == ESP_OK) {
        *changed = true;
        *dolphin_changed = dolphin_did_change;
    } else if(wrote_any) {
        FURI_LOG_E(TAG, "NVS commit failed");
        backup_note_error(first_error, FSE_INTERNAL);
    }

    nvs_close(nvs);
    storage_dir_close(directory);
    storage_file_free(directory);

    FURI_LOG_I(
        TAG,
        "restore: %u new, %u merged, %u current kept, %u identical, %u skipped",
        (unsigned)written,
        (unsigned)merged,
        (unsigned)preserved,
        (unsigned)unchanged,
        (unsigned)(*skipped));

    return count;
}

/* ------------------------------------------------------------------ */
/* Work                                                                */
/* ------------------------------------------------------------------ */

static bool backup_restore_file(
    Storage* storage,
    const char* from,
    const char* to,
    FS_Error* first_error,
    bool* changed,
    size_t* preserved) {
    if(!storage_file_exists(storage, from)) return false;

    if(storage_file_exists(storage, to)) {
        FURI_LOG_I(TAG, "restore: preserving current file %s", to);
        ++(*preserved);
        return true;
    }

    if(!backup_copy_file_atomic(storage, from, to, first_error)) return false;
    *changed = true;
    return true;
}

static void backup_run(Backup* app, bool to_sd) {
    Storage* storage = furi_record_open(RECORD_STORAGE);

    size_t copied = 0;
    size_t skipped = 0;
    FS_Error first_error = FSE_OK;
    bool restore_changed = false;
    bool dolphin_changed = false;
    Dolphin* dolphin = NULL;

    const FS_Error sd_status = storage_sd_status(storage);
    if(sd_status != FSE_OK) {
        backup_note_error(&first_error, sd_status);
        goto finish;
    }

    if(!storage_simply_mkdir(storage, BACKUP_DIR) ||
       !storage_simply_mkdir(storage, BACKUP_NVS_DIR)) {
        backup_note_error(&first_error, FSE_INTERNAL);
        goto finish;
    }

    /* Persist the live Dolphin state before reading/merging NVS. Earned XP is
     * otherwise delayed by the flush timer. */
    dolphin = furi_record_open(RECORD_DOLPHIN);
    dolphin_flush(dolphin);
    furi_record_close(RECORD_DOLPHIN);

    if(to_sd) {
        for(size_t i = 0; i < BACKUP_FILE_COUNT; ++i) {
            char internal[BACKUP_PATH_LEN];
            char sd[BACKUP_PATH_LEN];
            snprintf(
                internal,
                sizeof(internal),
                "%s/%s",
                STORAGE_INT_PATH_PREFIX,
                backup_files[i]);
            snprintf(sd, sizeof(sd), "%s/%s", BACKUP_DIR, backup_files[i]);

            if(!storage_file_exists(storage, internal)) continue;
            if(backup_copy_file_atomic(storage, internal, sd, &first_error)) ++copied;
        }

        copied += backup_nvs_all(storage, &first_error, &skipped);
    } else {
        size_t preserved = 0;
        for(size_t i = 0; i < BACKUP_FILE_COUNT; ++i) {
            char internal[BACKUP_PATH_LEN];
            char sd[BACKUP_PATH_LEN];
            snprintf(
                internal,
                sizeof(internal),
                "%s/%s",
                STORAGE_INT_PATH_PREFIX,
                backup_files[i]);
            snprintf(sd, sizeof(sd), "%s/%s", BACKUP_DIR, backup_files[i]);

            if(backup_restore_file(
                   storage, sd, internal, &first_error, &restore_changed, &preserved)) {
                ++copied;
            }
        }

        copied += backup_restore_nvs_all(
            storage, &first_error, &skipped, &restore_changed, &dolphin_changed);
    }

finish:
    furi_record_close(RECORD_STORAGE);

    /* Refresh Dolphin's live copy immediately when its NVS blob changed, so a
     * postponed reboot cannot let stale in-memory XP overwrite the restore. */
    if(!to_sd && dolphin_changed) {
        Dolphin* live_dolphin = furi_record_open(RECORD_DOLPHIN);
        dolphin_reload_state(live_dolphin);
        furi_record_close(RECORD_DOLPHIN);
    }

    furi_mutex_acquire(app->mutex, FuriWaitForever);
    const bool failed = (first_error != FSE_OK);
    app->ok = !failed && skipped == 0 && copied > 0;

    if(copied == 0 && !failed && skipped == 0) {
        strlcpy(
            app->message,
            to_sd ? "Nothing to back up" : "Nothing to restore",
            BACKUP_MSG_LEN);
    } else if(failed) {
        snprintf(
            app->message,
            BACKUP_MSG_LEN,
            "Copied %u, skip %u, %s",
            (unsigned)copied,
            (unsigned)skipped,
            storage_error_get_desc(first_error));
    } else if(skipped > 0) {
        snprintf(
            app->message,
            BACKUP_MSG_LEN,
            "Copied %u, skipped %u",
            (unsigned)copied,
            (unsigned)skipped);
    } else {
        snprintf(
            app->message,
            BACKUP_MSG_LEN,
            to_sd ? "Saved %u items to SD" : "Merged %u items",
            (unsigned)copied);
    }

    app->needs_reboot = !to_sd && app->ok && restore_changed;
    app->state = BackupStateResult;
    furi_mutex_release(app->mutex);
}

/* ------------------------------------------------------------------ */
/* Rendering                                                           */
/* ------------------------------------------------------------------ */

static void backup_render_menu(Canvas* canvas, Backup* app) {
    const int32_t width = (int32_t)canvas_width(canvas);
    const int32_t height = (int32_t)canvas_height(canvas);
    const bool compact = height <= 80;

    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str_aligned(
        canvas, width / 2, compact ? 8 : 16, AlignCenter, AlignCenter, "Backup Settings");

    canvas_set_font(canvas, FontSecondary);
    static const char* const items[BackupMenuCount] = {"Save to SD", "Restore from SD"};

    const int32_t frame_width = width > 200 ? 180 : width - 20;
    const int32_t first_y = compact ? 28 : 52;
    const int32_t step = compact ? 16 : 30;
    const int32_t frame_height = compact ? 14 : 20;

    for(uint8_t i = 0; i < BackupMenuCount; ++i) {
        const int32_t y = first_y + (int32_t)i * step;
        if(app->idx == i) {
            elements_frame(
                canvas,
                (width - frame_width) / 2,
                y - frame_height / 2,
                frame_width,
                frame_height);
        }
        canvas_draw_str_aligned(canvas, width / 2, y, AlignCenter, AlignCenter, items[i]);
    }

    canvas_draw_str_aligned(
        canvas,
        width / 2,
        height - (compact ? 5 : 10),
        AlignCenter,
        AlignCenter,
        compact ? "SD:/backup" : "SD:/backup    ESC: back");
}

static void backup_render_busy(Canvas* canvas) {
    const int32_t width = (int32_t)canvas_width(canvas);
    const int32_t height = (int32_t)canvas_height(canvas);

    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str_aligned(canvas, width / 2, height / 2 - 10, AlignCenter, AlignCenter, "Working...");
    canvas_set_font(canvas, FontSecondary);
    canvas_draw_str_aligned(canvas, width / 2, height / 2 + 12, AlignCenter, AlignCenter, "Do not remove SD");
}

static void backup_render_result(Canvas* canvas, Backup* app) {
    const int32_t width = (int32_t)canvas_width(canvas);
    const int32_t height = (int32_t)canvas_height(canvas);
    const bool compact = height <= 80;

    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str_aligned(
        canvas,
        width / 2,
        compact ? 10 : 20,
        AlignCenter,
        AlignCenter,
        app->ok ? "Done" : "Failed");

    canvas_set_font(canvas, FontSecondary);
    canvas_draw_str_aligned(
        canvas,
        width / 2,
        compact ? 30 : 52,
        AlignCenter,
        AlignCenter,
        app->message);

    if(app->needs_reboot) {
        canvas_draw_str_aligned(
            canvas,
            width / 2,
            compact ? 46 : 84,
            AlignCenter,
            AlignCenter,
            "OK: reboot to apply");
        canvas_draw_str_aligned(
            canvas,
            width / 2,
            compact ? 58 : 106,
            AlignCenter,
            AlignCenter,
            "Back: later");
    } else {
        canvas_draw_str_aligned(
            canvas,
            width / 2,
            height - (compact ? 8 : 26),
            AlignCenter,
            AlignCenter,
            "Press any key");
    }
}

static void backup_render_callback(Canvas* canvas, void* context) {
    Backup* app = context;
    if(furi_mutex_acquire(app->mutex, 200) != FuriStatusOk) return;

    switch(app->state) {
    case BackupStateMenu:
        backup_render_menu(canvas, app);
        break;
    case BackupStateBusy:
        backup_render_busy(canvas);
        break;
    case BackupStateResult:
        backup_render_result(canvas, app);
        break;
    }

    furi_mutex_release(app->mutex);
}

static void backup_input_callback(InputEvent* input_event, void* context) {
    const bool navigation_repeat = input_event->type == InputTypeRepeat &&
                                  (input_event->key == InputKeyUp ||
                                   input_event->key == InputKeyDown);
    if(input_event->type != InputTypeShort && !navigation_repeat) return;

    Backup* app = context;
    BackupEvent event = {.input = *input_event};
    /* SD operations can pause the consumer while the GUI handles input. */
    furi_message_queue_put(app->queue, &event, 0);
}

/* ------------------------------------------------------------------ */
/* Input                                                               */
/* ------------------------------------------------------------------ */

/** @return false when the app should exit. */
static bool backup_handle_key(Backup* app, const InputEvent* input) {
    switch(app->state) {
    case BackupStateMenu:
        if(input->key == InputKeyBack) return false;

        if(input->key == InputKeyUp) {
            app->idx = (app->idx == 0) ? BackupMenuCount - 1 : app->idx - 1;
        } else if(input->key == InputKeyDown) {
            app->idx = (app->idx + 1 >= BackupMenuCount) ? 0 : app->idx + 1;
        } else if(input->key == InputKeyOk) {
            app->state = BackupStateBusy;
            app->pending = (app->idx == BackupMenuBackup) ? 1 : 2;
        }
        break;

    case BackupStateBusy:
        break;

    case BackupStateResult:
        if(app->needs_reboot && input->key == InputKeyOk) {
            app->reboot = true;
            return false;
        }
        app->state = BackupStateMenu;
        break;
    }

    return true;
}

/* ------------------------------------------------------------------ */
/* Entry point                                                         */
/* ------------------------------------------------------------------ */

int32_t backup_settings_app(void* p) {
    UNUSED(p);

    Backup* app = malloc(sizeof(Backup));
    furi_check(app);

    app->mutex = furi_mutex_alloc(FuriMutexTypeNormal);
    app->queue = furi_message_queue_alloc(8, sizeof(BackupEvent));
    app->state = BackupStateMenu;
    app->idx = 0;
    app->pending = 0;
    app->reboot = false;
    app->needs_reboot = false;
    app->ok = false;
    app->message[0] = '\0';

    app->view_port = view_port_alloc();
    view_port_draw_callback_set(app->view_port, backup_render_callback, app);
    view_port_input_callback_set(app->view_port, backup_input_callback, app);

    Gui* gui = furi_record_open(RECORD_GUI);
    gui_add_view_port(gui, app->view_port, GuiLayerFullscreen);

    BackupEvent event;
    bool running = true;
    while(running) {
        if(furi_message_queue_get(app->queue, &event, FuriWaitForever) != FuriStatusOk) {
            continue;
        }

        furi_mutex_acquire(app->mutex, FuriWaitForever);
        running = backup_handle_key(app, &event.input);
        const uint8_t pending = app->pending;
        app->pending = 0;
        furi_mutex_release(app->mutex);

        view_port_update(app->view_port);

        if(running && pending != 0) {
            backup_run(app, pending == 1);
            view_port_update(app->view_port);
        }
    }

    gui_remove_view_port(gui, app->view_port);
    view_port_free(app->view_port);
    furi_record_close(RECORD_GUI);

    furi_message_queue_free(app->queue);
    furi_mutex_free(app->mutex);

    const bool reboot = app->reboot;
    free(app);

    if(reboot) {
        Power* power = furi_record_open(RECORD_POWER);
        power_reboot(power, PowerBootModeNormal);
        furi_record_close(RECORD_POWER);
    }

    return 0;
}
