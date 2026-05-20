#pragma once

#include <stdbool.h>
#include <stdint.h>

#include <furi_hal_usb.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint8_t buttons1;
    uint8_t buttons2;
    uint8_t dpad;
    uint8_t lx;
    uint8_t ly;
    uint8_t rx;
    uint8_t ry;
    uint8_t vendor;
} __attribute__((packed)) SwitchHidReport;

#define SWITCH_BTN1_Y    0x01
#define SWITCH_BTN1_B    0x02
#define SWITCH_BTN1_A    0x04
#define SWITCH_BTN1_X    0x08
#define SWITCH_BTN1_L    0x10
#define SWITCH_BTN1_R    0x20
#define SWITCH_BTN1_ZL   0x40
#define SWITCH_BTN1_ZR   0x80

#define SWITCH_BTN2_MINUS   0x01
#define SWITCH_BTN2_PLUS    0x02
#define SWITCH_BTN2_LCLICK  0x04
#define SWITCH_BTN2_RCLICK  0x08
#define SWITCH_BTN2_HOME    0x10
#define SWITCH_BTN2_CAPTURE 0x20

#define SWITCH_DPAD_UP        0
#define SWITCH_DPAD_UPRIGHT   1
#define SWITCH_DPAD_RIGHT     2
#define SWITCH_DPAD_DOWNRIGHT 3
#define SWITCH_DPAD_DOWN      4
#define SWITCH_DPAD_DOWNLEFT  5
#define SWITCH_DPAD_LEFT      6
#define SWITCH_DPAD_UPLEFT    7
#define SWITCH_DPAD_NEUTRAL   8

#define SWITCH_STICK_CENTER 128

extern FuriHalUsbInterface usb_switch_pad;

bool switch_pad_hid_is_connected(void);

void switch_pad_hid_update_report(const SwitchHidReport* report);

bool switch_pad_hid_send_report(void);

#ifdef __cplusplus
}
#endif
