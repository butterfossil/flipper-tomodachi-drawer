#include "switch_pad_tdld.h"
#include "switch_pad_usb.h"

#include <furi.h>
#include <storage/storage.h>

#include <stddef.h>
#include <string.h>

#define TDLD_TAG          "SwitchPadTdld"
#define TDLD_VERSION      0x03
#define TDLD_HEADER_SIZE  6u
#define TDLD_READ_BUF_LEN 256u
#define TDLD_CMD_PATH_MAX 256u
#define TDLD_CMD_QUEUE_LEN 8u

// Tap implies 25ms hold + 25ms release in the reference firmware. We keep
// the same value so .tdld files authored for the RP2040 firmware behave
// identically here.
#define TDLD_TAP_HOLD_MS    25u
#define TDLD_TAP_RELEASE_MS 25u

// Opcodes packed into the upper nibble. Mirrored from
// TomodachiDrawer.Firmware/TomodachiDrawer.Firmware.c.
#define OP_INVALID        0x0
#define OP_PRESS_BUTTON   0x1
#define OP_RELEASE_BUTTON 0x2
#define OP_PRESS_DPAD     0x3
#define OP_RELEASE_DPAD   0x4
#define OP_RELEASE_ALL    0x5
#define OP_DELAY          0x6
#define OP_SET_STICK      0x7
#define OP_TAP_BUTTON     0x8
#define OP_TAP_DPAD       0x9
#define OP_REPEAT_LAST_1  0xE
#define OP_REPEAT_LAST_2  0xF

typedef enum {
    CmdTypeLoad,
    CmdTypeStart,
    CmdTypePause,
    CmdTypeReset,
    CmdTypeTestTap,
    CmdTypeExit,
} CmdType;

typedef struct {
    CmdType type;
    char path[TDLD_CMD_PATH_MAX];
} Cmd;

typedef struct {
    uint8_t byte_index;
    uint8_t mask;
} ButtonBit;

// Mirrors the C# Button enum: A,B,X,Y,L,R,ZL,ZR,Minus,Plus,LClick,RClick,Home,Capture.
static const ButtonBit button_map[14] = {
    {0, SWITCH_BTN1_A},      {0, SWITCH_BTN1_B},      {0, SWITCH_BTN1_X},
    {0, SWITCH_BTN1_Y},      {0, SWITCH_BTN1_L},      {0, SWITCH_BTN1_R},
    {0, SWITCH_BTN1_ZL},     {0, SWITCH_BTN1_ZR},     {1, SWITCH_BTN2_MINUS},
    {1, SWITCH_BTN2_PLUS},   {1, SWITCH_BTN2_LCLICK}, {1, SWITCH_BTN2_RCLICK},
    {1, SWITCH_BTN2_HOME},   {1, SWITCH_BTN2_CAPTURE},
};

// Stick axis index 0..3 -> SwitchHidReport field offset.
// Report layout: buttons1, buttons2, dpad, lx, ly, rx, ry, vendor.
static const size_t stick_axis_offset[4] = {
    offsetof(SwitchHidReport, lx),
    offsetof(SwitchHidReport, ly),
    offsetof(SwitchHidReport, rx),
    offsetof(SwitchHidReport, ry),
};

struct SwitchPadTdld {
    FuriThread* thread;
    FuriMessageQueue* cmd_queue;
    FuriMutex* mutex;

    Storage* storage;
    File* file;

    SwitchPadTdldCallbacks cb;

    // Shared state guarded by mutex.
    SwitchPadPlayerState state;
    uint32_t bytes_done;
    uint32_t bytes_total;
    uint16_t speed_pct;
    char filename[64];
    char error_msg[64];

    // Owned by player thread only.
    SwitchHidReport report;
    uint8_t last_1byte_record;
    uint8_t read_buf[TDLD_READ_BUF_LEN];
    size_t read_buf_pos;
    size_t read_buf_len;
    uint32_t file_offset;
    uint32_t file_size;
    bool file_open;
    bool exit_requested;
};

static void tdld_neutralize_report(SwitchHidReport* report) {
    memset(report, 0, sizeof(*report));
    report->dpad = SWITCH_DPAD_NEUTRAL;
    report->lx = SWITCH_STICK_CENTER;
    report->ly = SWITCH_STICK_CENTER;
    report->rx = SWITCH_STICK_CENTER;
    report->ry = SWITCH_STICK_CENTER;
}

static void tdld_set_state_locked(SwitchPadTdld* p, SwitchPadPlayerState s) {
    if(p->state != s) {
        p->state = s;
    }
}

