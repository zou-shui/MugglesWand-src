#pragma once
#include <stdint.h>
#include <mutex>
#include "NetworkPolicy.h"

namespace net {
// Sources and event names are constant firmware literals. No credentials,
// console payloads or caller-owned strings are stored in the history.
struct Status {
    Mode mode = Mode::AP;
    Phase phase = Phase::Inactive;
    bool configured = false;
    uint32_t boot = 0, seq = 0, ip = 0, wait = 0, retries = 0, losses = 0;
    uint32_t recovery = 0, overflow = 0;
    uint8_t channel = 0, clients = 0, lastReason = 0;
    int8_t rssi = 0;
    uint64_t outage = 0;
    const char *source = "boot", *lastLoss = "";
};
struct Entry {
    uint64_t at;
    const char *kind;
    uint32_t seq, freeHeap, largest, delay, duration;
    Mode mode;
    int8_t rssi;
    uint8_t channel, clients, reason;
    int32_t result;
};
struct Page {
    Status status;
    uint32_t oldest;
    Entry events[8];
    unsigned count;
};
class History {
    std::mutex guard;
    Status current;
    Entry log[64]{};
public:
    // Only the network task mutates 'live'. Readers copy committed state,
    // then release the lock before formatting JSON, logging or doing I/O.
    Status live;
    void publish() {
        std::lock_guard<std::mutex> lock(guard);
        current = live;
    }
    Status status() {
        std::lock_guard<std::mutex> lock(guard);
        return current;
    }
    void append(uint64_t at, const char *kind, uint32_t freeHeap, uint32_t largest,
                uint8_t reason=0, uint32_t duration=0, int32_t result=0) {
        ++live.seq;
        std::lock_guard<std::mutex> lock(guard);
        log[(live.seq-1)%64] = {at,kind,live.seq,freeHeap,largest,live.wait,duration,
                                 live.mode,live.rssi,live.channel,live.clients,reason,result};
        current = live;
    }
    void page(uint32_t after, Page &out) {
        std::lock_guard<std::mutex> lock(guard);
        out.status = current;
        out.oldest = current.seq > 64 ? current.seq-63 : 1;
        out.count = 0;
        if (after < out.oldest-1) after = out.oldest-1;
        while (after < current.seq && out.count < 8)
            out.events[out.count++] = log[after++ % 64];
    }
};
inline const char *phaseName(Phase p) {
    switch (p) {
        case Phase::Waiting: return "backoff";
        case Phase::Starting: return "connecting";
        case Phase::Online: return "online";
        case Phase::Suspended: return "suspended";
        default: return "inactive";
    }
}
} // namespace net

net::History &network_history();
