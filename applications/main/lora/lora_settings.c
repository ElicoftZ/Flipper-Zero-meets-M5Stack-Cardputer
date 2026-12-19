#include "lora_settings.h"

#include <furi.h>
#include <furi_hal_version.h>
#include <storage/storage.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define LORA_CONFIG_DIR  "/ext/apps_data/meshtasic"
#define LORA_CONFIG_PATH "/ext/apps_data/meshtasic/config.txt"
#define LORA_CONFIG_MAX  512

/* Meshtastic LongFast default slots: US 906.875 MHz, EU 869.525 MHz. */
static const uint32_t lora_frequencies[LORA_REGION_COUNT] = {
    906875000,
    869525000,
};

static const char* const lora_region_names[LORA_REGION_COUNT] = {
    "US",
    "EU",
};

uint32_t lora_settings_frequency_at(uint8_t region_index) {
    if(region_index >= LORA_REGION_COUNT) region_index = LORA_REGION_US;
    return lora_frequencies[region_index];
}

const char* lora_settings_region_name(uint8_t region_index) {
    if(region_index >= LORA_REGION_COUNT) region_index = LORA_REGION_US;
    return lora_region_names[region_index];
}

void lora_settings_frequency_label(uint32_t frequency, char* out, size_t out_size) {
    if(!out || out_size == 0) return;
    snprintf(
        out,
        out_size,
        "%u.%03u",
        (unsigned)(frequency / 1000000u),
        (unsigned)((frequency % 1000000u) / 1000u));
}

void lora_settings_defaults(LoraSettings* settings) {
    memset(settings, 0, sizeof(*settings));

    uint32_t id = 0;
    const uint8_t* mac = furi_hal_version_get_ble_mac();
    if(mac) {
        id = ((uint32_t)mac[2] << 24) | ((uint32_t)mac[3] << 16) | ((uint32_t)mac[4] << 8) |
             (uint32_t)mac[5];
    }
    if(id == 0 || id == LORA_MT_BROADCAST) id = 0x4C524131u;

    settings->node_id = id;
    settings->region = LORA_REGION_US;
    settings->frequency = lora_settings_frequency_at(settings->region);
    settings->mesh_relay = true;
    snprintf(
        settings->long_name,
        sizeof(settings->long_name),
        "Cardputer %04X",
        (unsigned)(id & 0xFFFFu));
    snprintf(
        settings->short_name,
        sizeof(settings->short_name),
        "%04X",
        (unsigned)(id & 0xFFFFu));
    snprintf(settings->channel, sizeof(settings->channel), "LongFast");
}

static void lora_settings_sanitize(LoraSettings* settings) {
    if(settings->region >= LORA_REGION_COUNT) settings->region = LORA_REGION_US;
    settings->frequency = lora_settings_frequency_at(settings->region);
    if(settings->node_id == 0 || settings->node_id == LORA_MT_BROADCAST) {
        settings->node_id = 0x4C524131u;
    }

    settings->long_name[LORA_NAME_MAX - 1] = '\0';
    settings->short_name[LORA_SHORT_MAX - 1] = '\0';
    settings->channel[LORA_CHANNEL_MAX - 1] = '\0';

    if(settings->long_name[0] == '\0') {
        snprintf(
            settings->long_name,
            sizeof(settings->long_name),
            "Cardputer %04X",
            (unsigned)(settings->node_id & 0xFFFFu));
    }
    if(settings->short_name[0] == '\0') {
        snprintf(
            settings->short_name,
            sizeof(settings->short_name),
            "%04X",
            (unsigned)(settings->node_id & 0xFFFFu));
    }
    if(settings->channel[0] == '\0') {
        snprintf(settings->channel, sizeof(settings->channel), "LongFast");
    }
}

static char* lora_settings_trim(char* text) {
    while(*text == ' ' || *text == '\t') text++;
    char* end = text + strlen(text);
    while(end > text && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r' || end[-1] == '\n')) {
        end--;
    }
    *end = '\0';
    return text;
}

