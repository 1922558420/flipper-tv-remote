#include "remote_ir.h"

#include <bt/bt_service/bt.h>
#include <extra_profiles/hid_profile.h>
#include <furi.h>
#include <furi_hal.h>
#include <gui/gui.h>
#include <gui/view_dispatcher.h>
#include <hid_usage_consumer.h>
#include <hid_usage_keyboard.h>
#include <stdatomic.h>
#include <toolbox/saved_struct.h>

#define REMOTE_MODE_PATH REMOTE_DATA_DIR "/mode"
#define REMOTE_MODE_MAGIC 0xa7
#define REMOTE_MODE_VERSION 1

typedef enum {
    ButtonBack,
    ButtonUp,
    ButtonPlay,
    ButtonPower,
    ButtonLeft,
    ButtonEnter,
    ButtonRight,
    ButtonSetup,
    ButtonQuiet,
    ButtonDown,
    ButtonLoud,
    ButtonMute,
    ButtonCount,
} RemoteButton;

typedef struct {
    const char* label;
    uint16_t key;
    bool consumer;
    const char* ir_file;
} RemoteCommand;

static const RemoteCommand commands[ButtonCount] = {
    [ButtonBack] = {"Back", HID_KEYBOARD_ESCAPE, false, NULL},
    [ButtonUp] = {"Up", HID_KEYBOARD_UP_ARROW, false, NULL},
    [ButtonPlay] = {"Play", HID_CONSUMER_PLAY_PAUSE, true, NULL},
    [ButtonPower] = {"Power", 0, false, "power"},
    [ButtonLeft] = {"Left", HID_KEYBOARD_LEFT_ARROW, false, NULL},
    [ButtonEnter] = {"Enter", HID_KEYBOARD_RETURN, false, NULL},
    [ButtonRight] = {"Right", HID_KEYBOARD_RIGHT_ARROW, false, NULL},
    [ButtonSetup] = {"Setup", 0, false, NULL},
    [ButtonQuiet] = {"Vol-", HID_CONSUMER_VOLUME_DECREMENT, true, "vol_down"},
    [ButtonDown] = {"Down", HID_KEYBOARD_DOWN_ARROW, false, NULL},
    [ButtonLoud] = {"Vol+", HID_CONSUMER_VOLUME_INCREMENT, true, "vol_up"},
    [ButtonMute] = {"Mute", HID_CONSUMER_MUTE, true, "mute"},
};

static const RemoteButton ir_buttons[] = {ButtonPower, ButtonLoud, ButtonQuiet, ButtonMute};
static const char* const ir_library_keys[ButtonCount] = {
    [ButtonPower] = "Power",
    [ButtonLoud] = "Vol_up",
    [ButtonQuiet] = "Vol_dn",
    [ButtonMute] = "Mute",
};
static const char* const pairing_failed = "Bluetooth unavailable";

typedef enum {
    IrActionTest,
    IrActionScan,
    IrActionKeep,
    IrActionCount,
} IrAction;

typedef enum {
    ScreenRemote,
    ScreenSetup,
    ScreenIrKeys,
    ScreenIrBrowse,
    ScreenLearning,
    ScreenSave,
} RemotePage;

typedef struct {
    RemotePage page;
    bool modern;
    bool learned[ButtonCount];
    bool pending[ButtonCount];
    bool ble_ready;
    BtStatus bt_status;
    RemoteButton selected;
    uint8_t menu_index;
    RemoteButton learning_button;
    const char* notice;
    bool use_library;
    size_t code_index;
    size_t code_count;
    IrAction action;
    bool scanning;
} RemoteScreen;

typedef struct {
    RemoteScreen screen;
    View* view;
    ViewDispatcher* dispatcher;
    Bt* bt;
    FuriHalBleProfileBase* hid;
    Storage* storage;
    InfraredWorker* receiver;
    RemoteIrLibrary* library;
    RemoteIrSignal signal;
    RemoteIrSignal* pending[2][ButtonCount];
    atomic_bool captured;
    atomic_uchar bt_status;
    uint32_t notice_start;
    uint32_t last_scan_tick;
} RemoteApp;

static bool button_uses_ir(RemoteButton button, bool modern) {
    return button == ButtonPower || (!modern && commands[button].ir_file != NULL);
}

