#include "bridge_display.h"

#include <cstdio>
#include <cstring>

#include "hardware/gpio.h"
#include "hardware/i2c.h"
#include "hardware/structs/ioqspi.h"
#include "hardware/structs/sio.h"
#include "hardware/sync.h"
#include "pico/stdlib.h"
#include "bridge_controls.h"
#include "bridge_usb.h"

namespace {
// Reads the BOOT button on the flash chip-select line. Must run from RAM with
// interrupts off because flash is inaccessible while the pin is overridden.
bool __no_inline_not_in_flash_func(bootselPressed)() {
    const uint32_t irq = save_and_disable_interrupts();
    hw_write_masked(&ioqspi_hw->io[1].ctrl,
                    GPIO_OVERRIDE_LOW << IO_QSPI_GPIO_QSPI_SS_CTRL_OEOVER_LSB,
                    IO_QSPI_GPIO_QSPI_SS_CTRL_OEOVER_BITS);
    for (volatile int i = 0; i < 1000; ++i) {
    }
    const bool state = !(sio_hw->gpio_hi_in & SIO_GPIO_HI_IN_QSPI_CSN_BITS);
    hw_write_masked(&ioqspi_hw->io[1].ctrl,
                    GPIO_OVERRIDE_NORMAL << IO_QSPI_GPIO_QSPI_SS_CTRL_OEOVER_LSB,
                    IO_QSPI_GPIO_QSPI_SS_CTRL_OEOVER_BITS);
    restore_interrupts(irq);
    return state;
}

constexpr uint kSda = 4;
constexpr uint kScl = 5;
constexpr uint kButton = 6;
constexpr uint8_t kAddress = 0x3c;
constexpr size_t kSize = 512;
uint8_t frame[kSize];
uint8_t pending[kSize];
size_t sent = kSize;
uint32_t retryAt = 0;
uint32_t lastFrame = 0;
bool online = false;
bool reported = false;
bridge::OledShift shift(0);

// Five-column, seven-row glyphs for the display's uppercase interface.
const uint8_t glyphs[][5] = {
    {0x3e,0x51,0x49,0x45,0x3e}, {0x00,0x42,0x7f,0x40,0x00},
    {0x42,0x61,0x51,0x49,0x46}, {0x21,0x41,0x45,0x4b,0x31},
    {0x18,0x14,0x12,0x7f,0x10}, {0x27,0x45,0x45,0x45,0x39},
    {0x3c,0x4a,0x49,0x49,0x30}, {0x01,0x71,0x09,0x05,0x03},
    {0x36,0x49,0x49,0x49,0x36}, {0x06,0x49,0x49,0x29,0x1e},
    {0x7e,0x11,0x11,0x11,0x7e}, {0x7f,0x49,0x49,0x49,0x36},
    {0x3e,0x41,0x41,0x41,0x22}, {0x7f,0x41,0x41,0x22,0x1c},
    {0x7f,0x49,0x49,0x49,0x41}, {0x7f,0x09,0x09,0x09,0x01},
    {0x3e,0x41,0x49,0x49,0x7a}, {0x7f,0x08,0x08,0x08,0x7f},
    {0x00,0x41,0x7f,0x41,0x00}, {0x20,0x40,0x41,0x3f,0x01},
    {0x7f,0x08,0x14,0x22,0x41}, {0x7f,0x40,0x40,0x40,0x40},
    {0x7f,0x02,0x0c,0x02,0x7f}, {0x7f,0x04,0x08,0x10,0x7f},
    {0x3e,0x41,0x41,0x41,0x3e}, {0x7f,0x09,0x09,0x09,0x06},
    {0x3e,0x41,0x51,0x21,0x5e}, {0x7f,0x09,0x19,0x29,0x46},
    {0x46,0x49,0x49,0x49,0x31}, {0x01,0x01,0x7f,0x01,0x01},
    {0x3f,0x40,0x40,0x40,0x3f}, {0x1f,0x20,0x40,0x20,0x1f},
    {0x3f,0x40,0x38,0x40,0x3f}, {0x63,0x14,0x08,0x14,0x63},
    {0x07,0x08,0x70,0x08,0x07}, {0x61,0x51,0x49,0x45,0x43}
};

bool write(const uint8_t* data, size_t size) {
    return i2c_write_timeout_us(i2c0, kAddress, data, size, false, 3000) ==
           static_cast<int>(size);
}

void failed(uint32_t now) {
    online = false;
    sent = kSize;
    retryAt = now + 5000;
    if (!reported) {
        usb::log("ERROR: OLED not responding at 0x3c; retrying\r\n");
        reported = true;
    }
}

void text(int x, int y, const char* str) {
    while (*str && x + 5 <= 128) {
        char ch = *str++;
        if (ch >= 'a' && ch <= 'z') ch -= 'a' - 'A';
        const uint8_t* glyph = nullptr;
        if (ch >= '0' && ch <= '9') glyph = glyphs[ch - '0'];
        if (ch >= 'A' && ch <= 'Z') glyph = glyphs[10 + ch - 'A'];
        uint8_t punctuation[5] = {};
        if (ch == ':') punctuation[2] = 0x14;
        if (ch == '-') punctuation[2] = 0x08, punctuation[1] = 0x08, punctuation[3] = 0x08;
        if (ch == '>') punctuation[1] = 0x41, punctuation[2] = 0x22, punctuation[3] = 0x14, punctuation[4] = 0x08;
        if (!glyph) glyph = punctuation;
        for (int col = 0; col < 5; ++col) {
            for (int row = 0; row < 7; ++row) {
                const int px = x + col, py = y + row;
                if ((glyph[col] & (1u << row)) && px >= 0 && px < 128 && py >= 0 && py < 32)
                    frame[(py / 8) * 128 + px] |= 1u << (py % 8);
            }
        }
        x += 6;
    }
}

void largeNumber(int value, int x, int y) {
    char digits[4];
    snprintf(digits, sizeof(digits), "%u", static_cast<unsigned>(value));
    for (const char* digit = digits; *digit; ++digit) {
        const uint8_t* glyph = glyphs[*digit - '0'];
        for (int col = 0; col < 5; ++col) {
            for (int row = 0; row < 7; ++row) {
                if (!(glyph[col] & (1u << row))) continue;
                for (int dx = 0; dx < 2; ++dx) {
                    for (int dy = 0; dy < 2; ++dy) {
                        const int px = x + col * 2 + dx;
                        const int py = y + row * 2 + dy;
                        if (px >= 0 && px < 128 && py >= 0 && py < 32)
                            frame[(py / 8) * 128 + px] |= 1u << (py % 8);
                    }
                }
            }
        }
        x += 12;
    }
}

void updateFrame(uint32_t now, const char* const lines[4], int connectedDevices,
                 bool home) {
    if (!online) {
        if (static_cast<int32_t>(now - retryAt) < 0) return;
        const uint8_t initCommands[] = {
            0x00, 0xae, 0xd5, 0x80, 0xa8, 0x1f, 0xd3, 0x00,
            0x40, 0x8d, 0x14, 0x20, 0x00, 0xa1, 0xc8, 0xda, 0x02,
            0x81, 0x7f, 0xd9, 0xf1, 0xdb, 0x40, 0xa4, 0xa6, 0xaf
        };
        if (!write(initCommands, sizeof(initCommands))) { failed(now); return; }
        online = true;
        reported = false;
        lastFrame = now - 250;
        usb::log("OLED ready\r\n");
    }
    if (sent == kSize && uint32_t(now - lastFrame) >= 250) {
        lastFrame = now;
        memset(frame, 0, sizeof(frame));
        const bridge::PixelOffset offset = shift.update(now);
        if (home) {
            char digits[4];
            snprintf(digits, sizeof(digits), "%u", static_cast<unsigned>(connectedDevices));
            const int width = static_cast<int>(strlen(digits)) * 12 - 2;
            text((128 - 48) / 2 + offset.x, 3 + offset.y, "DEVICES:");
            largeNumber(connectedDevices, (128 - width) / 2 + offset.x,
                        14 + offset.y);
        } else {
            for (int i = 0; i < 4; ++i)
                text(2 + offset.x, 2 + offset.y + i * 7, lines[i]);
        }
        memcpy(pending, frame, kSize);
        const uint8_t window[] = {0x00, 0x21, 0, 127, 0x22, 0, 3};
        if (!write(window, sizeof(window))) { failed(now); return; }
        sent = 0;
    }
    if (sent < kSize) {
        uint8_t block[17] = {0x40};
        memcpy(block + 1, pending + sent, 16);
        if (!write(block, sizeof(block))) { failed(now); return; }
        sent += 16;
    }
}
}

namespace display {
void init() {
    i2c_init(i2c0, 400000);
    gpio_set_function(kSda, GPIO_FUNC_I2C);
    gpio_set_function(kScl, GPIO_FUNC_I2C);
    gpio_pull_up(kSda);
    gpio_pull_up(kScl);
    gpio_init(kButton);
    gpio_set_dir(kButton, GPIO_IN);
    gpio_pull_up(kButton);
}

bool pressed() {
    static uint32_t lastPoll = 0;
    static bool boot = false;
    const uint32_t now = to_ms_since_boot(get_absolute_time());
    if (now - lastPoll >= 5) {
        lastPoll = now;
        boot = bootselPressed();
    }
    return boot || !gpio_get(kButton);
}

void update(uint32_t now, const char* const lines[4]) {
    updateFrame(now, lines, 0, false);
}

void updateHome(uint32_t now, uint8_t connectedDevices) {
    updateFrame(now, nullptr, connectedDevices, true);
}
}
