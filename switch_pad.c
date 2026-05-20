#include "switch_pad_usb.h"
#include "switch_pad_tdld.h"
#include "switch_pad_config.h"

#include <furi.h>
#include <furi_hal.h>
#include <furi_hal_usb.h>

#include <gui/gui.h>
#include <gui/view.h>
#include <gui/view_dispatcher.h>
#include <gui/elements.h>

#include <dialogs/dialogs.h>
#include <notification/notification.h>
#include <notification/notification_messages.h>
#include <storage/storage.h>

#include <stdlib.h>
#include <string.h>

#define SWITCH_PAD_TAG "SwitchPad"

#define MAIN_VIEW_ID 0

#define TICK_INTERVAL_MS 100u

// Speed multipliers the user can cycle through with Left.
static const uint16_t SPEED_VALUES[] = {10, 25, 50, 100, 125, 150, 200, 300};
static const char* const SPEED_LABELS[] = {
    "10%", "25%", "50%", "100%", "125%", "150%", "200%", "300%",
};
#define SPEED_COUNT (sizeof(SPEED_VALUES) / sizeof(SPEED_VALUES[0]))
#define SPEED_DEFAULT_INDEX 3u // 100%

typedef enum {
    CustomEventTick = 0,
    CustomEventStateChange,
    CustomEventProgress,
    CustomEventComplete,
} CustomEvent;

typedef struct {
    char filename[64];
    char error_msg[64];
    char speed_text[8];
    SwitchPadPlayerState state;
    uint32_t bytes_done;
    uint32_t bytes_total;
    bool usb_connected;
    bool celebrating;
} MainViewModel;

typedef struct {
    Gui* gui;
    ViewDispatcher* view_dispatcher;
    View* main_view;

    DialogsApp* dialogs;
    NotificationApp* notifications;

    SwitchPadTdld* player;
    SwitchPadConfig config;

    FuriTimer* tick_timer;
    FuriTimer* celebrate_timer;

    bool usb_claimed;
} SwitchPadApp;

// Vibration burst + LED R->G->B flash mirroring the firmware's done_rainbow.
static const NotificationSequence sequence_done = {
    &message_vibro_on,
    &message_delay_50,
    &message_vibro_off,
    &message_red_255,
    &message_delay_100,
    &message_red_0,
    &message_green_255,
    &message_delay_100,
    &message_green_0,
    &message_blue_255,
    &message_delay_100,
    &message_blue_0,
    NULL,
};

static const NotificationSequence sequence_test_ok = {
    &message_blue_255,
    &message_delay_100,
    &message_blue_0,
    NULL,
};

static void switch_pad_persist_config(SwitchPadApp* app) {
    app->config.speed_pct = switch_pad_tdld_get_speed_pct(app->player);
    switch_pad_config_save(&app->config);
}

static size_t speed_index_for(uint16_t pct) {
    for(size_t i = 0; i < SPEED_COUNT; i++) {
        if(SPEED_VALUES[i] == pct) return i;
    }
    return SPEED_DEFAULT_INDEX;
}

static const char* speed_label_for(uint16_t pct) {
    return SPEED_LABELS[speed_index_for(pct)];
}

// Advance the speed cycle by one step with wrap-around.
static void cycle_speed_forward(SwitchPadApp* app) {
    uint16_t cur = switch_pad_tdld_get_speed_pct(app->player);
    size_t idx = speed_index_for(cur);
    idx = (idx + 1) % SPEED_COUNT;
    switch_pad_tdld_set_speed_pct(app->player, SPEED_VALUES[idx]);
    switch_pad_persist_config(app);
}

// --- Main view drawing -----------------------------------------------------

// Triangle / disc glyph drawers for the button hints. All anchor on top-left
// of a 5x5 bounding box, so they can sit on the text baseline cleanly.
static void glyph_up(Canvas* c, uint8_t x, uint8_t y) {
    canvas_draw_dot(c, x + 2, y);
    canvas_draw_line(c, x + 1, y + 1, x + 3, y + 1);
    canvas_draw_line(c, x, y + 2, x + 4, y + 2);
}
static void glyph_down(Canvas* c, uint8_t x, uint8_t y) {
    canvas_draw_line(c, x, y, x + 4, y);
    canvas_draw_line(c, x + 1, y + 1, x + 3, y + 1);
    canvas_draw_dot(c, x + 2, y + 2);
}
static void glyph_left(Canvas* c, uint8_t x, uint8_t y) {
    canvas_draw_dot(c, x, y + 2);
    canvas_draw_line(c, x + 1, y + 1, x + 1, y + 3);
    canvas_draw_line(c, x + 2, y, x + 2, y + 4);
}
static void glyph_right(Canvas* c, uint8_t x, uint8_t y) {
    canvas_draw_line(c, x, y, x, y + 4);
    canvas_draw_line(c, x + 1, y + 1, x + 1, y + 3);
    canvas_draw_dot(c, x + 2, y + 2);
}
static void glyph_ok(Canvas* c, uint8_t x, uint8_t y) {
    canvas_draw_disc(c, x + 2, y + 2, 2);
}