static void remote_draw_row(Canvas* canvas, uint8_t row, const char* label, bool selected) {
    uint8_t y = 12 + row * 11;
    if(selected) {
        canvas_draw_box(canvas, 2, y, 124, 10);
        canvas_set_color(canvas, ColorWhite);
    }
    canvas_draw_str(canvas, 6, y + 8, label);
    canvas_set_color(canvas, ColorBlack);
}

static void remote_draw_browser(Canvas* canvas, const RemoteScreen* screen) {
    char heading[28];
    snprintf(
        heading,
        sizeof(heading),
        "%s   %lu/%lu",
        commands[screen->learning_button].label,
        (unsigned long)(screen->code_index + 1),
        (unsigned long)screen->code_count);
    canvas_set_font(canvas, FontPrimary);
    canvas_draw_str(canvas, 4, 12, heading);
    canvas_set_font(canvas, FontSecondary);
    if(screen->scanning) {
        canvas_draw_str(canvas, 4, 32, "Trying TV codes...");
        canvas_draw_str(canvas, 4, 61, "OK or Back: pause");
        return;
    }

    static const char* const actions[] = {"Test", "Scan", "Keep"};
    canvas_draw_str(canvas, 4, 28, screen->notice ? screen->notice : "Up/Down: choose code");
    for(size_t i = 0; i < COUNT_OF(actions); i++) {
        uint8_t x = 1 + i * 42;
        if(screen->action == i) {
            canvas_draw_box(canvas, x, 35, 42, 15);
            canvas_set_color(canvas, ColorWhite);
        } else {
            canvas_draw_frame(canvas, x, 35, 42, 15);
        }
        canvas_draw_str_aligned(canvas, x + 21, 42, AlignCenter, AlignCenter, actions[i]);
        canvas_set_color(canvas, ColorBlack);
    }
    canvas_draw_str(canvas, 4, 62, "Left/Right + OK");
}

static uint8_t remote_ir_key_count(bool modern) {
    return modern ? 1 : COUNT_OF(ir_buttons);
}

static void remote_draw(Canvas* canvas, void* model) {
    const RemoteScreen* screen = model;
    canvas_clear(canvas);
    canvas_set_font(canvas, FontSecondary);
    if(screen->page == ScreenRemote) {
        canvas_draw_str(canvas, 2, 8, screen->modern ? "Apple TV / New" : "Apple TV / Old");
        const char* bt_label = !screen->ble_ready ?
                                   "BT error" :
                                   (screen->bt_status == BtStatusConnected ? "BT linked" : "BT pair");
        canvas_draw_str_aligned(canvas, 126, 8, AlignRight, AlignBottom, bt_label);
        for(size_t i = 0; i < ButtonCount; i++) {
            uint8_t x = (i % 4) * 32;
            uint8_t y = 11 + (i / 4) * 14;
            if(i == screen->selected) {
                canvas_draw_box(canvas, x, y, 32, 13);
                canvas_set_color(canvas, ColorWhite);
            } else {
                canvas_draw_frame(canvas, x, y, 32, 13);
            }
            canvas_draw_str_aligned(canvas, x + 16, y + 6, AlignCenter, AlignCenter, commands[i].label);
            canvas_set_color(canvas, ColorBlack);
        }
        const char* footer = screen->notice;
        if(!footer) {
            if(screen->selected == ButtonSetup) {
                footer = "OK: modes and IR";
            } else if(button_uses_ir(screen->selected, screen->modern)) {
                footer = screen->learned[screen->selected] ? "OK: send IR" : "Setup: choose TV IR";
            } else {
                footer = "OK: send Bluetooth";
            }
        }
        canvas_draw_str_aligned(canvas, 64, 63, AlignCenter, AlignBottom, footer);
    } else if(screen->page == ScreenSetup) {
        canvas_draw_str(canvas, 2, 9, "TV mode");
        remote_draw_row(canvas, 0, screen->modern ? "Old TV: IR volume" : "* Old TV: IR volume", screen->menu_index == 0);
        remote_draw_row(canvas, 1, screen->modern ? "* New TV: BT volume" : "New TV: BT volume", screen->menu_index == 1);
        remote_draw_row(canvas, 2, "Find TV codes", screen->menu_index == 2);
        remote_draw_row(canvas, 3, "Learn IR keys", screen->menu_index == 3);
    } else if(screen->page == ScreenIrKeys) {
        const char* title = screen->use_library ?
                                (screen->modern ? "TV codes / New TV" : "TV codes / Old TV") :
                                (screen->modern ? "Learn IR / New TV" : "Learn IR / Old TV");
        canvas_draw_str(canvas, 2, 9, title);
        uint8_t count = remote_ir_key_count(screen->modern);
        uint8_t first = screen->menu_index < 4 ? 0 : screen->menu_index - 3;
        for(size_t i = first; i <= count && i < first + 4u; i++) {
            if(i == count) {
                remote_draw_row(canvas, i - first, "Save TV config", screen->menu_index == i);
                break;
            }
            const RemoteButton button = ir_buttons[i];
            const char* status = screen->pending[button] ?
                                     "Ready" :
                                     (screen->learned[button] ? "Saved" : "Empty");
            char label[28];
            snprintf(label, sizeof(label), "%s  %s", commands[button].label, status);
            remote_draw_row(canvas, i - first, label, screen->menu_index == i);
        }
        canvas_draw_str(canvas, 4, 63, screen->notice ? screen->notice : "Set keys, then save config");
    } else if(screen->page == ScreenIrBrowse) {
        remote_draw_browser(canvas, screen);
    } else {
        canvas_set_font(canvas, FontPrimary);
        canvas_draw_str(canvas, 5, 13, commands[screen->learning_button].label);
        canvas_set_font(canvas, FontSecondary);
        if(screen->page == ScreenLearning) {
            canvas_draw_str(canvas, 5, 28, "Aim original remote at IR port");
            canvas_draw_str(canvas, 5, 41, "Press the matching button");
            canvas_draw_str(canvas, 5, 61, "Back: cancel");
        } else {
            canvas_draw_str(canvas, 5, 32, screen->notice ? screen->notice : "Signal captured");
            canvas_draw_str(canvas, 5, 61, "OK: keep     Back: discard");
        }
    }
}

