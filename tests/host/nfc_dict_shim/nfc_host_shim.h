/* Host-build shim for the NFC application's scene layer.
 *
 * The harness compiles the REAL firmware translation units
 * (applications/main/nfc/scenes/nfc_scene_mf_classic_dict_attack.c,
 *  applications/main/nfc/scenes/nfc_scene_read.c,
 *  applications/main/nfc/helpers/protocol_support/mf_classic/mf_classic.c,
 *  applications/main/nfc/helpers/nfc_diag.c and the read-scene handlers of
 *  applications/main/nfc/helpers/protocol_support/nfc_protocol_support.c)
 * on the build machine.  tests/host/gen_nfc_dict_units.py strips their
 * #include lines and re-emits the bodies with #line directives pointing back at
 * the real files, so every allocation and every free reports the real
 * firmware file and line.
 *
 * Nothing here emulates FreeRTOS, the GUI or the NFC radio.  What it does
 * emulate, exactly, is *ownership*: nfc_poller, KeysDict, Stream and the CUID
 * bitmap are allocated and freed through the tracker in
 * tests/host/nfc_dict_shim.c, which fails the run on a second free and on any
 * use of an object that was already freed.
 *
 * HST_STUB_IMPL is defined by the shim implementation itself, so its own
 * internals link against the C runtime directly instead of recursing through
 * the tracking macros.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdarg.h>

/* ─────────────────────────────── furi core ─────────────────────────────── */

void hst_check_failed(const char* expr, const char* file, int line);
int hst_failure_count(void);
int hst_hard_fault_count(void);

#define furi_check(expr) ((expr) ? (void)0 : hst_check_failed(#expr, __FILE__, __LINE__))
#define furi_assert(expr) furi_check(expr)
#define furi_crash(msg)   hst_check_failed((msg), __FILE__, __LINE__)

#ifndef UNUSED
#define UNUSED(x) ((void)(x))
#endif

#ifndef COUNT_OF
#define COUNT_OF(a) (sizeof(a) / sizeof((a)[0]))
#endif

#ifndef MIN
#define MIN(a, b) (((a) < (b)) ? (a) : (b))
#endif

#ifndef MAX
#define MAX(a, b) (((a) > (b)) ? (a) : (b))
#endif

void hst_log(char level, const char* tag, const char* fmt, ...);
#define FURI_LOG_T(tag, ...) hst_log('T', (tag), __VA_ARGS__)
#define FURI_LOG_D(tag, ...) hst_log('D', (tag), __VA_ARGS__)
#define FURI_LOG_I(tag, ...) hst_log('I', (tag), __VA_ARGS__)
#define FURI_LOG_W(tag, ...) hst_log('W', (tag), __VA_ARGS__)
#define FURI_LOG_E(tag, ...) hst_log('E', (tag), __VA_ARGS__)

/* ───────────────────────────── lifetime tracker ────────────────────────── */

/** Object classes the tracker knows.  A pointer that is freed twice, or used
 * after it was freed, is a hard failure with the pointer and both call sites
 * (the free site and the offending use site) in real firmware file:line form. */
typedef enum {
    HstObjPoller,
    HstObjDict,
    HstObjStream,
    HstObjString,
    HstObjBlock, /**< Raw malloc()/free() from the firmware, e.g. the bitmap. */
    HstObjKindCount,
} HstObjKind;

const char* hst_kind_name(HstObjKind kind);

/** Record an allocation.  Never returns NULL for a non-zero size. */
void* hst_alloc(size_t bytes, HstObjKind kind, const char* what, const char* file, int line);

/** Record a free.  A pointer that is unknown or already dead is a failure. */
void hst_free(void* ptr, const char* what, const char* file, int line);

/** Verify that ptr is live; returns ptr.  Dead or unknown means use-after-free. */
void* hst_use(void* ptr, const char* what, const char* file, int line);

bool hst_is_live(const void* ptr);
int hst_live_count(HstObjKind kind);
int hst_live_since_baseline(HstObjKind kind);
void hst_mark_baseline(void);
int hst_alloc_count(HstObjKind kind);
int hst_free_count(HstObjKind kind);
void hst_report_leaks(void);

/* ─────────────────────────────── FuriString ───────────────────────────── */

typedef struct FuriString FuriString;

#define furi_string_alloc()                    hst_string_alloc(__FILE__, __LINE__)
#define furi_string_alloc_printf(fmt, ...)     hst_string_alloc_printf(__FILE__, __LINE__, (fmt), __VA_ARGS__)
#define furi_string_free(s)                    hst_string_free((s), __FILE__, __LINE__)

FuriString* hst_string_alloc(const char* file, int line);
FuriString* hst_string_alloc_printf(const char* file, int line, const char* fmt, ...);
void hst_string_free(FuriString* str, const char* file, int line);

void furi_string_reset(FuriString* str);
void furi_string_set(FuriString* str, const char* text);
void furi_string_set_str(FuriString* str, const char* text);
void furi_string_set_n(FuriString* str, FuriString* other, size_t start, size_t size);
void furi_string_cat_printf(FuriString* str, const char* fmt, ...);
void furi_string_cat_str(FuriString* str, const char* text);
void furi_string_printf(FuriString* str, const char* fmt, ...);
const char* furi_string_get_cstr(FuriString* str);
size_t furi_string_size(FuriString* str);
void furi_string_replace(FuriString* str, const char* what, const char* with);
void furi_string_left(FuriString* str, size_t len);
bool furi_string_end_with(FuriString* str, const char* suffix);
char furi_string_get_char(FuriString* str, size_t pos);
bool furi_string_equal(FuriString* a, FuriString* b);

/* ─────────────────────────────── GUI types ───────────────────────────── */

typedef struct Widget Widget;
typedef struct Popup Popup;
typedef struct NfcApp NfcApp;
typedef struct Submenu Submenu;
typedef struct TextBox TextBox;
typedef struct DialogEx DialogEx;
typedef struct Loading Loading;
typedef struct ViewDispatcher ViewDispatcher;
typedef struct SceneManager SceneManager;
typedef struct NotificationApp NotificationApp;
typedef struct Storage Storage;
typedef struct KeysDict KeysDict;
typedef struct DictAttack DictAttack;
typedef struct Nfc Nfc;
typedef struct NfcPoller NfcPoller;
typedef struct NfcDevice NfcDevice;
typedef struct NfcScanner NfcScanner;
typedef struct NfcListener NfcListener;
typedef struct NfcSupportedCards NfcSupportedCards;
typedef struct NfcDetectedProtocols NfcDetectedProtocols;
typedef struct MfClassicKeyCache MfClassicKeyCache;
typedef struct FuriTimer FuriTimer;
typedef struct FuriThread FuriThread;

