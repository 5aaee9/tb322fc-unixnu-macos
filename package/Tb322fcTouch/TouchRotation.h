// SPDX-License-Identifier: BSD-2-Clause-Patent
// Minimal PatPoint / pat_rotate helper for PianoTouch's TouchHid.h.
#pragma once
#include <stdint.h>

struct PatPoint {
    int32_t x, y, width, height;
};

inline PatPoint pat_rotate(uint32_t degrees, int32_t x, int32_t y, int32_t w, int32_t h)
{
    if (x < 0) x = 0;
    if (x >= w) x = w - 1;
    if (y < 0) y = 0;
    if (y >= h) y = h - 1;
    switch (degrees % 360u) {
    case 90:  return {y, w - 1 - x, h, w};
    case 180: return {w - 1 - x, h - 1 - y, w, h};
    case 270: return {h - 1 - y, x, h, w};
    default:  return {x, y, w, h};
    }
}