static void remote_refresh(RemoteApp* app) {
    with_view_model(app->view, RemoteScreen * model, { *model = app->screen; }, true);
}

static void remote_notice(RemoteApp* app, const char* notice) {
    app->screen.notice = notice;
    app->notice_start = furi_get_tick();
}

static void remote_ir_path(char* path, size_t size, bool modern, RemoteButton button) {
    snprintf(path, size, REMOTE_DATA_DIR "/%s_%s.cfg", modern ? "new" : "old", commands[button].ir_file);
}

static const char* remote_config_path(bool modern) {
    return modern ? REMOTE_DATA_DIR "/new_tv.cfg" : REMOTE_DATA_DIR "/old_tv.cfg";
}

static bool remote_load_ir(RemoteApp* app, RemoteButton button, RemoteIrSignal* signal) {
    bool modern = app->screen.modern;
    if(remote_ir_config_load(app->storage, remote_config_path(modern), commands[button].ir_file, signal)) {
        return true;
    }
    char path[96];
    remote_ir_path(path, sizeof(path), modern, button);
    return remote_ir_load(app->storage, path, signal);
}

static void remote_read_ir_keys(RemoteApp* app) {
    for(size_t i = 0; i < COUNT_OF(ir_buttons); i++) {
        RemoteButton button = ir_buttons[i];
        app->screen.learned[button] = button_uses_ir(button, app->screen.modern) &&
                                      remote_load_ir(app, button, &app->signal);
        app->screen.pending[button] = app->pending[app->screen.modern][button] != NULL;
    }
}

static void remote_status_changed(BtStatus status, void* context) {
    RemoteApp* app = context;
    atomic_store(&app->bt_status, status);
}

static void remote_received(void* context, InfraredWorkerSignal* signal) {
    RemoteApp* app = context;
    if(!atomic_load(&app->captured) && remote_ir_capture(&app->signal, signal)) {
        atomic_store(&app->captured, true);
    }
}

static void remote_send(RemoteApp* app, RemoteButton button) {
    if(button_uses_ir(button, app->screen.modern)) {
        if(remote_load_ir(app, button, &app->signal)) {
            remote_ir_send(&app->signal);
            remote_notice(app, "IR sent");
        } else {
            app->screen.learned[button] = false;
            remote_notice(app, "Setup: choose TV IR");
        }
        return;
    }

    if(!app->hid || atomic_load(&app->bt_status) != BtStatusConnected) {
        remote_notice(app, app->hid ? "Pair TVPad in Apple TV" : pairing_failed);
        return;
    }
    const RemoteCommand* command = &commands[button];
    bool pressed = command->consumer ? ble_profile_hid_consumer_key_press(app->hid, command->key) :
                                       ble_profile_hid_kb_press(app->hid, command->key);
    furi_delay_ms(50);
    bool released = command->consumer ? ble_profile_hid_consumer_key_release(app->hid, command->key) :
                                        ble_profile_hid_kb_release(app->hid, command->key);
    remote_notice(app, pressed && released ? "Bluetooth sent" : "Bluetooth send failed");
}

