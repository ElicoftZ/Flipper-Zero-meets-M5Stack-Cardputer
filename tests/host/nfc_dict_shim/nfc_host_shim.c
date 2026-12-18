/* Host-build implementation of the NFC scene-layer shim.
 *
 * Everything the real firmware units call that is *not* the subject of this test
 * lives here.  The parts that matter for ownership -- nfc_poller, KeysDict,
 * Stream, the CUID bitmap and FuriString -- go through the tracker, so a second
 * free or a use after free is reported with the pointer and both call sites in
 * real firmware file:line form.
 *
 * The scene manager and the view dispatcher are faithful in the one way that
 * matters here: custom events are *queued* by the worker and drained by the GUI
 * thread, and a scene transition runs on_exit(current) then on_enter(next).
 */
#define HST_STUB_IMPL
#include "nfc_host_shim.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ─────────────────────────────── tracker ─────────────────────────────── */

#define HST_SLOT_MAX 512

typedef struct {
    void* ptr;
    HstObjKind kind;
    bool live;
    const char* what;
    const char* alloc_file;
    int alloc_line;
    const char* free_file;
    int free_line;
    size_t bytes;
} HstSlot;

static HstSlot g_slots[HST_SLOT_MAX];
static int g_slot_count = 0;
static int g_baseline_slots = 0;
static int g_failures = 0;
static int g_hard_faults = 0;
static int g_alloc_count[HstObjKindCount];
static int g_free_count[HstObjKindCount];

int hst_hard_fault_count(void) {
    return g_hard_faults;
}

void hst_mark_baseline(void) {
    g_baseline_slots = g_slot_count;
}

int hst_live_since_baseline(HstObjKind kind) {
    int n = 0;
    for(int i = g_baseline_slots; i < g_slot_count; i++) {
        if(g_slots[i].kind == kind && g_slots[i].live) n++;
    }
    return n;
}

static const char* g_current_phase = "setup";

void hst_phase(const char* phase) {
    g_current_phase = phase;
    printf("\n--- %s\n", phase);
}

int hst_failure_count(void) {
    return g_failures;
}

int hst_alloc_count(HstObjKind kind) {
    return g_alloc_count[kind];
}

int hst_free_count(HstObjKind kind) {
    return g_free_count[kind];
}

const char* hst_kind_name(HstObjKind kind) {
    switch(kind) {
    case HstObjPoller: return "nfc_poller";
    case HstObjDict: return "KeysDict";
    case HstObjStream: return "Stream";
    case HstObjString: return "FuriString";
    case HstObjBlock: return "malloc";
    default: return "?";
    }
}

static void hst_fail(const char* kind, const char* fmt, va_list args) {
    g_failures++;
    printf("FAIL [%s] ", kind);
    vprintf(fmt, args);
    printf("\n");
}

static void hst_failf(const char* kind, const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    hst_fail(kind, fmt, args);
    va_end(args);
}

static HstSlot* hst_find(const void* ptr) {
    for(int i = 0; i < g_slot_count; i++) {
        if(g_slots[i].ptr == ptr) return &g_slots[i];
    }
    return NULL;
}

void* hst_alloc(size_t bytes, HstObjKind kind, const char* what, const char* file, int line) {
    if(bytes == 0) bytes = 1;
    void* ptr = malloc(bytes);
    if(!ptr) {
        hst_failf("out-of-memory", "%s: malloc(%zu) returned NULL", what, bytes);
        return NULL;
    }
    memset(ptr, 0, bytes);

    g_alloc_count[kind]++;

    /* malloc() reuses a freed block, so a new allocation can land on the very
     * address a dead slot still remembers.  Recycle that slot: otherwise the
     * tracker would report a use-after-free on a pointer that is live again. */
    HstSlot* slot = hst_find(ptr);
    if(slot) {
        if(slot->live) {
            hst_failf(
                "tracker",
                "%s at %s:%d: malloc returned %p, which is still live",
                what,
                file,
                line,
                ptr);
            return ptr;
        }
        slot->kind = kind;
        slot->live = true;
        slot->what = what;
        slot->alloc_file = file;
        slot->alloc_line = line;
        slot->free_file = NULL;
        slot->free_line = 0;
        slot->bytes = bytes;
        return ptr;
    }

    if(g_slot_count >= HST_SLOT_MAX) {
        hst_failf("tracker", "%s: tracker table full", what);
        return ptr;
    }
    slot = &g_slots[g_slot_count++];
    slot->ptr = ptr;
    slot->kind = kind;
    slot->live = true;
    slot->what = what;
    slot->alloc_file = file;
    slot->alloc_line = line;
    slot->free_file = NULL;
    slot->free_line = 0;
    slot->bytes = bytes;
    return ptr;
}

void* hst_use(void* ptr, const char* what, const char* file, int line) {
    HstSlot* slot = hst_find(ptr);
    if(ptr == NULL) {
        hst_failf("null", "%s at %s:%d: NULL pointer", what, file, line);
        return ptr;
    }
    if(!slot) {
        hst_failf(
            "untracked", "%s at %s:%d: %p is not a tracked object", what, file, line, ptr);
        return ptr;
    }
    if(!slot->live) {
        g_hard_faults++;
        hst_failf(
            "use-after-free",
            "%s at %s:%d used %p, which was already freed at %s:%d",
            what,
            file,
            line,
            ptr,
            slot->free_file ? slot->free_file : "?",
            slot->free_line);
    }
    return ptr;
}

void hst_free(void* ptr, const char* what, const char* file, int line) {
    if(ptr == NULL) {
        /* free(NULL) is legal C, but the firmware paths under test never rely
         * on it; record it so an unexpected NULL free is visible. */
        printf("  note: %s at %s:%d: free(NULL)\n", what, file, line);
        return;
    }
    HstSlot* slot = hst_find(ptr);
    if(!slot) {
        g_hard_faults++;
        hst_failf(
            "untracked", "%s at %s:%d: %p was never allocated by the firmware", what, file, line, ptr);
        return;
    }
    if(!slot->live) {
        g_hard_faults++;
        hst_failf(
            "double-free",
            "%s at %s:%d: %p (allocated at %s:%d as %s) was already freed at %s:%d",
            what,
            file,
            line,
            ptr,
            slot->alloc_file ? slot->alloc_file : "?",
            slot->alloc_line,
            hst_kind_name(slot->kind),
            slot->free_file ? slot->free_file : "?",
            slot->free_line);
        return;
    }
    slot->live = false;
    slot->free_file = file;
    slot->free_line = line;
    g_free_count[slot->kind]++;
    free(ptr);
}

bool hst_is_live(const void* ptr) {
    HstSlot* slot = hst_find(ptr);
    return slot && slot->live;
}

int hst_live_count(HstObjKind kind) {
    int n = 0;
    for(int i = 0; i < g_slot_count; i++) {
        if(g_slots[i].kind == kind && g_slots[i].live) n++;
    }
    return n;
}

void hst_report_leaks(void) {
    int leaks = 0;
    for(int i = g_baseline_slots; i < g_slot_count; i++) {
        if(!g_slots[i].live) continue;
        if(g_slots[i].kind == HstObjString) continue;
        leaks++;
        printf(
            "LEAK [%s] %p, %zu bytes, allocated at %s:%d (%s)\n",
            hst_kind_name(g_slots[i].kind),
            g_slots[i].ptr,
            g_slots[i].bytes,
            g_slots[i].alloc_file ? g_slots[i].alloc_file : "?",
            g_slots[i].alloc_line,
            g_slots[i].what);
    }
    if(leaks == 0) printf("  no leaked poller/dict/stream/bitmap\n");
}

void hst_check_failed(const char* expr, const char* file, int line) {
    hst_failf("furi_check", "%s at %s:%d", expr, file, line);
}

void hst_test_fail(const char* msg, const char* file, int line) {
    hst_failf("assert", "%s (%s:%d)", msg, file, line);
}

void hst_log(char level, const char* tag, const char* fmt, ...) {
    if(level == 'E' || level == 'W') {
        va_list args;
        va_start(args, fmt);
        printf("  log %c/%s: ", level, tag);
        vprintf(fmt, args);
        printf("\n");
        va_end(args);
    }
}

/* ───────────────────────────── FuriString ────────────────────────────── */

struct FuriString {
    char text[192];
    size_t len;
};

FuriString* hst_string_alloc(const char* file, int line) {
    return hst_alloc(sizeof(FuriString), HstObjString, "furi_string_alloc", file, line);
}

