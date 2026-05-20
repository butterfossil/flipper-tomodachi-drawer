#include "switch_pad_config.h"

#include <furi.h>
#include <storage/storage.h>

#include <stdlib.h>
#include <string.h>

#define SWITCH_PAD_CONFIG_TMP SWITCH_PAD_CONFIG_FILE ".tmp"
#define SWITCH_PAD_CONFIG_TAG "SwitchPadCfg"

void switch_pad_config_init(SwitchPadConfig* cfg) {
    cfg->speed_pct = 100;
    cfg->last_file = furi_string_alloc();
}

void switch_pad_config_deinit(SwitchPadConfig* cfg) {
    if(cfg->last_file) {
        furi_string_free(cfg->last_file);
        cfg->last_file = NULL;
    }
}

static void parse_line(SwitchPadConfig* cfg, const char* line) {
    const char* eq = strchr(line, '=');
    if(!eq) return;
    size_t key_len = eq - line;
    const char* value = eq + 1;
    if(key_len == 9 && strncmp(line, "speed_pct", 9) == 0) {
        int v = atoi(value);
        if(v > 0 && v <= 1000) cfg->speed_pct = (uint16_t)v;
    } else if(key_len == 9 && strncmp(line, "last_file", 9) == 0) {
        furi_string_set_str(cfg->last_file, value);
    }
}

void switch_pad_config_load(SwitchPadConfig* cfg) {
    Storage* storage = furi_record_open(RECORD_STORAGE);
    File* file = storage_file_alloc(storage);

    if(!storage_file_open(file, SWITCH_PAD_CONFIG_FILE, FSAM_READ, FSOM_OPEN_EXISTING)) {
        storage_file_free(file);
        furi_record_close(RECORD_STORAGE);
        return;
    }

    char buf[512];
    uint64_t size = storage_file_size(file);
    if(size > sizeof(buf) - 1) size = sizeof(buf) - 1;
    uint16_t n = storage_file_read(file, buf, (uint16_t)size);
    buf[n] = '\0';

    storage_file_close(file);
    storage_file_free(file);
    furi_record_close(RECORD_STORAGE);

    // Hand-rolled line splitter: strtok_r isn't exposed in the FAP API.
    char* line_start = buf;
    for(char* p = buf;; p++) {
        if(*p == '\r' || *p == '\n' || *p == '\0') {
            bool last = (*p == '\0');
            *p = '\0';
            if(line_start != p && *line_start != '#') {
                parse_line(cfg, line_start);
            }
            if(last) break;
            line_start = p + 1;
        }
    }
}

void switch_pad_config_save(const SwitchPadConfig* cfg) {
    Storage* storage = furi_record_open(RECORD_STORAGE);

    storage_simply_mkdir(storage, SWITCH_PAD_CONFIG_DIR);

    File* file = storage_file_alloc(storage);
    if(!storage_file_open(file, SWITCH_PAD_CONFIG_TMP, FSAM_WRITE, FSOM_CREATE_ALWAYS)) {
        FURI_LOG_E(SWITCH_PAD_CONFIG_TAG, "open tmp failed");
        storage_file_free(file);
        furi_record_close(RECORD_STORAGE);
        return;
    }

    char line[320];
    int n = snprintf(line, sizeof(line), "speed_pct=%u\n", (unsigned)cfg->speed_pct);
    if(n > 0) storage_file_write(file, line, (uint16_t)n);

    const char* path = cfg->last_file ? furi_string_get_cstr(cfg->last_file) : "";
    n = snprintf(line, sizeof(line), "last_file=%s\n", path);
    if(n > 0) storage_file_write(file, line, (uint16_t)n);

    storage_file_close(file);
    storage_file_free(file);

    // Replace the live config atomically via rename.
    FS_Error err = storage_common_remove(storage, SWITCH_PAD_CONFIG_FILE);
    if(err != FSE_OK && err != FSE_NOT_EXIST) {
        FURI_LOG_W(SWITCH_PAD_CONFIG_TAG, "remove old failed: %d", err);
    }
    err = storage_common_rename(storage, SWITCH_PAD_CONFIG_TMP, SWITCH_PAD_CONFIG_FILE);
    if(err != FSE_OK) {
        FURI_LOG_E(SWITCH_PAD_CONFIG_TAG, "rename failed: %d", err);
    }

    furi_record_close(RECORD_STORAGE);
}
