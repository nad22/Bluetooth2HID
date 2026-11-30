#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace bridge {

constexpr size_t kMaxDevices = 3;
constexpr size_t kKeyboardBytes = 8;
constexpr size_t kMouseBytes = 3;

struct KeyboardReport {
    uint8_t modifiers;
    uint8_t reserved;
    uint8_t keys[6];
};

struct MouseReport {
    uint8_t buttons;
    int8_t x;
    int8_t y;
    int8_t wheel;
    int8_t pan;
};

class State {
public:
    bool keyboard(size_t slot, const uint8_t* data, size_t length) {
        if (slot >= kMaxDevices || length != kKeyboardBytes) return false;
        memcpy(&keyboards_[slot], data, kKeyboardBytes);
        return true;
    }

    bool mouse(size_t slot, const uint8_t* data, size_t length, MouseReport& report) {
        if (slot >= kMaxDevices || length != kMouseBytes) return false;
        buttons_[slot] = data[0] & 0x07;
        report = {buttons(), static_cast<int8_t>(data[1]),
                  static_cast<int8_t>(data[2]), 0, 0};
        return true;
    }

    void clear(size_t slot) {
        if (slot >= kMaxDevices) return;
        keyboards_[slot] = {};
        buttons_[slot] = 0;
    }

    void clearAll() {
        for (size_t i = 0; i < kMaxDevices; ++i) clear(i);
    }

    uint8_t buttons() const {
        uint8_t combined = 0;
        for (uint8_t value : buttons_) combined |= value;
        return combined;
    }

    KeyboardReport keyboard() const {
        KeyboardReport combined = {};
        size_t count = 0;
        bool rollover = false;
        for (const auto& device : keyboards_) {
            combined.modifiers |= device.modifiers;
            for (uint8_t key : device.keys) {
                if (!key) continue;
                if (key <= 3) {
                    rollover = true;
                    continue;
                }
                bool exists = false;
                for (size_t i = 0; i < count; ++i) {
                    if (combined.keys[i] == key) exists = true;
                }
                if (exists) continue;
                if (count == 6) rollover = true;
                else combined.keys[count++] = key;
            }
        }
        if (rollover) memset(combined.keys, 1, sizeof(combined.keys));
        return combined;
    }

private:
    KeyboardReport keyboards_[kMaxDevices] = {};
    uint8_t buttons_[kMaxDevices] = {};
};

}  // namespace bridge
