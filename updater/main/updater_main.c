#include "updater_screen.h"
#include "../../components/update_util/sha256.h"

#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <stdint.h>
#include <stdbool.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "driver/sdspi_host.h"
#include "sdmmc_cmd.h"
#include "esp_vfs_fat.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_app_format.h"
#include "esp_image_format.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "nvs.h"
#include "nvs_flash.h"

#define TAG "Updater"

#define FW_UPDATE_NVS_NS      "firmware_update"
#define FW_UPDATE_NVS_PATH    "path"
#define FW_UPDATE_NVS_UPDATED "updated"
#define FW_UPDATE_NVS_BOARD   "board"
#define FW_UPDATE_NVS_PENDING "pending"

#define FW_UPDATE_APP_DESC_OFFSET 32u
#define FW_UPDATE_MAX_IMAGE       (0x600000u)
#define FW_UPDATE_CHUNK           4096u
#define FW_UPDATE_DIR             "/ext/firmware"
#define FW_UPDATE_PREVIOUS_FILE   "previous.bin"
#define SD_MOUNT_POINT            "/ext"

#define PIN_SD_CS   12
#define PIN_SD_MOSI 14
#define PIN_SD_MISO 39
#define PIN_SD_SCLK 40
#define PIN_BUTTON_BOOT 0

static bool nvs_read_path(char* out, size_t out_size) {
    nvs_handle_t nvs;
    if(nvs_open(FW_UPDATE_NVS_NS, NVS_READONLY, &nvs) != ESP_OK) {
        return false;
    }

    size_t len = out_size;
    esp_err_t err = nvs_get_str(nvs, FW_UPDATE_NVS_PATH, out, &len);
    nvs_close(nvs);

    return err == ESP_OK && out[0] != '\0';
}

static bool nvs_has_path(void) {
    nvs_handle_t nvs;
    if(nvs_open(FW_UPDATE_NVS_NS, NVS_READONLY, &nvs) != ESP_OK) {
        return false;
    }

    size_t len = 0;
    esp_err_t err = nvs_get_str(nvs, FW_UPDATE_NVS_PATH, NULL, &len);
    nvs_close(nvs);

    return err == ESP_OK && len > 1;
}

static bool nvs_read_board(char* out, size_t out_size) {
    nvs_handle_t nvs;
    if(nvs_open(FW_UPDATE_NVS_NS, NVS_READONLY, &nvs) != ESP_OK) {
        return false;
    }

    size_t len = out_size;
    esp_err_t err = nvs_get_str(nvs, FW_UPDATE_NVS_BOARD, out, &len);
    nvs_close(nvs);

    return err == ESP_OK && out[0] != '\0';
}

static bool updater_is_hex(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
           (c >= 'A' && c <= 'F');
}

