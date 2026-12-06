#include "lora_settings.h"

#include "lora_proto.h"

#include <furi.h>
#include <furi_hal_version.h>
#include <storage/storage.h>

#include <sx126x.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LORA_CONFIG_DIR  "/ext/apps_data/lora"
#define LORA_CONFIG_PATH "/ext/apps_data/lora/config.txt"
#define LORA_CONFIG_MAX  512

/* Bandwidth menu order: ascending, so the index is also a "narrower/n wider"
 * scale the user can reason about without knowing the register codes. */
typedef struct {
    uint8_t code;
    uint32_t hz;
    const char* label;
} LoraBandwidthEntry;

static const LoraBandwidthEntry lora_bandwidths[LORA_BW_COUNT] = {
    {Sx126xLoraBw7_8, 7800, "7.8k"},
    {Sx126xLoraBw10_4, 10400, "10.4k"},
    {Sx126xLoraBw15_6, 15600, "15.6k"},
    {Sx126xLoraBw20_8, 20800, "20.8k"},
    {Sx126xLoraBw31_25, 31250, "31.2k"},
    {Sx126xLoraBw41_7, 41700, "41.7k"},
    {Sx126xLoraBw62_5, 62500, "62.5k"},
    {Sx126xLoraBw125, 125000, "125k"},
    {Sx126xLoraBw250, 250000, "250k"},
    {Sx126xLoraBw500, 500000, "500k"},
};

typedef struct {
    const char* name;
    uint32_t frequency;
    uint8_t sf;
    uint8_t bw;
    uint8_t cr;
    int8_t power;
    uint16_t preamble;
    uint16_t sync_word;
    bool crc;
} LoraPreset;

/* Frequencies are the public ISM centres. The Meshtastic preset is the
 * documented LONG_FAST PHY: SF11 / 250 kHz / CR 4/5 / sync 0x2B / 16-symbol
 * preamble, which is what a stock Meshtastic node transmits on that channel. */
static const LoraPreset lora_presets[LORA_PRESET_COUNT] = {
    {"US 906.875", 906875000, 11, Sx126xLoraBw250, 1, 22, 16, 0x2B, true},
    {"EU 869.525", 869525000, 11, Sx126xLoraBw250, 1, 22, 16, 0x2B, true},
    {"EU 868 SF7", 868100000, 7, Sx126xLoraBw125, 1, 14, 8, 0x12, true},
    {"EU 433 SF12", 433775000, 12, Sx126xLoraBw125, 1, 14, 8, 0x12, true},
    {"US 914.9 SF7", 914900000, 7, Sx126xLoraBw125, 1, 20, 8, 0x12, true},
};

static const uint32_t lora_frequencies[LORA_FREQ_COUNT] = {
    433175000,
    433775000,
    868100000,
    868500000,
    869525000,
    902300000,
    906875000,
    914900000,
    923200000,
};

void lora_settings_defaults(LoraSettings* settings) {
    memset(settings, 0, sizeof(*settings));

    uint32_t id = 0x4C524131u;
    const uint8_t* mac = furi_hal_version_get_ble_mac();
    if(mac) {
        id = ((uint32_t)mac[2] << 24) | ((uint32_t)mac[3] << 16) | ((uint32_t)mac[4] << 8) |
             (uint32_t)mac[5];
    }
    if(id == 0 || id == LORA_PROTO_BROADCAST) id = 0x4C524131u;

    settings->node_id = id;
    snprintf(
        settings->callsign, sizeof(settings->callsign), "LR%04X", (unsigned)(id & 0xFFFFu));
    settings->mesh_relay = true;
    lora_settings_apply_preset(settings, 0);
}

void lora_settings_apply_preset(LoraSettings* settings, uint8_t preset_index) {
    if(preset_index >= LORA_PRESET_COUNT) preset_index = 0;
    const LoraPreset* preset = &lora_presets[preset_index];
    settings->frequency = preset->frequency;
    settings->sf = preset->sf;
    settings->bw = preset->bw;
    settings->cr = preset->cr;
    settings->power = preset->power;
    settings->preamble = preset->preamble;
    settings->sync_word = preset->sync_word;
    settings->crc = preset->crc;
}

const char* lora_settings_preset_name(uint8_t preset_index) {
    if(preset_index >= LORA_PRESET_COUNT) preset_index = 0;
    return lora_presets[preset_index].name;
}

uint8_t lora_settings_match_preset(const LoraSettings* settings) {
    if(!settings) return LORA_PRESET_COUNT;
    for(uint8_t i = 0; i < LORA_PRESET_COUNT; i++) {
        const LoraPreset* preset = &lora_presets[i];
        if(settings->frequency == preset->frequency && settings->sf == preset->sf &&
           settings->bw == preset->bw && settings->cr == preset->cr &&
           settings->power == preset->power && settings->sync_word == preset->sync_word) {
            return i;
        }
    }
    return LORA_PRESET_COUNT;
}

