#pragma once
#include <stdint.h>

// Enter only after the HAL has acknowledged mux 5. Unsigned time deltas also
// handle millis() wrap. Once consumed, only a new mode entry can arm a sweep.
struct Sweep {
    uint32_t start = 0, quiet = 0, last = 0;
    bool still = false, armed = false, playing = false;
    void enter(uint32_t now) { *this = Sweep(); start = now; }
    bool expired(uint32_t now) const { return !playing && now - start >= 10000; }
    bool motion(uint32_t now, float g) {
        if (playing || expired(now)) return false;
        if (now - last > 60) still = armed = false;
        last = now;
        if (!armed) {
            if (g < 0.1f) {
                if (!still) quiet = now;
                still = true;
                armed = now - quiet >= 200;
            } else still = false;
        } else if (g > 0.2f) {
            playing = true;
            return true;
        }
        return false;
    }
};
