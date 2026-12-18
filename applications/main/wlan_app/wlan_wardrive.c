#include "wlan_wardrive.h"
#include "wlan_hal.h"

#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <furi_hal.h>
#include <furi_hal_gps.h>
#include <furi_hal_rtc.h>
#include <storage/storage.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TAG "WlanWardrive"

/* One scan sweep is capped at the same width the rest of the app uses: the
 * driver's AP list is malloc'd per sweep and this board has no PSRAM. */
#define WD_SCAN_MAX 32
#define WD_SCAN_INTERVAL_MS 3000
/* A static AP does not need a row per sweep: one row a minute is what WiGLE
 * wants, and it keeps a parked drive from filling the card. */
#define WD_RELOG_MS 60000
#define WD_SEEN_MAX 128
/* Track sampling / memory trade: 256 points at 5 s is a 21 minute drive at
 * full resolution. When the buffer fills it is compacted in place (every
 * other point dropped) and the interval doubles, so the whole drive stays
 * covered at coarser resolution and the buffer never grows. ~4 KB total. */
#define WD_TRK_MAX 256
#define WD_TRK_SAMPLE_MS 5000
#define WD_TRK_SAMPLE_MAX_MS 3600000
#define WD_SYNC_MS 10000
#define WD_WORKER_STACK (8 * 1024)
#define WD_WORKER_PRIO 4
#define WD_PATH_MAX 80
#define WD_LINE_MAX 256
#define WD_ESC_MAX 192

typedef struct {
    uint8_t mac[6];
    uint32_t last_log_tick;
    bool used;
} WdSeen;

typedef struct {
    int32_t lat_micro;
    int32_t lon_micro;
    int32_t alt_dm;
    uint32_t epoch;
} WdTrkPoint;

struct WlanWardrive {
    FuriMutex* lock;
    FuriThread* worker;
    Storage* storage;
    File* csv;
    File* gpx;
    File* kml;

    volatile bool stop;
    volatile bool fatal;
    bool running;
    bool session_open;
    bool gps_unit;

    char base[40];
    char error[32];

    uint32_t ap_rows;
    uint32_t unique_bssid;
    int8_t best_rssi;
    bool fix;
    uint8_t sats;
    double latitude;
    double longitude;

    WdSeen seen[WD_SEEN_MAX];

    WdTrkPoint trk[WD_TRK_MAX];
    uint16_t trk_count;
    uint32_t trk_stride;
    uint32_t trk_last_tick;
    bool have_last;
    int32_t last_lat_micro;
    int32_t last_lon_micro;
    int64_t dist_cm;

    DateTime start_dt;
    DateTime end_dt;
};

/* ------------------------------------------------------------------------- */
/* helpers                                                                   */
/* ------------------------------------------------------------------------- */

static void wd_stamp(DateTime* dt) {
    if(dt->year < 2000 || dt->year > 2099) dt->year = 2000;
    if(dt->month < 1 || dt->month > 12) dt->month = 1;
    if(dt->day < 1 || dt->day > 31) dt->day = 1;
    if(dt->hour > 23) dt->hour = 0;
    if(dt->minute > 59) dt->minute = 0;
    if(dt->second > 59) dt->second = 0;
}

/* WiGLE FirstSeen column: YYYY-MM-DD HH:MM:SS. */
static void wd_fmt_time(char* out, size_t len, const DateTime* dt) {
    /* The modulo makes each field's range visible to the compiler:
     * -Werror=format-truncation cannot see wd_stamp()'s clamps. */
    snprintf(
        out,
        len,
        "%04u-%02u-%02u %02u:%02u:%02u",
        (unsigned)(dt->year % 10000),
        (unsigned)(dt->month % 100),
        (unsigned)(dt->day % 100),
        (unsigned)(dt->hour % 100),
        (unsigned)(dt->minute % 100),
        (unsigned)(dt->second % 100));
}

/* GPX/KML time: ISO 8601 in UTC. */
static void wd_fmt_iso(char* out, size_t len, const DateTime* dt) {
    snprintf(
        out,
        len,
        "%04u-%02u-%02uT%02u:%02u:%02uZ",
        (unsigned)(dt->year % 10000),
        (unsigned)(dt->month % 100),
        (unsigned)(dt->day % 100),
        (unsigned)(dt->hour % 100),
        (unsigned)(dt->minute % 100),
        (unsigned)(dt->second % 100));
}

/* Integer fixed point instead of %f: newlib-nano's float formatter is not
 * linked in, and 6 decimals is what WiGLE and GPX both expect. */
static void wd_fmt_coord(char* out, size_t len, double deg) {
    int32_t micro = (int32_t)(deg * 1000000.0 + (deg >= 0.0 ? 0.5 : -0.5));
    const bool neg = micro < 0;
    if(neg) micro = -micro;
    snprintf(
        out,
        len,
        "%s%ld.%06ld",
        neg ? "-" : "",
        (long)(micro / 1000000),
        (long)(micro % 1000000));
}

static void wd_fmt_alt(char* out, size_t len, float altitude_m) {
    int32_t decimeters = (int32_t)(altitude_m * 10.0f + (altitude_m >= 0.0f ? 0.5f : -0.5f));
    const bool neg = decimeters < 0;
    if(neg) decimeters = -decimeters;
    snprintf(
        out, len, "%s%ld.%01ld", neg ? "-" : "", (long)(decimeters / 10), (long)(decimeters % 10));
}