FuriString* hst_string_alloc_printf(const char* file, int line, const char* fmt, ...) {
    FuriString* str = hst_string_alloc(file, line);
    va_list args;
    va_start(args, fmt);
    vsnprintf(str->text, sizeof(str->text), fmt, args);
    va_end(args);
    str->len = strlen(str->text);
    return str;
}

void hst_string_free(FuriString* str, const char* file, int line) {
    hst_free(str, "furi_string_free", file, line);
}

void furi_string_reset(FuriString* str) {
    if(!hst_is_live(str)) return;
    str->text[0] = '\0';
    str->len = 0;
}

void furi_string_set_str(FuriString* str, const char* text) {
    if(!hst_is_live(str)) return;
    snprintf(str->text, sizeof(str->text), "%s", text ? text : "");
    str->len = strlen(str->text);
}

void furi_string_set(FuriString* str, const char* text) {
    furi_string_set_str(str, text);
}

void furi_string_set_n(FuriString* str, FuriString* other, size_t start, size_t size) {
    if(!hst_is_live(str) || !hst_is_live(other)) return;
    size_t n = strlen(other->text);
    if(start > n) start = n;
    if(size > n - start) size = n - start;
    memcpy(str->text, other->text + start, size);
    str->text[size] = '\0';
    str->len = size;
}

void furi_string_cat_printf(FuriString* str, const char* fmt, ...) {
    if(!hst_is_live(str)) return;
    size_t used = strlen(str->text);
    va_list args;
    va_start(args, fmt);
    vsnprintf(str->text + used, sizeof(str->text) - used, fmt, args);
    va_end(args);
    str->len = strlen(str->text);
}

void furi_string_cat_str(FuriString* str, const char* text) {
    if(!hst_is_live(str)) return;
    size_t used = strlen(str->text);
    snprintf(str->text + used, sizeof(str->text) - used, "%s", text ? text : "");
    str->len = strlen(str->text);
}

void furi_string_printf(FuriString* str, const char* fmt, ...) {
    if(!hst_is_live(str)) return;
    va_list args;
    va_start(args, fmt);
    vsnprintf(str->text, sizeof(str->text), fmt, args);
    va_end(args);
    str->len = strlen(str->text);
}

const char* furi_string_get_cstr(FuriString* str) {
    return hst_is_live(str) ? str->text : "";
}

size_t furi_string_size(FuriString* str) {
    return hst_is_live(str) ? str->len : 0;
}

void furi_string_replace(FuriString* str, const char* what, const char* with) {
    if(!hst_is_live(str) || !what || !with) return;
    size_t what_len = strlen(what);
    if(what_len == 0) return;
    char* hit = strstr(str->text, what);
    if(!hit) return;
    char tail[192];
    snprintf(tail, sizeof(tail), "%s", hit + what_len);
    *hit = '\0';
    snprintf(str->text + strlen(str->text), sizeof(str->text) - strlen(str->text), "%s%s", with, tail);
    str->len = strlen(str->text);
}

void furi_string_left(FuriString* str, size_t len) {
    if(!hst_is_live(str)) return;
    if(len < str->len) {
        str->text[len] = '\0';
        str->len = len;
    }
}

bool furi_string_end_with(FuriString* str, const char* suffix) {
    if(!hst_is_live(str) || !suffix) return false;
    size_t a = strlen(str->text), b = strlen(suffix);
    return a >= b && strcmp(str->text + a - b, suffix) == 0;
}

char furi_string_get_char(FuriString* str, size_t pos) {
    if(!hst_is_live(str) || pos >= str->len) return '\0';
    return str->text[pos];
}

bool furi_string_equal(FuriString* a, FuriString* b) {
    if(!hst_is_live(a) || !hst_is_live(b)) return false;
    return strcmp(a->text, b->text) == 0;
}

/* ──────────────────────────── GUI modules ───────────────────────────── */

struct Widget {
    WidgetButtonCallback center;
    void* center_context;
};

struct Popup {
    int unused;
};

struct Submenu {
    int unused;
};

struct TextBox {
    int unused;
};

struct DictAttack {
    DictAttackCallback callback;
    void* context;
};

static uint32_t g_notification_count = 0;
static bool g_semi_success_seen = false;

/* Identity only: the firmware passes these to notification_message(). */
static const int s_sequence_success = 1;
static const int s_sequence_semi_success = 2;
static const int s_sequence_error = 3;
static const int s_sequence_single_vibro = 4;
static const int s_sequence_blink_start_yellow = 5;
static const int s_sequence_blink_start_cyan = 6;
static const int s_sequence_blink_stop = 7;

const void* sequence_success = &s_sequence_success;
const void* sequence_semi_success = &s_sequence_semi_success;
const void* sequence_error = &s_sequence_error;
const void* sequence_single_vibro = &s_sequence_single_vibro;
const void* sequence_blink_start_yellow = &s_sequence_blink_start_yellow;
const void* sequence_blink_start_cyan = &s_sequence_blink_start_cyan;
const void* sequence_blink_stop = &s_sequence_blink_stop;

void notification_message(NotificationApp* app, const void* sequence) {
    UNUSED(app);
    g_notification_count++;
    if(sequence == sequence_semi_success) g_semi_success_seen = true;
}

uint32_t hst_notification_count(void) {
    return g_notification_count;
}

/* ─────────────────────────── screen text ────────────────────────── */

/* The user report quotes the words on the screen ("no tag\nno ATQA\nput tag on
 * unit"), so the shim keeps the text the firmware just put on the widget or
 * popup.  widget_reset()/popup_reset() clear it, like the real objects. */

static char g_screen[HST_SCREEN_SIZE];

void hst_screen_clear(void) {
    g_screen[0] = '\0';
}

static void hst_screen_append(const char* text) {
    if(!text) return;
    size_t used = strlen(g_screen);
    if(used > 0 && used + 1 < HST_SCREEN_SIZE) {
        g_screen[used] = '\n';
        g_screen[used + 1] = '\0';
        used++;
    }
    if(used >= HST_SCREEN_SIZE - 1) return;
    size_t room = HST_SCREEN_SIZE - 1 - used;
    size_t n = strlen(text);
    if(n > room) n = room;
    memcpy(&g_screen[used], text, n);
    g_screen[used + n] = '\0';
}

const char* hst_screen_text(void) {
    return g_screen;
}

bool hst_screen_contains(const char* needle) {
    if(!needle) return false;
    return strstr(g_screen, needle) != NULL;
}

void widget_reset(Widget* widget) {
    if(!widget) return;
    widget->center = NULL;
    widget->center_context = NULL;
    hst_screen_clear();
}

void widget_add_string_element(
    Widget* widget,
    uint8_t x,
    uint8_t y,
    Align horizontal,
    Align vertical,
    Font font,
    const char* text) {
    UNUSED(widget);
    UNUSED(x);
    UNUSED(y);
    UNUSED(horizontal);
    UNUSED(vertical);
    UNUSED(font);
    hst_screen_append(text);
}

void widget_add_string_multiline_element(
    Widget* widget,
    uint8_t x,
    uint8_t y,
    Align horizontal,
    Align vertical,
    Font font,
    const char* text) {
    UNUSED(widget);
    UNUSED(x);
    UNUSED(y);
    UNUSED(horizontal);
    UNUSED(vertical);
    UNUSED(font);
    hst_screen_append(text);
}

void widget_add_button_element(
    Widget* widget,
    GuiButtonType type,
    const char* text,
    WidgetButtonCallback callback,
    void* context) {
    UNUSED(text);
    if(!widget) return;
    if(type == GuiButtonTypeCenter) {
        widget->center = callback;
        widget->center_context = context;
    }
}

void widget_add_text_scroll_element(
    Widget* widget,
    uint8_t x,
    uint8_t y,
    uint8_t w,
    uint8_t h,
    const char* text) {
    UNUSED(widget);
    UNUSED(x);
    UNUSED(y);
    UNUSED(w);
    UNUSED(h);
    UNUSED(text);
}

void popup_reset(Popup* popup) {
    UNUSED(popup);
    hst_screen_clear();
}

void popup_set_header(Popup* popup, const char* text, uint8_t x, uint8_t y, Align h, Align v) {
    UNUSED(popup);
    UNUSED(x);
    UNUSED(y);
    UNUSED(h);
    UNUSED(v);
    hst_screen_append(text);
}

void popup_set_text(Popup* popup, const char* text, uint8_t x, uint8_t y, Align h, Align v) {
    UNUSED(popup);
    UNUSED(x);
    UNUSED(y);
    UNUSED(h);
    UNUSED(v);
    hst_screen_append(text);
}