typedef enum {
    HintUp,
    HintDown,
    HintLeft,
    HintRight,
    HintOk,
} HintKind;

// Draws a small filled rounded chip with the button glyph inside, followed
// by an action label on the right of it. Returns the total width consumed
// so callers can place adjacent hints.
static uint8_t draw_button_hint(
    Canvas* canvas,
    uint8_t x,
    uint8_t baseline,
    HintKind kind,
    const char* label) {
    const uint8_t chip_w = 9;
    const uint8_t chip_h = 9;
    const uint8_t chip_y = baseline - 7;

    canvas_set_color(canvas, ColorBlack);
    canvas_draw_rbox(canvas, x, chip_y, chip_w, chip_h, 2);

    canvas_set_color(canvas, ColorWhite);
    const uint8_t gx = x + 2;
    const uint8_t gy = chip_y + 2;
    switch(kind) {
    case HintUp:
        glyph_up(canvas, gx, gy);
        break;
    case HintDown:
        glyph_down(canvas, gx, gy);
        break;
    case HintLeft:
        glyph_left(canvas, gx, gy);
        break;
    case HintRight:
        glyph_right(canvas, gx, gy);
        break;
    case HintOk:
        glyph_ok(canvas, gx, gy);
        break;
    }

    canvas_set_color(canvas, ColorBlack);
    if(label && *label) {
        canvas_draw_str(canvas, x + chip_w + 2, baseline, label);
        return chip_w + 2 + canvas_string_width(canvas, label);
    }
    return chip_w;
}

static const char* state_label(SwitchPadPlayerState s) {
    switch(s) {
    case SwitchPadPlayerStateReady:
        return "Ready";
    case SwitchPadPlayerStateRunning:
        return "Running";
    case SwitchPadPlayerStatePaused:
        return "Paused";
    case SwitchPadPlayerStateError:
        return "Error";
    }
    return "?";
}

// Truncate a filename string into out (out_len includes terminator) so it
// fits within max_px when drawn with the current font. Adds an ellipsis
// when shortening.
static void fit_filename(
    Canvas* canvas,
    const char* src,
    char* out,
    size_t out_len,
    uint16_t max_px) {
    if(out_len == 0) return;
    strncpy(out, src, out_len - 1);
    out[out_len - 1] = '\0';
    if(canvas_string_width(canvas, out) <= max_px) return;

    // Trim from the right and append "..".
    size_t n = strlen(out);
    while(n > 0) {
        n--;
        out[n] = '\0';
        if(n + 2 < out_len) {
            out[n] = '.';
            out[n + 1] = '.';
            out[n + 2] = '\0';
        }
        if(canvas_string_width(canvas, out) <= max_px) return;
        if(n + 2 < out_len) out[n] = '\0';
    }
}

