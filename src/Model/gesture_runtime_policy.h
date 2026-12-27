#pragma once

// Generated only in deployment snapshots; the numerical model profile is
// independent of this acceptance limit. Built-in and V2 inference stay intact.
#ifndef GESTURE_MAX_MOTION_MS
#define GESTURE_MAX_MOTION_MS 3000
#endif
static_assert(GESTURE_MAX_MOTION_MS >= 1000 && GESTURE_MAX_MOTION_MS <= 5000 &&
              GESTURE_MAX_MOTION_MS % 500 == 0, "Gesture maximum must be 1..5 seconds in 0.5-second steps");
