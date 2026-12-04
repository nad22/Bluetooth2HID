#include <assert.h>
#include <stdint.h>
#include "bridge_controls.h"

using bridge::Button;
using bridge::ButtonAction;

static ButtonAction press(Button& button, uint32_t start, uint32_t duration) {
    assert(button.update(true, start) == ButtonAction::None);
    assert(button.update(true, start + 30) == ButtonAction::None);
    if (duration >= 1000) {
        assert(button.update(true, start + 1000) == ButtonAction::Next);
        assert(button.update(true, start + duration) == ButtonAction::None);
    }
    assert(button.update(false, start + duration) == ButtonAction::None);
    return button.update(false, start + duration + 30);
}

int main() {
    Button button;
    assert(press(button, 100, 100) == ButtonAction::Ok);
    assert(press(button, 300, 1999) == ButtonAction::Ok);
    assert(press(button, 2400, 999) == ButtonAction::Ok);
    assert(press(button, 4500, 1000) == ButtonAction::None);
    assert(press(button, 5600, 2999) == ButtonAction::None);
    assert(press(button, 8700, 4000) == ButtonAction::None);
    assert(button.update(true, 15000) == ButtonAction::None);
    assert(button.update(false, 15010) == ButtonAction::None);
    assert(button.update(false, 15050) == ButtonAction::None);
    Button rollover;
    assert(press(rollover, UINT32_MAX - 100, 2000) == ButtonAction::None);
    bridge::OledShift shift(0);
    auto first = shift.update(0);
    assert(first.x == 0 && first.y == -2);
    auto oneMinute = shift.update(60000);
    assert(oneMinute.x == 1 && oneMinute.y == -2);
    bridge::OledShift cycle(0);
    for (uint32_t i = 0; i < 16; ++i) {
        auto p = cycle.update(i * 60000);
        auto next = cycle.update((i + 1) * 60000);
        int dx = next.x - p.x;
        int dy = next.y - p.y;
        assert(dx >= -1 && dx <= 1 && dy >= -1 && dy <= 1);
        assert((dx == 0) != (dy == 0));
    }
    bridge::OledShift wrap(UINT32_MAX - 1000);
    auto afterWrap = wrap.update(58999);
    assert(afterWrap.x == 1 && afterWrap.y == -2);

    bridge::Menu menu;
    assert(menu.update(ButtonAction::Ok) == bridge::MenuAction::None);
    assert(menu.screen() == bridge::Screen::Menu);
    assert(menu.update(ButtonAction::Ok) == bridge::MenuAction::TogglePairing);
    assert(menu.screen() == bridge::Screen::Status);
    menu.update(ButtonAction::Ok);
    menu.update(ButtonAction::Next);
    menu.update(ButtonAction::Ok);
    assert(menu.screen() == bridge::Screen::ConfirmDelete && !menu.yes());
    assert(menu.update(ButtonAction::Ok) == bridge::MenuAction::None);
    assert(menu.screen() == bridge::Screen::Menu);
    menu.update(ButtonAction::Ok);
    menu.update(ButtonAction::Next);
    assert(menu.yes());
    assert(menu.update(ButtonAction::Ok) == bridge::MenuAction::DeleteBonds);
    menu.showMessage();
    menu.update(ButtonAction::Ok);
    assert(menu.screen() == bridge::Screen::Status);
    menu.update(ButtonAction::Ok);
    menu.update(ButtonAction::Next);
    assert(menu.item() == 2);
    menu.update(ButtonAction::Ok);
    assert(menu.screen() == bridge::Screen::Status);

    bridge::Menu pairingMenu;
    pairingMenu.showPairing();
    assert(pairingMenu.screen() == bridge::Screen::Pairing);
    assert(pairingMenu.update(ButtonAction::Ok) == bridge::MenuAction::TogglePairing);
    assert(pairingMenu.screen() == bridge::Screen::Status);
}
