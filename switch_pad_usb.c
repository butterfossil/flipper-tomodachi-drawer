#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <furi.h>
#include <furi_hal.h>
#include <furi_hal_usb.h>
#include <usb.h>
#include <usb_hid.h>

#include "switch_pad_usb.h"

#define SWITCH_VID 0x0F0D
#define SWITCH_PID 0x0092

#define SWITCH_EP_IN  0x81
#define SWITCH_EP_SZ  64
#define SWITCH_EP_INT 5

#define SWITCH_EP0_SIZE 0x08
#define SWITCH_CFG_ATTR_REMOTE_WAKEUP 0x20

#define SWITCH_BCD_HID 0x0111

static const uint8_t switch_hid_report_descriptor[] = {
    0x05, 0x01, 0x09, 0x05, 0xA1, 0x01, 0x15, 0x00,
    0x25, 0x01, 0x35, 0x00, 0x45, 0x01, 0x75, 0x01,
    0x95, 0x10, 0x05, 0x09, 0x19, 0x01, 0x29, 0x10,
    0x81, 0x02, 0x05, 0x01, 0x25, 0x07, 0x46, 0x3B,
    0x01, 0x75, 0x04, 0x95, 0x01, 0x65, 0x14, 0x09,
    0x39, 0x81, 0x42, 0x65, 0x00, 0x95, 0x01, 0x81,
    0x01, 0x26, 0xFF, 0x00, 0x46, 0xFF, 0x00, 0x09,
    0x30, 0x09, 0x31, 0x09, 0x32, 0x09, 0x35, 0x75,
    0x08, 0x95, 0x04, 0x81, 0x02, 0xC0,
};

struct SwitchHidClassDescriptor {
    uint8_t bLength;
    uint8_t bDescriptorType;
    uint16_t bcdHID;
    uint8_t bCountryCode;
    uint8_t bNumDescriptors;
    uint8_t bReportDescriptorType;
    uint16_t wReportDescriptorLength;
} FURI_PACKED;

struct SwitchInterfaceDescriptor {
    struct usb_interface_descriptor intf;
    struct SwitchHidClassDescriptor hid;
    struct usb_endpoint_descriptor ep_in;
} FURI_PACKED;

struct SwitchConfigDescriptor {
    struct usb_config_descriptor config;
    struct SwitchInterfaceDescriptor intf_0;
} FURI_PACKED;

static const struct usb_device_descriptor switch_device_desc = {
    .bLength = sizeof(struct usb_device_descriptor),
    .bDescriptorType = USB_DTYPE_DEVICE,
    .bcdUSB = VERSION_BCD(2, 0, 0),
    .bDeviceClass = USB_CLASS_PER_INTERFACE,
    .bDeviceSubClass = USB_SUBCLASS_NONE,
    .bDeviceProtocol = USB_PROTO_NONE,
    .bMaxPacketSize0 = SWITCH_EP0_SIZE,
    .idVendor = SWITCH_VID,
    .idProduct = SWITCH_PID,
    .bcdDevice = VERSION_BCD(1, 0, 0),
    .iManufacturer = 1,
    .iProduct = 2,
    .iSerialNumber = 3,
    .bNumConfigurations = 1,
};

