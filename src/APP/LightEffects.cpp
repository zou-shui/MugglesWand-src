#include "LightEffects.h"
#include <math.h>
#include <string.h>

namespace {
const char *const kIds[] = {"none", "lumos", "stupefy", "expelliarmus",
    "patronus", "protego", "incendio", "accio", "hogwarts", "pov",
    "illumination_toggle", "lights_off", "legacy_flow", "legacy_blink", "legacy_ha"};
uint32_t mix(uint32_t x) { x ^= x >> 16; x *= 0x7feb352du; x ^= x >> 15; x *= 0x846ca68bu; return x ^ (x >> 16); }
uint8_t channel(uint32_t color, int shift, float level, uint8_t brightness) {
    float value = float((color >> shift) & 255) * level * brightness / 255.0f;
    return uint8_t(value < 0 ? 0 : value > 255 ? 255 : floorf(value + 0.5f));
}
}
const char *light_effect_id(LightKind kind) {
    const auto i = static_cast<unsigned>(kind);
    return i < sizeof(kIds) / sizeof(kIds[0]) ? kIds[i] : "none";
}
bool light_effect_kind(const char *id, LightKind &kind) {
    if (!id) return false;
    for (size_t i = 0; i < sizeof(kIds) / sizeof(kIds[0]); ++i)
        if (!strcmp(id, kIds[i])) { kind = static_cast<LightKind>(i); return true; }
    return false;
}
LightEffect light_effect_defaults(LightKind kind) {
    LightEffect e{}; e.kind = kind; e.colors[0] = 0xFFF4D6; e.color_count = 1;
    e.duration_ms = 2400; e.period_ms = 1000; e.brightness = 64;
    e.start_led = 1; e.end_led = 40; e.tail = 8;
    switch (kind) {
    case LightKind::Lumos: e.start_led = 38; break;
    case LightKind::Stupefy: e.colors[0] = 0xFF3040; e.duration_ms = 600; break;
    case LightKind::Expelliarmus: e.colors[0] = 0xFF3B30; e.colors[1] = 0xFFC247; e.color_count = 2; e.duration_ms = 900; e.tail = 6; break;
    case LightKind::Patronus: e.colors[0] = 0xA8E9FF; e.period_ms = 1800; e.duration_ms = 3600; break;
    case LightKind::Protego: e.colors[0] = 0xBFDFFF; e.duration_ms = 1200; break;
    case LightKind::Incendio: e.colors[0] = 0xFF4800; e.colors[1] = 0xFFB000; e.color_count = 2; e.period_ms = 400; break;
    case LightKind::Accio: e.colors[0] = 0xB874FF; e.duration_ms = 900; e.reverse = true; break;
    case LightKind::Hogwarts: e.colors[0] = 0xC92B38; e.colors[1] = 0x218B54; e.colors[2] = 0x356AD3; e.colors[3] = 0xEAB83B; e.color_count = 4; e.duration_ms = 4000; e.period_ms = 2000; break;
    case LightKind::Pov: strcpy(e.asset_id, "builtin.muggleswand"); e.brightness = 255; break;
    case LightKind::LegacyFlow: case LightKind::LegacyHa: e.colors[0] = 0xFFFFFF; e.brightness = 77; e.duration_ms = 400; break;
    case LightKind::LegacyBlink: e.colors[0] = 0xFFFFFF; e.start_led = 40; e.duration_ms = 200; e.brightness = 255; break;
    default: break;
    }
    return e;
}
bool light_effect_valid(const LightEffect &e) {
    if (static_cast<unsigned>(e.kind) > static_cast<unsigned>(LightKind::LegacyHa)) return false;
    if (e.kind == LightKind::Pov) return e.asset_id[0] && memchr(e.asset_id, 0, sizeof(e.asset_id));
    if (e.kind == LightKind::None || e.kind == LightKind::LightsOff || e.kind == LightKind::IlluminationToggle) return true;
    return e.color_count >= 1 && e.color_count <= 4 && e.duration_ms >= 200 && e.duration_ms <= 8000 &&
        e.period_ms >= 200 && e.period_ms <= 4000 && e.start_led >= 1 && e.end_led <= 40 &&
        e.start_led <= e.end_led && e.tail >= 1 && e.tail <= 20;
}
bool light_effect_render(const LightEffect &e, uint32_t elapsed, LightPixel *pixels, size_t count, uint32_t seed) {
    if (!pixels) return false;
    memset(pixels, 0, count * sizeof(*pixels));
    if (!light_effect_valid(e) || elapsed >= e.duration_ms || e.kind == LightKind::None ||
        e.kind == LightKind::Pov || e.kind == LightKind::LightsOff || e.kind == LightKind::IlluminationToggle) return false;
    const float phase = float(elapsed) / e.duration_ms;
    const int span = e.end_led - e.start_led + 1;
    for (int i = e.start_led; i <= e.end_led && size_t(i) < count; ++i) {
        int pos = e.reverse ? e.end_led - i : i - e.start_led;
        float level = 1.0f;
        uint32_t color = e.colors[0];
        switch (e.kind) {
        case LightKind::Lumos:
            level = phase < .05f ? phase / .05f : phase > .875f ? (1.0f - phase) / .125f : 1;
            break;
        case LightKind::Stupefy: case LightKind::Accio: case LightKind::LegacyFlow:
        case LightKind::LegacyHa: case LightKind::Expelliarmus: {
            float local = phase;
            if (e.kind == LightKind::Expelliarmus) { local = fmodf(phase * 2, 1); color = e.colors[(phase >= .5f ? 1 : 0) % e.color_count]; }
            const float head = local * (span + e.tail);
            const float distance = head - pos;
            level = distance >= 0 && distance <= e.tail ? 1.0f - distance / e.tail : 0;
            break;
        }
        case LightKind::Patronus:
            level = .12f + .88f * (.5f - .5f * cosf(6.28318530718f * (elapsed % e.period_ms) / e.period_ms));
            break;
        case LightKind::Protego: {
            const float distance = fabsf(pos - (span - 1) * .5f);
            const float radius = phase / .42f * span * .5f;
            level = phase < .42f ? (distance <= radius ? 1.0f : 0) : (1.0f - phase) / .58f;
            break;
        }
        case LightKind::Incendio: {
            const uint32_t step = elapsed / (e.period_ms / 4);
            const uint32_t hash = mix(seed ^ (step * 0x9E3779B9u) ^ uint32_t(pos));
            color = e.colors[(hash >> 8) % e.color_count];
            level = hash % 7 == 0 ? .35f + .65f * (1.0f - float(elapsed % (e.period_ms / 4)) / (e.period_ms / 4)) : 0;
            break;
        }
        case LightKind::Hogwarts:
            color = e.colors[((pos * e.color_count / span) + elapsed * e.color_count / e.period_ms) % e.color_count];
            break;
        default: break;
        }
        pixels[i] = {channel(color, 16, level, e.brightness), channel(color, 8, level, e.brightness), channel(color, 0, level, e.brightness)};
    }
    return true;
}