void popup_set_icon(Popup* popup, uint8_t x, uint8_t y, const void* icon) {
    UNUSED(popup);
    UNUSED(x);
    UNUSED(y);
    UNUSED(icon);
}

void submenu_add_item(
    Submenu* submenu,
    const char* label,
    uint32_t index,
    SubmenuItemCallback callback,
    void* context) {
    UNUSED(submenu);
    UNUSED(label);
    UNUSED(index);
    UNUSED(callback);
    UNUSED(context);
}

void submenu_change_item_label(Submenu* submenu, uint32_t index, const char* label) {
    UNUSED(submenu);
    UNUSED(index);
    UNUSED(label);
}

void text_box_set_font(TextBox* box, int font) {
    UNUSED(box);
    UNUSED(font);
}

void text_box_set_text(TextBox* box, const char* text) {
    UNUSED(box);
    UNUSED(text);
}

void text_box_reset(TextBox* box) {
    UNUSED(box);
}

/* ──────────────────────── scene manager + dispatcher ────────────────── */

#define HST_SCENE_NONE 0xFFFFFFFFu

struct SceneManager {
    void* app;
    uint32_t current;
    uint32_t previous;
    uint32_t state[NfcSceneCount];
    HstSceneOnEnter on_enter[NfcSceneCount];
    HstSceneOnEvent on_event[NfcSceneCount];
    HstSceneOnExit on_exit[NfcSceneCount];
    int depth;
};

SceneManager* hst_scene_manager_alloc(void* app) {
    SceneManager* manager = hst_alloc(sizeof(SceneManager), HstObjBlock, "scene_manager", __FILE__, __LINE__);
    manager->app = app;
    manager->current = HST_SCENE_NONE;
    manager->previous = HST_SCENE_NONE;
    for(int i = 0; i < NfcSceneCount; i++) manager->state[i] = 0;
    return manager;
}

void hst_scene_register(
    SceneManager* manager,
    uint32_t scene,
    HstSceneOnEnter on_enter,
    HstSceneOnEvent on_event,
    HstSceneOnExit on_exit) {
    if(scene >= NfcSceneCount) return;
    manager->on_enter[scene] = on_enter;
    manager->on_event[scene] = on_event;
    manager->on_exit[scene] = on_exit;
}

void hst_scene_switch_to(SceneManager* manager, uint32_t scene) {
    if(scene >= NfcSceneCount) {
        hst_failf("scene", "transition to unknown scene %u", scene);
        return;
    }
    if(manager->depth > 4) {
        hst_failf("scene", "scene transition recursion at scene %u", scene);
        return;
    }
    manager->depth++;

    uint32_t from = manager->current;
    if(from != HST_SCENE_NONE && manager->on_exit[from]) {
        printf("  scene %u -> %u: on_exit(%u)\n", from, scene, from);
        manager->on_exit[from](manager->app);
    }
    manager->previous = from;
    manager->current = scene;
    if(manager->on_enter[scene]) {
        printf("  scene %u -> %u: on_enter(%u)\n", from, scene, scene);
        manager->on_enter[scene](manager->app);
    }
    manager->depth--;
}

uint32_t hst_scene_current(SceneManager* manager) {
    return manager->current;
}

bool hst_scene_dispatch(SceneManager* manager, SceneManagerEvent event) {
    uint32_t scene = manager->current;
    if(scene == HST_SCENE_NONE) return false;
    if(!manager->on_event[scene]) return false;
    return manager->on_event[scene](manager->app, event);
}

uint32_t scene_manager_get_scene_state(SceneManager* manager, uint32_t scene) {
    return scene < NfcSceneCount ? manager->state[scene] : 0;
}

void scene_manager_set_scene_state(SceneManager* manager, uint32_t scene, uint32_t state) {
    if(scene < NfcSceneCount) manager->state[scene] = state;
}

void scene_manager_next_scene(SceneManager* manager, uint32_t next) {
    hst_scene_switch_to(manager, next);
}

bool scene_manager_search_and_switch_to_previous_scene(SceneManager* manager, uint32_t previous) {
    hst_scene_switch_to(manager, previous);
    return true;
}

bool scene_manager_search_and_switch_to_previous_scene_one_of(
    SceneManager* manager,
    const uint32_t* scenes,
    size_t count) {
    for(size_t i = 0; i < count; i++) {
        if(scenes[i] == manager->previous) {
            hst_scene_switch_to(manager, scenes[i]);
            return true;
        }
    }
    return false;
}

bool scene_manager_has_previous_scene(SceneManager* manager, uint32_t scene) {
    UNUSED(manager);
    UNUSED(scene);
    return false;
}

struct ViewDispatcher {
    uint32_t current;
    uint32_t queue[32];
    size_t head;
    size_t tail;
};

ViewDispatcher* hst_view_dispatcher_alloc(void) {
    ViewDispatcher* dispatcher =
        hst_alloc(sizeof(ViewDispatcher), HstObjBlock, "view_dispatcher", __FILE__, __LINE__);
    dispatcher->current = 0;
    dispatcher->head = 0;
    dispatcher->tail = 0;
    return dispatcher;
}

void view_dispatcher_send_custom_event(ViewDispatcher* dispatcher, uint32_t event) {
    if(!dispatcher) return;
    if((dispatcher->tail + 1) % COUNT_OF(dispatcher->queue) == dispatcher->head) {
        hst_failf("queue", "custom event queue full, event %u dropped", event);
        return;
    }
    dispatcher->queue[dispatcher->tail] = event;
    dispatcher->tail = (dispatcher->tail + 1) % COUNT_OF(dispatcher->queue);
}

void view_dispatcher_switch_to_view(ViewDispatcher* dispatcher, uint32_t view) {
    if(dispatcher) dispatcher->current = view;
}

uint32_t hst_view_current(ViewDispatcher* dispatcher) {
    return dispatcher ? dispatcher->current : 0;
}

size_t hst_event_queue_depth(ViewDispatcher* dispatcher) {
    if(!dispatcher) return 0;
    return (dispatcher->tail + COUNT_OF(dispatcher->queue) - dispatcher->head) % COUNT_OF(dispatcher->queue);
}

void hst_event_queue_clear(ViewDispatcher* dispatcher) {
    if(!dispatcher) return;
    dispatcher->head = 0;
    dispatcher->tail = 0;
}

size_t hst_view_dispatcher_pump(ViewDispatcher* dispatcher, SceneManager* manager) {
    size_t ran = 0;
    if(!dispatcher) return 0;
    while(dispatcher->head != dispatcher->tail) {
        uint32_t event = dispatcher->queue[dispatcher->head];
        dispatcher->head = (dispatcher->head + 1) % COUNT_OF(dispatcher->queue);
        SceneManagerEvent scene_event = {.type = SceneManagerEventTypeCustom, .event = event};
        hst_scene_dispatch(manager, scene_event);
        ran++;
    }
    return ran;
}

/* ──────────────────────────── NFC protocol ─────────────────────────── */

struct NfcDevice {
    NfcProtocol protocol;
    MfClassicData data;
    bool has_data;
    bool data_from_poller;
};

NfcDevice* hst_nfc_device_alloc(void) {
    return hst_alloc(sizeof(NfcDevice), HstObjBlock, "nfc_device", __FILE__, __LINE__);
}

const void* nfc_device_get_data(const NfcDevice* device, NfcProtocol protocol) {
    if(!device || device->protocol != protocol || !device->has_data) return NULL;
    return &device->data;
}

bool nfc_device_set_data(NfcDevice* device, NfcProtocol protocol, const void* data) {
    if(!device || !data) return false;
    device->protocol = protocol;
    memcpy(&device->data, data, sizeof(MfClassicData));
    device->has_data = true;
    return true;
}

static const uint8_t g_uid[4] = {0x11, 0x22, 0x33, 0x44};

const uint8_t* nfc_device_get_uid(const NfcDevice* device, size_t* uid_len) {
    UNUSED(device);
    if(uid_len) *uid_len = sizeof(g_uid);
    return g_uid;
}

NfcProtocol nfc_device_get_protocol(const NfcDevice* device) {
    return device ? device->protocol : NfcProtocolInvalid;
}

const char* nfc_device_get_name(const NfcDevice* device, NfcDeviceNameType type) {
    UNUSED(device);
    UNUSED(type);
    return "MIFARE Classic";
}

/* ─────────────────────── MIFARE Classic helpers ─────────────────────── */

static bool g_card_read = false;
static uint8_t g_total_sectors = 16;

