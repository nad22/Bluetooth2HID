#pragma once

#include <stdint.h>

namespace bridge {

inline bool normalizeBleReport(bool reportIdDeclared, const uint8_t*& report, uint16_t& length) {
    if (!report || length < 2) return false;
    if (!reportIdDeclared) {
        if (report[0] != 0) return false;
        ++report;
        --length;
    }
    return true;
}

}