bool lora_settings_load(LoraSettings* settings) {
    if(!settings) return false;
    lora_settings_defaults(settings);

    Storage* storage = furi_record_open(RECORD_STORAGE);
    File* file = storage_file_alloc(storage);
    bool loaded = false;

    if(storage_file_open(file, LORA_CONFIG_PATH, FSAM_READ, FSOM_OPEN_EXISTING)) {
        char buffer[LORA_CONFIG_MAX];
        const size_t read = storage_file_read(file, buffer, sizeof(buffer) - 1);
        buffer[read] = '\0';
        storage_file_close(file);

        LoraSettings parsed = *settings;
        bool has_region = false;
        bool has_freq = false;
        uint32_t freq = 0;
        char* cursor = buffer;
        while(cursor && *cursor) {
            char* line = cursor;
            char* nl = strchr(cursor, '\n');
            if(nl) {
                *nl = '\0';
                cursor = nl + 1;
            } else {
                cursor = NULL;
            }

            char* eq = strchr(line, '=');
            if(!eq) continue;
            *eq = '\0';
            const char* key = lora_settings_trim(line);
            const char* value = lora_settings_trim(eq + 1);

            if(strcmp(key, "name") == 0) {
                snprintf(parsed.long_name, sizeof(parsed.long_name), "%s", value);
            } else if(strcmp(key, "short") == 0) {
                snprintf(parsed.short_name, sizeof(parsed.short_name), "%s", value);
            } else if(strcmp(key, "channel") == 0) {
                snprintf(parsed.channel, sizeof(parsed.channel), "%s", value);
            } else if(strcmp(key, "region") == 0) {
                if(strcasecmp(value, "EU") == 0) {
                    parsed.region = LORA_REGION_EU;
                } else {
                    parsed.region = LORA_REGION_US;
                }
                has_region = true;
            } else if(strcmp(key, "freq") == 0) {
                freq = (uint32_t)strtoul(value, NULL, 10);
                has_freq = true;
            } else if(strcmp(key, "mesh") == 0) {
                parsed.mesh_relay = strtoul(value, NULL, 10) != 0;
            } else if(strcmp(key, "ble") == 0) {
                parsed.ble = strtoul(value, NULL, 10) != 0;
            } else if(strcmp(key, "node") == 0) {
                parsed.node_id = (uint32_t)strtoul(value, NULL, 10);
            }
        }

        if(!has_region && has_freq) {
            parsed.region = (freq >= 900000000u) ? LORA_REGION_US : LORA_REGION_EU;
        }

        lora_settings_sanitize(&parsed);
        *settings = parsed;
        loaded = true;
    } else {
        storage_file_close(file);
    }

    storage_file_free(file);
    furi_record_close(RECORD_STORAGE);
    return loaded;
}

bool lora_settings_save(const LoraSettings* settings) {
    if(!settings) return false;

    Storage* storage = furi_record_open(RECORD_STORAGE);
    storage_common_mkdir(storage, LORA_CONFIG_DIR);

    File* file = storage_file_alloc(storage);
    bool saved = false;
    if(storage_file_open(file, LORA_CONFIG_PATH, FSAM_WRITE, FSOM_CREATE_ALWAYS)) {
        char buffer[LORA_CONFIG_MAX];
        const int written = snprintf(
            buffer,
            sizeof(buffer),
            "name=%s\n"
            "short=%s\n"
            "region=%s\n"
            "freq=%lu\n"
            "channel=%s\n"
            "mesh=%u\n"
            "ble=%u\n"
            "node=%lu\n",
            settings->long_name,
            settings->short_name,
            lora_settings_region_name(settings->region),
            (unsigned long)settings->frequency,
            settings->channel,
            settings->mesh_relay ? 1u : 0u,
            settings->ble ? 1u : 0u,
            (unsigned long)settings->node_id);
        if(written > 0 && (size_t)written < sizeof(buffer)) {
            saved = storage_file_write(file, buffer, (size_t)written) == (size_t)written;
        }
        storage_file_close(file);
    }

    storage_file_free(file);
    furi_record_close(RECORD_STORAGE);
    return saved;
}