uint8_t mf_classic_get_total_sectors_num(MfClassicType type) {
    switch(type) {
    case MfClassicTypeMini: return 5;
    case MfClassicType1k: return 16;
    case MfClassicType4k: return 40;
    default: return 0;
    }
}

uint8_t mf_classic_get_sector_trailer_num_by_sector(uint8_t sector) {
    return sector < 32 ? (uint8_t)(sector * 4 + 3) : (uint8_t)(128 + (sector - 32) * 16 + 15);
}

bool mf_classic_is_block_read(const MfClassicData* data, uint8_t block_num) {
    UNUSED(data);
    UNUSED(block_num);
    return true;
}

bool mf_classic_is_card_read(const MfClassicData* data) {
    UNUSED(data);
    return g_card_read;
}

void mf_classic_get_read_sectors_and_keys(
    const MfClassicData* data,
    uint8_t* sectors_read,
    uint8_t* keys_found) {
    UNUSED(data);
    if(sectors_read) *sectors_read = g_card_read ? g_total_sectors : 0;
    if(keys_found) *keys_found = g_card_read ? (uint8_t)(g_total_sectors * 2) : 0;
}

bool iso14443_3a_is_equal(const Iso14443_3aData* a, const Iso14443_3aData* b) {
    return a == b;
}

void mf_classic_key_cache_reset(MfClassicKeyCache* cache) {
    UNUSED(cache);
}

static bool g_key_cache_present = false;
static bool g_key_cache_issued = false;

bool mf_classic_key_cache_load(MfClassicKeyCache* cache, const uint8_t* uid, size_t uid_len) {
    UNUSED(cache);
    UNUSED(uid);
    UNUSED(uid_len);
    g_key_cache_issued = false;
    return g_key_cache_present;
}

bool mf_classic_key_cache_get_next_key(
    MfClassicKeyCache* cache,
    uint8_t* sector_num,
    MfClassicKey* key,
    MfClassicKeyType* key_type) {
    UNUSED(cache);
    UNUSED(key);
    if(g_key_cache_issued) return false;
    g_key_cache_issued = true;
    if(sector_num) *sector_num = 0;
    if(key_type) *key_type = MfClassicKeyTypeA;
    return true;
}

void mf_classic_key_cache_save(MfClassicKeyCache* cache, const void* data) {
    UNUSED(cache);
    UNUSED(data);
}

void hst_set_card_read(bool read) {
    g_card_read = read;
}

void hst_set_key_cache(bool present) {
    g_key_cache_present = present;
}

/* ──────────────────────── poller (tracked) ─────────────────────────── */

typedef enum {
    HstSessionIdle,
    HstSessionActive,
} HstSession;

struct NfcPoller {
    int id;
    Nfc* nfc;
    NfcProtocol protocol;
    NfcGenericCallback callback;
    void* context;
    HstSession session;
    bool worker_running;
    MfClassicData* data;
};

static int g_poller_id = 0;NfcPoller* hst_poller_alloc(Nfc* nfc, NfcProtocol protocol, const char* file, int line) {
    NfcPoller* poller =
        hst_alloc(sizeof(NfcPoller), HstObjPoller, "nfc_poller_alloc", file, line);
    poller->id = ++g_poller_id;
    poller->nfc = nfc;
    poller->protocol = protocol;
    poller->session = HstSessionIdle;
    poller->worker_running = false;
    poller->data = calloc(1, sizeof(MfClassicData));
    poller->data->type = MfClassicType1k;
    printf("  nfc_poller_alloc -> poller#%d %p at %s:%d\n", poller->id, (void*)poller, file, line);
    return poller;
}

void hst_poller_start(
    NfcPoller* poller,
    NfcGenericCallback callback,
    void* context,
    const char* file,
    int line) {
    if(poller == NULL) {
        hst_failf("null", "nfc_poller_start(NULL) at %s:%d", file, line);
        return;
    }
    if(!hst_is_live(poller)) {
        hst_use(poller, "nfc_poller_start", file, line);
        return;
    }
    if(poller->session != HstSessionIdle) {
        hst_failf(
            "poller-active",
            "nfc_poller_start(poller#%d %p) at %s:%d while the session is not Idle "
            "(the real nfc_poller_start trips furi_check(session_state == Idle), nfc_poller.c:136)",
            poller->id,
            (void*)poller,
            file,
            line);
        return;
    }
    poller->callback = callback;
    poller->context = context;
    poller->session = HstSessionActive;
    poller->worker_running = true;
    printf("  nfc_poller_start  -> poller#%d %p at %s:%d\n", poller->id, (void*)poller, file, line);
}

void hst_poller_stop(NfcPoller* poller, const char* file, int line) {
    if(poller == NULL) {
        hst_failf("null", "nfc_poller_stop(NULL) at %s:%d", file, line);
        return;
    }
    if(!hst_is_live(poller)) {
        hst_use(poller, "nfc_poller_stop", file, line);
        return;
    }
    printf("  nfc_poller_stop   -> poller#%d %p at %s:%d\n", poller->id, (void*)poller, file, line);
    poller->session = HstSessionIdle;
    poller->worker_running = false;
}

void hst_poller_free(NfcPoller* poller, const char* file, int line) {
    if(poller == NULL) {
        hst_failf("null", "nfc_poller_free(NULL) at %s:%d", file, line);
        return;
    }
    if(!hst_is_live(poller)) {
        hst_use(poller, "nfc_poller_free", file, line);
        return;
    }
    if(poller->worker_running) {
        hst_failf(
            "poller-live-worker",
            "nfc_poller_free(poller#%d %p) at %s:%d while the NFC worker is still running: "
            "nfc_poller_free() does not call nfc_stop(), so the worker keeps invoking the "
            "protocol callback with freed state",
            poller->id,
            (void*)poller,
            file,
            line);
    }
    printf(
        "  nfc_poller_free   -> poller#%d %p at %s:%d\n", poller->id, (void*)poller, file, line);
    free(poller->data);
    hst_free(poller, "nfc_poller_free", file, line);
}

const MfClassicData* hst_poller_get_data(NfcPoller* poller, const char* file, int line) {
    if(poller == NULL) {
        hst_failf("null", "nfc_poller_get_data(NULL) at %s:%d", file, line);
        return NULL;
    }
    if(!hst_is_live(poller)) {
        hst_use(poller, "nfc_poller_get_data", file, line);
        return NULL;
    }
    return poller->data;
}

bool hst_poller_deliver(NfcPoller* poller, MfClassicPollerEvent* event) {
    if(!poller || !hst_is_live(poller) || !poller->worker_running) {
        hst_failf("worker", "poller event %d delivered to a poller that is not running", event->type);
        return true;
    }
    NfcGenericEvent generic = {
        .protocol = NfcProtocolMfClassic,
        .instance = poller->nfc,
        .event_data = event,
    };
    printf("  worker event %d -> poller#%d\n", event->type, poller->id);
    NfcCommand command = poller->callback(generic, poller->context);
    if(command == NfcCommandStop) {
        poller->worker_running = false;
        printf("  worker thread exits (callback returned NfcCommandStop), poller#%d\n", poller->id);
        return true;
    }
    return false;
}

bool hst_poller_worker_running(NfcPoller* poller) {
    return hst_is_live(poller) && poller->worker_running;
}

MfClassicData* hst_poller_data(NfcPoller* poller) {
    return hst_is_live(poller) ? poller->data : NULL;
}

struct Nfc {
    int unused;
};

static Nfc* g_nfc = NULL;

Nfc* hst_nfc_alloc(void) {
    g_nfc = hst_alloc(sizeof(Nfc), HstObjBlock, "nfc", __FILE__, __LINE__);
    return g_nfc;
}

Nfc* hst_nfc_instance(void) {
    return g_nfc;
}

NfcProtocol nfc_detected_protocols_get_selected(NfcDetectedProtocols* protocols) {
    UNUSED(protocols);
    return NfcProtocolMfClassic;
}

struct NfcListener {
    int unused;
};

NfcListener* nfc_listener_alloc(Nfc* nfc, NfcProtocol protocol, const void* data) {
    UNUSED(nfc);
    UNUSED(protocol);
    UNUSED(data);
    return hst_alloc(sizeof(NfcListener), HstObjBlock, "nfc_listener", __FILE__, __LINE__);
}

void nfc_listener_start(NfcListener* listener, NfcGenericCallback callback, void* context) {
    UNUSED(listener);
    UNUSED(callback);
    UNUSED(context);
}

/* ───────────────────────── keys_dict / streams ─────────────────────── */