static void tdld_emit_state_change(SwitchPadTdld* p) {
    if(p->cb.on_state_change) p->cb.on_state_change(p->cb.ctx);
}

static void tdld_emit_progress(SwitchPadTdld* p) {
    if(p->cb.on_progress) p->cb.on_progress(p->cb.ctx);
}

static void tdld_emit_complete(SwitchPadTdld* p) {
    if(p->cb.on_complete) p->cb.on_complete(p->cb.ctx);
}

static void tdld_push_report(SwitchPadTdld* p) {
    switch_pad_hid_update_report(&p->report);
    switch_pad_hid_send_report();
}

static void tdld_neutralize_and_push(SwitchPadTdld* p) {
    tdld_neutralize_report(&p->report);
    tdld_push_report(p);
}

static void tdld_close_file(SwitchPadTdld* p) {
    if(p->file_open) {
        storage_file_close(p->file);
        p->file_open = false;
    }
    if(p->file) {
        storage_file_free(p->file);
        p->file = NULL;
    }
    p->read_buf_pos = 0;
    p->read_buf_len = 0;
    p->file_offset = 0;
    p->file_size = 0;
}

static void tdld_set_filename_from_path(SwitchPadTdld* p, const char* path) {
    const char* slash = strrchr(path, '/');
    const char* name = slash ? slash + 1 : path;
    strncpy(p->filename, name, sizeof(p->filename) - 1);
    p->filename[sizeof(p->filename) - 1] = '\0';
}

static bool tdld_refill_buffer(SwitchPadTdld* p) {
    if(!p->file_open) return false;
    if(p->read_buf_pos < p->read_buf_len) return true;
    uint16_t n = storage_file_read(p->file, p->read_buf, sizeof(p->read_buf));
    if(n == 0) return false;
    p->read_buf_pos = 0;
    p->read_buf_len = n;
    return true;
}

static bool tdld_read_byte(SwitchPadTdld* p, uint8_t* out) {
    if(p->read_buf_pos >= p->read_buf_len) {
        if(!tdld_refill_buffer(p)) return false;
    }
    *out = p->read_buf[p->read_buf_pos++];
    p->file_offset++;
    return true;
}

// Open a .tdld file, validate the header, leave us positioned at the first
// record. On failure, set state=Error with a short message.
static bool tdld_open(SwitchPadTdld* p, const char* path) {
    tdld_close_file(p);

    p->file = storage_file_alloc(p->storage);
    if(!storage_file_open(p->file, path, FSAM_READ, FSOM_OPEN_EXISTING)) {
        storage_file_free(p->file);
        p->file = NULL;
        strncpy(p->error_msg, "Cannot open file", sizeof(p->error_msg) - 1);
        return false;
    }
    p->file_open = true;

    uint64_t total = storage_file_size(p->file);
    if(total < TDLD_HEADER_SIZE) {
        strncpy(p->error_msg, "File too small", sizeof(p->error_msg) - 1);
        tdld_close_file(p);
        return false;
    }
    p->file_size = (uint32_t)total;

    uint8_t header[TDLD_HEADER_SIZE];
    uint16_t n = storage_file_read(p->file, header, TDLD_HEADER_SIZE);
    if(n != TDLD_HEADER_SIZE) {
        strncpy(p->error_msg, "Header read failed", sizeof(p->error_msg) - 1);
        tdld_close_file(p);
        return false;
    }
    if(header[0] != 'T' || header[1] != 'D' || header[2] != 'L' || header[3] != 'D') {
        strncpy(p->error_msg, "Bad magic (not .tdld)", sizeof(p->error_msg) - 1);
        tdld_close_file(p);
        return false;
    }
    if(header[4] != TDLD_VERSION) {
        snprintf(p->error_msg, sizeof(p->error_msg), "Bad version 0x%02X", header[4]);
        tdld_close_file(p);
        return false;
    }

    p->file_offset = TDLD_HEADER_SIZE;
    p->read_buf_pos = 0;
    p->read_buf_len = 0;
    p->last_1byte_record = 0;
    return true;
}

// Rewind to just past the header. Used by Reset.
static bool tdld_rewind(SwitchPadTdld* p) {
    if(!p->file_open) return false;
    if(!storage_file_seek(p->file, TDLD_HEADER_SIZE, true)) return false;
    p->file_offset = TDLD_HEADER_SIZE;
    p->read_buf_pos = 0;
    p->read_buf_len = 0;
    p->last_1byte_record = 0;
    return true;
}

