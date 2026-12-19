/**
 * GPS -- receiver status screen.
 *
 * Reads the NMEA view model out of furi_hal_gps: fix state, satellites, HDOP,
 * altitude and both coordinates. The receiver is brought up on app entry and
 * released on exit; OK re-runs the bring-up, so a unit plugged in after the
 * screen opened is picked up without restarting the app.
 *
 * The screen is honest about what is fitted:
 *   starting...     receiver bring-up in progress (the 1 s NMEA probes)
 *   no GPS unit     init failed: nothing answered on the Cap LoRa or Grove
 *                   pins, with the reason row below saying where it looked
 *   receiver silent bytes arrive but no valid sentence yet
 *   waiting for fix receiver is decoding, no RMC with mode A yet
 *   fix locked      a checked RMC has produced coordinates
 */
#include <furi.h>
#include <furi_hal_gps.h>
#include <gui/gui.h>
#include <gui/view.h>
#include <gui/view_dispatcher.h>
#include <input/input.h>

#include <stdio.h>
#include <string.h>

#define GPS_TICK_MS 300

typedef struct {
    bool ready; /* the worker has published at least once */
    bool available; /* furi_hal_gps_init() returned true */
    bool present; /* a checked sentence was parsed */
    bool fix; /* the last snapshot carries coordinates */
    uint8_t sats;
    float hdop;
    float altitude;
    char lat[16];
    char lon[16];
    char reason[32];
} GpsModel;

typedef struct {
    Gui* gui;
    ViewDispatcher* dispatcher;
    View* view;
    FuriThread* worker;
    volatile bool stop;
    volatile bool retry;
} GpsApp;

/* Integer fixed point rather than %f: exact rounding of the last decimal
 * without depending on the nano float formatter. */
