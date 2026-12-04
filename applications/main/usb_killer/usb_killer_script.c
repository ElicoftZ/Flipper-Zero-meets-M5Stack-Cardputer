#include "usb_killer_script.h"

#include <furi.h>
#include <storage/storage.h>

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SCRIPT_MAX_BYTES 2048
#define SCRIPT_LINE_MAX  96

static char* script_trim(char* text) {
    while(*text && isspace((unsigned char)*text)) text++;
    if(*text == '\0') return text;

    char* end = text + strlen(text) - 1;
    while(end > text && isspace((unsigned char)*end)) {
        *end = '\0';
        end--;
    }
    return text;
}

static bool script_parse_u32(const char* text, uint32_t min, uint32_t max, uint32_t* out) {
    if(*text == '\0') return false;

    char* end = NULL;
    unsigned long value = strtoul(text, &end, 10);
    if(end == text || *end != '\0') return false;
    if(value < min || value > max) return false;

    *out = (uint32_t)value;
    return true;
}

static void script_error(char* error, size_t error_size, uint32_t line, const char* message) {
    snprintf(error, error_size, "line %lu: %s", (unsigned long)line, message);
}

static bool script_apply(
    UsbKillerConfig* config,
    const char* command,
    const char* value,
    char* error,
    size_t error_size,
    uint32_t line) {
    uint32_t number = 0;

    if(strcmp(command, "name") == 0) {
        size_t length = strlen(value);
        if(length >= 2 && (value[0] == '"' || value[0] == '\'') &&
           value[length - 1] == value[0]) {
            value++;
            length -= 2;
        }
        if(length == 0 || length >= sizeof(config->name)) {
            script_error(error, error_size, line, "name must be 1..23 characters");
            return false;
        }
        memcpy(config->name, value, length);
        config->name[length] = '\0';
        return true;
    }

    if(strcmp(command, "mode") == 0) {
        if(!usb_killer_mode_parse(value, &config->mode)) {
            script_error(error, error_size, line, "mode must be storm, fuzz or combo");
            return false;
        }
        return true;
    }

    if(strcmp(command, "duration") == 0) {
        if(!script_parse_u32(value, 0, 3600, &number)) {
            script_error(error, error_size, line, "duration must be 0..3600 seconds");
            return false;
        }
        config->duration_s = (uint16_t)number;
        return true;
    }

    if(strcmp(command, "burst") == 0) {
        if(!script_parse_u32(value, 1, 2048, &number)) {
            script_error(error, error_size, line, "burst must be 1..2048 reports");
            return false;
        }
        config->burst = (uint16_t)number;
        return true;
    }

    if(strcmp(command, "delay") == 0) {
        if(!script_parse_u32(value, 0, 1000, &number)) {
            script_error(error, error_size, line, "delay must be 0..1000 ms");
            return false;
        }
        config->delay_ms = (uint16_t)number;
        return true;
    }

    if(strcmp(command, "cycles") == 0) {
        if(!script_parse_u32(value, 0, 1000, &number)) {
            script_error(error, error_size, line, "cycles must be 0..1000");
            return false;
        }
        config->cycles = (uint16_t)number;
        return true;
    }

    if(strcmp(command, "descstart") == 0) {
        if(!script_parse_u32(value, 0, 255, &number)) {
            script_error(error, error_size, line, "descstart must be 0..255");
            return false;
        }
        config->desc_start = (uint8_t)number;
        return true;
    }

    if(strcmp(command, "sysrq") == 0) {
        if(!script_parse_u32(value, 0, 1, &number)) {
            script_error(error, error_size, line, "sysrq must be 0 or 1");
            return false;
        }
        config->sysrq = number == 1;
        return true;
    }

    script_error(error, error_size, line, "unknown command");
    return false;
}

bool usb_killer_script_load(
    const char* path,
    UsbKillerConfig* config,
    char* error,
    size_t error_size) {
    if(error && error_size) error[0] = '\0';
    if(!path || !config) return false;

    usb_killer_script_defaults(config);

    Storage* storage = furi_record_open(RECORD_STORAGE);
    File* file = storage_file_alloc(storage);
    bool file_open = false;
    bool loaded = false;
    char* buffer = malloc(SCRIPT_MAX_BYTES + 1);

    if(!buffer) {
        snprintf(error, error_size, "out of memory");
        goto cleanup;
    }

    if(!storage_file_open(file, path, FSAM_READ, FSOM_OPEN_EXISTING)) {
        snprintf(error, error_size, "cannot open script");
        goto cleanup;
    }
    file_open = true;

    uint64_t size = storage_file_size(file);
    if(size == 0 || size > SCRIPT_MAX_BYTES) {
        snprintf(error, error_size, "script must be 1..%d bytes", SCRIPT_MAX_BYTES);
        goto cleanup;
    }

    size_t total = 0;
    while(total < size) {
        size_t chunk = storage_file_read(file, buffer + total, (size_t)size - total);
        if(chunk == 0) break;
        total += chunk;
    }
    storage_file_close(file);

    if(total == 0) {
        snprintf(error, error_size, "cannot read script");
        goto cleanup;
    }
    buffer[total] = '\0';
    storage_file_close(file);
    file_open = false;

    loaded = true;
    uint32_t line_number = 0;
    char* cursor = buffer;

    while(cursor && *cursor) {
        line_number++;
        char* newline = strchr(cursor, '\n');
        if(newline) *newline = '\0';

        char* line = script_trim(cursor);
        if(*line && *line != '#') {
            char* separator = line;
            while(*separator && !isspace((unsigned char)*separator)) separator++;

            if(*separator) {
                *separator = '\0';
                separator++;
            }

            char* value = script_trim(separator);
            if(!script_apply(config, line, value, error, error_size, line_number)) {
                loaded = false;
                break;
            }
        }

        if(!newline) break;
        cursor = newline + 1;
    }

cleanup:
    free(buffer);
    if(file_open) storage_file_close(file);
    storage_file_free(file);
    furi_record_close(RECORD_STORAGE);
    return loaded;
}

void usb_killer_script_defaults(UsbKillerConfig* config) {
    memset(config, 0, sizeof(*config));
    snprintf(config->name, sizeof(config->name), "Universal");
    config->mode = UsbKillerModeCombo;
    config->duration_s = 120;
    config->burst = 512;
    config->delay_ms = 2;
    config->cycles = 0;
    config->desc_start = 0;
    config->sysrq = false;
}
