#include "GesturePreprocess.h"
#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

namespace GestureV2 {
namespace {
constexpr double kStart = 0.35, kStill = 0.15;
constexpr uint64_t kReady = 200000, kStartTime = 30000, kEnd = 250000;
constexpr uint64_t kMinimum = 150000, kMaximum = 3000000, kContext = 50000;
constexpr uint64_t kMinInterval = 5000, kMaxInterval = 15000;
constexpr size_t kCapacity = 700;

double strength(const Frame& frame) { return std::hypot(double(frame.gx), double(frame.gz)); }
bool one(const Frame& frame, const char*& error) {
    if (!std::isfinite(frame.gx) || !std::isfinite(frame.gz)) {
        error = "运动数据含非有限数值"; return false;
    }
    if (frame.flags) { error = "设备报告采样质量异常"; return false; }
    return true;
}
bool pair(const Frame& before, const Frame& after, const char*& error) {
    if (uint32_t(after.seq - before.seq) != 1) { error = "采样序号不连续"; return false; }
    if (after.t_us <= before.t_us || after.t_us - before.t_us < kMinInterval ||
        after.t_us - before.t_us > kMaxInterval) { error = "采样时间不连续"; return false; }
    if (after.dropped != before.dropped) { error = "设备报告丢帧"; return false; }
    return true;
}
}
const char* profileName() { return "resample100-v2"; }
const char* profileHash() { return "57dbbdd9a29368a69c8fd3600fa323650f3397a8d3314f545b17a27ba525987c"; }

bool validateFrames(const Frame* frames, size_t count, const char*& error) {
    error = "";
    if (!frames || !count) { error = "没有运动数据"; return false; }
    for (size_t i = 0; i < count; ++i) {
        if (!one(frames[i], error) || (i && !pair(frames[i - 1], frames[i], error))) return false;
    }
    return true;
}

bool preprocess(const Frame* frames, size_t count, bool manual, Prepared& output, const char*& error) {
    if (!validateFrames(frames, count, error)) return false;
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
    if (first < count) {
        uint64_t duration = frames[last].t_us - frames[first].t_us;
        output.weak_signal = duration < kMinimum || peak < kStart;
        if (!manual && (duration < kMinimum || duration > kMaximum)) {
            error = "自动动作时长须为 0.15～3 秒"; return false;
        }
        uint64_t earliest = frames[first].t_us > kContext ? frames[first].t_us - kContext : 0;
        uint64_t latest = frames[last].t_us + kContext;
        while (begin < count - 1 && frames[begin].t_us < earliest) ++begin;
        while (end > begin && frames[end].t_us > latest) --end;
    } else if (!manual) { error = "没有检测到可截取的动作"; return false; }
    output.used_start = begin;
    output.used_end = end;
    uint64_t span = frames[end].t_us - frames[begin].t_us;
    size_t cursor = begin;
    for (size_t k = 0; k < kOutputSamples; ++k) {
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

int8_t quantize(float value, float scale, int zero_point) {
    if (!std::isfinite(value) || !std::isfinite(scale) || scale <= 0) return 0;
    // Keep float32 arithmetic, like NumPy's float32 model input array.
    float scaled = value / scale + float(zero_point);
    float rounded = std::nearbyintf(scaled);
    return static_cast<int8_t>(std::max(-128.0f, std::min(127.0f, rounded)));
}

Segmenter::Segmenter() { frames_.reserve(kCapacity + 1); reset(); }
int Segmenter::state() const {
    return state_ == State::Waiting ? 0 : state_ == State::Ready ? 1 : has_quiet_ ? 3 : 2;
}
void Segmenter::reset() {
    state_ = State::Waiting;
    frames_.clear();
    has_previous_ = has_quiet_ = has_on_ = false;
    quiet_ = on_ = motion_start_ = last_motion_ = 0;
    phase_ = "请先握稳，等待准备完成";
}
Result Segmenter::reject(const char* reason) {
    Result result;
    result.status = Status::Rejected;
    result.frames = frames_;
    result.reason = reason;
    reset();
    return result;
}
Result Segmenter::feed(const Frame& frame) {
    const char* error = "";
    if (!one(frame, error) || (has_previous_ && !pair(previous_, frame, error))) return reject(error);
    previous_ = frame;
    has_previous_ = true;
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
            if (now - quiet_ >= kReady) {
                state_ = State::Ready; has_quiet_ = false;
                phase_ = "已准备好，可以开始手势";
            }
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
                phase_ = "正在记录动作，完成后停稳";
            }
        } else has_on_ = false;
        return {};
    }
    if (quiet) {
        if (!has_quiet_) { quiet_ = now; has_quiet_ = true; }
        phase_ = "动作正在收尾，请停稳";
    } else {
        has_quiet_ = false; last_motion_ = now;
        phase_ = "正在记录动作，完成后停稳";
    }
    if (last_motion_ - motion_start_ > kMaximum) return reject("动作超过 3 秒，未保存；请重新握稳后再试");
    if (has_quiet_ && now - quiet_ >= kEnd) {
        auto last = std::upper_bound(frames_.begin(), frames_.end(), last_motion_ + kContext,
            [](uint64_t time, const Frame& item) { return time < item.t_us; });
        frames_.erase(last, frames_.end());
        if (last_motion_ - motion_start_ < kMinimum) return reject("动作太短，未形成完整的自动采集片段");
        // Streaming validation has already checked every frame. Check only the
        // crop duration here; interpolation runs once in the consumer wrapper,
        // keeping the 4KB IMU task stack free of a second 800-byte output array.
        size_t first_motion = 0, last_motion = frames_.size() - 1;
        while (first_motion < frames_.size() && strength(frames_[first_motion]) <= kStill) ++first_motion;
        while (last_motion > first_motion && strength(frames_[last_motion]) <= kStill) --last_motion;
        if (first_motion >= frames_.size()) return reject("没有检测到可截取的动作");
        uint64_t duration = frames_[last_motion].t_us - frames_[first_motion].t_us;
        if (duration < kMinimum || duration > kMaximum) return reject("自动动作时长须为 0.15～3 秒");
        Result result;
        result.status = Status::Complete;
        result.frames = frames_;
        reset();
        phase_ = "本次动作已截取，握稳后继续";
        return result;
    }
    if (frames_.size() > kCapacity) return reject("动作缓冲区已满，未保存");
    return {};
}
}
