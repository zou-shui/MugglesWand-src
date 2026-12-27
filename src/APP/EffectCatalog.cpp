#include "EffectCatalog.h"
#include "APP_POV.h"
#include <stdio.h>
#include <string.h>
#include <string>

namespace {
bool integer(JsonVariantConst v, int low, int high) { return v.is<int>() && v.as<int>() >= low && v.as<int>() <= high; }
bool color_parse(const char *text, uint32_t &color) {
    if (!text || strlen(text) != 7 || text[0] != '#') return false;
    color = 0;
    for (size_t i = 1; i != 7; ++i) {
        char c = text[i]; int v = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
        if (v < 0) return false;
        color = (color << 4) | unsigned(v);
    }
    return true;
}
bool known_keys(JsonObjectConst object, const char *const *keys, size_t count) {
    for (JsonPairConst pair : object) {
        bool found = false;
        for (size_t i = 0; i < count; ++i) if (!strcmp(pair.key().c_str(), keys[i])) found = true;
        if (!found) return false;
    }
    return true;
}
}
bool APP_light_parse(JsonVariantConst value, LightEffect &out, const char *&error, bool require_asset) {
    error = "invalid_light";
    LightKind kind;
    if (!value.is<JsonObjectConst>() || !value["type"].is<const char *>() ||
        !light_effect_kind(value["type"].as<const char *>(), kind) || !value["params"].is<JsonObjectConst>()) return false;
    const char *top[] = {"type", "params"};
    if (!known_keys(value.as<JsonObjectConst>(), top, 2)) return false;
    LightEffect candidate = light_effect_defaults(kind);
    JsonObjectConst p = value["params"];
    if (kind == LightKind::None || kind == LightKind::LightsOff || kind == LightKind::IlluminationToggle) {
        if (p.size()) return false;
    } else if (kind == LightKind::Pov) {
        const char *keys[] = {"asset_id", "brightness", "reverse"};
        if (!known_keys(p, keys, 3) || p.size() != 3 || !p["asset_id"].is<const char *>() ||
            !integer(p["brightness"], 0, 255) || !p["reverse"].is<bool>()) return false;
        const char *id = p["asset_id"];
        if (strlen(id) >= sizeof(candidate.asset_id) || (require_asset && !APP_POV_asset_exists(id))) { error = "unknown_pov_asset"; return false; }
        strcpy(candidate.asset_id, id); candidate.brightness = p["brightness"]; candidate.reverse = p["reverse"];
    } else {
        const char *keys[] = {"colors", "brightness", "duration_ms", "period_ms", "start_led", "end_led", "tail", "direction"};
        if (!known_keys(p, keys, 8) || p.size() != 8 || !p["colors"].is<JsonArrayConst>() ||
            !integer(p["brightness"], 0, 255) || !integer(p["duration_ms"], 200, 8000) ||
            !integer(p["period_ms"], 200, 4000) || !integer(p["start_led"], 1, 40) ||
            !integer(p["end_led"], 1, 40) || !integer(p["tail"], 1, 20) || !p["direction"].is<const char *>()) return false;
        const char *direction = p["direction"];
        if (strcmp(direction, "forward") && strcmp(direction, "reverse")) return false;
        JsonArrayConst colors = p["colors"];
        if (colors.size() < 1 || colors.size() > 4) return false;
        for (size_t i = 0; i < colors.size(); ++i) if (!color_parse(colors[i].as<const char *>(), candidate.colors[i])) return false;
        candidate.color_count = colors.size(); candidate.brightness = p["brightness"];
        candidate.duration_ms = p["duration_ms"]; candidate.period_ms = p["period_ms"];
        candidate.start_led = p["start_led"]; candidate.end_led = p["end_led"]; candidate.tail = p["tail"];
        candidate.reverse = !strcmp(direction, "reverse");
    }
    if (!light_effect_valid(candidate)) return false;
    out = candidate; error = nullptr; return true;
}
void APP_light_write(JsonObject object, const LightEffect &e) {
    object["type"] = light_effect_id(e.kind); JsonObject p = object["params"].to<JsonObject>();
    if (e.kind == LightKind::None || e.kind == LightKind::LightsOff || e.kind == LightKind::IlluminationToggle) return;
    p["brightness"] = e.brightness;
    if (e.kind == LightKind::Pov) { p["asset_id"] = std::string(e.asset_id); p["reverse"] = e.reverse; return; }
    JsonArray colors = p["colors"].to<JsonArray>();
    for (size_t i = 0; i < e.color_count; ++i) { char c[8]; snprintf(c, sizeof(c), "#%06lX", (unsigned long)(e.colors[i] & 0xFFFFFFu)); colors.add(c); }
    p["duration_ms"] = e.duration_ms; p["period_ms"] = e.period_ms;
    p["start_led"] = e.start_led; p["end_led"] = e.end_led; p["tail"] = e.tail;
    p["direction"] = e.reverse ? "reverse" : "forward";
}
size_t APP_effect_catalog_json(char *out, size_t capacity) {
    JsonDocument doc; doc["schema_version"] = 1;
    const char *names[] = {"无灯效", "荧光闪烁", "昏昏倒地", "除你武器", "呼神护卫", "盔甲护身", "火焰熊熊", "飞来咒", "学院光带", "光绘", "照明开关", "关闭装饰灯", "原版光流", "原版闪烁", "原版家居反馈"};
    JsonArray effects = doc["effects"].to<JsonArray>();
    for (unsigned i = 0; i <= static_cast<unsigned>(LightKind::LegacyHa); ++i) {
        LightEffect e = light_effect_defaults(static_cast<LightKind>(i));
        JsonObject entry = effects.add<JsonObject>(); entry["type"] = light_effect_id(e.kind); entry["name"] = names[i];
        JsonDocument temporary; APP_light_write(temporary.to<JsonObject>(), e); entry["defaults"] = temporary["params"];
        JsonObject limits = entry["limits"].to<JsonObject>();
        if ((i >= 1 && i <= 8) || i >= 12) {
            const char *keys[] = {"brightness", "duration_ms", "period_ms", "start_led", "end_led", "tail", "colors"};
            const int lo[] = {0,200,200,1,1,1,1}, hi[] = {255,8000,4000,40,40,20,4};
            for (size_t n = 0; n < 7; ++n) { JsonArray a = limits[keys[n]].to<JsonArray>(); a.add(lo[n]); a.add(hi[n]); }
            JsonArray d = limits["direction"].to<JsonArray>(); d.add("forward"); d.add("reverse");
        }
        JsonArray editable = entry["editable_params"].to<JsonArray>();
        if (i >= 1 && i <= 8) {
            for (const char *p : {"colors", "brightness", "duration_ms", "start_led", "end_led"}) editable.add(p);
            if (i == 2 || i == 3 || i == 7) { editable.add("tail"); editable.add("direction"); }
            if (i == 4 || i == 6 || i == 8) editable.add("period_ms");
            if (i == 8) editable.add("direction");
        } else if (i == 9) { editable.add("asset_id"); editable.add("brightness"); editable.add("reverse"); }
    }
    JsonArray functions = doc["function_types"].to<JsonArray>();
    for (const char *f : {"none", "espnow", "ble_keyboard", "ble_mouse", "ble_knob", "ha"}) functions.add(f);
    JsonObject help = doc["parameter_help"].to<JsonObject>(); help["espnow"] = "0..255 or 0x00..0xFF"; help["ble_keyboard"] = "key sequence, e.g. up or [win+ctrl+left]"; help["ha"] = "event name: a-z, 0-9, _";
    const size_t required = measureJson(doc); if (!out || capacity <= required) return 0;
    return serializeJson(doc, out, capacity);
}