/* HDOP is a horizontal dilution of precision: x5 is a usable accuracy radius
 * in metres, which is the scale WiGLE and every map renderer want. */
static uint32_t wd_accuracy_m(const FuriHalGpsFix* fix) {
    if(fix->hdop <= 0.0f) return 0;
    const float metres = fix->hdop * 5.0f;
    if(metres > 65535.0f) return 65535;
    return (uint32_t)(metres + 0.5f);
}

static void wd_set_error(WlanWardrive* wardrive, const char* why) {
    if(!wardrive) return;
    furi_mutex_acquire(wardrive->lock, FuriWaitForever);
    if(!wardrive->error[0]) {
        strncpy(wardrive->error, why, sizeof(wardrive->error) - 1);
        wardrive->error[sizeof(wardrive->error) - 1] = '\0';
        wardrive->fatal = true;
    }
    furi_mutex_release(wardrive->lock);
}

/* Every write goes through here: a short write is a fatal SD failure and stops
 * the logging instead of being retried in the worker loop. */
static bool wd_put(WlanWardrive* wardrive, File* file, const char* text) {
    if(!file || !text) return true;
    const size_t len = strlen(text);
    if(len == 0) return true;
    if(storage_file_write(file, text, len) != len) {
        ESP_LOGE(TAG, "short write, stopping");
        wd_set_error(wardrive, "SD write failed");
        return false;
    }
    return true;
}

static void wd_xml_escape(char* out, size_t cap, const char* in) {
    size_t j = 0;
    for(size_t i = 0; in[i] && j + 8 < cap; i++) {
        const char* rep = NULL;
        switch(in[i]) {
        case '&':
            rep = "&amp;";
            break;
        case '<':
            rep = "&lt;";
            break;
        case '>':
            rep = "&gt;";
            break;
        case '"':
            rep = "&quot;";
            break;
        case '\'':
            rep = "&apos;";
            break;
        default:
            break;
        }
        if(rep) {
            const size_t n = strlen(rep);
            memcpy(&out[j], rep, n);
            j += n;
        } else {
            out[j++] = (in[i] == '\n' || in[i] == '\r' || in[i] < 0x20) ? ' ' : in[i];
        }
    }
    out[j] = '\0';
}

/* WiGLE is a plain CSV: a comma in an SSID would shift every column after it. */
static void wd_csv_ssid(char* out, size_t cap, const uint8_t* ssid, size_t ssid_len) {
    size_t j = 0;
    for(size_t i = 0; i < ssid_len && ssid[i] && j + 1 < cap; i++) {
        char c = (char)ssid[i];
        /* Plain CSV: a control byte or a delimiter would break the columns. */
        if(c == ',' || c == '"' || c == '\n' || c == '\r' || (uint8_t)c < 0x20) c = '_';
        out[j++] = c;
    }
    out[j] = '\0';
}

/* Same auth labels the Wardriving app writes, so both logs import alike. */
static const char* wd_auth_str(wifi_auth_mode_t mode) {
    switch(mode) {
    case WIFI_AUTH_OPEN:
        return "[ESS]";
    case WIFI_AUTH_WEP:
        return "[WEP][ESS]";
    case WIFI_AUTH_WPA_PSK:
        return "[WPA-PSK-TKIP][ESS]";
    case WIFI_AUTH_WPA2_PSK:
        return "[WPA2-PSK-CCMP][ESS]";
    case WIFI_AUTH_WPA_WPA2_PSK:
        return "[WPA-PSK-CCMP][WPA2-PSK-CCMP][ESS]";
    case WIFI_AUTH_WPA2_ENTERPRISE:
        return "[WPA2-EAP][ESS]";
    case WIFI_AUTH_WPA3_PSK:
        return "[WPA3-SAE][ESS]";
    case WIFI_AUTH_WPA2_WPA3_PSK:
        return "[WPA2-PSK-CCMP][WPA3-SAE][ESS]";
    default:
        return "[ESS]";
    }
}

static void wd_mac_str(char* out, size_t len, const uint8_t* mac) {
    snprintf(
        out,
        len,
        "%02X:%02X:%02X:%02X:%02X:%02X",
        mac[0],
        mac[1],
        mac[2],
        mac[3],
        mac[4],
        mac[5]);
}

static uint32_t wd_isqrt64(int64_t value) {
    if(value <= 0) return 0;
    int64_t rem = value;
    int64_t root = 0;
    /* Bitwise square root: 64 shifts, no floats, no libm. */
    for(int64_t bit = (int64_t)1 << 62; bit > 0; bit >>= 2) {
        if(rem >= root + bit) {
            rem -= root + bit;
            root = (root >> 1) + bit;
        } else {
            root >>= 1;
        }
    }
    return (uint32_t)root;
}

/* Cosine of the latitude, scaled by 1e6, every 5 degrees. The track steps are
 * metres wide, so the equirectangular distance below is exact enough at this
 * scale and needs no libm in the worker loop. */
static const int32_t wd_cos_tab[] = {
    1000000, 996195, 984808, 965926, 939693, 906308, 866025, 819152, 766044, 707107,
    642788,  573576, 500000, 422618, 342020, 258819, 173648, 87156,  1,
};

static int32_t wd_cos_micro(int32_t lat_micro) {
    int32_t abs_lat = lat_micro < 0 ? -lat_micro : lat_micro;
    int32_t deg = abs_lat / 1000000;
    if(deg > 90) deg = 90;
    return wd_cos_tab[(deg + 2) / 5];
}

