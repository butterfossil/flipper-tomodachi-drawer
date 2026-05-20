#pragma once

#include <stdbool.h>
#include <stdint.h>

#include <furi.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SWITCH_PAD_CONFIG_DIR  "/ext/apps_data/tomodachi_drawer"
#define SWITCH_PAD_CONFIG_FILE SWITCH_PAD_CONFIG_DIR "/config"

typedef struct {
    uint16_t speed_pct;
    FuriString* last_file;
} SwitchPadConfig;

void switch_pad_config_init(SwitchPadConfig* cfg);
void switch_pad_config_deinit(SwitchPadConfig* cfg);
void switch_pad_config_load(SwitchPadConfig* cfg);
void switch_pad_config_save(const SwitchPadConfig* cfg);

#ifdef __cplusplus
}
#endif
