#pragma once
#include <stdint.h>

namespace net {
enum class Mode { AP, STA };
enum class Phase { Inactive, Waiting, Starting, Online, Suspended };

// All transitions are driven by one service task. Unsigned elapsed time also
// handles millis() wrapping during a connection attempt or a retry delay.
struct Policy {
    Mode mode = Mode::AP;
    Phase phase = Phase::Inactive;
    bool configured = false;
    uint32_t epoch = 0, since = 0, delay = 0;
    uint8_t failures = 0;

    void boot(bool hasCredentials, uint32_t now) {
        configured = hasCredentials;
        phase = Phase::Inactive;
        select(configured ? Mode::STA : Mode::AP, now);
    }
    bool select(Mode target, uint32_t now) {
        if (phase == Phase::Suspended || (target == Mode::STA && !configured) ||
            (phase != Phase::Inactive && mode == target)) return false;
        ++epoch;
        mode = target;
        phase = Phase::Waiting;
        since = now;
        delay = failures = 0;
        return true;
    }
    uint32_t wait(uint32_t now) const {
        uint32_t elapsed = now - since;
        return phase == Phase::Waiting && elapsed < delay ? delay - elapsed : 0;
    }
    bool start(uint32_t now) {
        if (phase != Phase::Waiting || wait(now)) return false;
        ++epoch;
        phase = Phase::Starting;
        since = now;
        return true;
    }
    bool expired(uint32_t now) const {
        return phase == Phase::Starting && now - since >= 15000;
    }
    bool up(uint32_t now) {
        if (phase != Phase::Starting) return false;
        phase = Phase::Online;
        since = now;
        return true;
    }
    void stable(uint32_t now) {
        if (phase == Phase::Online && now - since >= 60000) failures = 0;
    }
    bool fail(uint32_t now) {
        if (phase != Phase::Starting && phase != Phase::Online) return false;
        static const uint8_t seconds[] = {1,2,4,8,15,30};
        if (failures < sizeof(seconds)) ++failures;
        delay = 1000u * seconds[failures-1];
        since = now;
        phase = Phase::Waiting;
        ++epoch;
        return true;
    }
    bool accepts(uint32_t generation) const {
        return generation == epoch && (phase == Phase::Starting || phase == Phase::Online);
    }
    void suspend() { ++epoch; phase = Phase::Suspended; }
};
} // namespace net
