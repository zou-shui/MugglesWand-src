#pragma once
#include <stddef.h>
#include <stdint.h>

// These values are deliberately independent of FastLED, clocks and randomness:
// the desktop preview and host tests can render the same time/seed exactly.
enum class LightKind : uint8_t {
    None, Lumos, Stupefy, Expelliarmus, Patronus, Protego, Incendio, Accio,
    Hogwarts, Pov, IlluminationToggle, LightsOff, LegacyFlow, LegacyBlink, LegacyHa
};
struct LightEffect {
    LightKind kind;
    uint32_t colors[4];
    uint16_t duration_ms, period_ms;
    uint8_t brightness, color_count, start_led, end_led, tail;
    bool reverse;
    char asset_id[80];
};
struct LightPixel { uint8_t r, g, b; };
const char *light_effect_id(LightKind kind);
bool light_effect_kind(const char *id, LightKind &kind);
LightEffect light_effect_defaults(LightKind kind);
bool light_effect_valid(const LightEffect &effect);
// Returns false at/after duration. Pixels outside the selected range are zero.
bool light_effect_render(const LightEffect &effect, uint32_t elapsed_ms,
                         LightPixel *pixels, size_t count, uint32_t seed = 1);

// Starts an owned finite decoration or changes a persistent light mode.
bool APP_light_execute(const LightEffect &effect, bool function_success = true);
bool APP_light_stop();
void APP_light_stop_transient();
