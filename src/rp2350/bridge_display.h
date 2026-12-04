#pragma once

#include <stdint.h>

namespace display {
void init();
bool pressed();
void update(uint32_t now, const char* const lines[4]);
void updateHome(uint32_t now, uint8_t connectedDevices);
}
