#pragma once
#include "GesturePreprocess.h"
#include <vector>

namespace GestureV3 {
using Frame = GestureV2::Frame;
using Prepared = GestureV2::Prepared;
using Status = GestureV2::Status;
const char* profileName();
const char* profileHash();
bool validMaximum(uint32_t max_ms);

struct FilterState {
    bool valid = false;
    Frame previous = {};
    float gx = 0, gz = 0;
};
class Filter {
public:
    explicit Filter(const FilterState* state = nullptr);
    void reset();
    bool feed(const Frame& raw, Frame& filtered, const char*& error);
    FilterState state() const { return state_; }
private:
    FilterState state_;
};

bool preprocess(const Frame* raw, size_t count, bool manual, Prepared& output,
                const char*& error, uint32_t max_ms = 3000, const FilterState* initial = nullptr);

struct Result {
    Status status = Status::None;
    const char* reason = "";
    uint32_t start_seq = 0, end_seq = 0;
};

// The segmenter owns one bounded filtered-frame buffer and one output window.
// Successful gestures are interpolated in place, never copied into a second
// full-size vector. The continuous filter survives normal gesture boundaries.
class Segmenter {
public:
    explicit Segmenter(uint32_t max_ms = 3000);
    void reset();
    Result feed(const Frame& raw);
    int state() const;
    const Prepared& prepared() const { return prepared_; }
    size_t capacity() const { return capacity_; }
private:
    enum class State { Waiting, Ready, Moving };
    State state_;
    uint32_t max_ms_;
    size_t capacity_;
    Filter filter_;
    std::vector<Frame> frames_;
    Prepared prepared_;
    bool has_quiet_, has_on_;
    uint64_t quiet_, on_, motion_start_, last_motion_;
    void clearGate();
    Result reject(const char* reason);
};
}