static bool updater_read_sha_file(const char* path, char* out_hex, size_t out_size) {
    if(out_size < 65) return false;

    char sha_path[320];
    snprintf(sha_path, sizeof(sha_path), "%s.sha256", path);

    FILE* file = fopen(sha_path, "rb");
    if(!file) return false;

    char buf[96];
    size_t r = fread(buf, 1, sizeof(buf) - 1, file);
    fclose(file);
    buf[r] = '\0';

    char* p = buf;
    while(*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if(strncmp(p, "sha256:", 7) == 0) p += 7;

    size_t len = 0;
    while(len < 64 && p[len] && updater_is_hex(p[len])) {
        char h = p[len];
        if(h >= 'A' && h <= 'F') h = (char)(h - 'A' + 'a');
        out_hex[len] = h;
        len++;
    }
    if(len != 64) return false;
    out_hex[64] = '\0';
    return true;
}

static bool nvs_read_pending(void) {
    nvs_handle_t nvs;
    if(nvs_open(FW_UPDATE_NVS_NS, NVS_READONLY, &nvs) != ESP_OK) {
        return false;
    }

    uint8_t pending = 0;
    esp_err_t err = nvs_get_u8(nvs, FW_UPDATE_NVS_PENDING, &pending);
    nvs_close(nvs);

    return err == ESP_OK && pending == 1;
}

/* The new image is flashed and verified: drop the SD path so a later updater
 * boot with a still-pending update knows to roll back instead of flashing
 * the same file again, and flag the Dolphin popup for the new firmware. */
static bool nvs_finish_update(void) {
    nvs_handle_t nvs;
    if(nvs_open(FW_UPDATE_NVS_NS, NVS_READWRITE, &nvs) != ESP_OK) {
        return false;
    }

    esp_err_t err = nvs_set_u8(nvs, FW_UPDATE_NVS_UPDATED, 1);
    if(err == ESP_OK) {
        err = nvs_erase_key(nvs, FW_UPDATE_NVS_PATH);
        if(err == ESP_ERR_NVS_NOT_FOUND) err = ESP_OK;
    }
    if(err == ESP_OK) {
        err = nvs_commit(nvs);
    }
    nvs_close(nvs);

    return err == ESP_OK;
}

/* previous.bin is back in factory: the update is no longer pending and the
 * old firmware must not show the "Update complete" popup. */
static bool nvs_finish_rollback(void) {
    nvs_handle_t nvs;
    if(nvs_open(FW_UPDATE_NVS_NS, NVS_READWRITE, &nvs) != ESP_OK) {
        return false;
    }

    esp_err_t err = nvs_set_u8(nvs, FW_UPDATE_NVS_PENDING, 0);
    if(err == ESP_OK) {
        err = nvs_set_u8(nvs, FW_UPDATE_NVS_UPDATED, 0);
    }
    if(err == ESP_OK) {
        err = nvs_commit(nvs);
    }
    nvs_close(nvs);

    return err == ESP_OK;
}

static bool sd_mount(void) {
    gpio_reset_pin(PIN_SD_CS);
    gpio_set_direction(PIN_SD_CS, GPIO_MODE_OUTPUT);
    gpio_set_level(PIN_SD_CS, 1); /* CS high before the bus is initialized */
    vTaskDelay(pdMS_TO_TICKS(1));

    gpio_set_pull_mode(PIN_SD_CS, GPIO_PULLUP_ONLY);
    gpio_set_pull_mode(PIN_SD_MISO, GPIO_PULLUP_ONLY);
    gpio_set_pull_mode(PIN_SD_MOSI, GPIO_PULLUP_ONLY);
    gpio_set_pull_mode(PIN_SD_SCLK, GPIO_PULLUP_ONLY);

    spi_bus_config_t bus_cfg = {
        .mosi_io_num = PIN_SD_MOSI,
        .miso_io_num = PIN_SD_MISO,
        .sclk_io_num = PIN_SD_SCLK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = 4096,
    };
    esp_err_t err = spi_bus_initialize(SPI3_HOST, &bus_cfg, SPI_DMA_CH_AUTO);
    if(err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        return false;
    }

    sdmmc_host_t host = SDSPI_HOST_DEFAULT();
    host.max_freq_khz = 20 * 1000;

    sdspi_device_config_t slot_cfg = SDSPI_DEVICE_CONFIG_DEFAULT();
    slot_cfg.host_id = SPI3_HOST;
    slot_cfg.gpio_cs = PIN_SD_CS;
    slot_cfg.gpio_cd = SDSPI_SLOT_NO_CD;
    slot_cfg.gpio_wp = SDSPI_SLOT_NO_WP;
    slot_cfg.gpio_int = SDSPI_SLOT_NO_INT;

    esp_vfs_fat_sdmmc_mount_config_t mount_cfg = {
        .format_if_mount_failed = false,
        .max_files = 4,
        .allocation_unit_size = 4096,
    };

    sdmmc_card_t* card = NULL;
    err = esp_vfs_fat_sdspi_mount(
        SD_MOUNT_POINT, &host, &slot_cfg, &mount_cfg, &card);
    return err == ESP_OK;
}

static bool validate_image(
    const char* path,
    uint32_t* out_size,
    const char** out_reason) {
    FILE* file = fopen(path, "rb");
    if(!file) {
        *out_reason = "Open failed";
        return false;
    }

    bool valid = false;
    uint32_t size_u32 = 0;
    do {
        if(fseek(file, 0, SEEK_END) != 0) {
            *out_reason = "SD read failed";
            break;
        }
        long size = ftell(file);
        if(size < (long)(FW_UPDATE_APP_DESC_OFFSET + 4) ||
           size > (long)FW_UPDATE_MAX_IMAGE) {
            *out_reason = "Not an app image";
            break;
        }
        size_u32 = (uint32_t)size;
        if(fseek(file, 0, SEEK_SET) != 0) {
            *out_reason = "SD read failed";
            break;
        }

        uint8_t header[FW_UPDATE_APP_DESC_OFFSET + 4];
        if(fread(header, 1, sizeof(header), file) != sizeof(header)) {
            *out_reason = "SD read failed";
            break;
        }

        if(header[0] != 0xE9) {
            *out_reason = "Not an app image";
            break;
        }

        uint32_t desc_magic = 0;
        memcpy(&desc_magic, header + FW_UPDATE_APP_DESC_OFFSET, sizeof(desc_magic));
        if(desc_magic != ESP_APP_DESC_MAGIC_WORD) {
            *out_reason = "Pick app .bin";
            break;
        }

        char board[64];
        if(!nvs_read_board(board, sizeof(board))) {
            *out_reason = "No board info";
            break;
        }

        char expected[65];
        if(!updater_read_sha_file(path, expected, sizeof(expected))) {
            *out_reason = "No release SHA";
            break;
        }

        char marker[96];
        snprintf(marker, sizeof(marker), "FLIPPER_BOARD:%s", board);
        const size_t marker_len = strlen(marker) + 1; /* match the NUL too */

        if(fseek(file, 0, SEEK_SET) != 0) {
            *out_reason = "SD read failed";
            break;
        }

        FwSha256 ctx;
        fw_sha256_init(&ctx);
        uint8_t window[96];
        size_t window_len = 0;
        bool marker_found = false;
        uint32_t total = 0;
        uint8_t buf[512];

        for(;;) {
            size_t r = fread(buf, 1, sizeof(buf), file);
            if(r == 0) break;
            total += (uint32_t)r;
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
                    if(window_len == marker_len &&
                       memcmp(window, marker, marker_len) == 0) {
                        marker_found = true;
                        break;
                    }
                }
            }
        }

        if(ferror(file) || total != size_u32) {
            *out_reason = "SD read failed";
            break;
        }

        uint8_t digest[32];
        char hex[65];
        fw_sha256_final(&ctx, digest);
        fw_sha256_hex(digest, hex);

        if(!marker_found) {
            *out_reason = "Wrong board";
            break;
        }
        if(strcasecmp(hex, expected) != 0) {
            *out_reason = "SHA mismatch";
            break;
        }

        *out_size = size_u32;
        valid = true;
    } while(false);

    fclose(file);
    return valid;
}