typedef enum {
    AlignLeft,
    AlignRight,
    AlignTop,
    AlignBottom,
    AlignCenter,
} Align;

typedef enum {
    FontPrimary,
    FontSecondary,
    FontKeyboard,
    FontBigNumbers,
    FontTotalNumber,
} Font;

typedef enum {
    GuiButtonTypeLeft,
    GuiButtonTypeCenter,
    GuiButtonTypeRight,
} GuiButtonType;

typedef enum {
    InputTypePress,
    InputTypeRelease,
    InputTypeShort,
    InputTypeLong,
    InputTypeRepeat,
} InputType;

typedef struct {
    InputType type;
    uint32_t key;
} InputEvent;

typedef void (*WidgetButtonCallback)(GuiButtonType result, InputType type, void* context);
typedef void (*SubmenuItemCallback)(void* context, uint32_t index);

/* The NotificationApp message sequences the app names; only identity matters. */
extern const void* sequence_success;
extern const void* sequence_semi_success;
extern const void* sequence_error;
extern const void* sequence_single_vibro;
extern const void* sequence_blink_start_yellow;
extern const void* sequence_blink_start_cyan;
extern const void* sequence_blink_stop;

void notification_message(NotificationApp* app, const void* sequence);

#define A_Loading_24 hst_loading_icon
extern const int hst_loading_icon;

void widget_reset(Widget* widget);
void widget_add_string_element(
    Widget* widget,
    uint8_t x,
    uint8_t y,
    Align horizontal,
    Align vertical,
    Font font,
    const char* text);
void widget_add_string_multiline_element(
    Widget* widget,
    uint8_t x,
    uint8_t y,
    Align horizontal,
    Align vertical,
    Font font,
    const char* text);
void widget_add_button_element(
    Widget* widget,
    GuiButtonType type,
    const char* text,
    WidgetButtonCallback callback,
    void* context);
void widget_add_text_scroll_element(Widget* widget, uint8_t x, uint8_t y, uint8_t w, uint8_t h, const char* text);

void popup_reset(Popup* popup);
void popup_set_header(Popup* popup, const char* text, uint8_t x, uint8_t y, Align h, Align v);
void popup_set_text(Popup* popup, const char* text, uint8_t x, uint8_t y, Align h, Align v);
void popup_set_icon(Popup* popup, uint8_t x, uint8_t y, const void* icon);

void submenu_add_item(
    Submenu* submenu,
    const char* label,
    uint32_t index,
    SubmenuItemCallback callback,
    void* context);
void submenu_change_item_label(Submenu* submenu, uint32_t index, const char* label);

void text_box_set_font(TextBox* box, int font);
void text_box_set_text(TextBox* box, const char* text);
void text_box_reset(TextBox* box);
#define TextBoxFontHex 0
#define TextBoxFontText 1

/* ───────────────────────── scene manager / dispatcher ─────────────────── */

/* Values copied verbatim from applications/main/nfc/helpers/nfc_custom_event.h
 * so an event the firmware posts is the event the test posts. */
typedef enum {
    NfcCustomEventReserved = 100,

    NfcCustomEventDictAttackComplete,
    NfcCustomEventDictAttackSkip,
    NfcCustomEventDictAttackDataUpdate,

    NfcCustomEventCardDetected,
    NfcCustomEventCardLost,

    NfcCustomEventViewExit,
    NfcCustomEventRetry,
    NfcCustomEventWorkerExit,
    NfcCustomEventWorkerUpdate,
    NfcCustomEventWrongCard,
    NfcCustomEventTimerExpired,
    NfcCustomEventByteInputDone,
    NfcCustomEventTextInputDone,
    NfcCustomEventDictAttackDone,

    NfcCustomEventRpcLoadFile,
    NfcCustomEventRpcExit,
    NfcCustomEventRpcSessionClose,

    NfcCustomEventPollerSuccess,
    NfcCustomEventPollerIncomplete,
    NfcCustomEventPollerFailure,

    NfcCustomEventListenerUpdate,
    NfcCustomEventEmulationTimeExpired,

    NfcCustomEventChameleonButton,
    NfcCustomEventChameleonConnected,
    NfcCustomEventChameleonFailed,
    NfcCustomEventChameleonCardRead,
    NfcCustomEventReadTick,

    NfcCustomEventModuleCheck,

    NfcCustomEventNoReader,
    NfcCustomEventReaderRestored,
} NfcCustomEvent;

typedef enum {
    SceneManagerEventTypeCustom,
    SceneManagerEventTypeBack,
    SceneManagerEventTypeTick,
} SceneManagerEventType;

typedef struct {
    SceneManagerEventType type;
    uint32_t event;
} SceneManagerEvent;

typedef enum {
    NfcSceneStart,
    NfcSceneDetect,
    NfcSceneRead,
    NfcSceneReadSuccess,
    NfcSceneReadMenu,
    NfcSceneSaveConfirm,
    NfcSceneSavedMenu,
    NfcSceneMfClassicDictAttack,
    NfcSceneMfClassicUpdateInitial,
    NfcSceneMfClassicDetectReader,
    NfcSceneMfClassicShowKeys,
    NfcSceneExitConfirm,
    NfcSceneMoreInfo,
    NfcSceneSelectProtocol,
    NfcSceneCount,
} NfcScene;

typedef enum {
    NfcViewMenu,
    NfcViewDialogEx,
    NfcViewPopup,
    NfcViewLoading,
    NfcViewTextInput,
    NfcViewByteInput,
    NfcViewTextBox,
    NfcViewWidget,
    NfcViewDictAttack,
    NfcViewDetectReader,
    NfcViewScan,
} NfcView;