static bool remote_grid_input(RemoteApp* app, InputKey key) {
    RemoteScreen* screen = &app->screen;
    if(key == InputKeyBack) return false;
    uint8_t row = screen->selected / 4;
    uint8_t col = screen->selected % 4;
    switch(key) {
    case InputKeyUp:
        row = (row + 2) % 3;
        break;
    case InputKeyDown:
        row = (row + 1) % 3;
        break;
    case InputKeyLeft:
        col = (col + 3) % 4;
        break;
    case InputKeyRight:
        col = (col + 1) % 4;
        break;
    case InputKeyOk:
        if(screen->selected == ButtonSetup) {
            screen->page = ScreenSetup;
            screen->menu_index = screen->modern ? 1 : 0;
        } else {
            remote_send(app, screen->selected);
        }
        return true;
    default:
        return true;
    }
    screen->selected = row * 4 + col;
    return true;
}

static void remote_open_library(RemoteApp* app) {
    RemoteScreen* screen = &app->screen;
    app->library =
        remote_ir_library_open(app->storage, ir_library_keys[screen->learning_button]);
    if(!app->library) {
        screen->notice = "TV library unavailable";
        return;
    }
    screen->code_count = remote_ir_library_count(app->library);
    if(!screen->code_count) {
        remote_ir_library_close(app->library);
        app->library = NULL;
        screen->notice = "No codes for this key";
        return;
    }
    screen->code_index = 0;
    screen->action = IrActionTest;
    screen->scanning = false;
    screen->page = ScreenIrBrowse;
}

static void remote_save_tv_config(RemoteApp* app) {
    RemoteScreen* screen = &app->screen;
    size_t count = remote_ir_key_count(screen->modern);
    const char* keys[COUNT_OF(ir_buttons)];
    const RemoteIrSignal* signals[COUNT_OF(ir_buttons)];
    RemoteIrSignal* previous[COUNT_OF(ir_buttons)] = {0};
    bool ready = true;
    for(size_t i = 0; i < count; i++) {
        RemoteButton button = ir_buttons[i];
        keys[i] = commands[button].ir_file;
        signals[i] = app->pending[screen->modern][button];
        if(!signals[i]) {
            previous[i] = malloc(sizeof(RemoteIrSignal));
            if(!previous[i] || !remote_load_ir(app, button, previous[i])) {
                ready = false;
                break;
            }
            signals[i] = previous[i];
        }
    }
    bool saved = ready && remote_ir_config_save(
                              app->storage, remote_config_path(screen->modern), keys, signals, count);
    for(size_t i = 0; i < count; i++) {
        free(previous[i]);
        if(saved) {
            RemoteButton button = ir_buttons[i];
            free(app->pending[screen->modern][button]);
            app->pending[screen->modern][button] = NULL;
        }
    }
    if(saved) remote_read_ir_keys(app);
    screen->notice = saved ? "TV config saved" :
                            (ready ? "Save failed. Try again." : "Set every IR key first");
}

static void remote_menu_input(RemoteApp* app, InputKey key) {
    RemoteScreen* screen = &app->screen;
    bool setup = screen->page == ScreenSetup;
    uint8_t count = setup ? 4 : remote_ir_key_count(screen->modern) + 1;
    if(key == InputKeyUp) {
        screen->menu_index = (screen->menu_index + count - 1) % count;
    } else if(key == InputKeyDown) {
        screen->menu_index = (screen->menu_index + 1) % count;
    } else if(key == InputKeyBack) {
        screen->page = setup ? ScreenRemote : ScreenSetup;
        if(!setup) screen->menu_index = screen->use_library ? 2 : 3;
    } else if(key == InputKeyOk && setup) {
        if(screen->menu_index >= 2) {
            screen->use_library = screen->menu_index == 2;
            screen->page = ScreenIrKeys;
            screen->menu_index = 0;
        } else {
            screen->modern = screen->menu_index == 1;
            uint8_t mode = screen->modern;
            bool saved = saved_struct_save(REMOTE_MODE_PATH, &mode, sizeof(mode), REMOTE_MODE_MAGIC, REMOTE_MODE_VERSION);
            remote_read_ir_keys(app);
            screen->page = ScreenRemote;
            if(!saved) remote_notice(app, "Mode not saved");
        }
    } else if(key == InputKeyOk && screen->menu_index == remote_ir_key_count(screen->modern)) {
        remote_save_tv_config(app);
    } else if(key == InputKeyOk) {
        screen->learning_button = ir_buttons[screen->menu_index];
        if(screen->use_library) {
            remote_open_library(app);
        } else {
            atomic_store(&app->captured, false);
            infrared_worker_rx_start(app->receiver);
            screen->page = ScreenLearning;
        }
    }
}