static const struct SwitchConfigDescriptor switch_cfg_desc = {
    .config = {
        .bLength = sizeof(struct usb_config_descriptor),
        .bDescriptorType = USB_DTYPE_CONFIGURATION,
        .wTotalLength = sizeof(struct SwitchConfigDescriptor),
        .bNumInterfaces = 1,
        .bConfigurationValue = 1,
        .iConfiguration = NO_DESCRIPTOR,
        .bmAttributes = USB_CFG_ATTR_RESERVED | SWITCH_CFG_ATTR_REMOTE_WAKEUP,
        .bMaxPower = USB_CFG_POWER_MA(500),
    },
    .intf_0 = {
        .intf = {
            .bLength = sizeof(struct usb_interface_descriptor),
            .bDescriptorType = USB_DTYPE_INTERFACE,
            .bInterfaceNumber = 0,
            .bAlternateSetting = 0,
            .bNumEndpoints = 1,
            .bInterfaceClass = USB_CLASS_HID,
            .bInterfaceSubClass = USB_HID_SUBCLASS_NONBOOT,
            .bInterfaceProtocol = USB_HID_PROTO_NONBOOT,
            .iInterface = NO_DESCRIPTOR,
        },
        .hid = {
            .bLength = sizeof(struct SwitchHidClassDescriptor),
            .bDescriptorType = USB_DTYPE_HID,
            .bcdHID = SWITCH_BCD_HID,
            .bCountryCode = USB_HID_COUNTRY_NONE,
            .bNumDescriptors = 1,
            .bReportDescriptorType = USB_DTYPE_HID_REPORT,
            .wReportDescriptorLength = sizeof(switch_hid_report_descriptor),
        },
        .ep_in = {
            .bLength = sizeof(struct usb_endpoint_descriptor),
            .bDescriptorType = USB_DTYPE_ENDPOINT,
            .bEndpointAddress = SWITCH_EP_IN,
            .bmAttributes = USB_EPTYPE_INTERRUPT,
            .wMaxPacketSize = SWITCH_EP_SZ,
            .bInterval = SWITCH_EP_INT,
        },
    },
};

static SwitchHidReport switch_report = {
    .buttons1 = 0,
    .buttons2 = 0,
    .dpad = SWITCH_DPAD_NEUTRAL,
    .lx = SWITCH_STICK_CENTER,
    .ly = SWITCH_STICK_CENTER,
    .rx = SWITCH_STICK_CENTER,
    .ry = SWITCH_STICK_CENTER,
    .vendor = 0,
};

static usbd_device* switch_usb_dev = NULL;
static FuriSemaphore* switch_tx_semaphore = NULL;
static volatile bool switch_connected = false;

static void* switch_string_descriptor_alloc(const char* str) {
    furi_check(str);
    size_t len = strlen(str);
    struct usb_string_descriptor* desc = malloc(len * 2 + 2);
    furi_check(desc);
    desc->bLength = len * 2 + 2;
    desc->bDescriptorType = USB_DTYPE_STRING;
    for(size_t i = 0; i < len; i++) {
        desc->wString[i] = str[i];
    }
    return desc;
}

static void switch_ep_callback(usbd_device* dev, uint8_t event, uint8_t ep) {
    UNUSED(dev);
    UNUSED(ep);
    if(event == usbd_evt_eptx) {
        furi_semaphore_release(switch_tx_semaphore);
    }
}

static usbd_respond switch_ep_config(usbd_device* dev, uint8_t cfg) {
    switch(cfg) {
    case 0:
        usbd_ep_deconfig(dev, SWITCH_EP_IN);
        usbd_reg_endpoint(dev, SWITCH_EP_IN, NULL);
        switch_connected = false;
        return usbd_ack;
    case 1:
        usbd_ep_config(dev, SWITCH_EP_IN, USB_EPTYPE_INTERRUPT, SWITCH_EP_SZ);
        usbd_reg_endpoint(dev, SWITCH_EP_IN, switch_ep_callback);
        switch_connected = true;
        usbd_ep_write(dev, SWITCH_EP_IN, &switch_report, sizeof(switch_report));
        return usbd_ack;
    default:
        return usbd_fail;
    }
}

