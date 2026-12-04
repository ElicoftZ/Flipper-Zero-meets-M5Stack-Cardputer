#include "wardriving_i.h"

#include <furi_hal_subghz.h>
#include <subghz/devices/registry.h>
#include <subghz/devices/cc1101_int/cc1101_int_interconnect.h>

#include <stdio.h>
#include <string.h>

#define TAG "WardrivingSubGhz"

#define WD_SG_INTERVAL_MS 140
#define WD_SG_HIT_DBM (-78.0f)
#define WD_SG_HIT_GAP_MS 1500

static const uint32_t wd_sg_freqs[WD_SG_FREQ_COUNT] = {
    315000000,
    433920000,
    868350000,
    915000000,
};

bool wd_radio_sg_present(void) {
    /* furi_hal_subghz_is_connected() probes the SPI bus for a real CC1101.
     * The internal registry entry exists even without hardware and its
     * interconnect begin() is NULL, so a registry walk would always look
     * "present"; the HAL probe is the authoritative answer. */
    return furi_hal_subghz_is_connected();
}

bool wd_radio_sg_start(WardrivingApp* app) {
    if(app->sg_up) return true;
    if(!furi_hal_subghz_is_connected()) return false; /* no module: not an error */

    /* subghz_devices_init() furi_checks that the registry is not already
     * valid, so only claim it when we are the first user this boot. */
    if(!subghz_device_registry_is_valid()) {
        subghz_devices_init();
        app->sg_owned = true;
    }

    const SubGhzDevice* dev = subghz_devices_get_by_name(SUBGHZ_DEVICE_CC1101_INT_NAME);
    if(!dev) {
        if(app->sg_owned) {
            subghz_devices_deinit();
            app->sg_owned = false;
        }
        return false;
    }

    /* The internal device has begin == NULL: subghz_devices_begin() always
     * returns false for it, which is what made a present radio look absent.
     * The Sub-GHz app itself never calls begin() on the internal device; it
     * checks furi_hal_subghz_is_connected() and then drives the radio. */
    app->sg = dev;
    subghz_devices_reset(dev);
    subghz_devices_idle(dev);
    subghz_devices_load_preset(dev, FuriHalSubGhzPresetOok650Async, NULL);

    app->sg_idx = 0;
    app->sg_tick = 0;
    memset(app->sg_hit_valid, 0, sizeof(app->sg_hit_valid));
    memset(app->sg_last_hit, 0, sizeof(app->sg_last_hit));
    app->sg_up = true;
    return true;
}

void wd_radio_sg_stop(WardrivingApp* app) {
    if(app->sg) {
        subghz_devices_idle(app->sg);
        app->sg = NULL;
    }
    app->sg_up = false;

    if(app->sg_owned) {
        if(subghz_device_registry_is_valid()) subghz_devices_deinit();
        app->sg_owned = false;
    }
}

static void wd_sg_step(WardrivingApp* app) {
    uint32_t idx = app->sg_idx;
    uint32_t freq = wd_sg_freqs[idx];
    app->sg_idx = (uint8_t)((idx + 1) % WD_SG_FREQ_COUNT);

    subghz_devices_set_frequency(app->sg, freq);
    subghz_devices_set_rx(app->sg);
    furi_delay_us(3000);
    float rssi = subghz_devices_get_rssi(app->sg);
    subghz_devices_idle(app->sg);

    app->sg_freq = freq;
    app->sg_rssi = (int)rssi;

    uint32_t now = furi_get_tick();
    if(rssi > WD_SG_HIT_DBM) {
        if(!app->sg_hit_valid[idx] || (now - app->sg_last_hit[idx]) >= WD_SG_HIT_GAP_MS) {
            app->sg_hit_valid[idx] = true;
            app->sg_last_hit[idx] = now;
            char ts[24];
            wd_time(ts, sizeof(ts));
            char line[64];
            snprintf(line, sizeof(line), "%s,%lu,%d\n", ts, (unsigned long)freq, (int)rssi);
            wd_csv_sg(app, line);
            app->sg_count++;
        }
    }
}

void wd_radio_sg_tick(WardrivingApp* app, uint32_t now) {
    if(!app->sg_up || !app->sg) return;
    if(app->sg_tick != 0 && (now - app->sg_tick) < WD_SG_INTERVAL_MS) return;
    app->sg_tick = now ? now : 1;
    wd_sg_step(app);
}