/* One micro-degree of latitude is 11.132 cm at sea level. Accumulated as
 * integer centimetres so the hot path never touches a float. */
static void wd_dist_add(WlanWardrive* wardrive, int32_t lat_micro, int32_t lon_micro) {
    if(!wardrive->have_last) {
        wardrive->have_last = true;
        wardrive->last_lat_micro = lat_micro;
        wardrive->last_lon_micro = lon_micro;
        return;
    }
    const int64_t dlat = (int64_t)lat_micro - wardrive->last_lat_micro;
    const int64_t dlon = (int64_t)lon_micro - wardrive->last_lon_micro;
    wardrive->last_lat_micro = lat_micro;
    wardrive->last_lon_micro = lon_micro;
    if(dlat == 0 && dlon == 0) return;

    const int64_t cm_lat = dlat * 11132 / 1000;
    const int64_t cm_lon = dlon * 11132 / 1000 * wd_cos_micro(lat_micro) / 1000000;
    wardrive->dist_cm += wd_isqrt64(cm_lat * cm_lat + cm_lon * cm_lon);
}

/* ------------------------------------------------------------------------- */
/* position                                                                  */
/* ------------------------------------------------------------------------- */

/* The receiver sets `valid` on a GGA quality field, but only RMC carries the
 * coordinates: until RMC arrives the position is 0/0, which is not a place
 * anyone drove. Same gate the Wardriving app uses. */
static bool wd_read_fix(WlanWardrive* wardrive, FuriHalGpsFix* fix) {
    if(!wardrive->gps_unit) return false;
    if(!furi_hal_gps_is_present()) return false;
    if(!furi_hal_gps_get_fix(fix)) return false;
    return fix->latitude != 0.0 || fix->longitude != 0.0;
}

static void wd_publish_fix(WlanWardrive* wardrive, bool have, const FuriHalGpsFix* fix) {
    furi_mutex_acquire(wardrive->lock, FuriWaitForever);
    wardrive->fix = have;
    if(have) {
        wardrive->sats = fix->satellites;
        wardrive->latitude = fix->latitude;
        wardrive->longitude = fix->longitude;
    } else {
        wardrive->latitude = 0.0;
        wardrive->longitude = 0.0;
    }
    furi_mutex_release(wardrive->lock);
}

/* ------------------------------------------------------------------------- */
/* dedup                                                                     */
/* ------------------------------------------------------------------------- */

/* Returns true when this sighting must be logged. `fresh` says whether the
 * BSSID is new this session (drives the unique counter, not the row). */
static bool wd_seen_accept(WlanWardrive* wardrive, const uint8_t* mac, uint32_t now, bool* fresh) {
    int32_t slot = -1;
    for(uint16_t i = 0; i < WD_SEEN_MAX; i++) {
        if(wardrive->seen[i].used && memcmp(wardrive->seen[i].mac, mac, 6) == 0) {
            slot = (int32_t)i;
            break;
        }
    }

    if(slot >= 0) {
        const uint32_t elapsed = now - wardrive->seen[slot].last_log_tick;
        if(elapsed < furi_ms_to_ticks(WD_RELOG_MS)) {
            *fresh = false;
            return false;
        }
        wardrive->seen[slot].last_log_tick = now;
        *fresh = false;
        return true;
    }

    /* New BSSID: take the next free row, else the oldest logged one. The table
     * is fixed so a crowded car park never allocates per AP per sweep. */
    slot = WD_SEEN_MAX;
    for(uint16_t i = 0; i < WD_SEEN_MAX; i++) {
        if(!wardrive->seen[i].used) {
            slot = (int32_t)i;
            break;
        }
    }
    if(slot == WD_SEEN_MAX) {
        slot = 0;
        for(uint16_t i = 1; i < WD_SEEN_MAX; i++) {
            if(wardrive->seen[i].last_log_tick < wardrive->seen[slot].last_log_tick) slot = i;
        }
        /* Past 128 distinct BSSIDs the evicted one may come back and be
         * counted twice: the counter stays a session estimate, never a promise. */
    }
    wardrive->unique_bssid++;

    memcpy(wardrive->seen[slot].mac, mac, 6);
    wardrive->seen[slot].used = true;
    wardrive->seen[slot].last_log_tick = now;
    *fresh = true;
    return true;
}

/* ------------------------------------------------------------------------- */
/* track                                                                     */
/* ------------------------------------------------------------------------- */

static void wd_track_push(WlanWardrive* wardrive, const FuriHalGpsFix* fix) {
    if(wardrive->trk_count >= WD_TRK_MAX) {
        uint16_t n = 0;
        for(uint16_t i = 0; i < wardrive->trk_count; i += 2) {
            wardrive->trk[n++] = wardrive->trk[i];
        }
        wardrive->trk_count = n;
        if(wardrive->trk_stride < WD_TRK_SAMPLE_MAX_MS) wardrive->trk_stride *= 2;
    }

    const int32_t lat_micro = (int32_t)(fix->latitude * 1000000.0);
    const int32_t lon_micro = (int32_t)(fix->longitude * 1000000.0);
    wardrive->trk[wardrive->trk_count].lat_micro = lat_micro;
    wardrive->trk[wardrive->trk_count].lon_micro = lon_micro;
    wardrive->trk[wardrive->trk_count].alt_dm = (int32_t)(fix->altitude_m * 10.0f);
    wardrive->trk[wardrive->trk_count].epoch = fix->utc_epoch;
    wardrive->trk_count++;

    wd_dist_add(wardrive, lat_micro, lon_micro);
}