typedef void (*HstSceneOnEnter)(void* context);
typedef bool (*HstSceneOnEvent)(void* context, SceneManagerEvent event);
typedef void (*HstSceneOnExit)(void* context);

SceneManager* hst_scene_manager_alloc(void* app);
void hst_scene_register(
    SceneManager* manager,
    uint32_t scene,
    HstSceneOnEnter on_enter,
    HstSceneOnEvent on_event,
    HstSceneOnExit on_exit);
/** Model one real scene transition: on_exit(current), then on_enter(next). */
void hst_scene_switch_to(SceneManager* manager, uint32_t scene);
uint32_t hst_scene_current(SceneManager* manager);
/** Dispatch one event to the current scene, exactly like the GUI thread does. */
bool hst_scene_dispatch(SceneManager* manager, SceneManagerEvent event);

uint32_t scene_manager_get_scene_state(SceneManager* manager, uint32_t scene);
void scene_manager_set_scene_state(SceneManager* manager, uint32_t scene, uint32_t state);
void scene_manager_next_scene(SceneManager* manager, uint32_t next);
bool scene_manager_search_and_switch_to_previous_scene(SceneManager* manager, uint32_t previous);
bool scene_manager_search_and_switch_to_previous_scene_one_of(
    SceneManager* manager,
    const uint32_t* scenes,
    size_t count);
bool scene_manager_has_previous_scene(SceneManager* manager, uint32_t scene);

/* Custom events are queued by the worker thread and drained by the GUI thread:
 * the queue is what makes "an event that was posted before a stop" reachable. */
typedef struct ViewDispatcher ViewDispatcher;
ViewDispatcher* hst_view_dispatcher_alloc(void);
void view_dispatcher_send_custom_event(ViewDispatcher* dispatcher, uint32_t event);
void view_dispatcher_switch_to_view(ViewDispatcher* dispatcher, uint32_t view);
uint32_t hst_view_current(ViewDispatcher* dispatcher);
/** Drain the queue into the current scene handler; returns how many ran. */
size_t hst_view_dispatcher_pump(ViewDispatcher* dispatcher, SceneManager* manager);
size_t hst_event_queue_depth(ViewDispatcher* dispatcher);
void hst_event_queue_clear(ViewDispatcher* dispatcher);

void nfc_show_loading_popup(void* context, bool show);

/* ──────────────────────────── NFC protocol layer ──────────────────────── */

typedef enum {
    NfcProtocolInvalid = 0,
    NfcProtocolIso14443_3a,
    NfcProtocolIso14443_3b,
    NfcProtocolIso14443_4a,
    NfcProtocolIso14443_4b,
    NfcProtocolIso15693_3,
    NfcProtocolFelica,
    NfcProtocolMfUltralight,
    NfcProtocolMfClassic,
    NfcProtocolMfDesfire,
    NfcProtocolSlix,
    NfcProtocolSt25tb,
    NfcProtocolNtag4xx,
    NfcProtocolType4Tag,
    NfcProtocolEmv,
    NfcProtocolMfPlus,
    NfcProtocolNum,
} NfcProtocol;

typedef enum {
    NfcCommandContinue,
    NfcCommandStop,
} NfcCommand;

typedef struct {
    NfcProtocol protocol;
    void* instance;
    void* event_data;
} NfcGenericEvent;

typedef NfcCommand (*NfcGenericCallback)(NfcGenericEvent event, void* context);

typedef enum {
    NfcEventTypePollerReady,
    NfcEventTypeUserAbort,
} NfcEventType;

typedef struct {
    NfcEventType type;
} NfcEvent;

typedef NfcCommand (*NfcEventCallback)(NfcEvent event, void* context);

Nfc* hst_nfc_alloc(void);
Nfc* hst_nfc_instance(void);

/* ─────────────────────────── MIFARE Classic types ─────────────────────── */

#define MF_CLASSIC_TOTAL_BLOCKS_MAX  256u
#define MF_CLASSIC_TOTAL_SECTORS_MAX 40u
#define MF_CLASSIC_READ_MASK_SIZE    8u

typedef struct {
    uint8_t data[16];
} MfClassicBlock;

typedef struct {
    uint8_t data[6];
} MfClassicKey;

typedef enum {
    MfClassicKeyTypeA,
    MfClassicKeyTypeB,
} MfClassicKeyType;

typedef enum {
    MfClassicTypeMini,
    MfClassicType1k,
    MfClassicType4k,
    MfClassicTypeNum,
} MfClassicType;

typedef enum {
    MfClassicErrorNone,
    MfClassicErrorNotPresent,
    MfClassicErrorProtocol,
} MfClassicError;

typedef enum {
    MfClassicPollerModeRead,
    MfClassicPollerModeWrite,
    MfClassicPollerModeDictAttackStandard,
    MfClassicPollerModeDictAttackCUID,
    MfClassicPollerModeDictAttackEnhanced,
} MfClassicPollerMode;

typedef enum {
    MfClassicNestedPhaseNone,
    MfClassicNestedPhaseAnalyzePRNG,
    MfClassicNestedPhaseDictAttack,
    MfClassicNestedPhaseDictAttackVerify,
    MfClassicNestedPhaseDictAttackResume,
    MfClassicNestedPhaseCalibrate,
    MfClassicNestedPhaseRecalibrate,
    MfClassicNestedPhaseCollectNtEnc,
    MfClassicNestedPhaseFinished,
} MfClassicNestedPhase;

typedef enum {
    MfClassicPrngTypeUnknown,
    MfClassicPrngTypeNoTag,
    MfClassicPrngTypeWeak,
    MfClassicPrngTypeHard,
} MfClassicPrngType;

typedef enum {
    MfClassicBackdoorUnknown,
    MfClassicBackdoorNone,
    MfClassicBackdoorAuth1,
    MfClassicBackdoorAuth2,
    MfClassicBackdoorAuth3,
} MfClassicBackdoor;

typedef struct {
    uint8_t atqa[2];
    uint8_t sak;
    uint8_t uid[10];
    size_t uid_len;
} Iso14443_3aData;

typedef struct {
    Iso14443_3aData* iso14443_3a_data;
    MfClassicType type;
    uint32_t block_read_mask[MF_CLASSIC_READ_MASK_SIZE];
    uint64_t key_a_mask;
    uint64_t key_b_mask;
    MfClassicBlock block[MF_CLASSIC_TOTAL_BLOCKS_MAX];
} MfClassicData;