/* Shape check for previous.bin: it was copied from the device's own factory
 * partition, so it only needs to be an app image that fits the slot. */
static bool validate_previous(
    const char* path,
    uint32_t* out_size,
    const char** out_reason) {
    FILE* file = fopen(path, "rb");
    if(!file) {
        *out_reason = "No backup";
        return false;
    }

    bool valid = false;
    do {
        if(fseek(file, 0, SEEK_END) != 0) {
            *out_reason = "SD read failed";
            break;
        }
        long size = ftell(file);
        if(size < (long)(FW_UPDATE_APP_DESC_OFFSET + 4) ||
           size > (long)FW_UPDATE_MAX_IMAGE) {
            *out_reason = "Bad backup";
            break;
        }
        if(fseek(file, 0, SEEK_SET) != 0) {
            *out_reason = "SD read failed";
            break;
        }

        uint8_t header[FW_UPDATE_APP_DESC_OFFSET + 4];
        if(fread(header, 1, sizeof(header), file) != sizeof(header)) {
            *out_reason = "SD read failed";
            break;
        }
        if(header[0] != 0xE9) {
            *out_reason = "Bad backup";
            break;
        }
        uint32_t desc_magic = 0;
        memcpy(&desc_magic, header + FW_UPDATE_APP_DESC_OFFSET, sizeof(desc_magic));
        if(desc_magic != ESP_APP_DESC_MAGIC_WORD) {
            *out_reason = "Bad backup";
            break;
        }

        *out_size = (uint32_t)size;
        valid = true;
    } while(false);

    fclose(file);
    return valid;
}

