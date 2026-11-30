#pragma once

#include <stddef.h>
#include <stdint.h>

namespace usb {
void init();
void poll();
bool ready();
bool mounted();
bool serialConnected();
bool sendKeyboard(uint8_t modifiers, const uint8_t keys[6]);
bool sendMouse(uint8_t buttons, int8_t x, int8_t y, int8_t wheel);
uint32_t completedReports();
uint32_t failedReports();
void log(const char* message);
int read();
}