struct Stream {
    Storage* storage;
    bool open;
    bool closed;
};

struct KeysDict {
    Stream* stream;
    size_t key_size;
    size_t key_size_symbols;
    size_t total_keys;
};

static size_t g_dict_cursor = 0;
static bool g_dict_present_user = true;
static bool g_dict_present_system = true;
static bool g_dict_present_cuid = false;

void hst_set_user_dict(bool present) {
    g_dict_present_user = present;
}

void hst_set_system_dict(bool present) {
    g_dict_present_system = present;
}

void hst_set_cuid_dict(bool present) {
    g_dict_present_cuid = present;
}

static bool hst_path_is_cuid(const char* path) {
    if(!path) return false;
    if(!strstr(path, "mf_classic_dict_")) return false;
    if(strstr(path, "user")) return false;
    if(strstr(path, "system")) return false;
    if(strstr(path, "nested")) return false;
    return strstr(path, ".nfc") != NULL;
}

bool hst_dict_presence(const char* path, const char* file, int line) {
    UNUSED(file);
    UNUSED(line);
    if(!path) return false;
    if(strcmp(path, NFC_APP_MF_CLASSIC_DICT_USER_PATH) == 0) return g_dict_present_user;
    if(strcmp(path, NFC_APP_MF_CLASSIC_DICT_SYSTEM_PATH) == 0) return g_dict_present_system;
    if(hst_path_is_cuid(path)) return g_dict_present_cuid;
    return false;
}

Stream* hst_stream_alloc(Storage* storage, const char* file, int line) {
    Stream* stream = hst_alloc(sizeof(Stream), HstObjStream, "buffered_file_stream", file, line);
    stream->storage = storage;
    return stream;
}

bool hst_stream_open(Stream* stream, const char* path, uint32_t access, int open_mode, const char* file, int line) {
    UNUSED(access);
    UNUSED(open_mode);
    UNUSED(path);
    if(!hst_is_live(stream)) {
        hst_use(stream, "buffered_file_stream_open", file, line);
        return false;
    }
    stream->open = true;
    return true;
}

void hst_stream_close(Stream* stream, const char* file, int line) {
    if(!hst_is_live(stream)) {
        hst_use(stream, "buffered_file_stream_close", file, line);
        return;
    }
    if(stream->closed) {
        printf("  note: buffered_file_stream_close on an already closed stream at %s:%d\n", file, line);
    }
    stream->closed = true;
}

void hst_stream_free(Stream* stream, const char* file, int line) {
    hst_free(stream, "stream_free", file, line);
}

KeysDict* hst_dict_alloc(const char* path, KeysDictMode mode, size_t key_size, const char* file, int line) {
    UNUSED(mode);
    if(!hst_dict_presence(path, file, line)) {
        /* The real keys_dict_alloc() still returns an instance whose stream
         * failed to open; total_keys is 0 in that case. */
        printf("  keys_dict_alloc(%s): file absent, empty dictionary\n", path ? path : "?");
    }
    KeysDict* dict = hst_alloc(sizeof(KeysDict), HstObjDict, "keys_dict_alloc", file, line);
    dict->stream = hst_stream_alloc(NULL, file, line);
    dict->key_size = key_size;
    dict->key_size_symbols = key_size * 2 + 1;
    if(key_size == sizeof(MfClassicKey) + 1) {
        dict->total_keys = 16;
    } else {
        dict->total_keys = 4;
    }
    printf(
        "  keys_dict_alloc(%s) -> dict %p keys=%zu at %s:%d\n",
        path ? path : "?",
        (void*)dict,
        dict->total_keys,
        file,
        line);
    return dict;
}

void hst_dict_free(KeysDict* dict, const char* file, int line) {
    if(dict == NULL) {
        /* keys_dict_free() begins with furi_check(instance): on the device this
         * is an immediate abort. */
        hst_failf("null", "keys_dict_free(NULL) at %s:%d (furi_check(instance) aborts)", file, line);
        return;
    }
    if(!hst_is_live(dict)) {
        hst_use(dict, "keys_dict_free", file, line);
        return;
    }
    printf("  keys_dict_free    -> dict %p at %s:%d\n", (void*)dict, file, line);
    if(!dict->stream) {
        hst_failf(
            "null", "keys_dict_free(%p) at %s:%d with instance->stream == NULL "
            "(furi_check(instance->stream) aborts)",
            (void*)dict,
            file,
            line);
    } else {
        hst_stream_close(dict->stream, file, line);
        hst_stream_free(dict->stream, file, line);
    }
    hst_free(dict, "keys_dict_free", file, line);
    g_dict_cursor = 0;
}

size_t hst_dict_total_keys(KeysDict* dict, const char* file, int line) {
    if(!dict) {
        hst_failf("null", "keys_dict_get_total_keys(NULL) at %s:%d", file, line);
        return 0;
    }
    if(!hst_is_live(dict)) {
        hst_use(dict, "keys_dict_get_total_keys", file, line);
        return 0;
    }
    return dict->total_keys;
}

bool hst_dict_rewind(KeysDict* dict, const char* file, int line) {
    if(!hst_is_live(dict)) {
        hst_use(dict, "keys_dict_rewind", file, line);
        return false;
    }
    g_dict_cursor = 0;
    return true;
}

bool hst_dict_next_key(KeysDict* dict, uint8_t* key, size_t key_size, const char* file, int line) {
    if(!hst_is_live(dict)) {
        hst_use(dict, "keys_dict_get_next_key", file, line);
        return false;
    }
    if(dict->key_size != key_size) {
        hst_failf(
            "contract",
            "keys_dict_get_next_key at %s:%d: key_size %zu != dict key_size %zu "
            "(furi_check in keys_dict.c:187)",
            file,
            line,
            key_size,
            dict->key_size);
        return false;
    }
    if(g_dict_cursor >= dict->total_keys && !(dict->key_size == sizeof(MfClassicKey) + 1)) {
        return false;
    }
    /* The hand-made CUID dictionary starts with total_keys == 0 and is counted
     * by the scan loop itself (nfc_scene_mf_classic_dict_attack.c:266-272), so
     * its file content is the scripted 16 entries. */
    if(dict->key_size == sizeof(MfClassicKey) + 1 && g_dict_cursor >= 16) {
        return false;
    }
    if(key_size == sizeof(MfClassicKey) + 1) {
        key[0] = (uint8_t)g_dict_cursor;
        memset(key + 1, 0xA0, sizeof(MfClassicKey));
    } else {
        memset(key, 0xFF, key_size);
    }
    g_dict_cursor++;
    return true;
}

/* ──────────────────────────── storage / fs ─────────────────────────── */

static Storage* g_storage = NULL;
static int g_record_refs = 0;

Storage* furi_record_open(const char* name) {
    if(strcmp(name, RECORD_STORAGE) == 0) {
        g_record_refs++;
        if(!g_storage) g_storage = hst_alloc(16, HstObjBlock, "storage", __FILE__, __LINE__);
        return g_storage;
    }
    return NULL;
}

void furi_record_close(const char* name) {
    if(strcmp(name, RECORD_STORAGE) == 0) g_record_refs--;
}

int hst_record_refs(void) {
    return g_record_refs;
}

FS_Error storage_common_stat(Storage* storage, const char* path, void* info) {
    UNUSED(storage);
    UNUSED(info);
    return hst_dict_presence(path, __FILE__, __LINE__) ? FSE_OK : FSE_NOT_EXIST;
}

FS_Error storage_common_copy(Storage* storage, const char* src, const char* dst) {
    UNUSED(storage);
    UNUSED(src);
    UNUSED(dst);
    return FSE_OK;
}

FS_Error storage_common_remove(Storage* storage, const char* path) {
    UNUSED(storage);
    UNUSED(path);
    return FSE_OK;
}

/* ─────────────────────────── dict attack view ──────────────────────── */

void dict_attack_reset(DictAttack* view) {
    UNUSED(view);
}

void dict_attack_set_header(DictAttack* view, const char* header) {
    UNUSED(view);
    UNUSED(header);
}

void dict_attack_set_card_state(DictAttack* view, bool detected) {
    UNUSED(view);
    UNUSED(detected);
}

void dict_attack_set_total_dict_keys(DictAttack* view, size_t total) {
    UNUSED(view);
    UNUSED(total);
}

void dict_attack_set_sectors_total(DictAttack* view, uint8_t total) {
    UNUSED(view);
    UNUSED(total);
}

void dict_attack_set_sectors_read(DictAttack* view, uint8_t read) {
    UNUSED(view);
    UNUSED(read);
}