// Forward declarations.
static bool tdld_handle_cmd(SwitchPadTdld* p, const Cmd* cmd);
static bool tdld_delay_scaled_ms(SwitchPadTdld* p, uint32_t base_ms);

// Run a 1-byte record. Used directly for normal opcodes and indirectly via
// the repeat opcodes. Returns true to keep playing, false if the player
// was interrupted (paused / reset / exit) during an internal delay.
static bool tdld_run_single_byte(SwitchPadTdld* p, uint8_t record) {
    uint8_t opcode = record >> 4;
    uint8_t nibble = record & 0x0F;

    switch(opcode) {
    case OP_PRESS_BUTTON: {
        if(nibble < sizeof(button_map) / sizeof(button_map[0])) {
            ButtonBit b = button_map[nibble];
            if(b.byte_index == 0) p->report.buttons1 |= b.mask;
            else p->report.buttons2 |= b.mask;
            tdld_push_report(p);
        }
        return true;
    }
    case OP_RELEASE_BUTTON: {
        if(nibble < sizeof(button_map) / sizeof(button_map[0])) {
            ButtonBit b = button_map[nibble];
            if(b.byte_index == 0) p->report.buttons1 &= ~b.mask;
            else p->report.buttons2 &= ~b.mask;
            tdld_push_report(p);
        }
        return true;
    }
    case OP_PRESS_DPAD:
        p->report.dpad = nibble;
        tdld_push_report(p);
        return true;
    case OP_RELEASE_DPAD:
        p->report.dpad = SWITCH_DPAD_NEUTRAL;
        tdld_push_report(p);
        return true;
    case OP_RELEASE_ALL:
        tdld_neutralize_and_push(p);
        return true;
    case OP_TAP_BUTTON: {
        if(nibble >= sizeof(button_map) / sizeof(button_map[0])) return true;
        ButtonBit b = button_map[nibble];
        if(b.byte_index == 0) p->report.buttons1 |= b.mask;
        else p->report.buttons2 |= b.mask;
        tdld_push_report(p);
        if(!tdld_delay_scaled_ms(p, TDLD_TAP_HOLD_MS)) return false;
        if(b.byte_index == 0) p->report.buttons1 &= ~b.mask;
        else p->report.buttons2 &= ~b.mask;
        tdld_push_report(p);
        if(!tdld_delay_scaled_ms(p, TDLD_TAP_RELEASE_MS)) return false;
        return true;
    }
    case OP_TAP_DPAD: {
        p->report.dpad = nibble;
        tdld_push_report(p);
        if(!tdld_delay_scaled_ms(p, TDLD_TAP_HOLD_MS)) return false;
        p->report.dpad = SWITCH_DPAD_NEUTRAL;
        tdld_push_report(p);
        if(!tdld_delay_scaled_ms(p, TDLD_TAP_RELEASE_MS)) return false;
        return true;
    }
    default:
        // Treat unknown 1-byte opcodes as a soft error -> stop playback.
        FURI_LOG_W(TDLD_TAG, "Unknown single-byte opcode 0x%X", opcode);
        furi_mutex_acquire(p->mutex, FuriWaitForever);
        snprintf(p->error_msg, sizeof(p->error_msg), "Unknown opcode 0x%X", opcode);
        tdld_set_state_locked(p, SwitchPadPlayerStateError);
        furi_mutex_release(p->mutex);
        tdld_emit_state_change(p);
        return false;
    }
}

// USB-aware delay, scaled by the current speed multiplier. Polls the
// command queue in small chunks so pause/reset/exit stay responsive. The
// equivalent of the firmware's delay_ms_usb helper.
static bool tdld_delay_scaled_ms(SwitchPadTdld* p, uint32_t base_ms) {
    if(base_ms == 0) return true;

    uint16_t speed;
    furi_mutex_acquire(p->mutex, FuriWaitForever);
    speed = p->speed_pct;
    furi_mutex_release(p->mutex);
    if(speed == 0) speed = 100;

    uint64_t adjusted_ms = ((uint64_t)base_ms * 100u) / speed;
    if(adjusted_ms == 0) adjusted_ms = 1;

    uint32_t start_tick = furi_get_tick();
    uint32_t freq = furi_kernel_get_tick_frequency();
    uint32_t target_ticks = (uint32_t)(((uint64_t)adjusted_ms * freq) / 1000u);
    if(target_ticks == 0) target_ticks = 1;

    while(true) {
        uint32_t elapsed = furi_get_tick() - start_tick;
        if(elapsed >= target_ticks) return true;

        uint32_t remaining_ticks = target_ticks - elapsed;
        uint32_t wait_ms = (uint32_t)(((uint64_t)remaining_ticks * 1000u) / freq);
        if(wait_ms > 10) wait_ms = 10;
        if(wait_ms == 0) wait_ms = 1;

        Cmd cmd;
        FuriStatus s = furi_message_queue_get(p->cmd_queue, &cmd, wait_ms);
        if(s == FuriStatusOk) {
            if(!tdld_handle_cmd(p, &cmd)) return false;
            // Check that we're still meant to be running.
            furi_mutex_acquire(p->mutex, FuriWaitForever);
            bool still_running = (p->state == SwitchPadPlayerStateRunning);
            furi_mutex_release(p->mutex);
            if(!still_running) return false;
        }
    }
}