static void main_view_draw(Canvas* canvas, void* model) {
    MainViewModel* m = model;
    canvas_clear(canvas);
    canvas_set_color(canvas, ColorBlack);

    // ------ Top row: Up hint + filename, USB badge on the right ------
    canvas_set_font(canvas, FontSecondary);
    const char* name = (m->filename[0] != '\0') ? m->filename : "Open a file";
    char shown[28];
    const uint16_t top_label_max = m->usb_connected ? 96 : 108;
    fit_filename(canvas, name, shown, sizeof(shown), top_label_max);
    draw_button_hint(canvas, 2, 9, HintUp, shown);

    if(m->usb_connected) {
        canvas_draw_rframe(canvas, 108, 2, 18, 9, 1);
        canvas_draw_str(canvas, 110, 9, "USB");
    }

    // Thin divider under the top row.
    canvas_draw_line(canvas, 0, 12, 127, 12);

    // ------ State (bold, with an inverted pill when Running/Paused) ------
    canvas_set_font(canvas, FontPrimary);
    const char* st = state_label(m->state);
    uint8_t st_w = canvas_string_width(canvas, st);
    if(m->state == SwitchPadPlayerStateRunning ||
       m->state == SwitchPadPlayerStatePaused) {
        canvas_draw_rbox(canvas, 2, 16, st_w + 6, 11, 2);
        canvas_set_color(canvas, ColorWhite);
        canvas_draw_str(canvas, 5, 25, st);
        canvas_set_color(canvas, ColorBlack);
    } else {
        canvas_draw_str(canvas, 5, 25, st);
    }

    // Progress percent right-aligned next to the state row.
    uint8_t pct = 0;
    if(m->bytes_total > 0) {
        uint32_t p = (uint32_t)(((uint64_t)m->bytes_done * 100u) / m->bytes_total);
        if(p > 100) p = 100;
        pct = (uint8_t)p;
    }
    char pctbuf[8];
    snprintf(pctbuf, sizeof(pctbuf), "%u%%", pct);
    canvas_set_font(canvas, FontSecondary);
    uint8_t pctw = canvas_string_width(canvas, pctbuf);
    canvas_draw_str(canvas, 126 - pctw, 25, pctbuf);

    // ------ Progress bar ------
    const uint8_t bar_x = 2;
    const uint8_t bar_y = 29;
    const uint8_t bar_w = 124;
    const uint8_t bar_h = 6;
    canvas_draw_rframe(canvas, bar_x, bar_y, bar_w, bar_h, 1);
    if(pct > 0) {
        uint8_t fill_w = (uint8_t)(((uint32_t)(bar_w - 2) * pct) / 100u);
        if(fill_w > 0) {
            canvas_draw_box(canvas, bar_x + 1, bar_y + 1, fill_w, bar_h - 2);
        }
    }

    // ------ Status line: speed (Left hint) + error / done message ------
    canvas_set_font(canvas, FontSecondary);
    uint8_t spw = draw_button_hint(canvas, 2, 45, HintLeft, m->speed_text);

    const char* status_text = NULL;
    if(m->state == SwitchPadPlayerStateError && m->error_msg[0]) {
        status_text = m->error_msg;
    } else if(m->celebrating) {
        status_text = "Done!";
    }
    if(status_text) {
        uint8_t sw = canvas_string_width(canvas, status_text);
        canvas_draw_str(canvas, 126 - sw, 45, status_text);
    }
    (void)spw;

    // Thin divider above the control row.
    canvas_draw_line(canvas, 0, 50, 127, 50);

    // ------ Bottom controls: OK / Down / Right ------
    const char* play_label = (m->state == SwitchPadPlayerStateRunning) ? "Pause" : "Play";
    uint8_t x = 2;
    x += draw_button_hint(canvas, x, 62, HintOk, play_label);
    x += 6;
    // Reset is only meaningful from Paused per spec — dim hint otherwise by
    // skipping the label.
    if(m->state == SwitchPadPlayerStatePaused) {
        x += draw_button_hint(canvas, x, 62, HintDown, "Reset");
    } else {
        x += draw_button_hint(canvas, x, 62, HintDown, NULL);
    }
    x += 6;
    draw_button_hint(canvas, x, 62, HintRight, "A");
}

// --- Main view input -------------------------------------------------------

static void show_file_browser(SwitchPadApp* app) {
    FuriString* result = furi_string_alloc();
    furi_string_set(result, app->config.last_file);
    if(furi_string_empty(result)) {
        furi_string_set_str(result, SWITCH_PAD_CONFIG_DIR);
    }

    DialogsFileBrowserOptions options;
    dialog_file_browser_set_basic_options(&options, ".tdld", NULL);
    options.base_path = SWITCH_PAD_CONFIG_DIR;
    options.hide_ext = false;
    options.skip_assets = true;
    options.hide_dot_files = true;

    bool chosen = dialog_file_browser_show(app->dialogs, result, result, &options);
    if(chosen) {
        const char* path = furi_string_get_cstr(result);
        switch_pad_tdld_load(app->player, path);
        furi_string_set(app->config.last_file, result);
        switch_pad_persist_config(app);
    }
    furi_string_free(result);
}