static void wd_track_tick(WlanWardrive* wardrive, uint32_t now, bool have, FuriHalGpsFix* fix) {
    if(!have) return;
    if(wardrive->trk_last_tick &&
       (now - wardrive->trk_last_tick) < furi_ms_to_ticks(wardrive->trk_stride)) {
        return;
    }
    wardrive->trk_last_tick = now ? now : 1;
    wd_track_push(wardrive, fix);
}

/* ------------------------------------------------------------------------- */
/* CSV                                                                       */
/* ------------------------------------------------------------------------- */

static bool wd_csv_open(WlanWardrive* wardrive) {
    char path[WD_PATH_MAX];
    snprintf(path, sizeof(path), WLAN_WARDRIVE_DIR "/wardrive_%s.csv", wardrive->base);
    wardrive->csv = storage_file_alloc(wardrive->storage);
    if(!wardrive->csv) return false;
    if(!storage_file_open(wardrive->csv, path, FSAM_WRITE, FSOM_CREATE_ALWAYS)) {
        storage_file_free(wardrive->csv);
        wardrive->csv = NULL;
        return false;
    }

    const char* header =
        "WigleWifi-1.4,appRelease=WLAN-1.0,model=Cardputer,release=1.0,"
        "device=Cardputer,display=128x64,board=ESP32S3,brand=M5Stack\n"
        "MAC,SSID,AuthMode,FirstSeen,Channel,RSSI,CurrentLatitude,CurrentLongitude,"
        "AltitudeMeters,AccuracyMeters,Type\n";
    return wd_put(wardrive, wardrive->csv, header);
}

static void wd_csv_row(
    WlanWardrive* wardrive,
    const wifi_ap_record_t* record,
    const char* first_seen,
    const char* lat,
    const char* lon,
    const char* alt,
    uint32_t accuracy) {
    char mac[18];
    char ssid[33];
    wd_mac_str(mac, sizeof(mac), record->bssid);
    wd_csv_ssid(ssid, sizeof(ssid), record->ssid, sizeof(record->ssid));

    char line[WD_LINE_MAX];
    snprintf(
        line,
        sizeof(line),
        "%s,%s,%s,%s,%u,%d,%s,%s,%s,%lu,WIFI\n",
        mac,
        ssid,
        wd_auth_str(record->authmode),
        first_seen,
        (unsigned)record->primary,
        (int)record->rssi,
        lat,
        lon,
        alt,
        (unsigned long)accuracy);
    wd_put(wardrive, wardrive->csv, line);
}

/* ------------------------------------------------------------------------- */
/* GPX                                                                       */
/* ------------------------------------------------------------------------- */

static bool wd_gpx_open(WlanWardrive* wardrive) {
    char path[WD_PATH_MAX];
    snprintf(path, sizeof(path), WLAN_WARDRIVE_DIR "/wardrive_%s.gpx", wardrive->base);
    wardrive->gpx = storage_file_alloc(wardrive->storage);
    if(!wardrive->gpx) return false;
    if(!storage_file_open(wardrive->gpx, path, FSAM_WRITE, FSOM_CREATE_ALWAYS)) {
        storage_file_free(wardrive->gpx);
        wardrive->gpx = NULL;
        return false;
    }

    char iso[40];
    wd_fmt_iso(iso, sizeof(iso), &wardrive->start_dt);

    char head[192];
    snprintf(
        head,
        sizeof(head),
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<gpx version=\"1.1\" creator=\"WLAN App wardrive\" "
        "xmlns=\"http://www.topografix.com/GPX/1/1\">\n");
    if(!wd_put(wardrive, wardrive->gpx, head)) return false;
    snprintf(
        head,
        sizeof(head),
        "<metadata><name>wardrive_%s</name><time>%s</time></metadata>\n",
        wardrive->base,
        iso);
    return wd_put(wardrive, wardrive->gpx, head);
}

/* GPX 1.1 orders wpts before the trk, so each sighting is appended here as
 * it is logged and the track is flushed on stop. Only sightings that had a fix
 * become waypoints: a 0/0 waypoint would put a fake pin in the Gulf of Guinea. */
/* Each waypoint is written in pieces: one snprintf holding a 32-char SSID
 * escaped to 192 bytes would be unprovable against -Werror=format-truncation,
 * and the pieces keep the worker's stack small. */
static void wd_gpx_wpt(
    WlanWardrive* wardrive,
    const wifi_ap_record_t* record,
    const char* lat,
    const char* lon,
    const char* alt,
    const char* iso) {
    char ssid[WD_ESC_MAX];
    char desc[WD_ESC_MAX];
    char mac[18];
    char line[WD_LINE_MAX];

    wd_xml_escape(ssid, sizeof(ssid), (const char*)record->ssid);
    if(ssid[0] == '\0') {
        strncpy(ssid, "(hidden)", sizeof(ssid) - 1);
    }
    wd_mac_str(mac, sizeof(mac), record->bssid);
    snprintf(
        desc,
        sizeof(desc),
        "%s ch %u rssi %d",
        wd_auth_str(record->authmode),
        (unsigned)record->primary,
        (int)record->rssi);

    snprintf(
        line,
        sizeof(line),
        "<wpt lat=\"%s\" lon=\"%s\"><ele>%s</ele><time>%s</time><name>",
        lat,
        lon,
        alt,
        iso);
    if(!wd_put(wardrive, wardrive->gpx, line)) return;
    if(!wd_put(wardrive, wardrive->gpx, ssid)) return;
    if(!wd_put(wardrive, wardrive->gpx, " ")) return;
    if(!wd_put(wardrive, wardrive->gpx, mac)) return;
    if(!wd_put(wardrive, wardrive->gpx, "</name><desc>")) return;
    if(!wd_put(wardrive, wardrive->gpx, desc)) return;
    wd_put(wardrive, wardrive->gpx, "</desc></wpt>\n");
}