static bool flash_factory(
    const char* title,
    const char* path,
    uint32_t image_size,
    const char** out_reason) {
    const esp_partition_t* part = esp_partition_find_first(
        ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_FACTORY, NULL);
    if(!part) {
        *out_reason = "No factory slot";
        return false;
    }
    if(image_size > part->size) {
        *out_reason = "Image too large";
        return false;
    }

    uint32_t erase_size = image_size;
    uint32_t erase_align = part->erase_size;
    if(erase_align == 0) erase_align = 4096;
    erase_size = (erase_size + erase_align - 1) / erase_align * erase_align;
    if(erase_size > part->size) erase_size = part->size;

    updater_screen_show_progress_title(title, "Erasing", 0);
    if(esp_partition_erase_range(part, 0, erase_size) != ESP_OK) {
        *out_reason = "Erase failed";
        return false;
    }

    FILE* file = fopen(path, "rb");
    if(!file) {
        *out_reason = "SD open failed";
        return false;
    }

    uint8_t* buf =
        heap_caps_aligned_alloc(16, FW_UPDATE_CHUNK, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    if(!buf) {
        fclose(file);
        *out_reason = "No memory";
        return false;
    }

    updater_screen_show_progress_title(title, "Writing", 0);
    uint8_t last_pct = 255;

    bool ok = true;
    uint32_t offset = 0;
    while(offset < image_size) {
        uint32_t want = FW_UPDATE_CHUNK;
        if(image_size - offset < want) want = image_size - offset;

        size_t got = fread(buf, 1, want, file);
        if(got != want) {
            *out_reason = "SD read failed";
            ok = false;
            break;
        }

        /* esp_partition_write needs a 4-byte aligned length; pad the tail
         * with erased flash value. */
        size_t write_len = got;
        while(write_len % 4 != 0) {
            buf[write_len++] = 0xFF;
        }

        if(esp_partition_write(part, offset, buf, write_len) != ESP_OK) {
            *out_reason = "Flash write failed";
            ok = false;
            break;
        }
        offset += (uint32_t)got;

        uint8_t pct = (uint8_t)((uint64_t)offset * 100u / image_size);
        if(pct > 100) pct = 100;
        if(pct != last_pct) {
            last_pct = pct;
            updater_screen_show_progress_title(title, "Writing", pct);
        }
    }

    heap_caps_free(buf);
    fclose(file);
    return ok;
}

static bool verify_factory(const char* title, const char** out_reason) {
    const esp_partition_t* part = esp_partition_find_first(
        ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_FACTORY, NULL);
    if(!part) {
        *out_reason = "No factory slot";
        return false;
    }

    esp_partition_pos_t pos = {
        .offset = part->address,
        .size = part->size,
    };
    updater_screen_show_progress_title(title, "Verifying", 100);
    esp_image_metadata_t meta;
    if(esp_image_verify(ESP_IMAGE_VERIFY, &pos, &meta) != ESP_OK) {
        *out_reason = "Verify failed";
        return false;
    }
    return true;
}

static void updater_wait_retry(void) {
    gpio_config_t btn_cfg = {
        .mode = GPIO_MODE_INPUT,
        .pin_bit_mask = 1ULL << PIN_BUTTON_BOOT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&btn_cfg);

    /* BOOT is active-low. Wait for a fresh press so a button held during
     * boot cannot skip the error screen. */
    while(gpio_get_level(PIN_BUTTON_BOOT) == 0) {
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    while(gpio_get_level(PIN_BUTTON_BOOT) != 0) {
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    vTaskDelay(pdMS_TO_TICKS(60));
    while(gpio_get_level(PIN_BUTTON_BOOT) == 0) {
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

static void updater_fail(const char* reason) {
    ESP_LOGE(TAG, "update failed: %s", reason ? reason : "?");
    updater_screen_show_error(reason ? reason : "Update failed");
    updater_wait_retry();
}

void app_main(void) {
    updater_screen_init();
    updater_screen_show("Updating...");
    vTaskDelay(pdMS_TO_TICKS(100));

    esp_err_t err = nvs_flash_init();
    if(err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        nvs_flash_init();
    }

    bool sd_mounted = false;

    for(;;) {
        /* pending with no SD path means the update was already flashed and
         * the new firmware rebooted before confirming a healthy boot. */
        const bool rolling_back = nvs_read_pending() && !nvs_has_path();
        const char* title = rolling_back ? "Rolling back" : "Updating...";
        updater_screen_show(title);

        if(!sd_mounted) {
            if(!sd_mount()) {
                updater_fail("No SD card");
                continue;
            }
            sd_mounted = true;
        }

        const esp_partition_t* factory = esp_partition_find_first(
            ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_FACTORY, NULL);
        if(!factory) {
            updater_fail("No factory slot");
            continue;
        }

        uint32_t image_size = 0;
        const char* reason = NULL;

        if(rolling_back) {
            char prev_path[64];
            snprintf(prev_path, sizeof(prev_path), "%s/%s", FW_UPDATE_DIR, FW_UPDATE_PREVIOUS_FILE);
            if(!validate_previous(prev_path, &image_size, &reason)) {
                updater_fail(reason);
                continue;
            }

            if(!flash_factory(title, prev_path, image_size, &reason)) {
                updater_fail(reason);
                continue;
            }

            if(!verify_factory(title, &reason)) {
                updater_fail(reason);
                continue;
            }

            if(esp_ota_set_boot_partition(factory) != ESP_OK) {
                updater_fail("Boot switch failed");
                continue;
            }

            nvs_finish_rollback();

            vTaskDelay(pdMS_TO_TICKS(150));
            esp_restart();
            continue;
        }

        char path[256] = {0};
        if(!nvs_read_path(path, sizeof(path))) {
            updater_fail("No update file");
            continue;
        }

        if(!validate_image(path, &image_size, &reason)) {
            updater_fail(reason);
            continue;
        }

        if(!flash_factory(title, path, image_size, &reason)) {
            updater_fail(reason);
            continue;
        }

        if(!verify_factory(title, &reason)) {
            updater_fail(reason);
            continue;
        }

        if(esp_ota_set_boot_partition(factory) != ESP_OK) {
            updater_fail("Boot switch failed");
            continue;
        }

        nvs_finish_update();

        vTaskDelay(pdMS_TO_TICKS(150));
        esp_restart();
    }
}