static bool main_view_input(InputEvent* event, void* context) {
    SwitchPadApp* app = context;
    if(event->type != InputTypeShort) {
        return false;
    }

    switch(event->key) {
    case InputKeyUp:
        show_file_browser(app);
        return true;
    case InputKeyLeft:
        cycle_speed_forward(app);
        return true;
    case InputKeyOk: {
        SwitchPadPlayerState s = switch_pad_tdld_get_state(app->player);
        if(s == SwitchPadPlayerStateRunning) {
            switch_pad_tdld_pause(app->player);
        } else if(s == SwitchPadPlayerStateReady || s == SwitchPadPlayerStatePaused) {
            switch_pad_tdld_start(app->player);
        }
        return true;
    }
    case InputKeyDown:
        switch_pad_tdld_reset(app->player);
        return true;
    case InputKeyRight:
        switch_pad_tdld_test_tap(app->player);
        notification_message(app->notifications, &sequence_test_ok);
        return true;
    case InputKeyBack:
        view_dispatcher_stop(app->view_dispatcher);
        return true;
    default:
        return false;
    }
}

static uint32_t main_view_previous(void* context) {
    UNUSED(context);
    return VIEW_NONE; // exit
}

// --- View model refresh ----------------------------------------------------

static void refresh_main_view(SwitchPadApp* app) {
    SwitchPadPlayerState state = switch_pad_tdld_get_state(app->player);
    uint32_t done = 0, total = 0;
    switch_pad_tdld_get_progress(app->player, &done, &total);
    char filename[64];
    char err[64];
    switch_pad_tdld_get_filename(app->player, filename, sizeof(filename));
    switch_pad_tdld_get_error(app->player, err, sizeof(err));
    uint16_t speed_pct = switch_pad_tdld_get_speed_pct(app->player);
    const char* speed_lbl = speed_label_for(speed_pct);
    bool usb = switch_pad_hid_is_connected();

    with_view_model(
        app->main_view,
        MainViewModel * model,
        {
            strncpy(model->filename, filename, sizeof(model->filename) - 1);
            model->filename[sizeof(model->filename) - 1] = '\0';
            strncpy(model->error_msg, err, sizeof(model->error_msg) - 1);
            model->error_msg[sizeof(model->error_msg) - 1] = '\0';
            strncpy(model->speed_text, speed_lbl, sizeof(model->speed_text) - 1);
            model->speed_text[sizeof(model->speed_text) - 1] = '\0';
            model->state = state;
            model->bytes_done = done;
            model->bytes_total = total;
            model->usb_connected = usb;
        },
        true);
}

static void clear_celebrating(void* ctx) {
    SwitchPadApp* app = ctx;
    with_view_model(
        app->main_view, MainViewModel * model, { model->celebrating = false; }, true);
}

// --- ViewDispatcher events -------------------------------------------------

static bool custom_event_cb(void* context, uint32_t event) {
    SwitchPadApp* app = context;
    switch(event) {
    case CustomEventTick:
    case CustomEventStateChange:
    case CustomEventProgress:
        refresh_main_view(app);
        return true;
    case CustomEventComplete:
        notification_message(app->notifications, &sequence_done);
        with_view_model(
            app->main_view, MainViewModel * model, { model->celebrating = true; }, true);
        refresh_main_view(app);
        furi_timer_start(app->celebrate_timer, furi_ms_to_ticks(1500));
        return true;
    default:
        return false;
    }
}

static bool nav_event_cb(void* context) {
    SwitchPadApp* app = context;
    view_dispatcher_stop(app->view_dispatcher);
    return true;
}

static void tick_cb(void* ctx) {
    SwitchPadApp* app = ctx;
    view_dispatcher_send_custom_event(app->view_dispatcher, CustomEventTick);
}

static void celebrate_done_cb(void* ctx) {
    clear_celebrating(ctx);
}

// --- Player callbacks (called on player thread) ----------------------------

static void player_state_change(void* ctx) {
    SwitchPadApp* app = ctx;
    view_dispatcher_send_custom_event(app->view_dispatcher, CustomEventStateChange);
}

static void player_progress(void* ctx) {
    SwitchPadApp* app = ctx;
    view_dispatcher_send_custom_event(app->view_dispatcher, CustomEventProgress);
}

static void player_complete(void* ctx) {
    SwitchPadApp* app = ctx;
    view_dispatcher_send_custom_event(app->view_dispatcher, CustomEventComplete);
}

// --- App lifecycle ---------------------------------------------------------

