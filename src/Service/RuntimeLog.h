#pragma once
#include <stdint.h>
#include <atomic>
#include <initializer_list>
class AsyncWebServer;

namespace rt {
// Names must have firmware lifetime (literal or immutable catalog entry).
// Never retain request buffers, keyboard macros or other user parameters.
struct Trace {
    uint32_t id = 0;
    const char *source = "system", *function = "none", *light = "none";
    int8_t gesture = -1;
    uint8_t brightness = 0;
    uint16_t duration = 0;
};
// IMU is the only producer. Latch the ID with each immutable inference window.
inline std::atomic<uint32_t> &segment_id() {
    static std::atomic<uint32_t> id{0};
    return id;
}
inline Trace segment_trace() {
    Trace t; t.id=segment_id().load(); t.source="model"; return t;
}
enum Level : uint8_t { Info, Ok, Warn, Error };
struct Event {
    Trace trace;
    const char *category = "", *code = "";
    uint32_t seq = 0, ms = 0;
    int32_t a = 0, b = 0, c = 0;
    Level level = Info;
    uint16_t count = 1;
};
#ifdef ARDUINO_ARCH_ESP32
static_assert(sizeof(Event) <= 64, "runtime event exceeds budget");
#endif
struct History {
    Event *data = nullptr;
    uint32_t capacity = 0, newest = 0;
    uint32_t oldest() const { return newest > capacity ? newest - capacity + 1 : 1; }
    const Event *find(uint32_t seq) const {
        return seq < oldest() || seq > newest ? nullptr : &data[(seq - 1) % capacity];
    }
    void append(Event e) {
        if (capacity) { e.seq = ++newest; data[(newest-1) % capacity] = e; }
    }
};
// One monotonic, per-boot ticket shared by ALL mutating endpoints. Even a
// very old retransmission cannot run after another operation or reboot.
struct Ticket {
    uint32_t next = 1;
    bool claim(uint32_t boot, uint32_t expected, uint32_t request) {
        if (boot != expected || !next || next != request) return false;
        ++next;
        return true;
    }
};
enum Layer { Fx, Exclusive, Illumination, Indicator };
#if defined(ARDUINO) || defined(WAND_RUNTIME_HOST)
void init();
void routes(AsyncWebServer &server);
uint32_t boot();
uint32_t next_id();
void log(const char *category, const char *code, Trace t={}, Level level=Info,
         int32_t a=0, int32_t b=0, int32_t c=0);
void layer(Layer which, Trace t, bool active);
void pov(Trace t, const char *stage, uint32_t start);
Trace current();
void dispatch(Trace t);
#else
// Native component harnesses do not run the Arduino logging task.
inline void log(const char*,const char*,Trace={},Level=Info,int32_t=0,int32_t=0,int32_t=0){}
inline uint32_t next_id(){return 1;}
inline void layer(Layer,Trace,bool){}
inline void pov(Trace,const char*,uint32_t){}
inline Trace current(){return {};}
inline void dispatch(Trace){}
#endif
}