typedef enum {
    MfClassicPollerEventTypeRequestMode,
    MfClassicPollerEventTypeRequestReadSector,
    MfClassicPollerEventTypeRequestSectorTrailer,
    MfClassicPollerEventTypeRequestWriteBlock,
    MfClassicPollerEventTypeRequestKey,
    MfClassicPollerEventTypeNextSector,
    MfClassicPollerEventTypeDataUpdate,
    MfClassicPollerEventTypeFoundKeyA,
    MfClassicPollerEventTypeFoundKeyB,
    MfClassicPollerEventTypeKeyAttackStart,
    MfClassicPollerEventTypeKeyAttackStop,
    MfClassicPollerEventTypeKeyAttackNextSector,
    MfClassicPollerEventTypeCardDetected,
    MfClassicPollerEventTypeCardLost,
    MfClassicPollerEventTypeSuccess,
    MfClassicPollerEventTypeFail,
} MfClassicPollerEventType;

typedef struct {
    MfClassicPollerMode mode;
    const MfClassicData* data;
} MfClassicPollerEventDataRequestMode;

typedef struct {
    uint8_t current_sector;
} MfClassicPollerEventDataDictAttackNextSector;

typedef struct {
    uint8_t sectors_read;
    uint8_t keys_found;
    uint8_t current_sector;
    MfClassicNestedPhase nested_phase;
    MfClassicPrngType prng_type;
    MfClassicBackdoor backdoor;
    uint16_t nested_target_key;
    uint16_t msb_count;
    /* Retry accounting the real poller now publishes per event: a failed
     * block/re-auth is retried MF_CLASSIC_BLOCK_RETRY_MAX times before the
     * phase gives up, and the app draws it. */
    uint8_t retry_count;
    uint8_t retry_max;
} MfClassicPollerEventDataUpdate;

typedef struct {
    MfClassicKey key;
    MfClassicKeyType key_type;
    bool key_provided;
} MfClassicPollerEventDataKeyRequest;

typedef struct {
    uint8_t sector_num;
    MfClassicKey key;
    MfClassicKeyType key_type;
    bool key_provided;
} MfClassicPollerEventDataReadSectorRequest;

typedef struct {
    uint8_t sector_num;
    MfClassicBlock sector_trailer;
    bool sector_trailer_provided;
} MfClassicPollerEventDataSectorTrailerRequest;

typedef struct {
    uint8_t block_num;
    MfClassicBlock write_block;
    bool write_block_provided;
} MfClassicPollerEventDataWriteBlockRequest;

typedef struct {
    uint8_t current_sector;
} MfClassicPollerEventKeyAttackData;

typedef union {
    MfClassicError error;
    MfClassicPollerEventDataRequestMode poller_mode;
    MfClassicPollerEventDataDictAttackNextSector next_sector_data;
    MfClassicPollerEventDataKeyRequest key_request_data;
    MfClassicPollerEventDataUpdate data_update;
    MfClassicPollerEventDataReadSectorRequest read_sector_request_data;
    MfClassicPollerEventKeyAttackData key_attack_data;
    MfClassicPollerEventDataSectorTrailerRequest sec_tr_data;
    MfClassicPollerEventDataWriteBlockRequest write_block_data;
} MfClassicPollerEventData;

typedef struct {
    MfClassicPollerEventType type;
    MfClassicPollerEventData* data;
} MfClassicPollerEvent;

uint8_t mf_classic_get_total_sectors_num(MfClassicType type);
uint8_t mf_classic_get_sector_trailer_num_by_sector(uint8_t sector);
bool mf_classic_is_block_read(const MfClassicData* data, uint8_t block_num);
bool mf_classic_is_card_read(const MfClassicData* data);
void mf_classic_get_read_sectors_and_keys(
    const MfClassicData* data,
    uint8_t* sectors_read,
    uint8_t* keys_found);
bool iso14443_3a_is_equal(const Iso14443_3aData* a, const Iso14443_3aData* b);

/* ───────────────────────── poller (tracked, real API) ─────────────────── */

NfcPoller* hst_poller_alloc(Nfc* nfc, NfcProtocol protocol, const char* file, int line);
void hst_poller_start(
    NfcPoller* poller,
    NfcGenericCallback callback,
    void* context,
    const char* file,
    int line);
void hst_poller_stop(NfcPoller* poller, const char* file, int line);
void hst_poller_free(NfcPoller* poller, const char* file, int line);
const MfClassicData* hst_poller_get_data(NfcPoller* poller, const char* file, int line);

#ifndef HST_STUB_IMPL
#define nfc_poller_alloc(nfc, protocol) hst_poller_alloc((nfc), (protocol), __FILE__, __LINE__)
#define nfc_poller_start(poller, callback, context) \
    hst_poller_start((poller), (callback), (context), __FILE__, __LINE__)
#define nfc_poller_stop(poller) hst_poller_stop((poller), __FILE__, __LINE__)
#define nfc_poller_free(poller) hst_poller_free((poller), __FILE__, __LINE__)
#define nfc_poller_get_data(poller) hst_poller_get_data((poller), __FILE__, __LINE__)
#endif

/** Simulate the NFC worker thread delivering one poller event to the callback
 * that nfc_poller_start() registered.  Returns true when the callback asked the
 * worker to stop (which is what really happens on the device). */
bool hst_poller_deliver(NfcPoller* poller, MfClassicPollerEvent* event);
bool hst_poller_worker_running(NfcPoller* poller);
MfClassicData* hst_poller_data(NfcPoller* poller);

/* ─────────────────────────── keys_dict / streams ──────────────────────── */

typedef enum {
    KeysDictModeOpenExisting,
    KeysDictModeOpenAlways,
} KeysDictMode;

typedef struct Stream Stream;

bool keys_dict_check_presence(const char* path);
size_t keys_dict_get_total_keys(KeysDict* instance);
bool keys_dict_rewind(KeysDict* instance);
bool keys_dict_get_next_key(KeysDict* instance, uint8_t* key, size_t key_size);
void keys_dict_free(KeysDict* instance);
KeysDict* keys_dict_alloc(const char* path, KeysDictMode mode, size_t key_size);