static SwitchPadApp* switch_pad_app_alloc(void) {
    SwitchPadApp* app = malloc(sizeof(SwitchPadApp));
    memset(app, 0, sizeof(*app));

    switch_pad_config_init(&app->config);
    switch_pad_config_load(&app->config);

    app->gui = furi_record_open(RECORD_GUI);
    app->dialogs = furi_record_open(RECORD_DIALOGS);
    app->notifications = furi_record_open(RECORD_NOTIFICATION);

    app->view_dispatcher = view_dispatcher_alloc();
    view_dispatcher_attach_to_gui(app->view_dispatcher, app->gui, ViewDispatcherTypeFullscreen);
    view_dispatcher_set_event_callback_context(app->view_dispatcher, app);
    view_dispatcher_set_custom_event_callback(app->view_dispatcher, custom_event_cb);
    view_dispatcher_set_navigation_event_callback(app->view_dispatcher, nav_event_cb);

    // Main view.
    app->main_view = view_alloc();
    view_allocate_model(app->main_view, ViewModelTypeLocking, sizeof(MainViewModel));
    view_set_context(app->main_view, app);
    view_set_draw_callback(app->main_view, main_view_draw);
    view_set_input_callback(app->main_view, main_view_input);
    view_set_previous_callback(app->main_view, main_view_previous);
    view_dispatcher_add_view(app->view_dispatcher, MAIN_VIEW_ID, app->main_view);

    SwitchPadTdldCallbacks cb = {
        .on_state_change = player_state_change,
        .on_progress = player_progress,
        .on_complete = player_complete,
        .ctx = app,
    };
    app->player = switch_pad_tdld_alloc(&cb);

    // Apply saved speed.
    switch_pad_tdld_set_speed_pct(app->player, app->config.speed_pct);

    // Auto-load the last-used file if it still exists.
    if(!furi_string_empty(app->config.last_file)) {
        Storage* storage = furi_record_open(RECORD_STORAGE);
        const char* path = furi_string_get_cstr(app->config.last_file);
        bool exists = storage_file_exists(storage, path);
        furi_record_close(RECORD_STORAGE);
        if(exists) {
            switch_pad_tdld_load(app->player, path);
        }
    }

    app->tick_timer = furi_timer_alloc(tick_cb, FuriTimerTypePeriodic, app);
    app->celebrate_timer = furi_timer_alloc(celebrate_done_cb, FuriTimerTypeOnce, app);

    return app;
}

static void switch_pad_app_free(SwitchPadApp* app) {
    if(app->tick_timer) {
        furi_timer_stop(app->tick_timer);
        furi_timer_free(app->tick_timer);
    }
    if(app->celebrate_timer) {
        furi_timer_stop(app->celebrate_timer);
        furi_timer_free(app->celebrate_timer);
    }

    if(app->player) {
        switch_pad_tdld_free(app->player);
        app->player = NULL;
    }

    view_dispatcher_remove_view(app->view_dispatcher, MAIN_VIEW_ID);
    if(app->main_view) {
        view_free(app->main_view);
        app->main_view = NULL;
    }

    view_dispatcher_free(app->view_dispatcher);

    furi_record_close(RECORD_NOTIFICATION);
    furi_record_close(RECORD_DIALOGS);
    furi_record_close(RECORD_GUI);

    switch_pad_config_deinit(&app->config);
    free(app);
}

int32_t switch_pad_app(void* p) {
    UNUSED(p);

    Storage* storage = furi_record_open(RECORD_STORAGE);
    storage_simply_mkdir(storage, SWITCH_PAD_CONFIG_DIR);
    furi_record_close(RECORD_STORAGE);

    SwitchPadApp* app = switch_pad_app_alloc();

    furi_hal_usb_unlock();
    if(!furi_hal_usb_set_config(&usb_switch_pad, NULL)) {
        FURI_LOG_E(SWITCH_PAD_TAG, "failed to claim USB");
        switch_pad_app_free(app);
        return -1;
    }
    app->usb_claimed = true;

    // Push an initial paint and start the ticker.
    refresh_main_view(app);
    furi_timer_start(app->tick_timer, furi_ms_to_ticks(TICK_INTERVAL_MS));

    view_dispatcher_switch_to_view(app->view_dispatcher, MAIN_VIEW_ID);
    view_dispatcher_run(app->view_dispatcher);

    if(app->usb_claimed) {
        furi_hal_usb_set_config(NULL, NULL);
    }

    // Final config save just in case (covers paths that bypassed the in-place save).
    switch_pad_config_save(&app->config);

    switch_pad_app_free(app);
    return 0;
}