/* Howard Hinnant's civil-from-days, the inverse of the arithmetic in
 * furi_hal_gps.c. newlib-nano's gmtime() would drag the timezone in, and these
 * values are UTC by definition (the receiver's RMC date). */
static void wd_epoch_to_iso(char* out, size_t cap, uint32_t epoch) {
    const int64_t days = (int64_t)(epoch / 86400);
    const uint32_t sod = epoch % 86400;
    const int64_t z = days + 719468;
    const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const uint32_t doe = (uint32_t)(z - era * 146097);
    const uint32_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const int64_t y = (int64_t)yoe + era * 400;
    const uint32_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const uint32_t mp = (5 * doy + 2) / 153;
    const uint32_t day = doy - (153 * mp + 2) / 5 + 1;
    const uint32_t month = mp < 10 ? mp + 3 : mp - 9;
    const int64_t year = y + (month <= 2 ? 1 : 0);

    snprintf(
        out,
        cap,
        "%04lld-%02u-%02uT%02u:%02u:%02uZ",
        (long long)year,
        (unsigned)month,
        (unsigned)day,
        (unsigned)(sod / 3600),
        (unsigned)((sod % 3600) / 60),
        (unsigned)(sod % 60));
}

static void wd_trk_coords(char* out, size_t cap, const WdTrkPoint* point) {
    char lat[16];
    char lon[16];
    wd_fmt_coord(lat, sizeof(lat), (double)point->lat_micro / 1000000.0);
    wd_fmt_coord(lon, sizeof(lon), (double)point->lon_micro / 1000000.0);
    snprintf(out, cap, "lat=\"%s\" lon=\"%s\"", lat, lon);
}

static bool wd_gpx_close(WlanWardrive* wardrive) {
    if(!wardrive->gpx) return true;

    char line[WD_LINE_MAX];
    snprintf(line, sizeof(line), "<trk><name>wardrive_%s</name><trkseg>\n", wardrive->base);
    if(!wd_put(wardrive, wardrive->gpx, line)) return false;

    for(uint16_t i = 0; i < wardrive->trk_count; i++) {
        const WdTrkPoint* p = &wardrive->trk[i];
        char coords[64];
        char alt[16];
        wd_trk_coords(coords, sizeof(coords), p);
        wd_fmt_alt(alt, sizeof(alt), (float)p->alt_dm / 10.0f);
        if(p->epoch) {
            /* The fix carries Unix UTC from the receiver's RMC date. */
            char iso[40];
            wd_epoch_to_iso(iso, sizeof(iso), p->epoch);
            snprintf(
                line,
                sizeof(line),
                "<trkpt %s><ele>%s</ele><time>%s</time></trkpt>\n",
                coords,
                alt,
                iso);
        } else {
            snprintf(line, sizeof(line), "<trkpt %s><ele>%s</ele></trkpt>\n", coords, alt);
        }
        if(!wd_put(wardrive, wardrive->gpx, line)) return false;
    }

    return wd_put(wardrive, wardrive->gpx, "</trkseg></trk>\n</gpx>\n");
}

/* ------------------------------------------------------------------------- */
/* KML                                                                       */
/* ------------------------------------------------------------------------- */

static bool wd_kml_open(WlanWardrive* wardrive) {
    char path[WD_PATH_MAX];
    snprintf(path, sizeof(path), WLAN_WARDRIVE_DIR "/wardrive_%s.kml", wardrive->base);
    wardrive->kml = storage_file_alloc(wardrive->storage);
    if(!wardrive->kml) return false;
    if(!storage_file_open(wardrive->kml, path, FSAM_WRITE, FSOM_CREATE_ALWAYS)) {
        storage_file_free(wardrive->kml);
        wardrive->kml = NULL;
        return false;
    }

    char head[WD_LINE_MAX];
    snprintf(
        head,
        sizeof(head),
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<kml xmlns=\"http://www.opengis.net/kml/2.2\"><Document>"
        "<name>wardrive_%s</name>\n",
        wardrive->base);
    return wd_put(wardrive, wardrive->kml, head);
}

