#include "firmware_update_app.h"

#include <furi.h>
#include <furi_hal.h>
#include <furi_hal_version.h>
#include <version.h>
#include <gui/gui.h>
#include <gui/elements.h>
#include <gui/view_dispatcher.h>
#include <gui/modules/submenu.h>
#include <gui/modules/file_browser.h>
#include <gui/modules/widget.h>
#include <gui/modules/variable_item_list.h>
#include <assets_icons.h>
#include <storage/storage.h>
#include <loader/loader.h>

#include <esp_app_format.h>
#include <esp_image_format.h>
#include <esp_ota_ops.h>
#include <esp_partition.h>
#include <esp_system.h>
#include <esp_http_client.h>
#include <esp_heap_caps.h>
#include <nvs.h>
#include <nvs_flash.h>

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "../../main/wlan_app/wlan_hal.h"
#include "../../main/wlan_app/wlan_passwords.h"
#include "../../../components/update_util/sha256.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define FW_UPDATE_NVS_NS         "firmware_update"
#define FW_UPDATE_NVS_PATH       "path"
#define FW_UPDATE_NVS_UPDATED    "updated"
#define FW_UPDATE_NVS_BOARD      "board"
#define FW_UPDATE_NVS_PENDING    "pending"
#define FW_UPDATE_NVS_AUTO_CHECK "auto_check"
#define FW_UPDATE_NVS_CHANNEL    "channel"
#define FW_UPDATE_NVS_AVAILABLE  "available"
#define FW_UPDATE_NVS_WIFI       "wifi"

#define FW_UPDATE_APP_DESC_OFFSET 32u
#define FW_UPDATE_MAX_IMAGE       (0x600000u)

#define FW_UPDATE_DIR     "/ext/firmware"
#define WIFI_DIR          "/ext/wifi"
#define FW_UPDATE_REPO    "ElicoftZ/Flipper-Zero-meets-M5Stack-Cardputer"
#define FW_UPDATE_LATEST_URL "https://github.com/" FW_UPDATE_REPO "/releases/latest"
#define FW_UPDATE_DOWNLOAD_URL "https://github.com/" FW_UPDATE_REPO "/releases/download/"
#define FW_UPDATE_API_URL "https://api.github.com/repos/" FW_UPDATE_REPO "/releases/latest"
#define FW_UPDATE_API_URL_BETA \
    "https://api.github.com/repos/" FW_UPDATE_REPO "/releases?per_page=1"

#define FW_UPDATE_ASSET_ADV "Flipper-cardputer_adv-app.bin"
#define FW_UPDATE_ASSET_STD "Flipper-cardputer-app.bin"

#define FW_UPDATE_CHUNK      4096u
#define FW_UPDATE_RETRIES    4
#define FW_UPDATE_TIMEOUT_MS 40000

typedef enum {
    FwUpdateViewSubmenu,
    FwUpdateViewSettings,
    FwUpdateViewFileBrowser,
    FwUpdateViewWifiBrowser,
    FwUpdateViewWidget,
    FwUpdateViewProgress,
} FwUpdateView;

typedef enum {
    FwUpdateEventErrorBack = 0x100,
    FwUpdateEventMenuDownload,
    FwUpdateEventMenuInstall,
    FwUpdateEventMenuPickFile,
    FwUpdateEventMenuSettings,
    FwUpdateEventFwFilePicked,
    FwUpdateEventWifiPicked,
    FwUpdateEventConfirmInstall,
    FwUpdateEventConfirmCancel,
    FwUpdateEventRetry,
    FwUpdateEventRetryCancel,
} FwUpdateEvent;

typedef enum {
    FwUpdateDownloadIdle = 0,
    FwUpdateDownloadRunning,
    FwUpdateDownloadDone,
    FwUpdateDownloadUpToDate,
    FwUpdateDownloadCancelled,
    FwUpdateDownloadError,
} FwUpdateDownloadState;

typedef enum {
    FwUpdateStageConnect = 0,
    FwUpdateStageCheck,
    FwUpdateStageDownload,
    FwUpdateStageFinish,
} FwUpdateStage;

typedef struct {
    char stage[24];
    char version[32];
    uint32_t done_bytes;
    uint32_t total_bytes;
    uint32_t speed_kbps;
    uint8_t percent;
} FwUpdateProgressModel;

struct FirmwareUpdateApp {
    Gui* gui;
    Storage* storage;
    ViewDispatcher* view_dispatcher;
    Submenu* submenu;
    VariableItemList* settings_list;
    FileBrowser* fw_browser;
    FileBrowser* wifi_browser;
    Widget* widget;
    View* progress_view;

    FuriString* fw_result_path;
    FuriString* wifi_result_path;

    char selected_path[256];
    char selected_name[64];
    bool install_ready;
    bool menu_available;

    char wifi_ssid[33];
    char wifi_pass[65];

    /* Download worker state (written by the task, read by the GUI tick). */
    volatile FwUpdateDownloadState dl_state;
    volatile bool dl_running;
    volatile bool dl_cancel;
    volatile bool dl_meta_ready;
    volatile uint8_t dl_stage;
    volatile uint32_t dl_done;
    volatile uint32_t dl_total;
    volatile uint32_t dl_speed;
    volatile uint8_t dl_percent;
    char dl_error[64];
    char download_version[32];
    char download_asset[64];
    bool dl_handled;
};

/* ------------------------------------------------------------------------- */
/* Small helpers                                                              */
/* ------------------------------------------------------------------------- */