void dict_attack_set_keys_found(DictAttack* view, uint8_t found) {
    UNUSED(view);
    UNUSED(found);
}

void dict_attack_set_current_dict_key(DictAttack* view, size_t current) {
    UNUSED(view);
    UNUSED(current);
}

void dict_attack_set_current_sector(DictAttack* view, uint8_t sector) {
    UNUSED(view);
    UNUSED(sector);
}

void dict_attack_set_key_attack(DictAttack* view, uint8_t sector) {
    UNUSED(view);
    UNUSED(sector);
}

void dict_attack_reset_key_attack(DictAttack* view) {
    UNUSED(view);
}

void dict_attack_set_nested_phase(DictAttack* view, int phase) {
    UNUSED(view);
    UNUSED(phase);
}

void dict_attack_set_prng_type(DictAttack* view, MfClassicPrngType type) {
    UNUSED(view);
    UNUSED(type);
}

void dict_attack_set_backdoor(DictAttack* view, MfClassicBackdoor backdoor) {
    UNUSED(view);
    UNUSED(backdoor);
}

void dict_attack_set_nested_target_key(DictAttack* view, uint16_t key) {
    UNUSED(view);
    UNUSED(key);
}

void dict_attack_set_msb_count(DictAttack* view, uint16_t count) {
    UNUSED(view);
    UNUSED(count);
}

void dict_attack_set_callback(DictAttack* view, DictAttackCallback callback, void* context) {
    if(!view) return;
    view->callback = callback;
    view->context = context;
}

/* The crack lane added these five to the scene; the harness does not assert on
 * them, so recording nothing is honest here and keeps the suite linking. */
void dict_attack_set_retry(DictAttack* view, uint8_t retry_count, uint8_t retry_max) {
    UNUSED(view);
    UNUSED(retry_count);
    UNUSED(retry_max);
}

void dict_attack_set_load_time(DictAttack* view, uint32_t load_ms) {
    UNUSED(view);
    UNUSED(load_ms);
}

void dict_attack_set_starting(DictAttack* view, bool starting) {
    UNUSED(view);
    UNUSED(starting);
}

void dict_attack_set_pass(DictAttack* view, uint8_t pass, uint8_t pass_max) {
    UNUSED(view);
    UNUSED(pass);
    UNUSED(pass_max);
}

/* Monotonic tick for the scene's "starting" window. The real firmware derives
 * it from the FreeRTOS tick; the harness only needs it to advance. */
uint32_t furi_get_tick(void) {
    static uint32_t tick;
    return ++tick;
}

/* ───────────────────────────── misc firmware ──────────────────────── */

void nfc_show_loading_popup(void* context, bool show) {
    UNUSED(context);
    UNUSED(show);
}

void nfc_render_mf_classic_info(const MfClassicData* data, int format, FuriString* str) {
    UNUSED(data);
    UNUSED(format);
    UNUSED(str);
}

void nfc_render_mf_classic_dump(const MfClassicData* data, FuriString* str) {
    UNUSED(data);
    UNUSED(str);
}

void nfc_append_filename_string_when_present(NfcApp* app, FuriString* str) {
    UNUSED(app);
    UNUSED(str);
}

void nfc_protocol_support_common_submenu_callback(void* context, uint32_t index) {
    UNUSED(context);
    UNUSED(index);
}

bool nfc_protocol_support_common_on_event_empty(NfcApp* app, SceneManagerEvent event) {
    UNUSED(app);
    UNUSED(event);
    return false;
}

void nfc_protocol_support_common_on_enter_empty(NfcApp* app) {
    UNUSED(app);
}

void nfc_supported_cards_load_cache(NfcSupportedCards* cards) {
    UNUSED(cards);
}

void nfc_blink_read_start(NfcApp* app) {
    UNUSED(app);
}

void nfc_blink_stop(NfcApp* app) {
    UNUSED(app);
}

int32_t dolphin_deed(uint32_t deed) {
    UNUSED(deed);
    return 0;
}

uint64_t bit_lib_bytes_to_num_be(const uint8_t* data, size_t len) {
    uint64_t value = 0;
    for(size_t i = 0; i < len; i++) value = (value << 8) | data[i];
    return value;
}

static bool g_chameleon_connected = false;

const int hst_loading_icon = 0;

void chameleon_disconnect(void) {
}

void chameleon_is_connected_set(bool connected) {
    g_chameleon_connected = connected;
}

bool chameleon_is_connected(void) {
    return g_chameleon_connected;
}

void nfc_protocol_support_read_build_view(NfcApp* instance) {
    UNUSED(instance);
}

static bool g_chameleon_worker_running = false;

void nfc_protocol_support_chameleon_read_worker_start(NfcApp* instance) {
    UNUSED(instance);
    g_chameleon_worker_running = true;
}

void nfc_protocol_support_chameleon_read_worker_stop(void) {
    g_chameleon_worker_running = false;
}

FuriTimer* furi_timer_alloc(void (*callback)(void* context), int type, void* context) {
    UNUSED(callback);
    UNUSED(type);
    UNUSED(context);
    return hst_alloc(sizeof(int), HstObjBlock, "furi_timer", __FILE__, __LINE__);
}

void furi_timer_start(FuriTimer* timer, uint32_t ticks) {
    UNUSED(timer);
    UNUSED(ticks);
}

void furi_timer_stop(FuriTimer* timer) {
    UNUSED(timer);
}

void furi_timer_free(FuriTimer* timer) {
    hst_free(timer, "furi_timer_free", __FILE__, __LINE__);
}

uint32_t furi_ms_to_ticks(uint32_t ms) {
    return ms;
}

/* ─────────────────────── nfc_diag HAL + log sink ──────────────────── */

static NfcDiagStage g_diag_stage = NfcDiagStageReqa;
static bool g_hal_ready = true;
static uint32_t g_diag_us = 0;
static int g_diag_probe_calls = 0;
static int g_hal_calls = 0;

void hst_set_diag_stage(NfcDiagStage stage) {
    g_diag_stage = stage;
}

void hst_set_hal_ready(bool ready) {
    g_hal_ready = ready;
}

int hst_diag_probe_calls(void) {
    return g_diag_probe_calls;
}

void hst_diag_count_probe(void) {
    g_diag_probe_calls++;
}

FuriHalNfcError furi_hal_nfc_is_hal_ready(void) {
    return g_hal_ready ? FuriHalNfcErrorNone : FuriHalNfcErrorCommunication;
}

/* ──────────────── scripted PICC (ISO/IEC 14443-3 6.4) ────────────────
 *
 * The old model answered "the deepest stage" from a table, which made every
 * activation look identical and could not express a HALTed PICC at all.  This
 * one is a state machine driven by the frames nfc_diag.c puts on the wire:
 * a HALTed PICC ignores REQA and answers only WUPA, and only losing the field
 * brings it back to IDLE.  hst_set_diag_stage() keeps its meaning as the
 * fault-scripting knob for the sequences that stop the card one stage early. */

#define HST_REQA     0x26 /* REQA: 7-bit short frame, answered in IDLE */
#define HST_WUPA     0x52 /* WUPA: 7-bit short frame, answered in IDLE/HALT */
#define HST_HLTA     0x50 /* HLTA: never answered, ACTIVE -> HALT */
#define HST_SEL_CL1  0x93 /* SEL for cascade level 1 */
#define HST_NVB_SDD  0x20 /* NVB = 2: request UID CL1 (anticollision) */
#define HST_NVB_SEL  0x70 /* NVB = 7: SELECT with the full UID CL1 */

static HstCardState g_card_state = HstCardIdle;
static HstCardBackend g_card_backend = HstCardBackendIso14443a;
static bool g_card_present = true;
static bool g_card_reset_effective = true;
static int g_card_asked[2];
static int g_card_wire[2];
static int g_card_sdd_frames_answered = 0;
static int g_card_hal_wakes = 0;
static int g_card_probes = 0;
static int g_card_auth_refusals = 0;
static uint8_t g_card_rx[8];
static size_t g_card_rx_bits = 0;

static const uint8_t g_card_uid[4] = {0x11, 0x22, 0x33, 0x44};
static const uint8_t g_card_atqa[2] = {0x00, 0x04}; /* MIFARE Classic 1K */
#define HST_CARD_SAK 0x08 /* MIFARE Classic 1K */

const char* hst_card_state_name(HstCardState state) {
    switch(state) {
    case HstCardIdle: return "IDLE";
    case HstCardReady: return "READY";
    case HstCardActive: return "ACTIVE";
    case HstCardHalt: return "HALT";
    default: return "?";
    }
}