// Advance the file by one record and execute it. Updates progress.
// Returns true to keep looping, false on EOF or interruption.
static bool tdld_execute_next(SwitchPadTdld* p) {
    if(!p->file_open) return false;

    uint8_t record;
    if(!tdld_read_byte(p, &record)) {
        // Physical EOF.
        return false;
    }

    uint8_t opcode = record >> 4;
    uint8_t nibble = record & 0x0F;

    bool keep_going = true;

    if(opcode == OP_INVALID) {
        keep_going = false;
    } else if(opcode == OP_DELAY) {
        uint8_t b2;
        if(!tdld_read_byte(p, &b2)) return false;
        uint16_t ms = ((uint16_t)nibble << 8) | b2;
        keep_going = tdld_delay_scaled_ms(p, ms);
    } else if(opcode == OP_SET_STICK) {
        uint8_t value;
        if(!tdld_read_byte(p, &value)) return false;
        if(nibble < 4) {
            uint8_t* report_bytes = (uint8_t*)&p->report;
            report_bytes[stick_axis_offset[nibble]] = value;
            tdld_push_report(p);
        }
    } else if(opcode == OP_REPEAT_LAST_1) {
        for(uint8_t i = 0; i < nibble; i++) {
            if(!tdld_run_single_byte(p, p->last_1byte_record)) return false;
        }
    } else if(opcode == OP_REPEAT_LAST_2) {
        uint8_t b2;
        if(!tdld_read_byte(p, &b2)) return false;
        uint16_t count = ((uint16_t)nibble << 8) | b2;
        for(uint16_t i = 0; i < count; i++) {
            if(!tdld_run_single_byte(p, p->last_1byte_record)) return false;
        }
    } else {
        keep_going = tdld_run_single_byte(p, record);
        p->last_1byte_record = record;
    }

    // Report progress (throttled - the GUI redraws on a timer anyway).
    furi_mutex_acquire(p->mutex, FuriWaitForever);
    p->bytes_done = p->file_offset;
    furi_mutex_release(p->mutex);
    tdld_emit_progress(p);

    return keep_going;
}

// Move the player to Ready and rewind the file (no progress, neutral HID).
static void tdld_action_reset(SwitchPadTdld* p) {
    tdld_neutralize_and_push(p);
    if(p->file_open) {
        tdld_rewind(p);
    }
    furi_mutex_acquire(p->mutex, FuriWaitForever);
    p->bytes_done = 0;
    p->error_msg[0] = '\0';
    tdld_set_state_locked(p, SwitchPadPlayerStateReady);
    furi_mutex_release(p->mutex);
    tdld_emit_state_change(p);
    tdld_emit_progress(p);
}

// Open a new file, refresh shared state. Failure -> Error state.
static void tdld_action_load(SwitchPadTdld* p, const char* path) {
    tdld_neutralize_and_push(p);

    bool ok = tdld_open(p, path);

    furi_mutex_acquire(p->mutex, FuriWaitForever);
    if(ok) {
        tdld_set_filename_from_path(p, path);
        p->bytes_done = 0;
        p->bytes_total = (p->file_size > TDLD_HEADER_SIZE) ? (p->file_size - TDLD_HEADER_SIZE) : 0;
        p->error_msg[0] = '\0';
        tdld_set_state_locked(p, SwitchPadPlayerStateReady);
    } else {
        // tdld_open already filled error_msg on failure.
        p->filename[0] = '\0';
        p->bytes_done = 0;
        p->bytes_total = 0;
        tdld_set_state_locked(p, SwitchPadPlayerStateError);
    }
    furi_mutex_release(p->mutex);
    tdld_emit_state_change(p);
    tdld_emit_progress(p);
}