static void wd_kml_placemark(
    WlanWardrive* wardrive,
    const wifi_ap_record_t* record,
    const char* lat,
    const char* lon,
    const char* alt) {
    char ssid[WD_ESC_MAX];
    char desc[WD_ESC_MAX];
    char mac[18];
    char coords[64];

    wd_xml_escape(ssid, sizeof(ssid), (const char*)record->ssid);
    if(ssid[0] == '\0') {
        strncpy(ssid, "(hidden)", sizeof(ssid) - 1);
    }
    wd_mac_str(mac, sizeof(mac), record->bssid);
    snprintf(
        desc,
        sizeof(desc),
        "%s ch %u rssi %d",
        wd_auth_str(record->authmode),
        (unsigned)record->primary,
        (int)record->rssi);
    /* KML coordinates are lon,lat,alt — the reverse of GPX. */
    snprintf(coords, sizeof(coords), "%s,%s,%s", lon, lat, alt);

    if(!wd_put(wardrive, wardrive->kml, "<Placemark><name>")) return;
    if(!wd_put(wardrive, wardrive->kml, ssid)) return;
    if(!wd_put(wardrive, wardrive->kml, " ")) return;
    if(!wd_put(wardrive, wardrive->kml, mac)) return;
    if(!wd_put(wardrive, wardrive->kml, "</name><description>")) return;
    if(!wd_put(wardrive, wardrive->kml, desc)) return;
    if(!wd_put(wardrive, wardrive->kml, "</description><Point><coordinates>")) return;
    if(!wd_put(wardrive, wardrive->kml, coords)) return;
    wd_put(wardrive, wardrive->kml, "</coordinates></Point></Placemark>\n");
}

static bool wd_kml_close(WlanWardrive* wardrive) {
    if(!wardrive->kml) return true;

    if(!wd_put(
           wardrive,
           wardrive->kml,
           "<Placemark><name>track</name><LineString><tessellate>1</tessellate>"
           "<coordinates>")) {
        return false;
    }

    /* Written in chunks: 256 points at ~30 bytes each does not fit one
     * buffer, and the coordinates text node has no length limit. */
    for(uint16_t i = 0; i < wardrive->trk_count; i++) {
        const WdTrkPoint* p = &wardrive->trk[i];
        char lon[16];
        char lat[16];
        char alt[16];
        char chunk[64];
        wd_fmt_coord(lon, sizeof(lon), (double)p->lon_micro / 1000000.0);
        wd_fmt_coord(lat, sizeof(lat), (double)p->lat_micro / 1000000.0);
        wd_fmt_alt(alt, sizeof(alt), (float)p->alt_dm / 10.0f);
        snprintf(chunk, sizeof(chunk), "%s%s,%s,%s", i ? " " : "", lon, lat, alt);
        if(!wd_put(wardrive, wardrive->kml, chunk)) return false;
    }

    return wd_put(
        wardrive,
        wardrive->kml,
        "</coordinates></LineString></Placemark>\n</Document></kml>\n");
}

/* ------------------------------------------------------------------------- */
/* scan                                                                      */
/* ------------------------------------------------------------------------- */

static void wd_scan_once(WlanWardrive* wardrive, uint32_t now, bool have_fix, FuriHalGpsFix* fix) {
    wifi_ap_record_t* records = NULL;
    uint16_t count = 0;
    wlan_hal_scan(&records, &count, WD_SCAN_MAX);
    if(!records || count == 0) {
        if(records) free(records);
        return;
    }
    if(count > WD_SCAN_MAX) count = WD_SCAN_MAX;

    DateTime stamp;
    furi_hal_rtc_get_datetime(&stamp);
    wd_stamp(&stamp);

    char first_seen[24];
    char iso[40];
    wd_fmt_time(first_seen, sizeof(first_seen), &stamp);
    wd_fmt_iso(iso, sizeof(iso), &stamp);

    /* Without a fix the four position columns are 0: WiGLE takes those rows
     * but drops them from the map instead of pinning them at a guess, and the
     * GPX/KML only get waypoints from real fixes. */
    char lat[16] = "0";
    char lon[16] = "0";
    char alt[16] = "0";
    uint32_t accuracy = 0;
    if(have_fix) {
        wd_fmt_coord(lat, sizeof(lat), fix->latitude);
        wd_fmt_coord(lon, sizeof(lon), fix->longitude);
        wd_fmt_alt(alt, sizeof(alt), fix->altitude_m);
        accuracy = wd_accuracy_m(fix);
    }

    for(uint16_t i = 0; i < count; i++) {
        wifi_ap_record_t* record = &records[i];
        bool fresh = false;
        if(!wd_seen_accept(wardrive, record->bssid, now, &fresh)) continue;

        wd_csv_row(wardrive, record, first_seen, lat, lon, alt, accuracy);
        if(wardrive->fatal) break;
        wardrive->ap_rows++;
        if(record->rssi > wardrive->best_rssi) wardrive->best_rssi = record->rssi;

        if(have_fix) {
            wd_gpx_wpt(wardrive, record, lat, lon, alt, iso);
            wd_kml_placemark(wardrive, record, lat, lon, alt);
            if(wardrive->fatal) break;
        }
    }

    free(records);
}

/* ------------------------------------------------------------------------- */
/* summary                                                                   */
/* ------------------------------------------------------------------------- */