#ifndef HST_STUB_IMPL
#define keys_dict_check_presence(path) hst_dict_presence((path), __FILE__, __LINE__)
#define keys_dict_alloc(path, mode, key_size) \
    hst_dict_alloc((path), (mode), (key_size), __FILE__, __LINE__)
#define keys_dict_free(dict) hst_dict_free((dict), __FILE__, __LINE__)
#define keys_dict_get_total_keys(dict) hst_dict_total_keys((dict), __FILE__, __LINE__)
#define keys_dict_rewind(dict) hst_dict_rewind((dict), __FILE__, __LINE__)
#define keys_dict_get_next_key(dict, key, key_size) \
    hst_dict_next_key((dict), (key), (key_size), __FILE__, __LINE__)
#endif

/* The firmware builds a KeysDict by hand for the CUID dictionary
 * (nfc_scene_mf_classic_dict_attack.c:242-283), so the stream entry points are
 * called directly by it and are tracked like the dictionary itself. */
bool hst_dict_presence(const char* path, const char* file, int line);
KeysDict* hst_dict_alloc(const char* path, KeysDictMode mode, size_t key_size, const char* file, int line);
void hst_dict_free(KeysDict* dict, const char* file, int line);
size_t hst_dict_total_keys(KeysDict* dict, const char* file, int line);
bool hst_dict_rewind(KeysDict* dict, const char* file, int line);
bool hst_dict_next_key(KeysDict* dict, uint8_t* key, size_t key_size, const char* file, int line);

Stream* buffered_file_stream_alloc(Storage* storage);
bool buffered_file_stream_open(Stream* stream, const char* path, uint32_t access, int open_mode);
void buffered_file_stream_close(Stream* stream);
void stream_free(Stream* stream);

#ifndef HST_STUB_IMPL
#define buffered_file_stream_alloc(storage) hst_stream_alloc((storage), __FILE__, __LINE__)
#define buffered_file_stream_open(stream, path, access, mode) \
    hst_stream_open((stream), (path), (access), (mode), __FILE__, __LINE__)
#define buffered_file_stream_close(stream) hst_stream_close((stream), __FILE__, __LINE__)
#define stream_free(stream) hst_stream_free((stream), __FILE__, __LINE__)
#endif

Stream* hst_stream_alloc(Storage* storage, const char* file, int line);
bool hst_stream_open(Stream* stream, const char* path, uint32_t access, int open_mode, const char* file, int line);
void hst_stream_close(Stream* stream, const char* file, int line);
void hst_stream_free(Stream* stream, const char* file, int line);

/* The raw malloc()/free() the firmware uses for the CUID bitmap and for its own
 * KeysDict (nfc_scene_mf_classic_dict_attack.c:242, 255, 261, 277). */
#ifndef HST_STUB_IMPL
#define malloc(size) hst_alloc((size), HstObjBlock, "malloc", __FILE__, __LINE__)
#define free(ptr)    hst_free((ptr), "free", __FILE__, __LINE__)
#endif

/* ───────────────────────────── storage / fs ───────────────────────────── */

typedef enum {
    FSAM_READ = 1,
    FSAM_WRITE = 2,
    FSAM_READ_WRITE = (FSAM_READ | FSAM_WRITE),
} FS_AccessMode;

typedef enum {
    FSOM_OPEN_EXISTING,
    FSOM_OPEN_ALWAYS,
    FSOM_OPEN_APPEND,
    FSOM_CREATE_NEW,
    FSOM_CREATE_ALWAYS,
} FS_OpenMode;

typedef enum {
    FSE_OK,
    FSE_NOT_READY,
    FSE_EXIST,
    FSE_NOT_EXIST,
    FSE_INVALID_PARAMETER,
    FSE_DENIED,
    FSE_INVALID_NAME,
    FSE_INTERNAL,
    FSE_NOT_IMPLEMENTED,
    FSE_ALREADY_OPEN,
} FS_Error;

#define RECORD_STORAGE "storage"
/* Same shape as the firmware's EXT_PATH: the caller concatenates more path
 * segments after it (e.g. NFC_APP_FOLDER "/assets/..."). */
#define EXT_PATH(path) "/ext/" path

Storage* furi_record_open(const char* name);
void furi_record_close(const char* name);

FS_Error storage_common_stat(Storage* storage, const char* path, void* info);
FS_Error storage_common_copy(Storage* storage, const char* src, const char* dst);
FS_Error storage_common_remove(Storage* storage, const char* path);

/* ─────────────────────────────── nfc device ──────────────────────────── */

typedef enum {
    NfcDeviceNameTypeFull,
    NfcDeviceNameTypeName,
    NfcDeviceNameTypeShort,
} NfcDeviceNameType;

NfcDevice* hst_nfc_device_alloc(void);
const void* nfc_device_get_data(const NfcDevice* device, NfcProtocol protocol);
bool nfc_device_set_data(NfcDevice* device, NfcProtocol protocol, const void* data);
const uint8_t* nfc_device_get_uid(const NfcDevice* device, size_t* uid_len);
NfcProtocol nfc_device_get_protocol(const NfcDevice* device);
const char* nfc_device_get_name(const NfcDevice* device, NfcDeviceNameType type);

/* ─────────────────────────────── dict attack ─────────────────────────── */

typedef enum {
    DictAttackEventSkipPressed,
} DictAttackEvent;

typedef void (*DictAttackCallback)(DictAttackEvent event, void* context);

