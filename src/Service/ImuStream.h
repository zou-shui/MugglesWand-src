#pragma once

#include <stddef.h>
#include <stdint.h>
#include "Model/GesturePreprocess.h"

// Pure timestamp helper: FIFO ticks are absolute uint16 values at 16 us/tick.
// flags != 0 always means this sample must not enter a training window.
class ImuSampleClock
{
public:
    enum : uint32_t { CLOCK_GAP = 1, SENSOR_ERROR = 2, NOT_ALIGNED = 4 };
    void reset() { *this = ImuSampleClock(); }
    void batch(uint64_t now_us)
    {
        if (last_batch_ && (now_us <= last_batch_ || now_us - last_batch_ >= 500000))
            pending_ |= CLOCK_GAP;
        last_batch_ = now_us;
    }
    void invalidate(uint32_t flags = SENSOR_ERROR) { pending_ |= flags; }
    GestureV2::Frame sample(uint16_t ticks)
    {
        uint32_t flags = pending_;
        pending_ = 0;
        if (have_tick_)
        {
            uint32_t delta = static_cast<uint16_t>(ticks - last_tick_) * 16u;
            if (delta < 5000 || delta > 15000)
                flags |= CLOCK_GAP;
            elapsed_ += delta ? delta : 10000;
        }
        have_tick_ = true;
        last_tick_ = ticks;
        return GestureV2::Frame{seq_++, elapsed_, 0, 0, flags, 0};
    }
private:
    uint32_t seq_ = 0, pending_ = 0;
    uint64_t elapsed_ = 0, last_batch_ = 0;
    uint16_t last_tick_ = 0;
    bool have_tick_ = false;
};

void imu_stream_server_start();
void imu_stream_server_stop();
void imu_stream_disconnect(); // RF recovery: keep listener, end current lease.
bool imu_stream_on_mode_changed(int8_t mode); // Called only by the IMU task.
void imu_stream_publish(const GestureV2::Frame &frame); // Nonblocking producer.
size_t imu_stream_capabilities_json(char *buffer, size_t capacity, bool hello = false);
