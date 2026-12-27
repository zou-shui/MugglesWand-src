#include "GesturePreprocessV3.h"
#include <algorithm>
#include <cmath>

namespace GestureV3 {
namespace {
constexpr double kStart = 0.35, kStill = 0.15;
constexpr uint64_t kReady = 200000, kStartTime = 30000, kEnd = 250000;
constexpr uint64_t kMinimum = 150000, kContext = 50000, kMinInterval = 5000, kMaxInterval = 15000;
double strength(const Frame& frame) { return std::hypot(double(frame.gx), double(frame.gz)); }
bool single(const Frame& frame, const char*& error) {
    if (!std::isfinite(frame.gx) || !std::isfinite(frame.gz)) { error = "运动数据含非有限数值"; return false; }
    if (frame.flags) { error = "设备报告采样质量异常"; return false; }
    return true;
}
bool consecutive(const Frame& before, const Frame& after, const char*& error) {
    if (uint32_t(after.seq - before.seq) != 1) { error = "采样序号不连续"; return false; }
    if (after.t_us <= before.t_us || after.t_us - before.t_us < kMinInterval ||
        after.t_us - before.t_us > kMaxInterval) { error = "采样时间不连续"; return false; }
    if (after.dropped != before.dropped) { error = "设备报告丢帧"; return false; }
    return true;
}
float ema(float previous, float raw, uint64_t dt) {
    const float alpha = float(1.0 - std::exp(-37.69911184307752 * (double(dt) / 1000000.0)));
    // Force each published float32 rounding point, also on FMA-capable hosts.
    volatile float difference = raw - previous;
    volatile float step = alpha * difference;
    return previous + step;
}
bool prepareFiltered(const Frame* frames, size_t count, bool manual, Prepared& output,
                     const char*& error, uint32_t max_ms) {
    if (!validMaximum(max_ms)) { error = "手势秒数须为1至5秒，步长0.5秒"; return false; }
    if (count < 2) { error = "至少需要两帧运动数据"; return false; }
    size_t first = count, last = 0;
    double peak = 0;
    for (size_t i = 0; i < count; ++i) {
        double motion = strength(frames[i]);
        peak = std::max(peak, motion);
        if (motion > kStill) { if (first == count) first = i; last = i; }
    }
    size_t begin = 0, end = count - 1;
    output.weak_signal = first == count;
    const uint64_t maximum = uint64_t(max_ms) * 1000;
    if (first < count) {
        uint64_t duration = frames[last].t_us - frames[first].t_us;
        output.weak_signal = duration < kMinimum || peak < kStart;
        if (duration > maximum) { error = "动作超过时长上限"; return false; }
        if (!manual && duration < kMinimum) { error = "自动动作太短"; return false; }
        uint64_t earliest = frames[first].t_us > kContext ? frames[first].t_us - kContext : 0;
        uint64_t latest = frames[last].t_us + kContext;
        while (begin < count - 1 && frames[begin].t_us < earliest) ++begin;
        while (end > begin && frames[end].t_us > latest) --end;
    } else if (!manual) { error = "没有检测到可截取的动作"; return false; }
    else if (frames[end].t_us - frames[begin].t_us > maximum) { error = "手动录制超过时长上限"; return false; }
    output.used_start = begin;
    output.used_end = end;
    uint64_t span = frames[end].t_us - frames[begin].t_us;
    size_t cursor = begin;
    for (size_t k = 0; k < 100; ++k) {
        uint64_t target = span * k;
        while (cursor < end && (frames[cursor + 1].t_us - frames[begin].t_us) * 99 < target) ++cursor;
        size_t following = std::min(cursor + 1, end);
        uint64_t left = (frames[cursor].t_us - frames[begin].t_us) * 99;
        uint64_t width = (frames[following].t_us - frames[cursor].t_us) * 99;
        double fraction = width ? double(target - left) / double(width) : 0.0;
        output.features[k][0] = float(double(frames[cursor].gx) * (1.0 - fraction) + double(frames[following].gx) * fraction);
        output.features[k][1] = float(double(frames[cursor].gz) * (1.0 - fraction) + double(frames[following].gz) * fraction);
    }
    return true;
}
}

const char* profileName() { return "smooth100-v3"; }
const char* profileHash() { return "dba4c4e518214314fa877eb56835b596cb64b17afdc652058442f9b07c400298"; }
bool validMaximum(uint32_t max_ms) { return max_ms >= 1000 && max_ms <= 5000 && max_ms % 500 == 0; }
Filter::Filter(const FilterState* state) { if (state) state_ = *state; }
void Filter::reset() { state_ = FilterState(); }
bool Filter::feed(const Frame& raw, Frame& filtered, const char*& error) {
    error = "";
    if (!single(raw, error) || (state_.valid &&
        (!single(state_.previous, error) || !consecutive(state_.previous, raw, error)))) {
        reset(); return false;
    }
    if (state_.valid && (!std::isfinite(state_.gx) || !std::isfinite(state_.gz))) {
        error = "滤波初始输出无效"; reset(); return false;
    }
    filtered = raw;
    filtered.gx = state_.valid ? ema(state_.gx, raw.gx, raw.t_us - state_.previous.t_us) : raw.gx;
    filtered.gz = state_.valid ? ema(state_.gz, raw.gz, raw.t_us - state_.previous.t_us) : raw.gz;
    if (!std::isfinite(filtered.gx) || !std::isfinite(filtered.gz)) {
        error = "滤波结果超出float32范围"; reset(); return false;
    }
    state_.valid = true;
    state_.previous = raw;
    state_.gx = filtered.gx;
    state_.gz = filtered.gz;
    return true;
}

bool preprocess(const Frame* raw, size_t count, bool manual, Prepared& output,
                const char*& error, uint32_t max_ms, const FilterState* initial) {
    if (!validMaximum(max_ms)) { error = "手势秒数无效"; return false; }
    if (!raw || count < 2 || count > (uint64_t(max_ms) * 1000 + 350000) / kMinInterval + 4) {
        error = "样本长度无效"; return false;
    }
    Filter filter(initial);
    std::vector<Frame> filtered(count);
    for (size_t i = 0; i < count; ++i)
        if (!filter.feed(raw[i], filtered[i], error)) return false;
    return prepareFiltered(filtered.data(), count, manual, output, error, max_ms);
}

Segmenter::Segmenter(uint32_t max_ms)
    : max_ms_(max_ms), capacity_(validMaximum(max_ms) ? (uint64_t(max_ms) * 1000 + 350000) / kMinInterval + 4 : 0) {
    frames_.reserve(capacity_);
    reset();
}
void Segmenter::clearGate() {
    state_ = State::Waiting;
    frames_.clear();
    has_quiet_ = has_on_ = false;
    quiet_ = on_ = motion_start_ = last_motion_ = 0;
}
void Segmenter::reset() { filter_.reset(); clearGate(); }
int Segmenter::state() const { return state_ == State::Waiting ? 0 : state_ == State::Ready ? 1 : has_quiet_ ? 3 : 2; }
Result Segmenter::reject(const char* reason) {
    Result result;
    result.status = Status::Rejected;
    result.reason = reason;
    if (!frames_.empty()) { result.start_seq = frames_.front().seq; result.end_seq = frames_.back().seq; }
    clearGate();
    return result;
}
Result Segmenter::feed(const Frame& raw) {
    Frame frame;
    const char* error = "";
    if (!capacity_) return reject("手势秒数无效");
    if (!filter_.feed(raw, frame, error)) return reject(error);
    if (frames_.size() >= capacity_) return reject("动作缓冲区已满");
    frames_.push_back(frame);
    uint64_t now = frame.t_us;
    double motion = strength(frame);
    bool quiet = motion <= kStill;
    if (state_ != State::Moving) {
        uint64_t retention = kReady + kContext + kStartTime;
        if (now > retention) {
            auto first = std::lower_bound(frames_.begin(), frames_.end(), now - retention,
                [](const Frame& item, uint64_t time) { return item.t_us < time; });
            frames_.erase(frames_.begin(), first);
        }
    }
    if (state_ == State::Waiting) {
        if (quiet) {
            if (!has_quiet_) { quiet_ = now; has_quiet_ = true; }
            if (now - quiet_ >= kReady) { state_ = State::Ready; has_quiet_ = false; }
        } else has_quiet_ = false;
        return {};
    }
    if (state_ == State::Ready) {
        if (motion >= kStart) {
            if (!has_on_) { on_ = now; has_on_ = true; }
            if (now - on_ >= kStartTime) {
                state_ = State::Moving; motion_start_ = on_; last_motion_ = now; has_quiet_ = false;
                uint64_t earliest = on_ > kContext ? on_ - kContext : 0;
                auto first = std::lower_bound(frames_.begin(), frames_.end(), earliest,
                    [](const Frame& item, uint64_t time) { return item.t_us < time; });
                frames_.erase(frames_.begin(), first);
            }
        } else has_on_ = false;
        return {};
    }
    if (quiet) {
        if (!has_quiet_) { quiet_ = now; has_quiet_ = true; }
    } else { has_quiet_ = false; last_motion_ = now; }
    if (last_motion_ - motion_start_ > uint64_t(max_ms_) * 1000) return reject("动作超过时长上限");
    if (has_quiet_ && now - quiet_ >= kEnd) {
        auto last = std::upper_bound(frames_.begin(), frames_.end(), last_motion_ + kContext,
            [](uint64_t time, const Frame& item) { return time < item.t_us; });
        frames_.erase(last, frames_.end());
        if (!prepareFiltered(frames_.data(), frames_.size(), false, prepared_, error, max_ms_)) return reject(error);
        Result result;
        result.status = Status::Complete;
        result.start_seq = frames_.front().seq;
        result.end_seq = frames_.back().seq;
        clearGate();
        return result;
    }
    return {};
}
}