void dict_attack_reset(DictAttack* view);
void dict_attack_set_header(DictAttack* view, const char* header);
void dict_attack_set_card_state(DictAttack* view, bool detected);
void dict_attack_set_total_dict_keys(DictAttack* view, size_t total);
void dict_attack_set_sectors_total(DictAttack* view, uint8_t total);
void dict_attack_set_sectors_read(DictAttack* view, uint8_t read);
void dict_attack_set_keys_found(DictAttack* view, uint8_t found);
void dict_attack_set_current_dict_key(DictAttack* view, size_t current);
void dict_attack_set_current_sector(DictAttack* view, uint8_t sector);
void dict_attack_set_key_attack(DictAttack* view, uint8_t sector);
void dict_attack_reset_key_attack(DictAttack* view);
void dict_attack_set_nested_phase(DictAttack* view, int phase);
void dict_attack_set_prng_type(DictAttack* view, MfClassicPrngType type);
void dict_attack_set_backdoor(DictAttack* view, MfClassicBackdoor backdoor);
void dict_attack_set_nested_target_key(DictAttack* view, uint16_t key);
void dict_attack_set_msb_count(DictAttack* view, uint16_t count);
void dict_attack_set_callback(DictAttack* view, DictAttackCallback callback, void* context);
void dict_attack_set_retry(DictAttack* view, uint8_t retry_count, uint8_t retry_max);
void dict_attack_set_load_time(DictAttack* view, uint32_t load_ms);
void dict_attack_set_starting(DictAttack* view, bool starting);
void dict_attack_set_pass(DictAttack* view, uint8_t pass, uint8_t pass_max);
uint32_t furi_get_tick(void);

/* ─────────────────────── mf classic key cache (read path) ─────────────── */

void mf_classic_key_cache_reset(MfClassicKeyCache* cache);
bool mf_classic_key_cache_load(MfClassicKeyCache* cache, const uint8_t* uid, size_t uid_len);
bool mf_classic_key_cache_get_next_key(
    MfClassicKeyCache* cache,
    uint8_t* sector_num,
    MfClassicKey* key,
    MfClassicKeyType* key_type);
void mf_classic_key_cache_save(MfClassicKeyCache* cache, const void* data);

/* ─────────────────────────── mf classic render ────────────────────────── */

typedef enum {
    NfcProtocolFormatTypeFull,
    NfcProtocolFormatTypeShort,
    NfcProtocolFormatTypePartial,
} NfcProtocolFormatType;

void nfc_render_mf_classic_info(const MfClassicData* data, int format, FuriString* str);void nfc_render_mf_classic_dump(const MfClassicData* data, FuriString* str);
void nfc_append_filename_string_when_present(NfcApp* app, FuriString* str);
void nfc_protocol_support_common_submenu_callback(void* context, uint32_t index);
void chameleon_disconnect(void);
/* The real macro emits the plugin descriptor; the host build calls
 * nfc_protocol_support_mf_classic directly, so it expands to nothing. */
#define NFC_PROTOCOL_SUPPORT_PLUGIN(name, protocol)
bool nfc_protocol_support_common_on_event_empty(NfcApp* app, SceneManagerEvent event);
void nfc_protocol_support_common_on_enter_empty(NfcApp* app);
void nfc_supported_cards_load_cache(NfcSupportedCards* cards);
void nfc_blink_read_start(NfcApp* app);
void nfc_blink_stop(NfcApp* app);
int32_t dolphin_deed(uint32_t deed);
#define DolphinDeedNfcReadSuccess 1

/* ─────────────────────────── nfc diag (real code) ─────────────────────── */

typedef enum {
    NfcDiagStageField = 0,
    NfcDiagStageReqa,
    NfcDiagStageAtqa,
    NfcDiagStageSdd,
    NfcDiagStageSelect,
    NfcDiagStageRelease,
} NfcDiagStage;

typedef struct {
    NfcDiagStage stage;
    uint8_t atqa[2];
    uint8_t uid[4];
    uint8_t sak;
} NfcDiagReport;

NfcDiagStage nfc_diag_probe(NfcDiagReport* report);
const char* nfc_diag_stage_name(NfcDiagStage stage);
const char* nfc_diag_stage_hint(NfcDiagStage stage);

typedef enum {
    FuriHalNfcErrorNone = 0,
    FuriHalNfcErrorCommunication,
    FuriHalNfcErrorDataFormat,
    FuriHalNfcErrorTimeout,
} FuriHalNfcError;

typedef enum {
    FuriHalNfcaShortFrameSensReq,
    FuriHalNfcaShortFrameAllReq,
} FuriHalNfcaShortFrame;

FuriHalNfcError furi_hal_nfc_is_hal_ready(void);
FuriHalNfcError furi_hal_nfc_poller_field_on(void);
FuriHalNfcError furi_hal_nfc_low_power_mode_start(void);
FuriHalNfcError furi_hal_nfc_low_power_mode_stop(void);
FuriHalNfcError furi_hal_nfc_iso14443a_poller_trx_short_frame(FuriHalNfcaShortFrame frame);
FuriHalNfcError furi_hal_nfc_iso14443a_rx_sdd_frame(uint8_t* buffer, size_t buffer_size, size_t* bits);
FuriHalNfcError furi_hal_nfc_iso14443a_tx_sdd_frame(const uint8_t* buffer, size_t bits);
void furi_delay_ms(uint32_t ms);
uint32_t esp_timer_get_time(void);
void fw_diag_log(const char* fmt, ...);
void furi_hal_nfc_get_backend_name_hst(void);
const char* furi_hal_nfc_get_backend_name(void);
size_t heap_caps_get_free_size(int caps);
#define MALLOC_CAP_INTERNAL 0

/* ─────────────── scripted PICC: ISO/IEC 14443-3 6.4 states ──────────────
 *
 * nfc_diag.c is the one firmware path that talks to the PICC frame by frame,
 * so the shim scripts a PICC instead of a table of "the deepest stage answers".
 * The states and the frames that move between them are ISO/IEC 14443-3 6.4:
 *
 *   IDLE   --REQA(0x26) or WUPA(0x52)--> READY --SDD(0x93 0x20)--> READY
 *   READY  --SELECT(0x93 0x70 UID BCC CRC)--> ACTIVE
 *   ACTIVE --HLTA(0x50)--> HALT            (a refused AUTH halts by itself)
 *   HALT   --WUPA(0x52)--> READY            (REQA is ignored)
 *   any    --field off--> IDLE
 *
 * HALT is what the field report needs and what the old table could not say:
 * mid-crack the tag is HALTed by its own answer to a refused AUTH, the poller
 * gives up, and the probe has to wake the tag with WUPA - a REQA-only probe
 * reports "no tag" while the tag is still on the coil. */

typedef enum {
    HstCardIdle, /**< No activation yet: answers REQA and WUPA. */
    HstCardReady, /**< Answered REQA/WUPA: anticollision running. */
    HstCardActive, /**< Answered SELECT: ignores REQA and WUPA. */
    HstCardHalt, /**< HALTed (refused AUTH / HLTA): answers only WUPA. */
} HstCardState;