uint32_t lora_settings_frequency_at(uint8_t index) {
    if(index >= LORA_FREQ_COUNT) index = 0;
    return lora_frequencies[index];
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

const char* lora_settings_bw_label(uint8_t bw) {
    for(size_t i = 0; i < LORA_BW_COUNT; i++) {
        if(lora_bandwidths[i].code == bw) return lora_bandwidths[i].label;
    }
    return "?";
}

uint32_t lora_settings_bw_hz(uint8_t bw) {
    for(size_t i = 0; i < LORA_BW_COUNT; i++) {
        if(lora_bandwidths[i].code == bw) return lora_bandwidths[i].hz;
    }
    return 125000;
}

uint8_t lora_settings_bw_index(uint8_t bw) {
    for(uint8_t i = 0; i < LORA_BW_COUNT; i++) {
        if(lora_bandwidths[i].code == bw) return i;
    }
    return 7;
}

uint8_t lora_settings_bw_from_index(uint8_t index) {
    if(index >= LORA_BW_COUNT) index = 7;
    return lora_bandwidths[index].code;
}

uint8_t lora_settings_freq_index(uint32_t frequency) {
    for(uint8_t i = 0; i < LORA_FREQ_COUNT; i++) {
        if(lora_frequencies[i] == frequency) return i;
    }
    /* Nearest entry, so a hand-edited config still lands on a menu row. */
    uint8_t best = 0;
    uint32_t best_delta = UINT32_MAX;
    for(uint8_t i = 0; i < LORA_FREQ_COUNT; i++) {
        uint32_t delta = frequency > lora_frequencies[i] ? frequency - lora_frequencies[i] :
                                                           lora_frequencies[i] - frequency;
        if(delta < best_delta) {
            best_delta = delta;
            best = i;
        }
    }
    return best;
}

static void lora_settings_sanitize(LoraSettings* settings) {
    if(settings->frequency < 150000000u || settings->frequency > 960000000u) {
        settings->frequency = 906875000u;
    }
    if(settings->sf < LORA_SF_MIN) settings->sf = LORA_SF_MIN;
    if(settings->sf > LORA_SF_MAX) settings->sf = LORA_SF_MAX;
    if(settings->cr < 1) settings->cr = 1;
    if(settings->cr > LORA_CR_MAX) settings->cr = LORA_CR_MAX;
    if(settings->power < 2) settings->power = 2;
    if(settings->power > 22) settings->power = 22;
    if(settings->preamble < 6) settings->preamble = 6;
    if(settings->preamble > 32) settings->preamble = 32;
    if(settings->node_id == 0 || settings->node_id == LORA_PROTO_BROADCAST) {
        settings->node_id = 0x4C524131u;
    }
    settings->callsign[LORA_CALLSIGN_MAX - 1] = '\0';
    if(settings->callsign[0] == '\0') {
        snprintf(
            settings->callsign,
            sizeof(settings->callsign),
            "LR%04X",
            (unsigned)(settings->node_id & 0xFFFFu));
    }
    bool bw_ok = false;
    for(size_t i = 0; i < LORA_BW_COUNT; i++) {
        if(lora_bandwidths[i].code == settings->bw) bw_ok = true;
    }
    if(!bw_ok) settings->bw = Sx126xLoraBw250;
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

            if(strcmp(key, "freq") == 0) {
                parsed.frequency = (uint32_t)strtoul(value, NULL, 10);
            } else if(strcmp(key, "sf") == 0) {
                parsed.sf = (uint8_t)strtoul(value, NULL, 10);
            } else if(strcmp(key, "bw") == 0) {
                parsed.bw = (uint8_t)strtoul(value, NULL, 10);
            } else if(strcmp(key, "cr") == 0) {
                parsed.cr = (uint8_t)strtoul(value, NULL, 10);
            } else if(strcmp(key, "pwr") == 0) {
                parsed.power = (int8_t)strtol(value, NULL, 10);
            } else if(strcmp(key, "pre") == 0) {
                parsed.preamble = (uint16_t)strtoul(value, NULL, 10);
            } else if(strcmp(key, "sync") == 0) {
                parsed.sync_word = (uint16_t)strtoul(value, NULL, 0);
            } else if(strcmp(key, "crc") == 0) {
                parsed.crc = strtoul(value, NULL, 10) != 0;
            } else if(strcmp(key, "mesh") == 0) {
                parsed.mesh_relay = strtoul(value, NULL, 10) != 0;
            } else if(strcmp(key, "call") == 0) {
                snprintf(parsed.callsign, sizeof(parsed.callsign), "%s", value);
            } else if(strcmp(key, "node") == 0) {
                parsed.node_id = (uint32_t)strtoul(value, NULL, 10);
            }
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
            "freq=%lu\n"
            "sf=%u\n"
            "bw=%u\n"
            "cr=%u\n"
            "pwr=%d\n"
            "pre=%u\n"
            "sync=0x%04X\n"
            "crc=%u\n"
            "mesh=%u\n"
            "call=%s\n"
            "node=%lu\n",
            (unsigned long)settings->frequency,
            settings->sf,
            settings->bw,
            settings->cr,
            settings->power,
            settings->preamble,
            settings->sync_word,
            settings->crc ? 1u : 0u,
            settings->mesh_relay ? 1u : 0u,
            settings->callsign,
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