void hst_set_card_backend(HstCardBackend backend) {
    g_card_backend = backend;
}

void hst_set_card_present(bool present) {
    g_card_present = present;
}

void hst_set_front_end_reset_effective(bool effective) {
    g_card_reset_effective = effective;
}

void hst_card_auth_refused(void) {
    /* MIFARE Classic: a PICC that refuses an AUTH answers NAK and halts by
     * itself - the reader sends no HLTA.  This is the transition the field
     * report is about, and the one the old model could not express. */
    g_card_auth_refusals++;
    g_card_rx_bits = 0;
    g_card_state = HstCardHalt;
}

HstCardState hst_card_state(void) {
    return g_card_state;
}

int hst_card_auth_refusals(void) {
    return g_card_auth_refusals;
}

int hst_card_asked(FuriHalNfcaShortFrame frame) {
    return g_card_asked[frame == FuriHalNfcaShortFrameAllReq ? 1 : 0];
}

int hst_card_on_wire(FuriHalNfcaShortFrame frame) {
    return g_card_wire[frame == FuriHalNfcaShortFrameAllReq ? 1 : 0];
}

int hst_card_sdd_frames(void) {
    return g_card_sdd_frames_answered;
}

int hst_card_hal_wakes(void) {
    return g_card_hal_wakes;
}

int hst_card_probes(void) {
    return g_card_probes;
}

/* CRC_A, same polynomial and init the driver and nfc_diag.c use. */
static void hst_crc_a_append(uint8_t* data, size_t len) {
    uint16_t crc = 0x6363;
    for(size_t i = 0; i < len; i++) {
        uint8_t bt = (uint8_t)(data[i] ^ (uint8_t)(crc & 0xFF));
        bt = (uint8_t)(bt ^ (bt << 4));
        crc = (uint16_t)((crc >> 8) ^ ((uint16_t)bt << 8) ^ ((uint16_t)bt << 3) ^
                         ((uint16_t)bt >> 4));
    }
    data[len] = (uint8_t)(crc & 0xFF);
    data[len + 1] = (uint8_t)(crc >> 8);
}

/* Does the PICC answer this 7-bit frame, and what does it move to? */
static bool hst_card_short_frame_answer(uint8_t frame) {
    if(!g_card_present) return false;
    if(frame == HST_REQA) {
        /* ISO/IEC 14443-3 6.4: only a PICC in IDLE answers REQA. */
        return g_card_state == HstCardIdle;
    }
    if(frame == HST_WUPA) {
        /* WUPA wakes IDLE and HALT; READY and ACTIVE already answered an
         * activation and ignore both short frames. */
        return g_card_state == HstCardIdle || g_card_state == HstCardHalt;
    }
    return false;
}

FuriHalNfcError furi_hal_nfc_poller_field_on(void) {
    g_hal_calls++;
    g_card_probes++;
    if(g_diag_stage == NfcDiagStageField) return FuriHalNfcErrorCommunication;
    /* The carrier comes up.  A HALTed PICC stays HALTed: HALT is left by a
     * WUPA or by losing the field, not by the carrier coming back. */
    g_card_rx_bits = 0;
    return FuriHalNfcErrorNone;
}

FuriHalNfcError furi_hal_nfc_low_power_mode_start(void) {
    g_hal_calls++;
    /* Carrier down: every state falls back to IDLE.  This is the one step that
     * clears HALT (ISO/IEC 14443-3 6.4), and it is what the probe's own reset
     * and release do (nfc_diag.c:nfc_diag_reset_front_end,
     * nfc_diag_release_field; furi_hal_nfc.c:2255-2261).  The PN532 backend
     * reports success without checking that the chip took the command, so
     * hst_set_front_end_reset_effective(false) models the unit where the field
     * stays up and the PICC stays HALTed. */
    if(g_card_reset_effective) {
        g_card_state = HstCardIdle;
    }
    g_card_rx_bits = 0;
    return FuriHalNfcErrorNone;
}

FuriHalNfcError furi_hal_nfc_low_power_mode_stop(void) {
    g_hal_calls++;
    /* Wake the front end: no PICC state change, the field drop above already
     * decided the card's state. */
    return FuriHalNfcErrorNone;
}

FuriHalNfcError furi_hal_nfc_iso14443a_poller_trx_short_frame(FuriHalNfcaShortFrame frame) {
    g_hal_calls++;
    g_card_asked[frame == FuriHalNfcaShortFrameAllReq ? 1 : 0]++;

    /* Which 7-bit frame actually reaches the card, per backend:
     *   ST25R3916 / WS1850S send what the caller asked for
     *   (furi_hal_nfc.c:3572-3579).
     *   The current PN532 backend sends WUPA through pn532_wake_picc(): InSelect
     *   on a listed target, or a real carrier off/on cycle before the re-poll
     *   (furi_hal_nfc.c:3517-3562), and only then InListPassiveTarget (REQA).
     *   The pre-fix PN532 backend dropped the frame kind ("UNUSED(frame);
     *   PN532 always does REQA internally", furi_hal_nfc.c:3468 at revision
     *   a28823c5), so a HALTed PICC never answered - the field report. */
    uint8_t wire = HST_REQA;
    if(g_card_backend == HstCardBackendIso14443a) {
        wire = (frame == FuriHalNfcaShortFrameAllReq) ? HST_WUPA : HST_REQA;
    } else if(g_card_backend == HstCardBackendPn532Wake) {
        if(frame == FuriHalNfcaShortFrameAllReq) {
            /* pn532_wake_picc(): InSelect on a target the chip still lists
             * sends the WUP_REQ itself (AN133910), so the WUPA the app asked
             * for is what reaches the PICC.  Modelled conservatively: the wake
             * is only taken when the app asks for WUPA, so this backend cannot
             * pass without the app-side retry. */
            wire = HST_WUPA;
            g_card_hal_wakes++;
        }
    }
    g_card_wire[wire == HST_WUPA ? 1 : 0]++;

    if(g_diag_stage == NfcDiagStageField) return FuriHalNfcErrorCommunication;
    /* Fault scripting: a card that answers neither short frame. */
    if(g_diag_stage == NfcDiagStageReqa) return FuriHalNfcErrorTimeout;

    if(!hst_card_short_frame_answer(wire)) {
        g_card_rx_bits = 0;
        return FuriHalNfcErrorTimeout;
    }

    /* ATQA: the answer to REQA/WUPA, read back through rx_sdd_frame. */
    g_card_state = HstCardReady;
    memcpy(g_card_rx, g_card_atqa, sizeof(g_card_atqa));
    g_card_rx_bits = 16;
    return FuriHalNfcErrorNone;
}

FuriHalNfcError furi_hal_nfc_iso14443a_rx_sdd_frame(uint8_t* buffer, size_t buffer_size, size_t* bits) {
    g_hal_calls++;
    if(buffer_size < 8 || !bits) return FuriHalNfcErrorDataFormat;
    if(g_card_rx_bits == 0) return FuriHalNfcErrorTimeout;
    memset(buffer, 0, buffer_size);
    memcpy(buffer, g_card_rx, (g_card_rx_bits + 7) / 8);
    *bits = g_card_rx_bits;
    g_card_rx_bits = 0;
    return FuriHalNfcErrorNone;
}

FuriHalNfcError furi_hal_nfc_iso14443a_tx_sdd_frame(const uint8_t* buffer, size_t bits) {
    g_hal_calls++;
    size_t bytes = (bits + 7) / 8;
    bool anticollision = bytes >= 2 && buffer[0] == HST_SEL_CL1 && buffer[1] == HST_NVB_SDD;
    bool select = bytes >= 2 && buffer[0] == HST_SEL_CL1 && buffer[1] == HST_NVB_SEL;

    g_card_rx_bits = 0;

    /* Fault scripting, same meaning as before: the card stops one stage early. */
    if(anticollision && g_diag_stage == NfcDiagStageAtqa) return FuriHalNfcErrorTimeout;
    if(select && g_diag_stage == NfcDiagStageSdd) return FuriHalNfcErrorTimeout;

    if(!g_card_present || g_card_state != HstCardReady) return FuriHalNfcErrorTimeout;

    if(anticollision) {
        /* UID CL1 + BCC, 40 bits. */
        uint8_t bcc = 0;
        for(size_t i = 0; i < sizeof(g_card_uid); i++) bcc ^= g_card_uid[i];
        memcpy(g_card_rx, g_card_uid, sizeof(g_card_uid));
        g_card_rx[sizeof(g_card_uid)] = bcc;
        g_card_rx_bits = 40;
        g_card_sdd_frames_answered++;
        return FuriHalNfcErrorNone;
    }

    if(select) {
        /* SAK + CRC_A, 24 bits; the PICC is now ACTIVE and ignores REQA. */
        g_card_rx[0] = HST_CARD_SAK;
        hst_crc_a_append(g_card_rx, 1);
        g_card_rx_bits = 24;
        g_card_state = HstCardActive;
        g_card_sdd_frames_answered++;
        return FuriHalNfcErrorNone;
    }

    return FuriHalNfcErrorTimeout;
}