const char* hst_card_state_name(HstCardState state);

/** Which 7-bit frame the HAL really puts on the wire. */
typedef enum {
    HstCardBackendIso14443a, /**< Frames are sent as the caller asked (ST25R/WS1850). */
    HstCardBackendPn532Wake, /**< Current PN532 HAL: pn532_wake_picc(), i.e. InSelect
                              *  (WUPA) on a listed target or a real carrier
                              *  off/on cycle before the re-poll. */
    HstCardBackendPn532DropsFrame, /**< Pre-fix PN532 HAL (revision a28823c5,
                                    *  "UNUSED(frame); PN532 always does REQA
                                    *  internally"): every short frame becomes
                                    *  InListPassiveTarget, i.e. REQA, with no
                                    *  field cycle.  This is the report. */
} HstCardBackend;

void hst_set_card_backend(HstCardBackend backend);
void hst_set_card_present(bool present);
/** Model what the front-end reset does to the PICC.  The firmware claims its
 * "field off" returns the PICC to IDLE (furi_hal_nfc.c:2255-2261), but it never
 * checks that the PN532 accepted the RFConfiguration command, so on a unit where
 * the field stays up the HALT survives - that is the state the report shows.
 * true (default): the reset really is a field drop.  false: it is a no-op as
 * far as the PICC is concerned. */
void hst_set_front_end_reset_effective(bool effective);
/** Model the PICC's own reaction to a refused AUTH: it NAKs, then HALTs. */
void hst_card_auth_refused(void);
HstCardState hst_card_state(void);
int hst_card_auth_refusals(void);
/** Short frames the app asked for, and short frames that reached the card. */
int hst_card_asked(FuriHalNfcaShortFrame frame);
int hst_card_on_wire(FuriHalNfcaShortFrame frame);
/** Anticollision/SELECT frames the card answered. */
int hst_card_sdd_frames(void);
/** How many short frames the HAL's own wake path had to cycle the carrier for
 * (pn532_wake_picc(): InSelect failed, so the field was dropped and re-polled). */
int hst_card_hal_wakes(void);
/** How many times the carrier was brought up: nfc_diag_probe() does that once
 * per probe, so this counts the probes the firmware ran. */
int hst_card_probes(void);

/* What the current screen says.  The user report is about the words on the
 * screen, so the tests assert on those words instead of on an internal enum.
 * widget_reset()/popup_reset() clear it, exactly like the real widgets. */
#define HST_SCREEN_SIZE 512
const char* hst_screen_text(void);
bool hst_screen_contains(const char* needle);
void hst_screen_clear(void);

uint64_t bit_lib_bytes_to_num_be(const uint8_t* data, size_t len);

/* ─────────────────────────── protocol support glue ────────────────────── */

typedef enum {
    NfcProtocolFeatureNone = 0,
    NfcProtocolFeatureEmulateUid = 1UL << 0,
    NfcProtocolFeatureEmulateFull = 1UL << 1,
    NfcProtocolFeatureEditUid = 1UL << 2,
    NfcProtocolFeatureMoreInfo = 1UL << 3,
    NfcProtocolFeatureWrite = 1UL << 4,
} NfcProtocolFeature;

typedef enum {
    NfcProtocolSupportSceneInfo,
    NfcProtocolSupportSceneMoreInfo,
    NfcProtocolSupportSceneRead,
    NfcProtocolSupportSceneReadMenu,
    NfcProtocolSupportSceneReadSuccess,
    NfcProtocolSupportSceneSavedMenu,
    NfcProtocolSupportSceneSaveName,
    NfcProtocolSupportSceneEmulate,
    NfcProtocolSupportSceneWrite,
    NfcProtocolSupportSceneRpc,
    NfcProtocolSupportSceneCount,
} NfcProtocolSupportScene;

typedef void (*NfcProtocolSupportOnEnter)(NfcApp* instance);
typedef bool (*NfcProtocolSupportOnEvent)(NfcApp* instance, SceneManagerEvent event);

typedef struct {
    NfcProtocolSupportOnEnter on_enter;
    NfcProtocolSupportOnEvent on_event;
} NfcProtocolSupportSceneBase;

typedef struct {
    const uint32_t features;
    NfcProtocolSupportSceneBase scene_info;
    NfcProtocolSupportSceneBase scene_more_info;
    NfcProtocolSupportSceneBase scene_read;
    NfcProtocolSupportSceneBase scene_read_menu;
    NfcProtocolSupportSceneBase scene_read_success;
    NfcProtocolSupportSceneBase scene_saved_menu;
    NfcProtocolSupportSceneBase scene_save_name;
    NfcProtocolSupportSceneBase scene_emulate;
    NfcProtocolSupportSceneBase scene_write;
} NfcProtocolSupportBase;

typedef void (*NfcProtocolSupportCommonOnEnter)(NfcApp* instance);
typedef bool (*NfcProtocolSupportCommonOnEvent)(NfcApp* instance, SceneManagerEvent event);
typedef void (*NfcProtocolSupportCommonOnExit)(NfcApp* instance);

typedef struct {
    NfcProtocolSupportCommonOnEnter on_enter;
    NfcProtocolSupportCommonOnEvent on_event;
    NfcProtocolSupportCommonOnExit on_exit;
} NfcProtocolSupportCommonSceneBase;

extern const NfcProtocolSupportBase nfc_protocol_support_mf_classic;

/* ─────────────────────────────── app instance ─────────────────────────── */

#define NFC_APP_FOLDER                       EXT_PATH("nfc")
#define NFC_APP_MF_CLASSIC_DICT_USER_PATH    (NFC_APP_FOLDER "/assets/mf_classic_dict_user.nfc")
#define NFC_APP_MF_CLASSIC_DICT_USER_NESTED_PATH \
    (NFC_APP_FOLDER "/assets/mf_classic_dict_user_nested.nfc")
#define NFC_APP_MF_CLASSIC_DICT_SYSTEM_PATH (NFC_APP_FOLDER "/assets/mf_classic_dict.nfc")
#define NFC_APP_MF_CLASSIC_DICT_SYSTEM_NESTED_PATH \
    (NFC_APP_FOLDER "/assets/mf_classic_dict_nested.nfc")