// Press A, hold, release. Only effective when not in the middle of a playback.
static void tdld_action_test_tap(SwitchPadTdld* p) {
    furi_mutex_acquire(p->mutex, FuriWaitForever);
    bool busy = (p->state == SwitchPadPlayerStateRunning);
    furi_mutex_release(p->mutex);
    if(busy) return;

    p->report.buttons1 |= SWITCH_BTN1_A;
    tdld_push_report(p);
    furi_delay_ms(TDLD_TAP_HOLD_MS);
    p->report.buttons1 &= ~SWITCH_BTN1_A;
    tdld_push_report(p);
}

// Returns false only when we should exit the thread.
static bool tdld_handle_cmd(SwitchPadTdld* p, const Cmd* cmd) {
    switch(cmd->type) {
    case CmdTypeLoad:
        tdld_action_load(p, cmd->path);
        break;
    case CmdTypeStart: {
        furi_mutex_acquire(p->mutex, FuriWaitForever);
        bool can_run = p->file_open &&
                       (p->state == SwitchPadPlayerStateReady ||
                        p->state == SwitchPadPlayerStatePaused);
        if(can_run) {
            tdld_set_state_locked(p, SwitchPadPlayerStateRunning);
        }
        furi_mutex_release(p->mutex);
        if(can_run) tdld_emit_state_change(p);
        break;
    }
    case CmdTypePause: {
        furi_mutex_acquire(p->mutex, FuriWaitForever);
        bool changed = (p->state == SwitchPadPlayerStateRunning);
        if(changed) {
            tdld_set_state_locked(p, SwitchPadPlayerStatePaused);
        }
        furi_mutex_release(p->mutex);
        if(changed) {
            tdld_neutralize_and_push(p);
            tdld_emit_state_change(p);
        }
        break;
    }
    case CmdTypeReset: {
        furi_mutex_acquire(p->mutex, FuriWaitForever);
        bool allow = (p->state == SwitchPadPlayerStatePaused);
        furi_mutex_release(p->mutex);
        if(allow) tdld_action_reset(p);
        break;
    }
    case CmdTypeTestTap:
        tdld_action_test_tap(p);
        break;
    case CmdTypeExit:
        p->exit_requested = true;
        return false;
    }
    return true;
}

static int32_t tdld_thread_main(void* ctx) {
    SwitchPadTdld* p = ctx;

    while(!p->exit_requested) {
        SwitchPadPlayerState state;
        furi_mutex_acquire(p->mutex, FuriWaitForever);
        state = p->state;
        furi_mutex_release(p->mutex);

        Cmd cmd;
        FuriStatus s;
        if(state == SwitchPadPlayerStateRunning) {
            s = furi_message_queue_get(p->cmd_queue, &cmd, 0);
        } else {
            s = furi_message_queue_get(p->cmd_queue, &cmd, FuriWaitForever);
        }

        if(s == FuriStatusOk) {
            if(!tdld_handle_cmd(p, &cmd)) break;
        }

        furi_mutex_acquire(p->mutex, FuriWaitForever);
        state = p->state;
        furi_mutex_release(p->mutex);

        if(state == SwitchPadPlayerStateRunning) {
            if(!tdld_execute_next(p)) {
                // Reached EOF or got interrupted. Decide based on state.
                furi_mutex_acquire(p->mutex, FuriWaitForever);
                bool was_running = (p->state == SwitchPadPlayerStateRunning);
                if(was_running) {
                    p->bytes_done = p->bytes_total;
                    tdld_set_state_locked(p, SwitchPadPlayerStateReady);
                }
                furi_mutex_release(p->mutex);
                if(was_running) {
                    tdld_neutralize_and_push(p);
                    tdld_emit_progress(p);
                    tdld_emit_state_change(p);
                    tdld_emit_complete(p);
                    // Rewind so the next Start replays from the top.
                    tdld_rewind(p);
                    furi_mutex_acquire(p->mutex, FuriWaitForever);
                    p->bytes_done = 0;
                    furi_mutex_release(p->mutex);
                    tdld_emit_progress(p);
                }
            }
        }
    }

    tdld_neutralize_and_push(p);
    tdld_close_file(p);
    return 0;
}