static bool remote_keep_ir(RemoteApp* app) {
    RemoteScreen* screen = &app->screen;
    RemoteIrSignal** pending = &app->pending[screen->modern][screen->learning_button];
    if(!*pending) *pending = malloc(sizeof(RemoteIrSignal));
    if(!*pending) {
        screen->notice = "Not enough memory";
        return false;
    }
    **pending = app->signal;
    screen->pending[screen->learning_button] = true;
    screen->page = ScreenIrKeys;
    return true;
}

static void remote_test_code(RemoteApp* app) {
    RemoteScreen* screen = &app->screen;
    if(remote_ir_library_read(app->library, screen->code_index, &app->signal)) {
        remote_ir_send(&app->signal);
        screen->notice = "Sent this code";
    } else {
        screen->notice = "Cannot read this code";
    }
    app->last_scan_tick = furi_get_tick();
}

static void remote_browser_input(RemoteApp* app, InputKey key) {
    RemoteScreen* screen = &app->screen;
    if(screen->scanning) {
        if(key == InputKeyOk || key == InputKeyBack) {
            screen->scanning = false;
            screen->action = IrActionTest;
            screen->notice = "Paused. Test or keep.";
        }
        return;
    }
    switch(key) {
    case InputKeyBack:
        remote_ir_library_close(app->library);
        app->library = NULL;
        screen->page = ScreenIrKeys;
        break;
    case InputKeyUp:
        if(screen->code_index) screen->code_index--;
        break;
    case InputKeyDown:
        if(screen->code_index + 1 < screen->code_count) screen->code_index++;
        break;
    case InputKeyLeft:
        screen->action = (screen->action + IrActionCount - 1) % IrActionCount;
        break;
    case InputKeyRight:
        screen->action = (screen->action + 1) % IrActionCount;
        break;
    case InputKeyOk:
        if(screen->action == IrActionTest) {
            remote_test_code(app);
        } else if(screen->action == IrActionScan) {
            screen->scanning = true;
            remote_test_code(app);
        } else if(!remote_ir_library_read(app->library, screen->code_index, &app->signal)) {
            screen->notice = "Cannot read this code";
        } else if(remote_keep_ir(app)) {
            remote_ir_library_close(app->library);
            app->library = NULL;
        }
        break;
    default:
        break;
    }
}

static bool remote_input(InputEvent* event, void* context) {
    if(event->type != InputTypeShort) return true;
    RemoteApp* app = context;
    RemoteScreen* screen = &app->screen;
    screen->notice = NULL;
    if(screen->page == ScreenRemote) {
        if(!remote_grid_input(app, event->key)) return false;
    } else if(screen->page == ScreenSetup || screen->page == ScreenIrKeys) {
        remote_menu_input(app, event->key);
    } else if(screen->page == ScreenIrBrowse) {
        remote_browser_input(app, event->key);
    } else if(event->key == InputKeyBack) {
        if(screen->page == ScreenLearning) infrared_worker_rx_stop(app->receiver);
        screen->page = ScreenIrKeys;
    } else if(event->key == InputKeyOk && screen->page == ScreenSave) {
        remote_keep_ir(app);
    }
    remote_refresh(app);
    return true;
}