static void wd_write_summary(WlanWardrive* wardrive) {
    char path[WD_PATH_MAX];
    snprintf(path, sizeof(path), WLAN_WARDRIVE_DIR "/wardrive_%s.json", wardrive->base);

    File* file = storage_file_alloc(wardrive->storage);
    if(!file) return;
    if(!storage_file_open(file, path, FSAM_WRITE, FSOM_CREATE_ALWAYS)) {
        storage_file_free(file);
        return;
    }

    char start[24];
    char end[24];
    char iso[40];
    wd_fmt_time(start, sizeof(start), &wardrive->start_dt);
    wd_fmt_time(end, sizeof(end), &wardrive->end_dt);
    wd_fmt_iso(iso, sizeof(iso), &wardrive->end_dt);

    const int64_t metres_10 = wardrive->dist_cm / 10;
    const bool neg = metres_10 < 0;
    const int64_t abs_10 = neg ? -metres_10 : metres_10;

    char body[512];
    snprintf(
        body,
        sizeof(body),
        "{\n"
        "  \"start\": \"%s\",\n"
        "  \"end\": \"%s\",\n"
        "  \"end_utc\": \"%s\",\n"
        "  \"ap_rows\": %lu,\n"
        "  \"unique_bssid\": %lu,\n"
        "  \"distance_m\": \"%s%lld.%01lld\",\n"
        "  \"max_rssi\": %d,\n"
        "  \"satellites\": %u,\n"
        "  \"gps_unit\": %s,\n"
        "  \"files\": {\n"
        "    \"csv\": \"wardrive_%s.csv\",\n"
        "    \"gpx\": \"wardrive_%s.gpx\",\n"
        "    \"kml\": \"wardrive_%s.kml\"\n"
        "  }\n"
        "}\n",
        start,
        end,
        iso,
        (unsigned long)wardrive->ap_rows,
        (unsigned long)wardrive->unique_bssid,
        neg ? "-" : "",
        (long long)(abs_10 / 10),
        (long long)(abs_10 % 10),
        wardrive->ap_rows ? (int)wardrive->best_rssi : 0,
        (unsigned)wardrive->sats,
        wardrive->gps_unit ? "true" : "false",
        wardrive->base,
        wardrive->base,
        wardrive->base);

    /* The summary is the only file whose failure is not fatal: the CSV, GPX and
     * KML already hold the data. */
    if(storage_file_write(file, body, strlen(body)) != strlen(body)) {
        ESP_LOGW(TAG, "summary write failed");
    }
    storage_file_sync(file);
    storage_file_close(file);
    storage_file_free(file);
}

/* ------------------------------------------------------------------------- */
/* worker                                                                    */
/* ------------------------------------------------------------------------- */

static void wd_wait(WlanWardrive* wardrive, uint32_t ms) {
    for(uint32_t done = 0; done < ms && !wardrive->stop; done += 50) {
        furi_delay_ms(50);
    }
}

static int32_t wd_worker(void* context) {
    WlanWardrive* wardrive = context;
    uint32_t last_sync = 0;

    while(!wardrive->stop) {
        const uint32_t now = furi_get_tick();

        FuriHalGpsFix fix = {0};
        const bool have_fix = wd_read_fix(wardrive, &fix);
        wd_publish_fix(wardrive, have_fix, &fix);
        wd_track_tick(wardrive, now, have_fix, &fix);

        wd_scan_once(wardrive, now, have_fix, &fix);
        if(wardrive->fatal) break;

        if(!last_sync || (now - last_sync) >= furi_ms_to_ticks(WD_SYNC_MS)) {
            last_sync = now ? now : 1;
            /* Sync so a killed drive still leaves rows on the card. */
            if(wardrive->csv) storage_file_sync(wardrive->csv);
            if(wardrive->gpx) storage_file_sync(wardrive->gpx);
            if(wardrive->kml) storage_file_sync(wardrive->kml);
        }

        wd_wait(wardrive, WD_SCAN_INTERVAL_MS);
    }

    furi_mutex_acquire(wardrive->lock, FuriWaitForever);
    wardrive->running = false;
    furi_mutex_release(wardrive->lock);
    return 0;
}

/* ------------------------------------------------------------------------- */
/* session                                                                   */
/* ------------------------------------------------------------------------- */

WlanWardrive* wlan_wardrive_alloc(void) {
    WlanWardrive* wardrive = malloc(sizeof(WlanWardrive));
    if(!wardrive) return NULL;
    memset(wardrive, 0, sizeof(WlanWardrive));
    wardrive->lock = furi_mutex_alloc(FuriMutexTypeNormal);
    if(!wardrive->lock) {
        free(wardrive);
        return NULL;
    }
    return wardrive;
}

static bool wd_ensure_dir(Storage* storage) {
    /* storage_common_mkdir() is a single mkdir: a card formatted outside the
     * device may lack /ext/apps_data, so that level is created too. */
    FS_Error err = storage_common_mkdir(storage, WLAN_WARDRIVE_DIR);
    if(err == FSE_OK || err == FSE_EXIST) return true;
    storage_common_mkdir(storage, "/ext/apps_data");
    err = storage_common_mkdir(storage, WLAN_WARDRIVE_DIR);
    return err == FSE_OK || err == FSE_EXIST;
}

static void wd_files_close(WlanWardrive* wardrive) {
    if(wardrive->csv) {
        storage_file_sync(wardrive->csv);
        storage_file_close(wardrive->csv);
        storage_file_free(wardrive->csv);
        wardrive->csv = NULL;
    }
    if(wardrive->gpx) {
        storage_file_sync(wardrive->gpx);
        storage_file_close(wardrive->gpx);
        storage_file_free(wardrive->gpx);
        wardrive->gpx = NULL;
    }
    if(wardrive->kml) {
        storage_file_sync(wardrive->kml);
        storage_file_close(wardrive->kml);
        storage_file_free(wardrive->kml);
        wardrive->kml = NULL;
    }
    if(wardrive->storage) {
        furi_record_close(RECORD_STORAGE);
        wardrive->storage = NULL;
    }
}