static const char* firmware_update_basename(const char* path) {
    const char* slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

static void firmware_update_copy_trimmed(char* dst, size_t dst_size, const char* src) {
    if(!dst_size) return;
    if(!src) {
        dst[0] = '\0';
        return;
    }
    while(*src == 'v' || *src == 'V' || *src == ' ' || *src == '\t') src++;
    snprintf(dst, dst_size, "%s", src);
    size_t len = strlen(dst);
    while(len > 0 && (dst[len - 1] == '\r' || dst[len - 1] == '\n' || dst[len - 1] == ' ')) {
        dst[--len] = '\0';
    }
}

static bool firmware_update_slot_available(void) {
    const esp_partition_t* running = esp_ota_get_running_partition();
    if(!running) return false;
    if(running->subtype != ESP_PARTITION_SUBTYPE_APP_FACTORY) return false;
    if(strcmp(running->label, "factory") != 0) return false;

    const esp_partition_t* updater = esp_partition_find_first(
        ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_0, "updater");
    return updater != NULL;
}

static const char* firmware_update_asset_name(void) {
    const char* board = furi_hal_version_get_board_name();
    if(board && strstr(board, "ADV")) {
        return FW_UPDATE_ASSET_ADV;
    }
    return FW_UPDATE_ASSET_STD;
}

static bool firmware_update_validate_file(
    FirmwareUpdateApp* app,
    const char* path,
    const char** reason) {
    File* file = storage_file_alloc(app->storage);
    bool valid = false;
    do {
        if(!storage_file_open(file, path, FSAM_READ, FSOM_OPEN_EXISTING)) {
            *reason = "Cannot open file";
            break;
        }

        uint64_t size = storage_file_size(file);
        if(size < FW_UPDATE_APP_DESC_OFFSET + 4 || size > FW_UPDATE_MAX_IMAGE) {
            *reason = "Not an app image";
            break;
        }

        uint8_t header[FW_UPDATE_APP_DESC_OFFSET + 4];
        if(storage_file_read(file, header, sizeof(header)) != sizeof(header)) {
            *reason = "SD read error";
            break;
        }

        if(header[0] != 0xE9) {
            *reason = "Not an app image";
            break;
        }

        uint32_t desc_magic = 0;
        memcpy(&desc_magic, header + FW_UPDATE_APP_DESC_OFFSET, sizeof(desc_magic));
        if(desc_magic != ESP_APP_DESC_MAGIC_WORD) {
            *reason = "Merged bin? pick app .bin";
            break;
        }

        valid = true;
    } while(false);

    storage_file_free(file);
    return valid;
}

static uint8_t firmware_update_auto_check_load(void) {
    nvs_handle_t nvs;
    uint8_t value = 1; /* Check on boot is on unless it was turned off */
    if(nvs_open(FW_UPDATE_NVS_NS, NVS_READONLY, &nvs) == ESP_OK) {
        if(nvs_get_u8(nvs, FW_UPDATE_NVS_AUTO_CHECK, &value) != ESP_OK) {
            value = 1;
        }
        nvs_close(nvs);
    }
    return value ? 1 : 0;
}

static uint8_t firmware_update_channel_load(void) {
    nvs_handle_t nvs;
    uint8_t value = 0; /* 0 = stable, 1 = beta */
    if(nvs_open(FW_UPDATE_NVS_NS, NVS_READONLY, &nvs) == ESP_OK) {
        if(nvs_get_u8(nvs, FW_UPDATE_NVS_CHANNEL, &value) != ESP_OK) {
            value = 0;
        }
        nvs_close(nvs);
    }
    return value == 1 ? 1 : 0;
}

static void firmware_update_setting_save(const char* key, uint8_t value) {
    nvs_handle_t nvs;
    if(nvs_open(FW_UPDATE_NVS_NS, NVS_READWRITE, &nvs) != ESP_OK) {
        return;
    }
    if(nvs_set_u8(nvs, key, value) == ESP_OK) {
        /* The row mark belongs to the previous setting combination. */
        nvs_erase_key(nvs, FW_UPDATE_NVS_AVAILABLE);
        nvs_commit(nvs);
    }
    nvs_close(nvs);
}

static void firmware_update_wifi_store(const char* ssid) {
    nvs_handle_t nvs;
    if(nvs_open(FW_UPDATE_NVS_NS, NVS_READWRITE, &nvs) != ESP_OK) {
        return;
    }
    if(nvs_set_str(nvs, FW_UPDATE_NVS_WIFI, ssid) == ESP_OK) {
        nvs_commit(nvs);
    }
    nvs_close(nvs);
}

static bool firmware_update_wifi_load(char* out, size_t out_size) {
    nvs_handle_t nvs;
    if(nvs_open(FW_UPDATE_NVS_NS, NVS_READONLY, &nvs) != ESP_OK) {
        return false;
    }
    size_t len = out_size;
    esp_err_t err = nvs_get_str(nvs, FW_UPDATE_NVS_WIFI, out, &len);
    nvs_close(nvs);
    return err == ESP_OK && out[0] != '\0';
}

static bool firmware_update_store_path(FirmwareUpdateApp* app) {
    nvs_handle_t nvs;
    if(nvs_open(FW_UPDATE_NVS_NS, NVS_READWRITE, &nvs) != ESP_OK) {
        return false;
    }

    esp_err_t err = nvs_set_str(nvs, FW_UPDATE_NVS_PATH, app->selected_path);
    if(err == ESP_OK) {
        const char* board = furi_hal_version_get_board_name();
        err = nvs_set_str(nvs, FW_UPDATE_NVS_BOARD, board ? board : "");
    }
    if(err == ESP_OK) {
        err = nvs_set_u8(nvs, FW_UPDATE_NVS_UPDATED, 0);
    }
    if(err == ESP_OK) {
        err = nvs_set_u8(nvs, FW_UPDATE_NVS_PENDING, 1);
    }
    if(err == ESP_OK) {
        err = nvs_commit(nvs);
    }
    nvs_close(nvs);

    return err == ESP_OK;
}

static bool firmware_update_is_hex(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
           (c >= 'A' && c <= 'F');
}

static void firmware_update_sha_path(const char* path, char* out, size_t out_size) {
    snprintf(out, out_size, "%s.sha256", path);
}

static bool firmware_update_read_sha_sidecar(
    Storage* storage,
    const char* path,
    char* out_hex,
    size_t out_size) {
    if(out_size < 65) return false;
    char sha_path[300];
    firmware_update_sha_path(path, sha_path, sizeof(sha_path));

    File* file = storage_file_alloc(storage);
    bool ok = false;
    if(storage_file_open(file, sha_path, FSAM_READ, FSOM_OPEN_EXISTING)) {
        char buf[96];
        size_t r = storage_file_read(file, buf, sizeof(buf) - 1);
        buf[r] = '\0';
        char* p = buf;
        while(*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
        if(strncmp(p, "sha256:", 7) == 0) p += 7;
        size_t len = 0;
        while(len < 64 && p[len] && firmware_update_is_hex(p[len])) {
            char h = p[len];
            if(h >= 'A' && h <= 'F') h = (char)(h - 'A' + 'a');
            out_hex[len] = h;
            len++;
        }
        if(len == 64) {
            out_hex[64] = '\0';
            ok = true;
        }
        storage_file_close(file);
    }
    storage_file_free(file);
    return ok;
}

static bool firmware_update_write_sha_sidecar(
    Storage* storage,
    const char* path,
    const char* hex) {
    char sha_path[300];
    firmware_update_sha_path(path, sha_path, sizeof(sha_path));

    File* file = storage_file_alloc(storage);
    bool ok = false;
    if(storage_file_open(file, sha_path, FSAM_WRITE, FSOM_CREATE_ALWAYS)) {
        size_t len = strlen(hex);
        ok = storage_file_write(file, hex, len) == len &&
             storage_file_write(file, "\n", 1) == 1;
        storage_file_close(file);
    }
    storage_file_free(file);
    return ok;
}

static bool firmware_update_validate_full(
    FirmwareUpdateApp* app,
    const char* path,
    const char** reason) {
    if(!firmware_update_validate_file(app, path, reason)) return false;

    char expected[65];
    if(!firmware_update_read_sha_sidecar(app->storage, path, expected, sizeof(expected))) {
        *reason = "No release SHA";
        return false;
    }

    const char* board = furi_hal_version_get_board_name();
    char marker[96];
    snprintf(marker, sizeof(marker), "FLIPPER_BOARD:%s", board ? board : "");
    const size_t marker_len = strlen(marker) + 1; /* match the NUL too */

    FileInfo fi;
    if(storage_common_stat(app->storage, path, &fi) != FSE_OK) {
        *reason = "SD read failed";
        return false;
    }

    File* file = storage_file_alloc(app->storage);
    if(!storage_file_open(file, path, FSAM_READ, FSOM_OPEN_EXISTING)) {
        storage_file_free(file);
        *reason = "Cannot open file";
        return false;
    }

    FwSha256 ctx;
    fw_sha256_init(&ctx);
    uint8_t window[96];
    size_t window_len = 0;
    bool marker_found = false;
    uint64_t total = 0;
    uint8_t buf[512];

    for(;;) {
        size_t r = storage_file_read(file, buf, sizeof(buf));
        if(r == 0) break;
        total += r;
        fw_sha256_update(&ctx, buf, r);
        if(!marker_found) {
            for(size_t i = 0; i < r; i++) {
                const uint8_t c = buf[i];
                if(window_len < marker_len) {
                    window[window_len++] = c;
                } else {
                    memmove(window, window + 1, marker_len - 1);
                    window[marker_len - 1] = c;
                }
                if(window_len == marker_len && memcmp(window, marker, marker_len) == 0) {
                    marker_found = true;
                    break;
                }
            }
        }
    }

    storage_file_close(file);
    storage_file_free(file);

    if(total != fi.size) {
        *reason = "SD read failed";
        return false;
    }

    uint8_t digest[32];
    char hex[65];
    fw_sha256_final(&ctx, digest);
    fw_sha256_hex(digest, hex);

    if(!marker_found) {
        *reason = "Wrong board";
        return false;
    }
    if(strcasecmp(hex, expected) != 0) {
        *reason = "SHA mismatch";
        return false;
    }
    return true;
}

/* Copy the running factory firmware to /ext/firmware/previous.bin so the
 * updater can roll back if the new image fails to boot. */
static bool firmware_update_backup_factory(FirmwareUpdateApp* app, const char** reason) {
    const esp_partition_t* factory = esp_partition_find_first(
        ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_FACTORY, NULL);
    if(!factory) {
        *reason = "No factory slot";
        return false;
    }

    esp_partition_pos_t pos = {
        .offset = factory->address,
        .size = factory->size,
    };
    esp_image_metadata_t meta;
    if(esp_image_verify(ESP_IMAGE_VERIFY_SILENT, &pos, &meta) != ESP_OK ||
       meta.image_len == 0 || meta.image_len > factory->size) {
        *reason = "Factory image unreadable";
        return false;
    }

    storage_simply_mkdir(app->storage, FW_UPDATE_DIR);

    char prev_path[64];
    snprintf(prev_path, sizeof(prev_path), "%s/previous.bin", FW_UPDATE_DIR);
    char sha_path[80];
    snprintf(sha_path, sizeof(sha_path), "%s.sha256", prev_path);
    storage_common_remove(app->storage, prev_path);
    storage_common_remove(app->storage, sha_path);

    File* file = storage_file_alloc(app->storage);
    uint8_t* buf = malloc(FW_UPDATE_CHUNK);
    bool ok = false;
    if(!buf) {
        *reason = "Out of memory";
    } else if(!storage_file_open(file, prev_path, FSAM_WRITE, FSOM_CREATE_ALWAYS)) {
        *reason = "SD write failed";
    } else {
        ok = true;
        FwSha256 sha;
        fw_sha256_init(&sha);
        uint32_t offset = 0;
        while(offset < meta.image_len) {
            uint32_t want = FW_UPDATE_CHUNK;
            if(meta.image_len - offset < want) want = meta.image_len - offset;
            if(esp_partition_read(factory, offset, buf, want) != ESP_OK) {
                *reason = "Flash read failed";
                ok = false;
                break;
            }
            if(storage_file_write(file, buf, want) != want) {
                *reason = "SD write failed";
                ok = false;
                break;
            }
            fw_sha256_update(&sha, buf, want);
            offset += want;
        }
        storage_file_close(file);

        if(ok) {
            uint8_t digest[32];
            char hex[65];
            fw_sha256_final(&sha, digest);
            fw_sha256_hex(digest, hex);
            if(!firmware_update_write_sha_sidecar(app->storage, prev_path, hex)) {
                *reason = "SHA save failed";
                ok = false;
            }
        }
    }
    if(buf) free(buf);
    storage_file_free(file);
    return ok;
}

/* ------------------------------------------------------------------------- */
/* HTTP helpers (redirect-aware)                                              */
/* ------------------------------------------------------------------------- */

typedef struct {
    char location[256];
    bool location_set;
} FwUpdateRedirect;

static esp_err_t firmware_update_http_event(esp_http_client_event_t* evt) {
    FwUpdateRedirect* redir = evt->user_data;
    if(evt->event_id == HTTP_EVENT_ON_HEADER && evt->header_key && evt->header_value) {
        if(redir && strcasecmp(evt->header_key, "Location") == 0) {
            snprintf(redir->location, sizeof(redir->location), "%s", evt->header_value);
            redir->location_set = true;
        }
    }
    return ESP_OK;
}

static void firmware_update_http_cfg(
    esp_http_client_config_t* cfg,
    const char* url,
    FwUpdateRedirect* redir) {
    memset(cfg, 0, sizeof(*cfg));
    cfg->url = url;
    cfg->timeout_ms = FW_UPDATE_TIMEOUT_MS;
    cfg->transport_type = HTTP_TRANSPORT_OVER_SSL;
    cfg->skip_cert_common_name_check = true;
    cfg->crt_bundle_attach = NULL;
    cfg->use_global_ca_store = false;
    cfg->buffer_size = 4096;
    cfg->buffer_size_tx = 1024;
    cfg->max_redirection_count = 0;
    cfg->disable_auto_redirect = true;
    cfg->event_handler = firmware_update_http_event;
    cfg->user_data = redir;
    cfg->user_agent = "Flipper-Cardputer";
}

/* Opens a GET request and follows up to 5 redirects. The caller owns the
 * returned client and must close/cleanup it. */
static bool firmware_update_http_open(
    const char* url,
    const char* range,
    const char* accept,
    esp_http_client_handle_t* out_client,
    int* out_status,
    int64_t* out_content_len,
    char* err,
    size_t err_size) {
    char current[512];
    snprintf(current, sizeof(current), "%s", url);

    for(int hop = 0; hop < 5; hop++) {
        FwUpdateRedirect redir;
        memset(&redir, 0, sizeof(redir));

        esp_http_client_config_t cfg;
        firmware_update_http_cfg(&cfg, current, &redir);
        esp_http_client_handle_t client = esp_http_client_init(&cfg);
        if(!client) {
            snprintf(err, err_size, "HTTP init failed");
            return false;
        }

        if(accept) {
            esp_http_client_set_header(client, "Accept", accept);
        }
        if(range && range[0]) {
            esp_http_client_set_header(client, "Range", range);
        }

        if(esp_http_client_open(client, 0) != ESP_OK) {
            esp_http_client_cleanup(client);
            snprintf(err, err_size, "HTTP connect failed");
            return false;
        }

        esp_http_client_fetch_headers(client);
        int status = esp_http_client_get_status_code(client);

        if(status == 301 || status == 302 || status == 303 || status == 307 || status == 308) {
            if(!redir.location_set || !redir.location[0]) {
                esp_http_client_cleanup(client);
                snprintf(err, err_size, "Redirect without location");
                return false;
            }
            snprintf(current, sizeof(current), "%s", redir.location);
            esp_http_client_cleanup(client);
            continue;
        }

        if(status != 200 && status != 206 && status != 416) {
            esp_http_client_cleanup(client);
            snprintf(err, err_size, "HTTP %d", status);
            return false;
        }

        *out_client = client;
        *out_status = status;
        *out_content_len = esp_http_client_get_content_length(client);
        return true;
    }

    snprintf(err, err_size, "Too many redirects");
    return false;
}

/* Reads the first `"tag_name":"..."` out of a GitHub releases list response
 * (beta channel: /releases?per_page=1). */
static bool firmware_update_http_stream_tag(
    esp_http_client_handle_t client,
    char* out_tag,
    size_t tag_size,
    char* err,
    size_t err_size) {
    const char* pat = "\"tag_name\":\"";
    const size_t pat_len = strlen(pat);

    char window[32];
    size_t window_len = 0;
    bool after = false;
    size_t len = 0;
    bool ok = false;
    bool failed = false;

    uint8_t chunk[256];
    while(!ok && !failed) {
        int r = esp_http_client_read(client, (char*)chunk, sizeof(chunk));
        if(r < 0) {
            snprintf(err, err_size, "API read failed");
            failed = true;
            break;
        }
        if(r == 0) break;

        for(int i = 0; i < r && !ok && !failed; i++) {
            const char c = (char)chunk[i];
            if(!after) {
                if(window_len < pat_len) {
                    window[window_len++] = c;
                } else {
                    memmove(window, window + 1, pat_len - 1);
                    window[pat_len - 1] = c;
                }
                if(window_len == pat_len && memcmp(window, pat, pat_len) == 0) {
                    after = true;
                }
            } else if(c == '"') {
                if(len > 0 && len < tag_size) {
                    out_tag[len] = '\0';
                    ok = true;
                } else {
                    failed = true;
                }
            } else if(len + 1 < tag_size) {
                out_tag[len++] = c;
            } else {
                failed = true;
            }
        }
    }

    if(!ok) {
        if(err[0] == '\0') snprintf(err, err_size, "No release tag");
        return false;
    }
    return true;
}

static bool firmware_update_http_latest_tag(
    uint8_t channel,
    char* out_tag,
    size_t tag_size,
    char* err,
    size_t err_size) {
    if(channel == 1) {
        /* Beta channel: the first release in the list, prereleases included. */
        esp_http_client_handle_t client = NULL;
        int status = 0;
        int64_t content_len = 0;
        if(!firmware_update_http_open(
               FW_UPDATE_API_URL_BETA,
               NULL,
               "application/vnd.github+json",
               &client,
               &status,
               &content_len,
               err,
               err_size)) {
            return false;
        }
        UNUSED(status);
        UNUSED(content_len);
        bool ok =
            firmware_update_http_stream_tag(client, out_tag, tag_size, err, err_size);
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return ok;
    }

    FwUpdateRedirect redir;
    memset(&redir, 0, sizeof(redir));

    esp_http_client_config_t cfg;
    firmware_update_http_cfg(&cfg, FW_UPDATE_LATEST_URL, &redir);
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if(!client) {
        snprintf(err, err_size, "HTTP init failed");
        return false;
    }

    bool ok = false;
    if(esp_http_client_open(client, 0) == ESP_OK) {
        esp_http_client_fetch_headers(client);
        const int status = esp_http_client_get_status_code(client);
        if((status == 301 || status == 302 || status == 303 || status == 307 ||
            status == 308) &&
           redir.location_set) {
            const char* marker = "/releases/tag/";
            const char* tag = strstr(redir.location, marker);
            if(tag) {
                tag += strlen(marker);
                const char* end = tag + strlen(tag);
                const char* query = strpbrk(tag, "?#");
                if(query) end = query;
                const size_t len = (size_t)(end - tag);
                if(len > 0 && len < tag_size) {
                    memcpy(out_tag, tag, len);
                    out_tag[len] = '\0';
                    ok = true;
                }
            }
        } else if(status == 404) {
            snprintf(err, err_size, "No release");
        } else {
            snprintf(err, err_size, "HTTP %d", status);
        }
    } else {
        snprintf(err, err_size, "HTTP connect failed");
    }

    esp_http_client_cleanup(client);
    return ok;
}

static bool firmware_update_http_fetch_digest(
    const char* asset,
    uint8_t channel,
    char* out_hex,
    size_t out_size,
    char* err,
    size_t err_size) {
    if(out_size < 65) {
        snprintf(err, err_size, "Digest buffer");
        return false;
    }

    esp_http_client_handle_t client = NULL;
    int status = 0;
    int64_t content_len = 0;
    if(!firmware_update_http_open(
           channel == 1 ? FW_UPDATE_API_URL_BETA : FW_UPDATE_API_URL,
           NULL,
           "application/vnd.github+json",
           &client,
           &status,
           &content_len,
           err,
           err_size)) {
        return false;
    }
    UNUSED(status);
    UNUSED(content_len);

    char name_pat[96];
    snprintf(name_pat, sizeof(name_pat), "\"name\":\"%s\"", asset);
    const size_t name_len = strlen(name_pat);
    const char* digest_pat = "\"digest\":\"sha256:";
    const size_t digest_pat_len = strlen(digest_pat);

    char window[96];
    size_t window_len = 0;
    bool after_name = false;
    size_t digest_pos = 0;
    size_t hex_len = 0;
    bool failed = false;
    bool ok = false;

    uint8_t chunk[512];
    while(!ok && !failed) {
        int r = esp_http_client_read(client, (char*)chunk, sizeof(chunk));
        if(r < 0) {
            snprintf(err, err_size, "API read failed");
            failed = true;
            break;
        }
        if(r == 0) break;

        for(int i = 0; i < r && !ok; i++) {
            const char c = (char)chunk[i];
            if(!after_name) {
                if(window_len < name_len) {
                    window[window_len++] = c;
                } else {
                    memmove(window, window + 1, name_len - 1);
                    window[name_len - 1] = c;
                }
                if(window_len == name_len && memcmp(window, name_pat, name_len) == 0) {
                    after_name = true;
                    digest_pos = 0;
                    hex_len = 0;
                }
            } else if(digest_pos < digest_pat_len) {
                if(c == digest_pat[digest_pos]) {
                    digest_pos++;
                } else {
                    digest_pos = (c == digest_pat[0]) ? 1 : 0;
                }
            } else {
                char h = c;
                if(h >= 'A' && h <= 'F') h = (char)(h - 'A' + 'a');
                if((h >= '0' && h <= '9') || (h >= 'a' && h <= 'f')) {
                    out_hex[hex_len++] = h;
                    if(hex_len == 64) {
                        out_hex[64] = '\0';
                        ok = true;
                    }
                } else {
                    snprintf(err, err_size, "Bad release SHA");
                    failed = true;
                    break;
                }
            }
        }
    }

    esp_http_client_close(client);
    esp_http_client_cleanup(client);

    if(!ok) {
        if(err[0] == '\0') snprintf(err, err_size, "No release SHA");
        return false;
    }
    return true;
}

typedef enum {
    FwUpdateReleaseError = 0,
    FwUpdateReleaseAvailable,
    FwUpdateReleaseUpToDate,
} FwUpdateReleaseResult;

static FwUpdateReleaseResult firmware_update_get_release(
    FirmwareUpdateApp* app,
    uint8_t channel,
    char* out_version,
    size_t version_size,
    char* out_asset,
    size_t asset_size,
    char* out_url,
    size_t url_size,
    uint32_t* out_size,
    char* err,
    size_t err_size) {
    UNUSED(app);
    err[0] = '\0';

    char tag[32] = {0};
    if(!firmware_update_http_latest_tag(channel, tag, sizeof(tag), err, err_size)) {
        if(err[0] == '\0') snprintf(err, err_size, "Release fetch failed");
        return FwUpdateReleaseError;
    }

    char version[32];
    firmware_update_copy_trimmed(version, sizeof(version), tag);
    if(version[0] == '\0') {
        snprintf(err, err_size, "No release tag");
        return FwUpdateReleaseError;
    }
    snprintf(out_version, version_size, "%s", version);

    char local[32];
    firmware_update_copy_trimmed(local, sizeof(local), version_get_version(NULL));
    if(strcmp(version, local) == 0) {
        return FwUpdateReleaseUpToDate;
    }

    const char* asset = firmware_update_asset_name();
    if(!asset || !asset[0]) {
        snprintf(err, err_size, "Unknown board");
        return FwUpdateReleaseError;
    }

    snprintf(out_asset, asset_size, "%s", asset);
    snprintf(out_url, url_size, "%s%s/%s", FW_UPDATE_DOWNLOAD_URL, tag, asset);
    *out_size = 0; /* the download response supplies Content-Length */
    return FwUpdateReleaseAvailable;
}

/* ------------------------------------------------------------------------- */
/* Download worker                                                            */
/* ------------------------------------------------------------------------- */

static bool firmware_update_download_file(
    FirmwareUpdateApp* app,
    const char* url,
    const char* part_path,
    const char* final_path,
    uint32_t expected_size,
    char* err,
    size_t err_size) {
    storage_simply_mkdir(app->storage, FW_UPDATE_DIR);

    FileInfo fi;
    uint32_t resume_from = 0;
    if(storage_common_stat(app->storage, part_path, &fi) == FSE_OK) {
        resume_from = (uint32_t)fi.size;
        if(resume_from > 0) app->dl_done = resume_from;
    }

    if(expected_size > 0 && resume_from >= expected_size) {
        if(resume_from == expected_size) {
            storage_common_remove(app->storage, final_path);
            if(storage_common_rename(app->storage, part_path, final_path) != FSE_OK) {
                snprintf(err, err_size, "Rename failed");
                return false;
            }
            app->dl_done = resume_from;
            app->dl_total = expected_size;
            app->dl_percent = 100;
            return true;
        }
        resume_from = 0;
        storage_common_remove(app->storage, part_path);
    }

    uint8_t* chunk = malloc(FW_UPDATE_CHUNK);
    if(!chunk) {
        snprintf(err, err_size, "Out of memory");
        return false;
    }

    bool complete = false;
    for(int attempt = 0; attempt < FW_UPDATE_RETRIES && !app->dl_cancel; attempt++) {
        if(attempt > 0) {
            vTaskDelay(pdMS_TO_TICKS(500));
        }

        char range[48];
        range[0] = '\0';
        if(resume_from > 0) {
            snprintf(range, sizeof(range), "bytes=%lu-", (unsigned long)resume_from);
        }

        esp_http_client_handle_t client = NULL;
        int status = 0;
        int64_t content_len = 0;
        if(!firmware_update_http_open(
               url, range, NULL, &client, &status, &content_len, err, err_size)) {
            continue;
        }

        if(status == 416) {
            esp_http_client_close(client);
            esp_http_client_cleanup(client);
            if(resume_from > 0) {
                storage_common_remove(app->storage, final_path);
                if(storage_common_rename(app->storage, part_path, final_path) != FSE_OK) {
                    snprintf(err, err_size, "Rename failed");
                    free(chunk);
                    return false;
                }
                app->dl_done = resume_from;
                app->dl_total = resume_from;
                app->dl_percent = 100;
                free(chunk);
                return true;
            }
            snprintf(err, err_size, "Range failed");
            continue;
        }

        bool resumed = (status == 206);
        if(resume_from > 0 && !resumed) {
            resume_from = 0;
        }

        File* file = storage_file_alloc(app->storage);
        bool file_ok = false;
        if(resumed && resume_from > 0) {
            if(storage_file_open(file, part_path, FSAM_WRITE, FSOM_OPEN_EXISTING) &&
               storage_file_seek(file, resume_from, true)) {
                file_ok = true;
            }
        } else {
            if(storage_file_open(file, part_path, FSAM_WRITE, FSOM_CREATE_ALWAYS)) {
                file_ok = true;
            }
        }

        uint32_t total = expected_size;
        if(resumed && content_len > 0) {
            total = resume_from + (uint32_t)content_len;
        } else if(content_len > 0) {
            total = (uint32_t)content_len;
        }
        if(total > 0) {
            app->dl_total = total;
        }

        bool wrote_all = file_ok;
        uint32_t t0 = furi_get_tick();
        uint32_t session = 0;

        while(file_ok && !app->dl_cancel) {
            int r = esp_http_client_read(client, (char*)chunk, FW_UPDATE_CHUNK);
            if(r < 0) {
                wrote_all = false;
                break;
            }
            if(r == 0) {
                complete = esp_http_client_is_complete_data_received(client);
                break;
            }
            if(storage_file_write(file, chunk, (size_t)r) != (size_t)r) {
                wrote_all = false;
                snprintf(err, err_size, "SD write failed");
                break;
            }

            resume_from += (uint32_t)r;
            session += (uint32_t)r;
            app->dl_done = resume_from;

            uint32_t dt = furi_get_tick() - t0;
            if(dt >= 200) {
                app->dl_speed = (uint32_t)((uint64_t)session * 1000u / 1024u / dt);
                uint32_t total_now = total;
                if(total_now > 0) {
                    uint32_t pct = (uint32_t)((uint64_t)resume_from * 100u / total_now);
                    if(pct > 100) pct = 100;
                    app->dl_percent = (uint8_t)pct;
                }
            }
        }

        if(file) {
            storage_file_close(file);
            storage_file_free(file);
        }
        esp_http_client_close(client);
        esp_http_client_cleanup(client);

        if(app->dl_cancel) {
            snprintf(err, err_size, "Cancelled");
            free(chunk);
            return false;
        }
        if(wrote_all && complete) {
            break;
        }
        if(attempt == FW_UPDATE_RETRIES - 1) {
            if(err[0] == '\0') snprintf(err, err_size, "Download failed");
            free(chunk);
            return false;
        }
    }

    free(chunk);

    if(app->dl_cancel || !complete) {
        if(err[0] == '\0') snprintf(err, err_size, "Download failed");
        return false;
    }

    storage_common_remove(app->storage, final_path);
    if(storage_common_rename(app->storage, part_path, final_path) != FSE_OK) {
        snprintf(err, err_size, "Rename failed");
        return false;
    }

    app->dl_done = resume_from;
    if(app->dl_total == 0) app->dl_total = resume_from;
    if(app->dl_total > 0) app->dl_percent = 100;
    return true;
}

static void firmware_update_worker(void* arg) {
    FirmwareUpdateApp* app = arg;
    char err[64];
    err[0] = '\0';

    FwUpdateDownloadState result = FwUpdateDownloadError;

    do {
        if(app->dl_cancel) {
            result = FwUpdateDownloadCancelled;
            break;
        }

        app->dl_stage = FwUpdateStageConnect;
        bool connected = false;
        for(int i = 0; i < 40 && !app->dl_cancel; i++) {
            if(wlan_hal_is_connected()) {
                connected = true;
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(250));
        }
        if(app->dl_cancel) {
            result = FwUpdateDownloadCancelled;
            break;
        }
        if(!connected) {
            snprintf(err, sizeof(err), "WiFi connect failed");
            break;
        }

        app->dl_stage = FwUpdateStageCheck;
        const uint8_t channel = firmware_update_channel_load();
        char version[32] = {0};
        char asset[64] = {0};
        char url[512] = {0};
        uint32_t asset_size = 0;
        FwUpdateReleaseResult rel = firmware_update_get_release(
            app,
            channel,
            version,
            sizeof(version),
            asset,
            sizeof(asset),
            url,
            sizeof(url),
            &asset_size,
            err,
            sizeof(err));
        if(rel == FwUpdateReleaseError) {
            break;
        }
        if(rel == FwUpdateReleaseUpToDate) {
            snprintf(app->download_version, sizeof(app->download_version), "%s", version);
            result = FwUpdateDownloadUpToDate;
            break;
        }

        snprintf(app->download_version, sizeof(app->download_version), "%s", version);
        snprintf(app->download_asset, sizeof(app->download_asset), "%s", asset);
        app->dl_total = asset_size;

        char digest[65] = {0};
        if(!firmware_update_http_fetch_digest(
               asset, channel, digest, sizeof(digest), err, sizeof(err))) {
            break;
        }

        app->dl_meta_ready = true;

        char part_path[256];
        char final_path[256];
        snprintf(part_path, sizeof(part_path), "%s/%s.part", FW_UPDATE_DIR, asset);
        snprintf(final_path, sizeof(final_path), "%s/%s", FW_UPDATE_DIR, asset);

        app->dl_stage = FwUpdateStageDownload;
        if(!firmware_update_download_file(
               app, url, part_path, final_path, asset_size, err, sizeof(err))) {
            if(app->dl_cancel) {
                result = FwUpdateDownloadCancelled;
            }
            break;
        }

        if(!firmware_update_write_sha_sidecar(app->storage, final_path, digest)) {
            snprintf(err, sizeof(err), "SHA save failed");
            break;
        }

        app->dl_stage = FwUpdateStageFinish;
        result = FwUpdateDownloadDone;
    } while(false);

    if(wlan_hal_is_started()) {
        wlan_hal_disconnect();
    }
    wlan_hal_stop();

    if(result == FwUpdateDownloadError && app->dl_cancel) {
        result = FwUpdateDownloadCancelled;
    }
    if(result == FwUpdateDownloadError) {
        snprintf(app->dl_error, sizeof(app->dl_error), "%s", err[0] ? err : "Download failed");
    }

    app->dl_state = result;
    app->dl_running = false;
    vTaskDelete(NULL);
}

/* ------------------------------------------------------------------------- */
/* UI                                                                         */
/* ------------------------------------------------------------------------- */

static void firmware_update_confirm_button_cb(
    GuiButtonType result,
    InputType type,
    void* context);
static void firmware_update_error_button_cb(
    GuiButtonType result,
    InputType type,
    void* context);
static void firmware_update_retry_button_cb(
    GuiButtonType result,
    InputType type,
    void* context);

static void firmware_update_show_error(
    FirmwareUpdateApp* app,
    const char* title,
    const char* text) {
    widget_reset(app->widget);
    widget_add_string_element(
        app->widget, 64, 2, AlignCenter, AlignTop, FontPrimary, title);
    widget_add_text_box_element(
        app->widget,
        0,
        20,
        128,
        36,
        AlignCenter,
        AlignTop,
        text ? text : "",
        true);
    widget_add_button_element(
        app->widget, GuiButtonTypeRight, "OK", firmware_update_error_button_cb, app);
    view_dispatcher_switch_to_view(app->view_dispatcher, FwUpdateViewWidget);
}

static void firmware_update_show_confirm(FirmwareUpdateApp* app) {
    const char* name = firmware_update_basename(app->selected_path);

    widget_reset(app->widget);
    widget_add_string_element(
        app->widget, 64, 2, AlignCenter, AlignTop, FontPrimary, "Install firmware?");
    widget_add_text_box_element(
        app->widget, 0, 16, 128, 32, AlignLeft, AlignTop, name, true);
    widget_add_string_element(
        app->widget,
        64,
        42,
        AlignCenter,
        AlignTop,
        FontSecondary,
        "The device will restart");
    widget_add_button_element(
        app->widget,
        GuiButtonTypeLeft,
        "Cancel",
        firmware_update_confirm_button_cb,
        app);
    widget_add_button_element(
        app->widget,
        GuiButtonTypeRight,
        "Install",
        firmware_update_confirm_button_cb,
        app);
    view_dispatcher_switch_to_view(app->view_dispatcher, FwUpdateViewWidget);
}

static void firmware_update_show_retry(
    FirmwareUpdateApp* app,
    const char* title,
    const char* text) {
    widget_reset(app->widget);
    widget_add_string_element(
        app->widget, 64, 2, AlignCenter, AlignTop, FontPrimary, title);
    widget_add_text_box_element(
        app->widget,
        0,
        20,
        128,
        36,
        AlignCenter,
        AlignTop,
        text ? text : "",
        true);
    widget_add_button_element(
        app->widget, GuiButtonTypeLeft, "Back", firmware_update_retry_button_cb, app);
    widget_add_button_element(
        app->widget, GuiButtonTypeRight, "Retry", firmware_update_retry_button_cb, app);
    view_dispatcher_switch_to_view(app->view_dispatcher, FwUpdateViewWidget);
}

static const char* firmware_update_stage_text(uint8_t stage) {
    switch(stage) {
    case FwUpdateStageConnect:
        return "WiFi handover...";
    case FwUpdateStageCheck:
        return "Checking release...";
    case FwUpdateStageDownload:
        return "Downloading...";
    case FwUpdateStageFinish:
        return "Finishing...";
    default:
        return "Preparing...";
    }
}

static void firmware_update_menu_cb(void* context, uint32_t index) {
    FirmwareUpdateApp* app = context;
    uint32_t event = FwUpdateEventMenuDownload;
    if(index == 1) {
        event = FwUpdateEventMenuInstall;
    } else if(index == 2) {
        event = FwUpdateEventMenuPickFile;
    } else if(index == 3) {
        event = FwUpdateEventMenuSettings;
    }
    view_dispatcher_send_custom_event(app->view_dispatcher, event);
}

static void firmware_update_build_menu(FirmwareUpdateApp* app) {
    uint32_t selected = 0;
    if(submenu_get_selected_item(app->submenu) < 4) {
        selected = submenu_get_selected_item(app->submenu);
    }

    submenu_reset(app->submenu);
    submenu_set_header(app->submenu, "Firmware Update");

    char label[80];
    if(app->dl_state == FwUpdateDownloadDone) {
        snprintf(label, sizeof(label), "Downloaded  v%s", app->download_version);
    } else if(app->dl_state == FwUpdateDownloadUpToDate) {
        snprintf(label, sizeof(label), "Up to date  v%s", app->download_version);
    } else if(app->dl_state == FwUpdateDownloadError) {
        snprintf(label, sizeof(label), "Download  retry");
    } else if(app->dl_state == FwUpdateDownloadCancelled) {
        snprintf(label, sizeof(label), "Download  resume");
    } else {
        snprintf(label, sizeof(label), "Download");
    }

    submenu_add_item(app->submenu, label, 0, firmware_update_menu_cb, app);
    submenu_add_lockable_item(
        app->submenu,
        "Install",
        1,
        firmware_update_menu_cb,
        app,
        !app->install_ready,
        "Pick or download a .bin");
    submenu_add_item(app->submenu, "Pick .bin from SD", 2, firmware_update_menu_cb, app);
    submenu_add_item(app->submenu, "Settings", 3, firmware_update_menu_cb, app);

    submenu_set_selected_item(app->submenu, selected);
}

static const char* const firmware_update_check_text[] = {"Off", "On"};
static const char* const firmware_update_channel_text[] = {"Stable", "Beta"};

static void firmware_update_auto_check_changed(VariableItem* item) {
    const uint8_t index = variable_item_get_current_value_index(item);
    variable_item_set_current_value_text(item, firmware_update_check_text[index]);
    firmware_update_setting_save(FW_UPDATE_NVS_AUTO_CHECK, index);
}

static void firmware_update_channel_changed(VariableItem* item) {
    const uint8_t index = variable_item_get_current_value_index(item);
    variable_item_set_current_value_text(item, firmware_update_channel_text[index]);
    firmware_update_setting_save(FW_UPDATE_NVS_CHANNEL, index);
}

static void firmware_update_build_settings(FirmwareUpdateApp* app) {
    variable_item_list_reset(app->settings_list);
    variable_item_list_set_header(app->settings_list, "Update Settings");

    VariableItem* item =
        variable_item_list_add(app->settings_list, "Version", 1, NULL, NULL);
    variable_item_set_current_value_text(item, version_get_version(NULL));

    item = variable_item_list_add(
        app->settings_list,
        "Check on boot",
        COUNT_OF(firmware_update_check_text),
        firmware_update_auto_check_changed,
        app);
    const uint8_t auto_check = firmware_update_auto_check_load();
    variable_item_set_current_value_index(item, auto_check);
    variable_item_set_current_value_text(item, firmware_update_check_text[auto_check]);

    item = variable_item_list_add(
        app->settings_list,
        "Channel",
        COUNT_OF(firmware_update_channel_text),
        firmware_update_channel_changed,
        app);
    const uint8_t channel = firmware_update_channel_load();
    variable_item_set_current_value_index(item, channel);
    variable_item_set_current_value_text(item, firmware_update_channel_text[channel]);
}

static uint32_t firmware_update_settings_previous_cb(void* context) {
    UNUSED(context);
    return FwUpdateViewSubmenu;
}

static void firmware_update_progress_draw(Canvas* canvas, void* _model) {
    FwUpdateProgressModel* m = _model;

    canvas_clear(canvas);
    canvas_set_color(canvas, ColorBlack);
    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str_aligned(canvas, 64, 1, AlignCenter, AlignTop, "Firmware Update");

    canvas_set_font(canvas, FontSecondary);
    canvas_draw_str_aligned(canvas, 64, 11, AlignCenter, AlignTop, m->stage);

    if(m->version[0]) {
        char line[40];
        snprintf(line, sizeof(line), "v%s", m->version);
        canvas_draw_str_aligned(canvas, 64, 20, AlignCenter, AlignTop, line);
    }

    elements_progress_bar(canvas, 8, 32, 112, (float)m->percent / 100.0f);

    char line[48];
    if(m->total_bytes > 0) {
        snprintf(
            line,
            sizeof(line),
            "%u / %u B",
            (unsigned)m->done_bytes,
            (unsigned)m->total_bytes);
    } else {
        snprintf(line, sizeof(line), "%u B", (unsigned)m->done_bytes);
    }
    canvas_draw_str_aligned(canvas, 64, 45, AlignCenter, AlignTop, line);

    snprintf(line, sizeof(line), "%u %%  %u kB/s", (unsigned)m->percent, (unsigned)m->speed_kbps);
    canvas_draw_str_aligned(canvas, 64, 54, AlignCenter, AlignTop, line);
}

static void firmware_update_progress_reset(FirmwareUpdateApp* app) {
    with_view_model(
        app->progress_view,
        FwUpdateProgressModel * m,
        {
            memset(m, 0, sizeof(*m));
            snprintf(m->stage, sizeof(m->stage), "%s", firmware_update_stage_text(app->dl_stage));
        },
        true);
}

static void firmware_update_tick(void* context) {
    FirmwareUpdateApp* app = context;

    if(app->dl_state == FwUpdateDownloadRunning) {
        if(app->dl_meta_ready) {
            bool changed = false;
            with_view_model(
                app->progress_view,
                FwUpdateProgressModel * m,
                {
                    const char* stage = firmware_update_stage_text(app->dl_stage);
                    if(strcmp(m->stage, stage) != 0) {
                        snprintf(m->stage, sizeof(m->stage), "%s", stage);
                        changed = true;
                    }
                    if(strcmp(m->version, app->download_version) != 0) {
                        snprintf(m->version, sizeof(m->version), "%s", app->download_version);
                        changed = true;
                    }
                    if(m->done_bytes != app->dl_done || m->total_bytes != app->dl_total ||
                       m->speed_kbps != app->dl_speed || m->percent != app->dl_percent) {
                        m->done_bytes = app->dl_done;
                        m->total_bytes = app->dl_total;
                        m->speed_kbps = app->dl_speed;
                        m->percent = app->dl_percent;
                        changed = true;
                    }
                },
                changed);
        } else {
            bool changed = false;
            with_view_model(
                app->progress_view,
                FwUpdateProgressModel * m,
                {
                    const char* stage = firmware_update_stage_text(app->dl_stage);
                    if(strcmp(m->stage, stage) != 0) {
                        snprintf(m->stage, sizeof(m->stage), "%s", stage);
                        changed = true;
                    }
                    if(m->done_bytes != app->dl_done || m->total_bytes != app->dl_total ||
                       m->speed_kbps != app->dl_speed || m->percent != app->dl_percent) {
                        m->done_bytes = app->dl_done;
                        m->total_bytes = app->dl_total;
                        m->speed_kbps = app->dl_speed;
                        m->percent = app->dl_percent;
                        changed = true;
                    }
                },
                changed);
        }
        return;
    }

    if(app->dl_state == FwUpdateDownloadIdle) {
        return;
    }
    if(app->dl_handled) return;
    app->dl_handled = true;

    if(app->dl_state == FwUpdateDownloadDone) {
        snprintf(
            app->selected_path,
            sizeof(app->selected_path),
            "%s/%s",
            FW_UPDATE_DIR,
            app->download_asset);
        snprintf(
            app->selected_name,
            sizeof(app->selected_name),
            "%s",
            app->download_asset);
        app->install_ready = true;
        firmware_update_build_menu(app);
        view_dispatcher_switch_to_view(app->view_dispatcher, FwUpdateViewSubmenu);
    } else if(app->dl_state == FwUpdateDownloadUpToDate) {
        firmware_update_build_menu(app);
        view_dispatcher_switch_to_view(app->view_dispatcher, FwUpdateViewSubmenu);
    } else if(app->dl_state == FwUpdateDownloadCancelled) {
        firmware_update_show_retry(app, "Download cancelled", "Partial file kept");
    } else {
        firmware_update_show_retry(
            app, "Download failed", app->dl_error[0] ? app->dl_error : "Unknown error");
    }
}

static void firmware_update_start_download(FirmwareUpdateApp* app) {
    if(app->dl_running) return;
    if(!app->wifi_ssid[0]) {
        firmware_update_show_error(app, "No Wi-Fi", "Use WiFi -> Connect");
        return;
    }

    app->dl_cancel = false;
    app->dl_handled = false;
    app->dl_meta_ready = false;
    app->dl_stage = FwUpdateStageConnect;
    app->dl_done = 0;
    app->dl_total = 0;
    app->dl_speed = 0;
    app->dl_percent = 0;
    app->dl_error[0] = '\0';
    app->download_version[0] = '\0';
    app->download_asset[0] = '\0';
    app->dl_state = FwUpdateDownloadRunning;
    app->dl_running = true;

    firmware_update_progress_reset(app);
    view_dispatcher_switch_to_view(app->view_dispatcher, FwUpdateViewProgress);

    /* Run the Bluetooth-to-WiFi handover on the UI thread, before the
     * HTTP worker task takes its 8 KB stack: wlan_hal_start() gates on
     * 48 KB free internal heap, and the existing WiFi app does it here. */
    if(!wlan_hal_start()) {
        wlan_hal_stop();
        app->dl_running = false;
        app->dl_state = FwUpdateDownloadError;
        snprintf(app->dl_error, sizeof(app->dl_error), "WiFi start failed");
        firmware_update_show_retry(app, "Download failed", app->dl_error);
        return;
    }
    if(!wlan_hal_connect(app->wifi_ssid, app->wifi_pass, NULL, 0)) {
        wlan_hal_disconnect();
        wlan_hal_stop();
        app->dl_running = false;
        app->dl_state = FwUpdateDownloadError;
        snprintf(app->dl_error, sizeof(app->dl_error), "WiFi connect failed");
        firmware_update_show_retry(app, "Download failed", app->dl_error);
        return;
    }

    if(xTaskCreate(firmware_update_worker, "FwDownload", 8192, app, 4, NULL) != pdPASS) {
        wlan_hal_disconnect();
        wlan_hal_stop();
        app->dl_running = false;
        app->dl_state = FwUpdateDownloadError;
        snprintf(app->dl_error, sizeof(app->dl_error), "Task spawn failed");
        firmware_update_show_retry(app, "Download failed", app->dl_error);
    }
}

static void firmware_update_install(FirmwareUpdateApp* app) {
    const char* reason = NULL;
    if(!firmware_update_validate_full(app, app->selected_path, &reason)) {
        firmware_update_show_error(app, "Invalid image", reason);
        return;
    }

    const esp_partition_t* updater = esp_partition_find_first(
        ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_0, "updater");
    if(!updater) {
        firmware_update_show_error(app, "No updater slot", "Re-flash the merged image");
        return;
    }

    /* Restoring previous.bin must not back the running firmware over the
     * file the updater is about to flash. */
    char prev_path[64];
    snprintf(prev_path, sizeof(prev_path), "%s/previous.bin", FW_UPDATE_DIR);
    const bool restoring_previous = strcmp(app->selected_path, prev_path) == 0;
    if(!restoring_previous && !firmware_update_backup_factory(app, &reason)) {
        firmware_update_show_error(app, "Backup failed", reason);
        return;
    }

    if(!firmware_update_store_path(app)) {
        firmware_update_show_error(app, "NVS error", "Could not save the update path");
        return;
    }

    if(esp_ota_set_boot_partition(updater) != ESP_OK) {
        firmware_update_show_error(app, "Updater invalid", "Re-flash the merged image");
        return;
    }

    esp_restart();
}

static void firmware_update_confirm_button_cb(
    GuiButtonType result,
    InputType type,
    void* context) {
    FirmwareUpdateApp* app = context;
    if(type != InputTypeShort) return;

    if(result == GuiButtonTypeLeft) {
        view_dispatcher_send_custom_event(app->view_dispatcher, FwUpdateEventConfirmCancel);
    } else if(result == GuiButtonTypeRight) {
        view_dispatcher_send_custom_event(app->view_dispatcher, FwUpdateEventConfirmInstall);
    }
}

static void firmware_update_error_button_cb(
    GuiButtonType result,
    InputType type,
    void* context) {
    UNUSED(result);
    FirmwareUpdateApp* app = context;
    if(type != InputTypeShort) return;
    view_dispatcher_send_custom_event(app->view_dispatcher, FwUpdateEventErrorBack);
}

static void firmware_update_retry_button_cb(
    GuiButtonType result,
    InputType type,
    void* context) {
    FirmwareUpdateApp* app = context;
    if(type != InputTypeShort) return;
    if(result == GuiButtonTypeLeft) {
        view_dispatcher_send_custom_event(app->view_dispatcher, FwUpdateEventRetryCancel);
    } else if(result == GuiButtonTypeRight) {
        view_dispatcher_send_custom_event(app->view_dispatcher, FwUpdateEventRetry);
    }
}

static void firmware_update_fw_file_cb(void* context) {
    FirmwareUpdateApp* app = context;
    view_dispatcher_send_custom_event(app->view_dispatcher, FwUpdateEventFwFilePicked);
}

static void firmware_update_wifi_file_cb(void* context) {
    FirmwareUpdateApp* app = context;
    view_dispatcher_send_custom_event(app->view_dispatcher, FwUpdateEventWifiPicked);
}

static bool firmware_update_custom_event_callback(void* context, uint32_t event) {
    FirmwareUpdateApp* app = context;
    switch(event) {
    case FwUpdateEventMenuDownload:
        if(app->dl_running) return true;
        /* Wi-Fi is only held during a transfer, so tapping Download when it
         * is not connected shows the saved Wi-Fi screen to connect; picking a
         * network then connects and downloads. When it is already connected,
         * skip the screen and download right away. */
        if(app->wifi_ssid[0] && wlan_hal_is_started() && wlan_hal_is_connected()) {
            firmware_update_start_download(app);
            return true;
        }
        {
            FuriString* start_path = furi_string_alloc_set(WIFI_DIR);
            file_browser_start(app->wifi_browser, start_path);
            furi_string_free(start_path);
        }
        view_dispatcher_switch_to_view(app->view_dispatcher, FwUpdateViewWifiBrowser);
        return true;

    case FwUpdateEventMenuSettings:
        firmware_update_build_settings(app);
        view_dispatcher_switch_to_view(app->view_dispatcher, FwUpdateViewSettings);
        return true;

    case FwUpdateEventMenuInstall:
        if(app->install_ready) {
            firmware_update_show_confirm(app);
        }
        return true;

    case FwUpdateEventMenuPickFile:
        {
            FuriString* start_path = furi_string_alloc_set("/ext");
            file_browser_start(app->fw_browser, start_path);
            furi_string_free(start_path);
        }
        view_dispatcher_switch_to_view(app->view_dispatcher, FwUpdateViewFileBrowser);
        return true;

    case FwUpdateEventFwFilePicked: {
        const char* path = furi_string_get_cstr(app->fw_result_path);
        const char* reason = NULL;
        if(!firmware_update_validate_file(app, path, &reason)) {
            firmware_update_show_error(app, "Invalid image", reason);
            return true;
        }
        snprintf(app->selected_path, sizeof(app->selected_path), "%s", path);
        snprintf(
            app->selected_name,
            sizeof(app->selected_name),
            "%s",
            firmware_update_basename(path));
        app->install_ready = true;
        firmware_update_build_menu(app);
        view_dispatcher_switch_to_view(app->view_dispatcher, FwUpdateViewSubmenu);
        return true;
    }

    case FwUpdateEventWifiPicked: {
        const char* path = furi_string_get_cstr(app->wifi_result_path);
        const char* base = firmware_update_basename(path);
        size_t len = strlen(base);
        if(len > 4 && strcasecmp(base + len - 4, ".txt") == 0) {
            len -= 4;
        }
        if(len == 0 || len >= sizeof(app->wifi_ssid)) {
            firmware_update_show_error(app, "Bad Wi-Fi file", "Pick a saved network .txt");
            return true;
        }
        memcpy(app->wifi_ssid, base, len);
        app->wifi_ssid[len] = '\0';

        if(!wlan_password_read(app->wifi_ssid, app->wifi_pass, sizeof(app->wifi_pass))) {
            firmware_update_show_error(app, "Wi-Fi password", "Could not read saved password");
            return true;
        }
        /* Remember the network for the boot release check. */
        firmware_update_wifi_store(app->wifi_ssid);
        firmware_update_start_download(app);
        return true;
    }

    case FwUpdateEventConfirmInstall:
        firmware_update_install(app);
        return true;

    case FwUpdateEventConfirmCancel:
    case FwUpdateEventErrorBack:
    case FwUpdateEventRetryCancel:
        if(app->menu_available) {
            firmware_update_build_menu(app);
            view_dispatcher_switch_to_view(app->view_dispatcher, FwUpdateViewSubmenu);
        } else {
            view_dispatcher_stop(app->view_dispatcher);
        }
        return true;

    case FwUpdateEventRetry:
        firmware_update_start_download(app);
        return true;

    default:
        return false;
    }
}

static bool firmware_update_back_event_callback(void* context) {
    FirmwareUpdateApp* app = context;
    if(app->dl_running) {
        app->dl_cancel = true;
        return true;
    }
    return false; /* stops the view dispatcher -> app exits */
}

static uint32_t firmware_update_widget_previous_menu_cb(void* context) {
    UNUSED(context);
    return FwUpdateViewSubmenu;
}

static uint32_t firmware_update_widget_previous_exit_cb(void* context) {
    UNUSED(context);
    return VIEW_IGNORE;
}

static uint32_t firmware_update_browser_previous_cb(void* context) {
    UNUSED(context);
    return FwUpdateViewSubmenu;
}

static uint32_t firmware_update_progress_previous_cb(void* context) {
    UNUSED(context);
    return VIEW_IGNORE;
}

static uint32_t firmware_update_submenu_previous_cb(void* context) {
    UNUSED(context);
    return VIEW_IGNORE;
}

/* ------------------------------------------------------------------------- */
/* Boot release check                                                         */
/* ------------------------------------------------------------------------- */

typedef struct {
    volatile bool done;
    volatile bool ok;
    char tag[32];
} FwUpdateBootProbe;

/* Runs in a real task: esp_http_client needs lwIP sockets, which do not run
 * on a FuriThread. Waits for the WiFi association before the request. */
static void firmware_update_boot_probe_worker(void* arg) {
    FwUpdateBootProbe* probe = arg;

    bool connected = false;
    for(int i = 0; i < 40; i++) {
        if(wlan_hal_is_connected()) {
            connected = true;
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(250));
    }

    if(connected) {
        char err[64];
        err[0] = '\0';
        const uint8_t channel = firmware_update_channel_load();
        probe->ok = firmware_update_http_latest_tag(
            channel, probe->tag, sizeof(probe->tag), err, sizeof(err));
    }

    probe->done = true;
    vTaskDelete(NULL);
}

/* Pick the saved network for the boot check: the last one picked in the
 * Download screen when it is still saved, else the first saved one. */
static bool firmware_update_pick_saved_ssid(char* out, size_t out_size) {
    Storage* storage = furi_record_open(RECORD_STORAGE);
    bool found = false;

    if(firmware_update_wifi_load(out, out_size) && wlan_password_exists(out)) {
        found = true;
    } else {
        out[0] = '\0';
        File* dir = storage_file_alloc(storage);
        char name[64];
        if(storage_dir_open(dir, WIFI_DIR)) {
            while(storage_dir_read(dir, NULL, name, sizeof(name))) {
                size_t n = strlen(name);
                if(n > 4 && strcasecmp(name + n - 4, ".txt") == 0 && n - 4 < out_size) {
                    memcpy(out, name, n - 4);
                    out[n - 4] = '\0';
                    found = wlan_password_exists(out);
                    break;
                }
            }
            storage_dir_close(dir);
        }
        storage_file_free(dir);
    }

    furi_record_close(RECORD_STORAGE);
    return found;
}

/* Reads only the release tag in the background when `Check on boot` is on and
 * stores it as the available update when it differs from the running version.
 * Nothing is downloaded or installed here. */
void firmware_update_boot_probe(void) {
    if(firmware_update_auto_check_load() != 1) {
        return;
    }

    char ssid[33];
    if(!firmware_update_pick_saved_ssid(ssid, sizeof(ssid))) {
        return;
    }

    char pass[65];
    if(!wlan_password_read(ssid, pass, sizeof(pass))) {
        return;
    }

    if(!wlan_hal_start()) {
        return;
    }
    if(!wlan_hal_connect(ssid, pass, NULL, 0)) {
        wlan_hal_disconnect();
        wlan_hal_stop();
        wlan_hal_worker_release();
        return;
    }

    FwUpdateBootProbe probe;
    memset(&probe, 0, sizeof(probe));
    const bool spawned =
        xTaskCreate(firmware_update_boot_probe_worker, "FwProbe", 8192, &probe, 4, NULL) ==
        pdPASS;
    if(spawned) {
        for(int i = 0; i < 600 && !probe.done; i++) {
            vTaskDelay(pdMS_TO_TICKS(25));
        }
    }

    wlan_hal_disconnect();
    wlan_hal_stop();
    wlan_hal_worker_release();

    if(!spawned || !probe.done || !probe.ok) {
        return;
    }

    char tag[32];
    firmware_update_copy_trimmed(tag, sizeof(tag), probe.tag);
    if(tag[0] == '\0') {
        return;
    }

    char local[32];
    firmware_update_copy_trimmed(local, sizeof(local), version_get_version(NULL));

    nvs_handle_t nvs;
    if(nvs_open(FW_UPDATE_NVS_NS, NVS_READWRITE, &nvs) != ESP_OK) {
        return;
    }

    esp_err_t err;
    if(strcmp(tag, local) != 0) {
        err = nvs_set_str(nvs, FW_UPDATE_NVS_AVAILABLE, tag);
    } else {
        err = nvs_erase_key(nvs, FW_UPDATE_NVS_AVAILABLE);
        if(err == ESP_ERR_NVS_NOT_FOUND) err = ESP_OK;
    }
    if(err == ESP_OK) {
        err = nvs_commit(nvs);
    }
    nvs_close(nvs);

    if(err != ESP_OK) {
        return;
    }

    /* Rebuild the Settings submenu so the Firmware Update row shows the mark. */
    Loader* loader = furi_record_open(RECORD_LOADER);
    loader_refresh_menu(loader);
    furi_record_close(RECORD_LOADER);
}

static FirmwareUpdateApp* firmware_update_app_alloc(void) {
    FirmwareUpdateApp* app = malloc(sizeof(FirmwareUpdateApp));
    memset(app, 0, sizeof(FirmwareUpdateApp));

    app->gui = furi_record_open(RECORD_GUI);
    app->storage = furi_record_open(RECORD_STORAGE);

    app->view_dispatcher = view_dispatcher_alloc();
    view_dispatcher_set_event_callback_context(app->view_dispatcher, app);
    view_dispatcher_set_custom_event_callback(
        app->view_dispatcher, firmware_update_custom_event_callback);
    view_dispatcher_set_navigation_event_callback(
        app->view_dispatcher, firmware_update_back_event_callback);
    view_dispatcher_set_tick_event_callback(app->view_dispatcher, firmware_update_tick, 100);
    view_dispatcher_attach_to_gui(
        app->view_dispatcher, app->gui, ViewDispatcherTypeFullscreen);

    app->fw_result_path = furi_string_alloc();
    app->wifi_result_path = furi_string_alloc();

    app->submenu = submenu_alloc();
    view_set_previous_callback(
        submenu_get_view(app->submenu), firmware_update_submenu_previous_cb);
    view_dispatcher_add_view(
        app->view_dispatcher, FwUpdateViewSubmenu, submenu_get_view(app->submenu));
    firmware_update_build_menu(app);

    app->settings_list = variable_item_list_alloc();
    view_set_previous_callback(
        variable_item_list_get_view(app->settings_list),
        firmware_update_settings_previous_cb);
    view_dispatcher_add_view(
        app->view_dispatcher,
        FwUpdateViewSettings,
        variable_item_list_get_view(app->settings_list));

    app->fw_browser = file_browser_alloc(app->fw_result_path);
    file_browser_configure(app->fw_browser, ".bin", "/ext", true, true, &I_file_10px, true);
    file_browser_set_callback(app->fw_browser, firmware_update_fw_file_cb, app);
    view_set_previous_callback(
        file_browser_get_view(app->fw_browser), firmware_update_browser_previous_cb);
    view_dispatcher_add_view(
        app->view_dispatcher,
        FwUpdateViewFileBrowser,
        file_browser_get_view(app->fw_browser));

    app->wifi_browser = file_browser_alloc(app->wifi_result_path);
    file_browser_configure(app->wifi_browser, ".txt", WIFI_DIR, true, true, &I_file_10px, true);
    file_browser_set_callback(app->wifi_browser, firmware_update_wifi_file_cb, app);
    view_set_previous_callback(
        file_browser_get_view(app->wifi_browser), firmware_update_browser_previous_cb);
    view_dispatcher_add_view(
        app->view_dispatcher,
        FwUpdateViewWifiBrowser,
        file_browser_get_view(app->wifi_browser));

    app->widget = widget_alloc();
    view_set_previous_callback(
        widget_get_view(app->widget), firmware_update_widget_previous_exit_cb);
    view_dispatcher_add_view(
        app->view_dispatcher, FwUpdateViewWidget, widget_get_view(app->widget));

    app->progress_view = view_alloc();
    view_allocate_model(
        app->progress_view, ViewModelTypeLocking, sizeof(FwUpdateProgressModel));
    view_set_draw_callback(app->progress_view, firmware_update_progress_draw);
    /* Back during a download must reach the navigation callback, which only
     * requests a cancel; the worker then lands on the Retry screen. */
    view_set_previous_callback(
        app->progress_view, firmware_update_progress_previous_cb);
    with_view_model(
        app->progress_view, FwUpdateProgressModel * m, { memset(m, 0, sizeof(*m)); }, false);
    view_dispatcher_add_view(
        app->view_dispatcher, FwUpdateViewProgress, app->progress_view);

    if(!firmware_update_slot_available()) {
        firmware_update_show_error(
            app, "Firmware Update", "Unavailable in M5Launcher / dualboot slot");
        return app;
    }

    if(storage_sd_status(app->storage) != FSE_OK) {
        firmware_update_show_error(app, "No SD card", "Insert the SD card and retry");
        return app;
    }

    app->menu_available = true;
    view_set_previous_callback(
        widget_get_view(app->widget), firmware_update_widget_previous_menu_cb);
    view_dispatcher_switch_to_view(app->view_dispatcher, FwUpdateViewSubmenu);

    return app;
}

static void firmware_update_app_free(FirmwareUpdateApp* app) {
    furi_assert(app);

    if(app->dl_running) {
        app->dl_cancel = true;
        for(int i = 0; i < 500 && app->dl_running; i++) {
            vTaskDelay(pdMS_TO_TICKS(50));
        }
    }

    view_dispatcher_remove_view(app->view_dispatcher, FwUpdateViewProgress);
    view_free(app->progress_view);
    view_dispatcher_remove_view(app->view_dispatcher, FwUpdateViewWidget);
    widget_free(app->widget);
    view_dispatcher_remove_view(app->view_dispatcher, FwUpdateViewWifiBrowser);
    file_browser_free(app->wifi_browser);
    view_dispatcher_remove_view(app->view_dispatcher, FwUpdateViewFileBrowser);
    file_browser_free(app->fw_browser);
    view_dispatcher_remove_view(app->view_dispatcher, FwUpdateViewSettings);
    variable_item_list_free(app->settings_list);
    view_dispatcher_remove_view(app->view_dispatcher, FwUpdateViewSubmenu);
    submenu_free(app->submenu);

    furi_string_free(app->wifi_result_path);
    furi_string_free(app->fw_result_path);
    view_dispatcher_free(app->view_dispatcher);

    furi_record_close(RECORD_STORAGE);
    furi_record_close(RECORD_GUI);

    free(app);
}

int32_t firmware_update_app(void* p) {
    UNUSED(p);

    FirmwareUpdateApp* app = firmware_update_app_alloc();
    view_dispatcher_run(app->view_dispatcher);
    firmware_update_app_free(app);

    return 0;
}
