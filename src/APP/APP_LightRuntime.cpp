#include "LightEffects.h"
#include "APP_Lumos.h"
#include "APP_POV.h"
#include "HAL/HAL.h"
#include "HAL/WS2812_Animation/AnimationBase.hpp"
#include "HAL/WS2812_Animation/AnimFlatline.hpp"
#include <new>

namespace {
class ParametricLight : public AnimationBase {
    LightEffect effect_;
public:
    explicit ParametricLight(const LightEffect &effect) : effect_(effect) {}
    void update(CRGB *leds, uint16_t count) override {
        LightPixel pixels[41];
        const uint16_t n = count < 41 ? count : 41;
        if (!light_effect_render(effect_, millis() - _startTime, pixels, n)) { _isFinished = true; return; }
        for (uint16_t i = effect_.start_led; i <= effect_.end_led && i < n; ++i)
            leds[i] = CRGB(pixels[i].r, pixels[i].g, pixels[i].b);
    }
};
}
bool APP_light_execute(const LightEffect &effect, bool function_success) {
    if (!light_effect_valid(effect)) return false;
    switch (effect.kind) {
    case LightKind::None: return true;
    case LightKind::IlluminationToggle: return APP_Lumos_trigger(CRGB::White);
    case LightKind::LightsOff:
        if (APP_POV_in_mode()) APP_POV_mode_exit();
        return APP_light_stop();
    case LightKind::Pov: return APP_POV_start(effect.asset_id, effect.brightness, effect.reverse);
    case LightKind::LegacyHa:
        if (!function_success) { auto *flat = new (std::nothrow) AnimFlatline(); return flat && HAL::ws2812_start_fx(flat); }
        break;
    default: break;
    }
    auto *animation = new (std::nothrow) ParametricLight(effect);
    if (!animation) return false;
    return HAL::ws2812_start_fx(animation);
}
bool APP_light_stop() {
    bool fx_ok = HAL::ws2812_start_fx(nullptr);
    bool pov_ok = HAL::ws2812_start_exclusive(nullptr);
    return APP_Lumos_off() && fx_ok && pov_ok;
}
void APP_light_stop_transient() {
    HAL::ws2812_start_fx(nullptr);
    HAL::ws2812_start_exclusive(nullptr);
    APP_Lumos_clear_mode_indicator();
}