static void gps_fmt_coord(char* out, size_t len, double deg) {
    /* Micro-degrees: +-180.000000 fits in int32 with room to spare. */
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

static void gps_fmt_tenths(char* out, size_t len, float value) {
    int32_t tenths = (int32_t)(value * 10.0f + (value >= 0.0f ? 0.5f : -0.5f));
    const bool neg = tenths < 0;
    if(neg) tenths = -tenths;
    snprintf(out, len, "%s%ld.%01ld", neg ? "-" : "", (long)(tenths / 10), (long)(tenths % 10));
}

static void gps_draw(Canvas* canvas, void* model) {
    GpsModel* m = model;
    char line[24];
    char hdop[32];
    char altitude[32];

    canvas_clear(canvas);
    canvas_set_font(canvas, FontSecondary);

    canvas_draw_str(canvas, 1, 9, "GPS");
    if(m->present) {
        snprintf(line, sizeof(line), "%u sats", (unsigned)m->sats);
    } else {
        snprintf(line, sizeof(line), "-- sats");
    }
    canvas_draw_str_aligned(canvas, 127, 9, AlignRight, AlignBottom, line);
    canvas_draw_line(canvas, 0, 11, 127, 11);

    const char* state;
    if(!m->ready) {
        state = "starting...";
    } else if(!m->available) {
        state = "no GPS unit";
    } else if(!m->present) {
        state = "receiver silent";
    } else if(!m->fix) {
        state = "waiting for fix";
    } else {
        state = "fix locked";
    }
    canvas_draw_str(canvas, 1, 21, state);

    if(m->ready && !m->available) {
        /* No receiver answered on either UART: show the short reason the HAL
         * recorded instead of a blank coordinate block. */
        if(m->reason[0]) {
            canvas_draw_str(canvas, 1, 33, m->reason);
        }
        canvas_draw_str(canvas, 1, 45, "check module/cable");
        canvas_draw_str(canvas, 1, 58, "OK retry  BACK exit");
        return;
    }

    if(m->fix) {
        snprintf(line, sizeof(line), "lat %s", m->lat);
        canvas_draw_str(canvas, 1, 30, line);
        snprintf(line, sizeof(line), "lon %s", m->lon);
        canvas_draw_str(canvas, 1, 39, line);
        gps_fmt_tenths(hdop, sizeof(hdop), m->hdop);
        gps_fmt_tenths(altitude, sizeof(altitude), m->altitude);
        snprintf(line, sizeof(line), "hd %.3s  a %.4s", hdop, altitude);
        canvas_draw_str(canvas, 1, 48, line);
    } else {
        canvas_draw_str(canvas, 1, 30, "lat --");
        canvas_draw_str(canvas, 1, 39, "lon --");
        canvas_draw_str(canvas, 1, 48, "hdop -- alt -- m");
    }

    canvas_draw_str(canvas, 1, 58, "OK retry  BACK exit");
}

/* Bring-up, then one model publish per tick. A retry tears the receiver down
 * and probes again, which is how a unit attached after launch is found. */
static int32_t gps_worker(void* context) {
    GpsApp* app = context;
    bool available = furi_hal_gps_init();

    while(!app->stop) {
        if(app->retry) {
            app->retry = false;
            furi_hal_gps_deinit();
            available = furi_hal_gps_init();
        }

        GpsModel next;
        memset(&next, 0, sizeof(next));
        next.ready = true;
        next.available = available;
        next.present = furi_hal_gps_is_present();
        if(!available) {
            snprintf(next.reason, sizeof(next.reason), "%s", furi_hal_gps_error());
        }

        FuriHalGpsFix fix;
        const bool valid = furi_hal_gps_get_fix(&fix);
        if(valid) {
            /* A GGA with a fix quality marks the snapshot valid before RMC has
             * carried coordinates; those rows show 0.000000 until it does. */
            next.fix = true;
            next.sats = fix.satellites;
            next.hdop = fix.hdop;
            next.altitude = fix.altitude_m;
            gps_fmt_coord(next.lat, sizeof(next.lat), fix.latitude);
            gps_fmt_coord(next.lon, sizeof(next.lon), fix.longitude);
        }

        with_view_model(
            app->view,
            GpsModel* m,
            { *m = next; },
            true);
        furi_delay_ms(GPS_TICK_MS);
    }

    furi_hal_gps_deinit();
    return 0;
}

static bool gps_input(InputEvent* event, void* context) {
    GpsApp* app = context;

    if(event->type == InputTypeShort && event->key == InputKeyOk) {
        app->retry = true;
        return true;
    }
    if((event->type == InputTypeShort || event->type == InputTypeLong) &&
       event->key == InputKeyBack) {
        app->stop = true;
        view_dispatcher_stop(app->dispatcher);
        return true;
    }
    return false;
}

int32_t gps_app(void* p) {
    UNUSED(p);

    GpsApp* app = malloc(sizeof(GpsApp));
    if(!app) return -1;
    memset(app, 0, sizeof(GpsApp));

    app->gui = furi_record_open(RECORD_GUI);

    app->view = view_alloc();
    view_allocate_model(app->view, ViewModelTypeLocking, sizeof(GpsModel));
    view_set_context(app->view, app);
    view_set_draw_callback(app->view, gps_draw);
    view_set_input_callback(app->view, gps_input);

    app->dispatcher = view_dispatcher_alloc();
    view_dispatcher_attach_to_gui(app->dispatcher, app->gui, ViewDispatcherTypeFullscreen);
    view_dispatcher_add_view(app->dispatcher, 0, app->view);
    view_dispatcher_switch_to_view(app->dispatcher, 0);

    with_view_model(
        app->view,
        GpsModel* m,
        { memset(m, 0, sizeof(GpsModel)); },
        true);

    /* 3 KB: the worker only formats and copies the fix; the receiver itself
     * owns its own 3.5 KB thread. */
    app->worker = furi_thread_alloc();
    furi_thread_set_name(app->worker, "Gps");
    furi_thread_set_stack_size(app->worker, 3 * 1024);
    furi_thread_set_callback(app->worker, gps_worker);
    furi_thread_set_context(app->worker, app);
    furi_thread_start(app->worker);

    view_dispatcher_run(app->dispatcher);

    app->stop = true;
    furi_thread_join(app->worker);
    furi_thread_free(app->worker);

    view_dispatcher_remove_view(app->dispatcher, 0);
    view_free(app->view);
    view_dispatcher_free(app->dispatcher);
    furi_record_close(RECORD_GUI);
    free(app);
    return 0;
}
