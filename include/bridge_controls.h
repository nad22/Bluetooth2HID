#pragma once

#include <stdint.h>

namespace bridge {

enum class ButtonAction : uint8_t { None, Ok, Next };

class Button {
public:
    ButtonAction update(bool pressed, uint32_t now) {
        if (pressed != raw_) {
            raw_ = pressed;
            changedAt_ = now;
        }
        if (raw_ != stable_ && uint32_t(now - changedAt_) >= 30) {
            stable_ = raw_;
            if (stable_) {
                pressedAt_ = changedAt_;
                nextSent_ = false;
                return ButtonAction::None;
            }
            const uint32_t duration = changedAt_ - pressedAt_;
            if (duration >= 500 && !nextSent_) {
                nextSent_ = true;
                return ButtonAction::Next;
            }
            return duration < 500 ? ButtonAction::Ok : ButtonAction::None;
        }
        if (stable_ && !nextSent_ && uint32_t(now - pressedAt_) >= 500) {
            nextSent_ = true;
            return ButtonAction::Next;
        }
        return ButtonAction::None;
    }

private:
    bool raw_ = false;
    bool stable_ = false;
    bool nextSent_ = false;
    uint32_t changedAt_ = 0;
    uint32_t pressedAt_ = 0;
};

enum class Screen : uint8_t { Status, Menu, Pairing, ConfirmDelete, Message };
enum class MenuAction : uint8_t { None, TogglePairing, DeleteBonds };

class Menu {
public:
    MenuAction update(ButtonAction action) {
        switch (screen_) {
        case Screen::Status:
            if (action == ButtonAction::Ok) screen_ = Screen::Menu;
            break;
        case Screen::Menu:
            if (action == ButtonAction::Next) item_ = (item_ + 1) % 3;
            if (action == ButtonAction::Ok) {
                if (item_ == 0) {
                    screen_ = Screen::Status;
                    return MenuAction::TogglePairing;
                }
                if (item_ == 1) confirmDelete();
                else screen_ = Screen::Status;
            }
            break;
        case Screen::Pairing:
            if (action == ButtonAction::Ok) {
                screen_ = Screen::Status;
                return MenuAction::TogglePairing;
            }
            break;
        case Screen::ConfirmDelete:
            if (action == ButtonAction::Next) yes_ = !yes_;
            if (action == ButtonAction::Ok) {
                if (yes_) return MenuAction::DeleteBonds;
                screen_ = Screen::Menu;
            }
            break;
        case Screen::Message:
            if (action == ButtonAction::Ok) screen_ = Screen::Status;
            break;
        }
        return MenuAction::None;
    }

    void confirmDelete() { yes_ = false; screen_ = Screen::ConfirmDelete; }
    void showMessage() { screen_ = Screen::Message; }
    void showPairing() { screen_ = Screen::Pairing; }
    void showStatus() { screen_ = Screen::Status; }
    Screen screen() const { return screen_; }
    uint8_t item() const { return item_; }
    bool yes() const { return yes_; }

private:
    Screen screen_ = Screen::Status;
    uint8_t item_ = 0;
    bool yes_ = false;
};

struct PixelOffset {
    int8_t x;
    int8_t y;
};

class OledShift {
public:
    explicit OledShift(uint32_t now) : lastShift_(now) {}

    PixelOffset update(uint32_t now) {
        const uint32_t steps = uint32_t(now - lastShift_) / 60000u;
        lastShift_ += steps * 60000u;
        position_ = static_cast<uint8_t>((position_ + steps) % 16u);
        static const PixelOffset offsets[] = {
            {0, -2}, {1, -2}, {2, -2}, {2, -1}, {2, 0}, {2, 1},
            {2, 2}, {1, 2}, {0, 2}, {-1, 2}, {-2, 2}, {-2, 1},
            {-2, 0}, {-2, -1}, {-2, -2}, {-1, -2}
        };
        return offsets[position_];
    }

private:
    uint32_t lastShift_;
    uint8_t position_ = 0;
};

}