SwitchPadTdld* switch_pad_tdld_alloc(const SwitchPadTdldCallbacks* cb) {
    SwitchPadTdld* p = malloc(sizeof(SwitchPadTdld));
    memset(p, 0, sizeof(*p));

    if(cb) p->cb = *cb;
    p->speed_pct = 100;
    p->state = SwitchPadPlayerStateReady;
    tdld_neutralize_report(&p->report);

    p->mutex = furi_mutex_alloc(FuriMutexTypeNormal);
    p->cmd_queue = furi_message_queue_alloc(TDLD_CMD_QUEUE_LEN, sizeof(Cmd));
    p->storage = furi_record_open(RECORD_STORAGE);

    p->thread = furi_thread_alloc_ex("SwitchPadTdld", 2048, tdld_thread_main, p);
    furi_thread_start(p->thread);
    return p;
}

void switch_pad_tdld_free(SwitchPadTdld* p) {
    if(!p) return;
    Cmd cmd = {.type = CmdTypeExit};
    furi_message_queue_put(p->cmd_queue, &cmd, FuriWaitForever);
    furi_thread_join(p->thread);
    furi_thread_free(p->thread);

    furi_record_close(RECORD_STORAGE);
    furi_message_queue_free(p->cmd_queue);
    furi_mutex_free(p->mutex);
    free(p);
}

static void tdld_send_simple(SwitchPadTdld* p, CmdType type) {
    Cmd cmd = {.type = type};
    furi_message_queue_put(p->cmd_queue, &cmd, FuriWaitForever);
}

void switch_pad_tdld_load(SwitchPadTdld* p, const char* path) {
    furi_check(p);
    furi_check(path);
    Cmd cmd = {.type = CmdTypeLoad};
    strncpy(cmd.path, path, sizeof(cmd.path) - 1);
    cmd.path[sizeof(cmd.path) - 1] = '\0';
    furi_message_queue_put(p->cmd_queue, &cmd, FuriWaitForever);
}

void switch_pad_tdld_start(SwitchPadTdld* p) {
    furi_check(p);
    tdld_send_simple(p, CmdTypeStart);
}

void switch_pad_tdld_pause(SwitchPadTdld* p) {
    furi_check(p);
    tdld_send_simple(p, CmdTypePause);
}

void switch_pad_tdld_reset(SwitchPadTdld* p) {
    furi_check(p);
    tdld_send_simple(p, CmdTypeReset);
}

void switch_pad_tdld_test_tap(SwitchPadTdld* p) {
    furi_check(p);
    tdld_send_simple(p, CmdTypeTestTap);
}

void switch_pad_tdld_set_speed_pct(SwitchPadTdld* p, uint16_t pct) {
    furi_check(p);
    if(pct == 0) pct = 100;
    furi_mutex_acquire(p->mutex, FuriWaitForever);
    p->speed_pct = pct;
    furi_mutex_release(p->mutex);
}

uint16_t switch_pad_tdld_get_speed_pct(SwitchPadTdld* p) {
    furi_check(p);
    uint16_t v;
    furi_mutex_acquire(p->mutex, FuriWaitForever);
    v = p->speed_pct;
    furi_mutex_release(p->mutex);
    return v;
}

SwitchPadPlayerState switch_pad_tdld_get_state(SwitchPadTdld* p) {
    furi_check(p);
    SwitchPadPlayerState s;
    furi_mutex_acquire(p->mutex, FuriWaitForever);
    s = p->state;
    furi_mutex_release(p->mutex);
    return s;
}

void switch_pad_tdld_get_progress(SwitchPadTdld* p, uint32_t* done, uint32_t* total) {
    furi_check(p);
    furi_mutex_acquire(p->mutex, FuriWaitForever);
    if(done) *done = p->bytes_done;
    if(total) *total = p->bytes_total;
    furi_mutex_release(p->mutex);
}

void switch_pad_tdld_get_filename(SwitchPadTdld* p, char* out, size_t out_len) {
    furi_check(p);
    furi_check(out);
    if(out_len == 0) return;
    furi_mutex_acquire(p->mutex, FuriWaitForever);
    strncpy(out, p->filename, out_len - 1);
    out[out_len - 1] = '\0';
    furi_mutex_release(p->mutex);
}

void switch_pad_tdld_get_error(SwitchPadTdld* p, char* out, size_t out_len) {
    furi_check(p);
    furi_check(out);
    if(out_len == 0) return;
    furi_mutex_acquire(p->mutex, FuriWaitForever);
    strncpy(out, p->error_msg, out_len - 1);
    out[out_len - 1] = '\0';
    furi_mutex_release(p->mutex);
}