static usbd_respond
    switch_control(usbd_device* dev, usbd_ctlreq* req, usbd_rqc_callback* callback) {
    UNUSED(callback);

    const uint8_t recipient_type = req->bmRequestType & (USB_REQ_RECIPIENT | USB_REQ_TYPE);

    if(recipient_type == (USB_REQ_INTERFACE | USB_REQ_CLASS) && req->wIndex == 0) {
        switch(req->bRequest) {
        case USB_HID_SETIDLE:
            return usbd_ack;
        case USB_HID_GETREPORT:
            dev->status.data_ptr = (uint8_t*)&switch_report;
            dev->status.data_count = sizeof(switch_report);
            return usbd_ack;
        case USB_HID_SETPROTOCOL:
            return usbd_ack;
        default:
            return usbd_fail;
        }
    }

    if(recipient_type == (USB_REQ_INTERFACE | USB_REQ_STANDARD) && req->wIndex == 0 &&
       req->bRequest == USB_STD_GET_DESCRIPTOR) {
        const uint8_t desc_type = req->wValue >> 8;
        if(desc_type == USB_DTYPE_HID) {
            dev->status.data_ptr = (uint8_t*)&switch_cfg_desc.intf_0.hid;
            dev->status.data_count = sizeof(switch_cfg_desc.intf_0.hid);
            return usbd_ack;
        }
        if(desc_type == USB_DTYPE_HID_REPORT) {
            dev->status.data_ptr = (uint8_t*)switch_hid_report_descriptor;
            dev->status.data_count = sizeof(switch_hid_report_descriptor);
            return usbd_ack;
        }
    }

    return usbd_fail;
}

static void switch_usb_init(usbd_device* dev, FuriHalUsbInterface* intf, void* ctx) {
    UNUSED(intf);
    UNUSED(ctx);

    if(switch_tx_semaphore == NULL) {
        switch_tx_semaphore = furi_semaphore_alloc(1, 1);
    }
    switch_usb_dev = dev;

    usb_switch_pad.str_manuf_descr = switch_string_descriptor_alloc("HORI CO.,LTD.");
    usb_switch_pad.str_prod_descr = switch_string_descriptor_alloc("POKKEN CONTROLLER");
    usb_switch_pad.str_serial_descr = switch_string_descriptor_alloc("000000000001");

    usbd_reg_config(dev, switch_ep_config);
    usbd_reg_control(dev, switch_control);
    usbd_connect(dev, true);
}

static void switch_usb_deinit(usbd_device* dev) {
    usbd_reg_config(dev, NULL);
    usbd_reg_control(dev, NULL);

    free(usb_switch_pad.str_manuf_descr);
    free(usb_switch_pad.str_prod_descr);
    free(usb_switch_pad.str_serial_descr);
    usb_switch_pad.str_manuf_descr = NULL;
    usb_switch_pad.str_prod_descr = NULL;
    usb_switch_pad.str_serial_descr = NULL;

    switch_usb_dev = NULL;
    switch_connected = false;
}

static void switch_usb_wakeup(usbd_device* dev) {
    UNUSED(dev);
}

static void switch_usb_suspend(usbd_device* dev) {
    UNUSED(dev);
    if(switch_connected) {
        switch_connected = false;
        if(switch_tx_semaphore) {
            furi_semaphore_release(switch_tx_semaphore);
        }
    }
}

FuriHalUsbInterface usb_switch_pad = {
    .init = switch_usb_init,
    .deinit = switch_usb_deinit,
    .wakeup = switch_usb_wakeup,
    .suspend = switch_usb_suspend,
    .dev_descr = (struct usb_device_descriptor*)&switch_device_desc,
    .str_manuf_descr = NULL,
    .str_prod_descr = NULL,
    .str_serial_descr = NULL,
    .cfg_descr = (void*)&switch_cfg_desc,
};

bool switch_pad_hid_is_connected(void) {
    return switch_connected;
}

void switch_pad_hid_update_report(const SwitchHidReport* report) {
    furi_check(report);
    FURI_CRITICAL_ENTER();
    memcpy(&switch_report, report, sizeof(switch_report));
    FURI_CRITICAL_EXIT();
}

bool switch_pad_hid_send_report(void) {
    if(switch_tx_semaphore == NULL || !switch_connected || switch_usb_dev == NULL) {
        return false;
    }

    FuriStatus status = furi_semaphore_acquire(switch_tx_semaphore, 16);
    if(status == FuriStatusErrorTimeout) {
        return false;
    }
    furi_check(status == FuriStatusOk);

    if(!switch_connected) {
        return false;
    }

    int32_t written =
        usbd_ep_write(switch_usb_dev, SWITCH_EP_IN, &switch_report, sizeof(switch_report));
    return written == (int32_t)sizeof(switch_report);
}
