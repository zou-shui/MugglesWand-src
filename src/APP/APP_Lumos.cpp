#include "APP_Lumos.h"
#include "HAL/HAL.h"
#include "HAL/WS2812_Animation/AnimLumos.hpp"
#include <Arduino.h>

namespace {
// User illumination and mode indicators own different engine layers. Entering
// a mode never alters the user's choice; its latest choice reappears on exit.
bool user_enabled = false;
uint32_t user_color = 0xFFFFFF;
SemaphoreHandle_t illumination_mutex() {
    static SemaphoreHandle_t mutex = xSemaphoreCreateMutex();
    return mutex;
}
}
bool APP_Lumos_trigger(uint32_t color) {
    auto mutex = illumination_mutex(); if (!mutex) return false;
    xSemaphoreTake(mutex, portMAX_DELAY);
    auto *next = user_enabled ? nullptr : new (std::nothrow) AnimLumos(CRGB(color));
    bool ok = (user_enabled || next) && HAL::ws2812_set_illumination(next);
    if (ok) { user_enabled = !user_enabled; user_color = color; }
    xSemaphoreGive(mutex);
    return ok;
}
void APP_Lumos_on(uint32_t color) {
    auto mutex = illumination_mutex(); if (!mutex) return;
    xSemaphoreTake(mutex, portMAX_DELAY); user_enabled = true; user_color = color;
    HAL::ws2812_set_illumination(new AnimLumos(CRGB(user_color))); xSemaphoreGive(mutex);
}
bool APP_Lumos_off() {
    auto mutex = illumination_mutex(); if (!mutex) return false;
    xSemaphoreTake(mutex, portMAX_DELAY);
    bool ok = HAL::ws2812_set_illumination(nullptr);
    if (ok) user_enabled = false;
    xSemaphoreGive(mutex);
    return ok;
}
class SteadyTip : public AnimationBase {
public:
    void update(CRGB *pixels, uint16_t n) override { if (n) pixels[n-1] = CRGB::Purple; }
};
bool APP_Lumos_mode_indicator(uint32_t color) {
    AnimationBase *anim = color == CRGB::Purple ? static_cast<AnimationBase *>(new (std::nothrow) SteadyTip())
                                              : new (std::nothrow) AnimLumos(CRGB(color));
    return anim && HAL::ws2812_set_mode_indicator(anim);
}
void APP_Lumos_clear_mode_indicator() { HAL::ws2812_set_mode_indicator(nullptr); }
bool APP_Lumos_execute(const char *) { return APP_Lumos_trigger(CRGB::White); }
