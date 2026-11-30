#include <cstring>
#include "tusb.h"
#include "bridge_usb.h"

namespace {

enum : uint8_t { kKeyboard = 1, kMouse = 2 };
enum : uint8_t { kCdcInterface, kCdcDataInterface, kHidInterface, kInterfaces };

const tusb_desc_device_t deviceDescriptor = {
    sizeof(tusb_desc_device_t), TUSB_DESC_DEVICE, 0x0200,
    TUSB_CLASS_MISC, MISC_SUBCLASS_COMMON, MISC_PROTOCOL_IAD,
    CFG_TUD_ENDPOINT0_SIZE, 0x2e8a, 0x10c0, 0x0100, 1, 2, 3, 1
};

const uint8_t reportDescriptor[] = {
    TUD_HID_REPORT_DESC_KEYBOARD(HID_REPORT_ID(kKeyboard)),
    TUD_HID_REPORT_DESC_MOUSE(HID_REPORT_ID(kMouse))
};

constexpr uint16_t kConfigLength =
    TUD_CONFIG_DESC_LEN + TUD_CDC_DESC_LEN + TUD_HID_DESC_LEN;
const uint8_t configDescriptor[] = {
    TUD_CONFIG_DESCRIPTOR(1, kInterfaces, 0, kConfigLength, 0, 100),
    TUD_CDC_DESCRIPTOR(kCdcInterface, 0, 0x81, 8, 0x02, 0x82, 64),
    TUD_HID_DESCRIPTOR(kHidInterface, 0, HID_ITF_PROTOCOL_NONE,
                       sizeof(reportDescriptor), 0x83, 16, 1)
};

const char* const strings[] = {
    nullptr, "Bluetooth2HID", "Bluetooth HID Bridge", "RP2350B"
};
uint16_t stringDescriptor[32];
uint32_t completed = 0;
uint32_t failed = 0;

}  // namespace

extern "C" const uint8_t* tud_descriptor_device_cb() {
    return reinterpret_cast<const uint8_t*>(&deviceDescriptor);
}

extern "C" const uint8_t* tud_descriptor_configuration_cb(uint8_t) {
    return configDescriptor;
}

extern "C" const uint8_t* tud_hid_descriptor_report_cb(uint8_t) {
    return reportDescriptor;
}

extern "C" const uint16_t* tud_descriptor_string_cb(uint8_t index, uint16_t) {
    if (index == 0) {
        stringDescriptor[0] = (TUSB_DESC_STRING << 8) | 4;
        stringDescriptor[1] = 0x0409;
        return stringDescriptor;
    }
    if (index >= sizeof(strings) / sizeof(strings[0])) return nullptr;
    size_t length = std::strlen(strings[index]);
    if (length > 31) length = 31;
    stringDescriptor[0] = (TUSB_DESC_STRING << 8) | (2 * length + 2);
    for (size_t i = 0; i < length; ++i) stringDescriptor[i + 1] = strings[index][i];
    return stringDescriptor;
}

extern "C" uint16_t tud_hid_get_report_cb(uint8_t, uint8_t,
                                            hid_report_type_t, uint8_t*, uint16_t) {
    return 0;
}

extern "C" void tud_hid_set_report_cb(uint8_t, uint8_t,
                                       hid_report_type_t, const uint8_t*, uint16_t) {}

extern "C" void tud_hid_report_complete_cb(uint8_t, const uint8_t*, uint16_t) {
    ++completed;
}

extern "C" void tud_hid_report_failed_cb(uint8_t, hid_report_type_t, const uint8_t*, uint16_t) {
    ++failed;
    usb::log("ERROR: USB HID transfer failed\r\n");
}

namespace usb {

void init() {
    tusb_init();
}

void poll() {
    tud_task();
    tud_cdc_write_flush();
}

bool ready() {
    return tud_hid_ready();
}

bool mounted() {
    return tud_mounted();
}

bool serialConnected() {
    return tud_cdc_connected();
}

bool sendKeyboard(uint8_t modifiers, const uint8_t keys[6]) {
    return tud_hid_keyboard_report(kKeyboard, modifiers, keys);
}

bool sendMouse(uint8_t buttons, int8_t x, int8_t y, int8_t wheel) {
    return tud_hid_mouse_report(kMouse, buttons, x, y, wheel, 0);
}

uint32_t completedReports() { return completed; }
uint32_t failedReports() { return failed; }

void log(const char* message) {
    if (tud_cdc_connected()) {
        tud_cdc_write_str(message);
        tud_cdc_write_flush();
    }
}

int read() {
    return tud_cdc_available() ? tud_cdc_read_char() : -1;
}

}