#define NFC_NAME_SIZE              22
#define NFC_TEXT_STORE_SIZE        128
#define NFC_BYTE_INPUT_STORE_SIZE  16

typedef struct {
    KeysDict* dict;
    uint8_t sectors_total;
    uint8_t sectors_read;
    uint8_t current_sector;
    uint8_t keys_found;
    size_t dict_keys_total;
    size_t dict_keys_current;
    bool is_key_attack;
    uint8_t key_attack_current_sector;
    bool is_card_present;
    MfClassicNestedPhase nested_phase;
    MfClassicPrngType prng_type;
    MfClassicBackdoor backdoor;
    uint16_t nested_target_key;
    uint16_t msb_count;
    bool enhanced_dict;
    uint16_t current_key_idx;
    uint8_t* cuid_key_indices_bitmap;
    /* The crack now builds the bitmap and a 7-byte-per-key table in one CUID
     * pass, so a key lookup is a memcpy from RAM instead of a re-read, and it
     * exposes the load timing and the pass counter to the view. */
    uint8_t* cuid_keys;
    uint32_t load_ms;
    uint8_t crack_pass;
    bool starting;
    /* Per-block / per-phase retry accounting the scene draws. */
    uint8_t retry_count;
    uint8_t retry_max;
} NfcMfClassicDictAttackContext;

/* The field order of the real NfcApp is irrelevant to the units under test;
 * the names are what the firmware reads. */
struct NfcApp {
    Storage* storage;
    ViewDispatcher* view_dispatcher;
    NotificationApp* notifications;
    SceneManager* scene_manager;

    char text_store[NFC_TEXT_STORE_SIZE + 1];
    FuriString* text_box_store;
    uint8_t byte_input_store[NFC_BYTE_INPUT_STORE_SIZE];

    NfcDetectedProtocols* detected_protocols;

    Submenu* submenu;
    Popup* popup;
    TextBox* text_box;
    Widget* widget;
    DictAttack* dict_attack;

    Nfc* nfc;
    NfcPoller* poller;
    NfcScanner* scanner;
    NfcListener* listener;

    NfcMfClassicDictAttackContext nfc_dict_context;
    MfClassicKeyCache* mfc_key_cache;
    NfcSupportedCards* nfc_supported_cards;

    NfcDevice* nfc_device;
    FuriString* file_path;
    FuriString* file_name;
    FuriTimer* timer;
};

typedef NfcApp NfcApp;

void chameleon_is_connected_set(bool connected);bool chameleon_is_connected(void);

/* Read path: the scenes the exported mf_classic / nfc_scene_read functions
 * are wired to.  Provided by the generated glue in units_read.c. */
void nfc_protocol_support_read_build_view(NfcApp* instance);
void nfc_protocol_support_chameleon_read_worker_start(NfcApp* instance);
void nfc_protocol_support_chameleon_read_worker_stop(void);
NfcProtocolSupportBase* nfc_protocol_support_get(NfcProtocol protocol, NfcApp* instance);

NfcProtocol nfc_detected_protocols_get_selected(NfcDetectedProtocols* protocols);
NfcListener* nfc_listener_alloc(Nfc* nfc, NfcProtocol protocol, const void* data);
void nfc_listener_start(NfcListener* listener, NfcGenericCallback callback, void* context);

enum {
    SubmenuIndexCommonMax = 100,
    SubmenuIndexCommonWrite = 101,
};

typedef enum {
    NfcSceneSaveConfirmStateDetectReader,
    NfcSceneSaveConfirmStateCrackNonces,
} NfcSceneSaveConfirmState;

#define DolphinDeedNfcDetectReader 2

/* The surfaces the generated units expose to the test. */
void nfc_scene_mf_classic_dict_attack_on_enter(void* context);
bool nfc_scene_mf_classic_dict_attack_on_event(void* context, SceneManagerEvent event);
void nfc_scene_mf_classic_dict_attack_on_exit(void* context);

void nfc_scene_read_on_enter(void* context);
bool nfc_scene_read_on_event(void* context, SceneManagerEvent event);
void nfc_scene_read_on_exit(void* context);

/* FuriTimer: the read-scene watchdog.  Only its lifetime is modelled. */
FuriTimer* furi_timer_alloc(void (*callback)(void* context), int type, void* context);
void furi_timer_start(FuriTimer* timer, uint32_t ticks);
void furi_timer_stop(FuriTimer* timer);
void furi_timer_free(FuriTimer* timer);
uint32_t furi_ms_to_ticks(uint32_t ms);
#define FuriTimerTypePeriodic 0
#define FuriTimerTypeOnce     1

/* Test control: how the scripted card and the scripted front-end behave. */
void hst_setup(void);
NfcApp* hst_app(void);
void hst_phase(const char* phase);
int hst_pump(NfcApp* app);
void hst_press_center_button(NfcApp* app);
void hst_press_dict_attack_skip(NfcApp* app);
uint32_t hst_notification_count(void);
int hst_record_refs(void);
int hst_hal_call_count(void);
void hst_set_hal_ready(bool ready);
void hst_test_fail(const char* msg, const char* file, int line);

#define HST_CHECK(cond, msg) ((cond) ? (void)0 : hst_test_fail((msg), __FILE__, __LINE__))
void hst_worker_card_detected(NfcApp* app);
void hst_worker_card_lost(NfcApp* app);
void hst_worker_data_update(NfcApp* app);
void hst_worker_success(NfcApp* app);
void hst_worker_fail(NfcApp* app);
void hst_worker_request_mode(NfcApp* app);
void hst_worker_request_key(NfcApp* app);
void hst_worker_next_sector(NfcApp* app);
void hst_read_worker_request_mode(NfcApp* app);
void hst_read_worker_success(NfcApp* app);
void hst_read_worker_card_lost(NfcApp* app);
void hst_read_worker_incomplete(NfcApp* app);
void hst_set_key_cache(bool present);
void hst_set_card_read(bool read);
void hst_set_cuid_dict(bool present);
void hst_set_user_dict(bool present);
void hst_set_system_dict(bool present);
void hst_set_diag_stage(NfcDiagStage stage);
