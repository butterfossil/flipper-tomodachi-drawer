#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    SwitchPadPlayerStateReady = 0,
    SwitchPadPlayerStateRunning,
    SwitchPadPlayerStatePaused,
    SwitchPadPlayerStateError,
} SwitchPadPlayerState;

typedef struct {
    void (*on_state_change)(void* ctx);
    void (*on_progress)(void* ctx);
    void (*on_complete)(void* ctx);
    void* ctx;
} SwitchPadTdldCallbacks;

typedef struct SwitchPadTdld SwitchPadTdld;

SwitchPadTdld* switch_pad_tdld_alloc(const SwitchPadTdldCallbacks* cb);
void switch_pad_tdld_free(SwitchPadTdld* tdld);

void switch_pad_tdld_load(SwitchPadTdld* tdld, const char* path);
void switch_pad_tdld_start(SwitchPadTdld* tdld);
void switch_pad_tdld_pause(SwitchPadTdld* tdld);
void switch_pad_tdld_reset(SwitchPadTdld* tdld);
void switch_pad_tdld_test_tap(SwitchPadTdld* tdld);

void switch_pad_tdld_set_speed_pct(SwitchPadTdld* tdld, uint16_t pct);
uint16_t switch_pad_tdld_get_speed_pct(SwitchPadTdld* tdld);

SwitchPadPlayerState switch_pad_tdld_get_state(SwitchPadTdld* tdld);
void switch_pad_tdld_get_progress(SwitchPadTdld* tdld, uint32_t* done, uint32_t* total);
void switch_pad_tdld_get_filename(SwitchPadTdld* tdld, char* out, size_t out_len);
void switch_pad_tdld_get_error(SwitchPadTdld* tdld, char* out, size_t out_len);

#ifdef __cplusplus
}
#endif