bool wlan_wardrive_start(WlanWardrive* wardrive) {
    if(!wardrive) return false;
    if(wardrive->running) return true;

    for(uint16_t i = 0; i < WD_SEEN_MAX; i++) {
        wardrive->seen[i].used = false;
    }
    wardrive->ap_rows = 0;
    wardrive->unique_bssid = 0;
    wardrive->best_rssi = -128;
    wardrive->trk_count = 0;
    wardrive->trk_stride = WD_TRK_SAMPLE_MS;
    wardrive->trk_last_tick = 0;
    wardrive->have_last = false;
    wardrive->dist_cm = 0;
    wardrive->fix = false;
    wardrive->sats = 0;
    wardrive->latitude = 0.0;
    wardrive->longitude = 0.0;
    wardrive->error[0] = '\0';
    wardrive->fatal = false;
    wardrive->session_open = false;
    wardrive->gps_unit = false;

    wardrive->storage = furi_record_open(RECORD_STORAGE);
    if(storage_sd_status(wardrive->storage) != FSE_OK) {
        wd_set_error(wardrive, "insert SD");
        wd_files_close(wardrive);
        return false;
    }
    if(!wd_ensure_dir(wardrive->storage)) {
        wd_set_error(wardrive, "SD write failed");
        wd_files_close(wardrive);
        return false;
    }
    furi_hal_rtc_get_datetime(&wardrive->start_dt);
    wd_stamp(&wardrive->start_dt);
    snprintf(
        wardrive->base,
        sizeof(wardrive->base),
        "%04u%02u%02u_%02u%02u%02u",
        (unsigned)wardrive->start_dt.year,
        (unsigned)wardrive->start_dt.month,
        (unsigned)wardrive->start_dt.day,
        (unsigned)wardrive->start_dt.hour,
        (unsigned)wardrive->start_dt.minute,
        (unsigned)wardrive->start_dt.second);

    if(!wd_csv_open(wardrive)) {
        wd_set_error(wardrive, "SD write failed");
        wd_files_close(wardrive);
        return false;
    }
    if(!wd_gpx_open(wardrive)) {
        wd_set_error(wardrive, "SD write failed");
        wd_files_close(wardrive);
        return false;
    }
    if(!wd_kml_open(wardrive)) {
        wd_set_error(wardrive, "SD write failed");
        wd_files_close(wardrive);
        return false;
    }

    if(!wlan_hal_start()) {
        wd_set_error(wardrive, "WiFi failed");
        wd_files_close(wardrive);
        return false;
    }

    /* A receiver that cannot install its UART is absent, not broken: the session
     * keeps logging rows with no position and the screen says so. */
    wardrive->gps_unit = furi_hal_gps_init();

    wardrive->session_open = true;
    wardrive->stop = false;
    wardrive->running = true;
    wardrive->worker = furi_thread_alloc_ex("Wardrive", WD_WORKER_STACK, wd_worker, wardrive);
    if(!wardrive->worker) {
        wd_set_error(wardrive, "no RAM for worker");
        wardrive->running = false;
        wd_files_close(wardrive);
        wardrive->session_open = false;
        return false;
    }
    furi_thread_set_priority(wardrive->worker, WD_WORKER_PRIO);
    furi_thread_start(wardrive->worker);
    return true;
}

void wlan_wardrive_stop(WlanWardrive* wardrive) {
    if(!wardrive) return;

    if(wardrive->worker) {
        wardrive->stop = true;
        furi_thread_join(wardrive->worker);
        furi_thread_free(wardrive->worker);
        wardrive->worker = NULL;
    }

    furi_mutex_acquire(wardrive->lock, FuriWaitForever);
    wardrive->running = false;
    furi_mutex_release(wardrive->lock);

    const bool session = wardrive->session_open;
    if(session) {
        furi_hal_rtc_get_datetime(&wardrive->end_dt);
        wd_stamp(&wardrive->end_dt);
        /* Header + footer: the GPX/KML tails are what make a clean stop a file
         * a map app takes whole. */
        wd_gpx_close(wardrive);
        wd_kml_close(wardrive);
        wd_write_summary(wardrive);
    }

    wd_files_close(wardrive);
    if(wardrive->gps_unit) {
        furi_hal_gps_deinit();
        wardrive->gps_unit = false;
    }
    wardrive->session_open = false;
    wardrive->stop = false;
}

void wlan_wardrive_free(WlanWardrive* wardrive) {
    if(!wardrive) return;
    wlan_wardrive_stop(wardrive);
    furi_mutex_free(wardrive->lock);
    free(wardrive);
}

void wlan_wardrive_get_status(WlanWardrive* wardrive, WlanWardriveStatus* out) {
    if(!out) return;
    memset(out, 0, sizeof(*out));
    if(!wardrive) return;

    furi_mutex_acquire(wardrive->lock, FuriWaitForever);
    out->running = wardrive->running;
    out->gps_unit = wardrive->gps_unit;
    out->fix = wardrive->fix;
    out->sats = wardrive->sats;
    out->latitude = wardrive->latitude;
    out->longitude = wardrive->longitude;
    out->ap_rows = wardrive->ap_rows;
    out->unique_bssid = wardrive->unique_bssid;
    out->best_rssi = wardrive->ap_rows ? wardrive->best_rssi : 0;
    strncpy(out->file, wardrive->base, sizeof(out->file) - 1);
    out->file[sizeof(out->file) - 1] = '\0';
    strncpy(out->error, wardrive->error, sizeof(out->error) - 1);
    out->error[sizeof(out->error) - 1] = '\0';
    furi_mutex_release(wardrive->lock);
}
