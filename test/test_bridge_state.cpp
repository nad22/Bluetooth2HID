#include <assert.h>
#include <stdint.h>
#include <string.h>

#include "bridge_state.h"
#include "bridge_ble.h"

int main() {
    const uint8_t bleReport[] = {0, 4, 5};
    const uint8_t* report = bleReport;
    uint16_t reportLength = sizeof(bleReport);
    assert(bridge::normalizeBleReport(false, report, reportLength));
    assert(report == bleReport + 1 && reportLength == 2 && report[0] == 4);
    report = bleReport;
    reportLength = sizeof(bleReport);
    assert(bridge::normalizeBleReport(true, report, reportLength));
    assert(report == bleReport && reportLength == sizeof(bleReport));
    report = bleReport + 1;
    reportLength = 2;
    assert(!bridge::normalizeBleReport(false, report, reportLength));
    report = bleReport;
    reportLength = 1;
    assert(!bridge::normalizeBleReport(false, report, reportLength));
    report = nullptr;
    reportLength = 2;
    assert(!bridge::normalizeBleReport(true, report, reportLength));

    bridge::State state;
    const uint8_t first[] = {2, 0, 4, 5, 0, 0, 0, 0};
    const uint8_t second[] = {1, 0, 5, 6, 0, 0, 0, 0};
    assert(state.keyboard(0, first, sizeof(first)));
    assert(state.keyboard(1, second, sizeof(second)));
    auto keys = state.keyboard();
    assert(keys.modifiers == 3 && keys.keys[0] == 4 && keys.keys[1] == 5 &&
           keys.keys[2] == 6 && keys.keys[3] == 0);

    assert(!state.keyboard(0, first, sizeof(first) - 1));
    assert(!state.keyboard(bridge::kMaxDevices, first, sizeof(first)));
    assert(state.keyboard().keys[0] == 4);

    const uint8_t many[] = {0, 0, 7, 8, 9, 10, 11, 12};
    assert(state.keyboard(2, many, sizeof(many)));
    keys = state.keyboard();
    for (uint8_t key : keys.keys) assert(key == 1);
    state.clear(2);
    state.clear(0);
    keys = state.keyboard();
    assert(keys.modifiers == 1 && keys.keys[0] == 5 && keys.keys[1] == 6);

    bridge::MouseReport mouse;
    const uint8_t mouse1[] = {1, 255, 2};
    const uint8_t mouse2[] = {2, 3, 254};
    assert(state.mouse(0, mouse1, sizeof(mouse1), mouse));
    assert(mouse.buttons == 1 && mouse.x == -1 && mouse.y == 2);
    assert(state.mouse(1, mouse2, sizeof(mouse2), mouse));
    assert(mouse.buttons == 3 && mouse.x == 3 && mouse.y == -2);
    assert(!state.mouse(1, mouse2, 2, mouse));
    assert(state.buttons() == 3);
    state.clear(0);
    assert(state.buttons() == 2);
    state.clearAll();
    assert(state.buttons() == 0);
    keys = state.keyboard();
    const bridge::KeyboardReport empty = {};
    assert(memcmp(&keys, &empty, sizeof(keys)) == 0);
    return 0;
}
