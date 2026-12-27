#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

// Portable: this module is also compiled and tested on the development PC.
namespace GestureV2 {
constexpr size_t kOutputSamples = 100;
struct Frame {
    uint32_t seq;
    uint64_t t_us;
    float gx;
    float gz;
    uint32_t flags;
    uint32_t dropped;
};
struct Prepared {
    float features[kOutputSamples][2];
    size_t used_start = 0;
    size_t used_end = 0;
    bool weak_signal = false;
};
enum class Status { None, Complete, Rejected };
struct Result {
    Status status = Status::None;
    std::vector<Frame> frames;
    const char* reason = "";
};
const char* profileName();
const char* profileHash();
bool validateFrames(const Frame* frames, size_t count, const char*& error);
bool preprocess(const Frame* frames, size_t count, bool manual, Prepared& output, const char*& error);
// Round to nearest, ties to even, and saturate to signed 8-bit bounds.
int8_t quantize(float value, float scale, int zero_point);

class Segmenter {
public:
    Segmenter();
    void reset();
    Result feed(const Frame& frame);
    const char* phase() const { return phase_; }
    int state() const;
private:
    enum class State { Waiting, Ready, Moving };
    State state_;
    std::vector<Frame> frames_;
    bool has_previous_, has_quiet_, has_on_;
    Frame previous_;
    uint64_t quiet_, on_, motion_start_, last_motion_;
    const char* phase_;
    Result reject(const char* reason);
};
}