void furi_delay_ms(uint32_t ms) {
    UNUSED(ms);
}

uint32_t esp_timer_get_time(void) {
    g_diag_us += 100;
    return g_diag_us;
}

void fw_diag_log(const char* fmt, ...) {
    UNUSED(fmt);
}

const char* furi_hal_nfc_get_backend_name(void) {
    return "host-shim";
}

size_t heap_caps_get_free_size(int caps) {
    UNUSED(caps);
    return 100000;
}

/* ───────────────────────────── app instance ───────────────────────── */

static NfcApp* g_app = NULL;

NfcApp* hst_app(void) {
    return g_app;
}

void hst_setup(void) {
    fflush(stdout);
    memset(&g_slots[0], 0, sizeof(g_slots));
    g_slot_count = 0;
    g_failures = 0;
    g_hard_faults = 0;
    for(int i = 0; i < HstObjKindCount; i++) {
        g_alloc_count[i] = 0;
        g_free_count[i] = 0;
    }
    g_poller_id = 0;
    g_dict_cursor = 0;
    g_notification_count = 0;
    g_semi_success_seen = false;
    g_diag_us = 0;
    g_diag_probe_calls = 0;
    g_hal_calls = 0;
    g_record_refs = 0;
    g_card_read = false;
    g_key_cache_present = false;
    g_key_cache_issued = false;
    g_chameleon_connected = false;
    g_dict_present_user = true;
    g_dict_present_system = true;
    g_dict_present_cuid = false;
    g_diag_stage = NfcDiagStageReqa;
    g_hal_ready = true;
    g_card_state = HstCardIdle;
    g_card_backend = HstCardBackendIso14443a;
    g_card_present = true;
    g_card_reset_effective = true;
    for(int i = 0; i < 2; i++) {
        g_card_asked[i] = 0;
        g_card_wire[i] = 0;
    }
    g_card_sdd_frames_answered = 0;
    g_card_hal_wakes = 0;
    g_card_probes = 0;
    g_card_auth_refusals = 0;
    g_card_rx_bits = 0;
    hst_screen_clear();

    hst_nfc_alloc();
    g_app = hst_alloc(sizeof(NfcApp), HstObjBlock, "NfcApp", __FILE__, __LINE__);
    g_app->nfc = g_nfc;
    g_app->view_dispatcher = hst_view_dispatcher_alloc();
    g_app->scene_manager = hst_scene_manager_alloc(g_app);
    g_app->nfc_device = hst_nfc_device_alloc();
    g_app->storage = furi_record_open(RECORD_STORAGE);
    g_app->notifications = (NotificationApp*)hst_alloc(4, HstObjBlock, "notification", __FILE__, __LINE__);
    g_app->widget = hst_alloc(sizeof(Widget), HstObjBlock, "widget", __FILE__, __LINE__);
    g_app->popup = hst_alloc(sizeof(Popup), HstObjBlock, "popup", __FILE__, __LINE__);
    g_app->submenu = hst_alloc(sizeof(Submenu), HstObjBlock, "submenu", __FILE__, __LINE__);
    g_app->text_box = hst_alloc(sizeof(TextBox), HstObjBlock, "text_box", __FILE__, __LINE__);
    g_app->dict_attack = hst_alloc(sizeof(DictAttack), HstObjBlock, "dict_attack", __FILE__, __LINE__);
    g_app->mfc_key_cache =
        hst_alloc(4, HstObjBlock, "mf_classic_key_cache", __FILE__, __LINE__);
    g_app->detected_protocols =
        hst_alloc(4, HstObjBlock, "detected_protocols", __FILE__, __LINE__);
    g_app->text_box_store = furi_string_alloc();
    memset(&g_app->nfc_dict_context, 0, sizeof(g_app->nfc_dict_context));

    hst_scene_register(
        g_app->scene_manager,
        NfcSceneMfClassicDictAttack,
        nfc_scene_mf_classic_dict_attack_on_enter,
        nfc_scene_mf_classic_dict_attack_on_event,
        nfc_scene_mf_classic_dict_attack_on_exit);
    hst_scene_register(
        g_app->scene_manager,
        NfcSceneRead,
        nfc_scene_read_on_enter,
        nfc_scene_read_on_event,
        nfc_scene_read_on_exit);

    hst_mark_baseline();
}

/* ─────────────────────────── worker scripting ─────────────────────── */

static MfClassicPollerEventData g_event_data;

static void hst_worker_event(NfcApp* app, MfClassicPollerEventType type, MfClassicPollerEventData* data) {
    MfClassicPollerEvent event = {.type = type, .data = data};
    hst_poller_deliver(app->poller, &event);
}

void hst_worker_card_detected(NfcApp* app) {
    app->nfc_dict_context.is_card_present = true;
    hst_worker_event(app, MfClassicPollerEventTypeCardDetected, NULL);
    /* The worker sends the custom event itself; the GUI thread later sees it. */
}

void hst_worker_card_lost(NfcApp* app) {
    app->nfc_dict_context.is_card_present = false;
    hst_worker_event(app, MfClassicPollerEventTypeCardLost, NULL);
}

void hst_worker_data_update(NfcApp* app) {
    memset(&g_event_data, 0, sizeof(g_event_data));
    g_event_data.data_update.sectors_read = 1;
    g_event_data.data_update.keys_found = 2;
    g_event_data.data_update.current_sector = 0;
    hst_worker_event(app, MfClassicPollerEventTypeDataUpdate, &g_event_data);
}

void hst_worker_request_mode(NfcApp* app) {
    memset(&g_event_data, 0, sizeof(g_event_data));
    hst_worker_event(app, MfClassicPollerEventTypeRequestMode, &g_event_data);
}

void hst_worker_request_key(NfcApp* app) {
    memset(&g_event_data, 0, sizeof(g_event_data));
    hst_worker_event(app, MfClassicPollerEventTypeRequestKey, &g_event_data);
}

void hst_worker_next_sector(NfcApp* app) {
    memset(&g_event_data, 0, sizeof(g_event_data));
    g_event_data.next_sector_data.current_sector = 1;
    hst_worker_event(app, MfClassicPollerEventTypeNextSector, &g_event_data);
}

void hst_worker_success(NfcApp* app) {
    hst_worker_event(app, MfClassicPollerEventTypeSuccess, &g_event_data);
}

void hst_worker_fail(NfcApp* app) {
    hst_worker_event(app, MfClassicPollerEventTypeFail, &g_event_data);
}

/* Read path scripting: the mf_classic read callback reports the same events
 * (RequestMode -> PollerIncomplete, Success, CardLost). */
void hst_read_worker_request_mode(NfcApp* app) {
    memset(&g_event_data, 0, sizeof(g_event_data));
    hst_worker_event(app, MfClassicPollerEventTypeRequestMode, &g_event_data);
}

void hst_read_worker_success(NfcApp* app) {
    hst_worker_event(app, MfClassicPollerEventTypeSuccess, &g_event_data);
}

void hst_read_worker_card_lost(NfcApp* app) {
    hst_worker_event(app, MfClassicPollerEventTypeCardLost, &g_event_data);
}

/* ───────────────────────────── test helpers ──────────────────────── */

int hst_pump(NfcApp* app) {
    return (int)hst_view_dispatcher_pump(app->view_dispatcher, app->scene_manager);
}

void hst_press_center_button(NfcApp* app) {
    Widget* widget = app->widget;
    if(!widget->center) {
        printf("  (no center button on the widget)\n");
        return;
    }
    widget->center(GuiButtonTypeCenter, InputTypeShort, widget->center_context);
}

void hst_press_dict_attack_skip(NfcApp* app) {
    if(!app->dict_attack->callback) {
        printf("  (dict attack view has no callback)\n");
        return;
    }
    app->dict_attack->callback(DictAttackEventSkipPressed, app->dict_attack->context);
}

int hst_hal_call_count(void) {
    return g_hal_calls;
}