static void remote_tick(void* context) {
    RemoteApp* app = context;
    RemoteScreen* screen = &app->screen;
    BtStatus status = atomic_load(&app->bt_status);
    bool redraw = screen->bt_status != status;
    screen->bt_status = status;
    if(screen->page == ScreenLearning && atomic_load(&app->captured)) {
        infrared_worker_rx_stop(app->receiver);
        screen->page = ScreenSave;
        redraw = true;
    }
    if(screen->page == ScreenIrBrowse && screen->scanning &&
       furi_get_tick() - app->last_scan_tick >= furi_ms_to_ticks(850)) {
        if(screen->code_index + 1 < screen->code_count) {
            screen->code_index++;
            remote_test_code(app);
        } else {
            screen->scanning = false;
            screen->action = IrActionTest;
            screen->notice = "End of TV codes";
        }
        redraw = true;
    }
    if(screen->page == ScreenRemote && screen->notice &&
       furi_get_tick() - app->notice_start >= furi_ms_to_ticks(1600)) {
        screen->notice = NULL;
        redraw = true;
    }
    if(redraw) remote_refresh(app);
}

static uint32_t remote_exit(void* context) {
    UNUSED(context);
    return VIEW_NONE;
}

int32_t apple_tv_remote_app(void* context) {
    UNUSED(context);
    RemoteApp* app = calloc(1, sizeof(RemoteApp));
    atomic_init(&app->captured, false);
    atomic_init(&app->bt_status, BtStatusOff);
    app->screen.selected = ButtonEnter;
    app->storage = furi_record_open(RECORD_STORAGE);
    storage_common_mkdir(app->storage, REMOTE_DATA_DIR);
    uint8_t mode;
    app->screen.modern =
        saved_struct_load(REMOTE_MODE_PATH, &mode, sizeof(mode), REMOTE_MODE_MAGIC, REMOTE_MODE_VERSION) &&
        mode == 1;
    remote_read_ir_keys(app);

    app->receiver = infrared_worker_alloc();
    infrared_worker_rx_set_received_signal_callback(app->receiver, remote_received, app);

    Gui* gui = furi_record_open(RECORD_GUI);
    app->dispatcher = view_dispatcher_alloc();
    view_dispatcher_set_event_callback_context(app->dispatcher, app);
    view_dispatcher_set_tick_event_callback(app->dispatcher, remote_tick, furi_ms_to_ticks(100));
    app->view = view_alloc();
    view_allocate_model(app->view, ViewModelTypeLocking, sizeof(RemoteScreen));
    view_set_context(app->view, app);
    view_set_draw_callback(app->view, remote_draw);
    view_set_input_callback(app->view, remote_input);
    view_set_previous_callback(app->view, remote_exit);
    view_dispatcher_add_view(app->dispatcher, 0, app->view);
    view_dispatcher_attach_to_gui(app->dispatcher, gui, ViewDispatcherTypeFullscreen);
    remote_refresh(app);
    view_dispatcher_switch_to_view(app->dispatcher, 0);

    app->bt = furi_record_open(RECORD_BT);
    bt_disconnect(app->bt);
    furi_delay_ms(200);
    bt_keys_storage_set_storage_path(app->bt, REMOTE_DATA_DIR "/.bt.keys");
    bt_set_status_changed_callback(app->bt, remote_status_changed, app);
    BleProfileHidParams params = {.device_name_prefix = "TVPad", .mac_xor = 0x53a6};
    app->hid = bt_profile_start(app->bt, ble_profile_hid, &params);
    app->screen.ble_ready = app->hid != NULL;
    if(app->hid) furi_hal_bt_start_advertising();
    remote_refresh(app);
    view_dispatcher_run(app->dispatcher);

    if(app->screen.page == ScreenLearning) infrared_worker_rx_stop(app->receiver);
    if(app->library) remote_ir_library_close(app->library);
    bt_set_status_changed_callback(app->bt, NULL, NULL);
    bt_disconnect(app->bt);
    furi_delay_ms(200);
    bt_keys_storage_set_default_path(app->bt);
    if(!bt_profile_restore_default(app->bt)) FURI_LOG_E("TVRemote", "BT profile restore failed");
    furi_record_close(RECORD_BT);

    view_dispatcher_remove_view(app->dispatcher, 0);
    view_dispatcher_free(app->dispatcher);
    view_free(app->view);
    furi_record_close(RECORD_GUI);
    infrared_worker_free(app->receiver);
    furi_record_close(RECORD_STORAGE);
    for(size_t mode_index = 0; mode_index < COUNT_OF(app->pending); mode_index++) {
        for(size_t i = 0; i < COUNT_OF(ir_buttons); i++) {
            free(app->pending[mode_index][ir_buttons[i]]);
        }
    }
    free(app);
    return 0;
}
