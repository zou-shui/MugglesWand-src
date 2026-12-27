#include "GestureBinding.h"
#include "Service/RuntimeLog.h"
#include "EffectCatalog.h"
#include "APP_BLE_HID.h"
#include "APP_EspNow.h"
#include "APP_HomeAssistant.h"
#include "APP_POV.h"
#include "Model/gesture_inference.h"
#include "Service/DeviceControl.h"
#include "Service/DualPrint.h"
#include "Service/EventBus.h"
#include <Arduino.h>
#include <ArduinoJson.h>
#include <Preferences.h>
#include <atomic>
#include <ctype.h>
#include <new>
#include <string.h>
#include <string>

namespace {
struct Handler { const char *name; bool (*validate)(const char *); bool (*execute)(const char *); };
bool blank(const char *text) { if (!text) return true; for (; *text; ++text) if (!isspace((unsigned char)*text)) return false; return true; }
const Handler handlers[] = {
    {"espnow", APP_espnow_validate, APP_espnow_execute},
    {"ble_keyboard", APP_ble_keyboard_validate, APP_ble_keyboard_execute},
    {"ble_mouse", blank, APP_ble_mouse_execute},
    {"ble_knob", blank, APP_ble_knob_execute},
    {"ha", APP_HomeAssistant_validate, APP_HomeAssistant_execute}
};
const Handler *handler_for(const char *name) { for (const Handler &h : handlers) if (!strcmp(h.name, name)) return &h; return nullptr; }
constexpr char kNamespace[] = "wand_map";
constexpr char kNewKey[] = "table_v2";
constexpr size_t kMaxJson = 16384;
GestureBinding bindings[GESTURE_BINDING_COUNT]{};
uint32_t revision = 0;
SemaphoreHandle_t state_mutex = nullptr, update_mutex = nullptr;
bool ready = false;
const char *config_error = nullptr;
std::atomic<TaskHandle_t> suppress_feedback_task{nullptr};
uint32_t crc32(const uint8_t *data, size_t length);
struct Lock { SemaphoreHandle_t mutex; explicit Lock(SemaphoreHandle_t m) : mutex(m) { if (mutex) xSemaphoreTake(mutex, portMAX_DELAY); } ~Lock() { if (mutex) xSemaphoreGive(mutex); } };
struct Buffer { GestureBinding *items = new (std::nothrow) GestureBinding[GESTURE_BINDING_COUNT](); ~Buffer() { delete[] items; } };
void copy_text(char *dest, size_t capacity, const char *source) { if (!source) source = ""; strncpy(dest, source, capacity - 1); dest[capacity - 1] = 0; }
void defaults(GestureBinding *out) {
    const char *apps[] = {"ha", "espnow", "espnow", "ble_keyboard", "ble_keyboard", "ble_keyboard", "ble_keyboard", "ble_mouse", "", "ble_knob", "ble_keyboard", "ble_keyboard", ""};
    const char *parameters[] = {"hello_homeassistant", "0x02", "0x03", "up", "down", "[win+ctrl+left]", "[win+ctrl+right]", "", "", "", "[win+x](,200),[alt+u],[alt+s]", "playpause", ""};
    for (size_t i = 0; i < GESTURE_BINDING_COUNT; ++i) {
        out[i] = {}; out[i].enabled = true; copy_text(out[i].app, sizeof(out[i].app), apps[i]); copy_text(out[i].parameter, sizeof(out[i].parameter), parameters[i]);
        LightKind kind = i == 0 ? LightKind::LegacyHa : i == 2 ? LightKind::LegacyBlink : i == 7 || i == 9 ? LightKind::None : i == 8 ? LightKind::IlluminationToggle : i == 12 ? LightKind::Pov : LightKind::LegacyFlow;
        out[i].light = light_effect_defaults(kind);
    }
}
bool valid_binding(const GestureBinding &b, const char *&error, bool require_asset = true) {
    const Handler *handler = b.app[0] ? handler_for(b.app) : nullptr;
    if (b.app[0] ? (!handler || !handler->validate(b.parameter)) : b.parameter[0] != 0) { error = "invalid_function"; return false; }
    if (!light_effect_valid(b.light)) { error = "invalid_light"; return false; }
    if (b.light.kind == LightKind::Pov) {
        if (require_asset && !APP_POV_asset_exists(b.light.asset_id)) { error = "unknown_pov_asset"; return false; }
        if (!strcmp(b.app, "ble_mouse") || !strcmp(b.app, "ble_knob")) { error = "incompatible_pov_function"; return false; }
    }
    return true;
}
void write_document(JsonDocument &doc, const GestureBinding *source, uint32_t rev) {
    doc["schema_version"] = 2; doc["revision"] = rev;
    JsonArray list = doc["bindings"].to<JsonArray>();
    for (size_t i = 0; i < GESTURE_BINDING_COUNT; ++i) {
        JsonObject item = list.add<JsonObject>(); item["id"] = i; item["enabled"] = source[i].enabled;
        JsonObject function = item["function"].to<JsonObject>();
        function["type"] = std::string(source[i].app[0] ? source[i].app : "none");
        function["parameter"] = std::string(source[i].parameter);
        APP_light_write(item["light"].to<JsonObject>(), source[i].light);
    }
}
bool parse_row(JsonObjectConst item, GestureBinding &row, const char *&error, bool require_asset) {
    error = "invalid_binding";
    if (!item["enabled"].is<bool>()) return false;
    if (item.size() != 4 || !item["function"].is<JsonObjectConst>()) return false;
    JsonObjectConst function = item["function"];
    if (function.size() != 2 || !function["type"].is<const char *>() || !function["parameter"].is<const char *>()) return false;
    const char *type = function["type"], *parameter = function["parameter"];
    if (strlen(type) >= GESTURE_APP_NAME_SIZE || strlen(parameter) >= GESTURE_PARAMETER_SIZE) return false;
    row = {}; row.enabled = item["enabled"];
    copy_text(row.app, sizeof(row.app), !strcmp(type, "none") ? "" : type);
    copy_text(row.parameter, sizeof(row.parameter), parameter);
    if (!APP_light_parse(item["light"], row.light, error, require_asset) || !valid_binding(row, error, require_asset)) return false;
    error = nullptr;
    return true;
}
bool parse_entries(JsonVariantConst value, GestureBinding *out, const char *&error, bool require_asset = true) {
    error = "invalid_binding";
    if (!value.is<JsonArrayConst>() || value.size() != GESTURE_BINDING_COUNT) return false;
    bool seen[GESTURE_BINDING_COUNT]{}; unsigned enabled = 0;
    for (JsonObjectConst item : value.as<JsonArrayConst>()) {
        if (!item["id"].is<int>() || item["id"].as<int>() < 0 || item["id"].as<int>() >= int(GESTURE_BINDING_COUNT) || !item["enabled"].is<bool>()) return false;
        unsigned id = item["id"]; if (seen[id]) return false; seen[id] = true;
        if (!parse_row(item,out[id],error,require_asset)) return false;
        enabled += out[id].enabled;
    }
    if (enabled == 0) { error = "all_gestures_disabled"; return false; }
    error = nullptr; return true;
}
bool save(const GestureBinding *source, uint32_t next_revision) {
    JsonDocument doc; write_document(doc, source, next_revision);
    std::string payload; serializeJson(doc, payload);
    doc["record_crc32"] = crc32(reinterpret_cast<const uint8_t *>(payload.data()), payload.size());
    const size_t n = measureJson(doc); if (n == 0 || n >= kMaxJson) return false;
    char *json = new (std::nothrow) char[n + 1]; if (!json) return false;
    serializeJson(doc, json, n + 1);
    Preferences preferences; bool ok = false;
    if (preferences.begin(kNamespace, false)) {
        // NVS replaces a blob atomically. Retain the legacy key so a failed
        // migration never destroys the last usable v1 record.
        ok = preferences.putBytes(kNewKey, json, n) == n; preferences.end();
    }
    delete[] json; return ok;
}
bool commit(const GestureBinding *candidate, const char *&error) {
    // Caller already holds update_mutex. Keep the configuration gate locked
    // through the durable write and publication: OTA cannot acknowledge its
    // suspended state while an earlier binding edit is still committing.
    struct CommitContext { const GestureBinding *candidate; const char *error; } context{candidate, nullptr};
    const bool completed = device_control_configuration_execute([](void *pointer) -> bool {
        CommitContext &context = *static_cast<CommitContext *>(pointer);
        if (revision == UINT32_MAX) { context.error = "revision_exhausted"; return false; }
        const uint32_t next = revision + 1;
        if (!save(context.candidate, next)) { context.error = "storage_failed"; return false; }
        device_control_bindings_changed();
        { Lock lock(state_mutex); memcpy(bindings, context.candidate, sizeof(bindings)); revision = next; config_error = nullptr; }
        EventBus::publish(EVENT_MAP_CHANGED);
        return true;
    }, &context);
    error = completed ? nullptr : context.error ? context.error : "busy";
    rt::log("config","bindings",{},completed ? rt::Ok : rt::Error,revision);
    return completed;
}
uint16_t u16(const uint8_t *p) { return uint16_t(p[0]) | uint16_t(p[1]) << 8; }
uint32_t u32(const uint8_t *p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; }
uint32_t crc32(const uint8_t *p, size_t length) { uint32_t crc = ~0u; for (size_t i = 0; i < length; ++i) { crc ^= p[i]; for (int j = 0; j < 8; ++j) crc = crc >> 1 ^ (0xEDB88320u & (0u - (crc & 1u))); } return ~crc; }
bool valid_record_crc(JsonDocument &doc) {
    if (!doc["record_crc32"].is<uint32_t>()) return false;
    const uint32_t expected = doc["record_crc32"];
    doc.remove("record_crc32");
    std::string payload; serializeJson(doc, payload);
    return crc32(reinterpret_cast<const uint8_t *>(payload.data()), payload.size()) == expected;
}
bool migrate_legacy(const uint8_t *record, size_t length, GestureBinding *out) {
    constexpr size_t entry_size = GESTURE_APP_NAME_SIZE + GESTURE_PARAMETER_SIZE;
    if (length != 12 + GESTURE_BINDING_COUNT * entry_size + 4 || memcmp(record, "MWG1", 4) || u16(record + 4) != 1 ||
        u16(record + 6) != GESTURE_BINDING_COUNT || record[8] != GESTURE_APP_NAME_SIZE || record[9] != GESTURE_PARAMETER_SIZE ||
        crc32(record, length - 4) != u32(record + length - 4)) return false;
    for (size_t i = 0; i < GESTURE_BINDING_COUNT; ++i) {
        const char *app = (const char *)record + 12 + i * entry_size, *parameter = app + GESTURE_APP_NAME_SIZE;
        if (!memchr(app, 0, GESTURE_APP_NAME_SIZE) || !memchr(parameter, 0, GESTURE_PARAMETER_SIZE)) return false;
        out[i] = {}; out[i].enabled = true; copy_text(out[i].app, sizeof(out[i].app), app); copy_text(out[i].parameter, sizeof(out[i].parameter), parameter);
        LightKind kind = LightKind::None;
        if (!strcmp(app, "lumos")) { out[i].app[0] = out[i].parameter[0] = 0; kind = LightKind::IlluminationToggle; }
        else if (!strcmp(app, "pov")) { out[i].app[0] = out[i].parameter[0] = 0; kind = LightKind::Pov; }
        else if (!strcmp(app, "ha")) kind = LightKind::LegacyHa;
        else if (!strcmp(app, "ble_keyboard")) kind = LightKind::LegacyFlow;
        else if (!strcmp(app, "espnow")) kind = strtoul(parameter, nullptr, 0) == 3 ? LightKind::LegacyBlink : LightKind::LegacyFlow;
        out[i].light = light_effect_defaults(kind); const char *error = nullptr;
        if (!valid_binding(out[i], error)) return false;
    }
    return true;
}
bool consume(const char *&cursor, char *out, size_t capacity) {
    while (*cursor && isspace((unsigned char)*cursor)) ++cursor;
    const char *start = cursor; while (*cursor && !isspace((unsigned char)*cursor)) ++cursor;
    size_t n = cursor - start; if (!n || n >= capacity) return false;
    memcpy(out, start, n); out[n] = 0; return true;
}
bool parse_id(const char *text, size_t &id) {
    if (!text || !*text) return false;
    unsigned n = 0; for (; *text; ++text) { if (!isdigit((unsigned char)*text)) return false; n = n * 10 + *text - '0'; if (n >= GESTURE_BINDING_COUNT) return false; }
    id = n; return true;
}
}
void APP_binding_init() {
    if (ready) return;
    state_mutex = xSemaphoreCreateMutex(); update_mutex = xSemaphoreCreateMutex();
    if (!state_mutex || !update_mutex) { DualSerial.println("[Map] Mutex allocation failed"); return; }
    defaults(bindings); revision = 0; config_error = nullptr;
    Preferences preferences;
    if (preferences.begin(kNamespace, true)) {
        const size_t length = preferences.getBytesLength(kNewKey);
        if (length > 0) {
            config_error = "invalid_v2_record";
            if (length >= kMaxJson) { preferences.end(); ready = true; return; }
            char *json = new (std::nothrow) char[length + 1](); Buffer candidate;
            if (json && candidate.items && preferences.getBytes(kNewKey, json, length) == length) {
                JsonDocument doc; const char *error = nullptr;
                if (!deserializeJson(doc, json, length) && valid_record_crc(doc) && doc["schema_version"].as<int>() == 2 && doc["revision"].is<uint32_t>() &&
                    parse_entries(doc["bindings"], candidate.items, error, false)) {
                    memcpy(bindings, candidate.items, sizeof(bindings)); revision = doc["revision"]; ready = true; config_error = nullptr;
                }
            }
            delete[] json;
        } else if (length == 0) {
            const size_t old_length = preferences.getBytesLength("table");
            if (old_length) config_error = "invalid_legacy_record";
            uint8_t *record = old_length && old_length < 4096 ? new (std::nothrow) uint8_t[old_length] : nullptr;
            Buffer candidate;
            if (record && candidate.items && preferences.getBytes("table", record, old_length) == old_length && migrate_legacy(record, old_length, candidate.items))
                { memcpy(bindings, candidate.items, sizeof(bindings)); config_error = nullptr; }
            delete[] record;
        }
        preferences.end();
    }
    if (!ready && !config_error) {
        if (save(bindings, 1)) revision = 1;
        else config_error = "storage_failed";
    }
    ready = true;
    DualSerial.printf("[Map] Ready: 13 gestures, revision %lu\n", (unsigned long)revision);
}
size_t APP_binding_json(char *out, size_t capacity) {
    if (!ready) return 0;
    JsonDocument doc; { Lock lock(state_mutex); write_document(doc, bindings, revision); doc["config_error"] = config_error; }
    if (!out || capacity <= measureJson(doc)) return 0;
    return serializeJson(doc, out, capacity);
}
bool APP_binding_update_json(const char *json, size_t length, const char *&error) {
    error = "invalid_request";
    if (!ready || !json || !length || length >= kMaxJson) return false;
    JsonDocument doc; if (deserializeJson(doc, json, length) || !doc["expected_revision"].is<uint32_t>()) return false;
    Buffer candidate; if (!candidate.items) { error = "out_of_memory"; return false; }
    if (doc["factory_defaults"].is<bool>() && doc["factory_defaults"].as<bool>()) defaults(candidate.items);
    else if (!parse_entries(doc["bindings"], candidate.items, error)) return false;
    Lock update(update_mutex);
    if (config_error && !doc["reset"].as<bool>()) { error = "config_error_requires_reset"; return false; }
    if (doc["expected_revision"].as<uint32_t>() != revision) { error = "revision_conflict"; return false; }
    return commit(candidate.items, error);
}
bool APP_binding_feedback_enabled() { return suppress_feedback_task.load() != xTaskGetCurrentTaskHandle(); }
namespace {
struct Dispatch {
    uint32_t generation;
    rt::Trace trace;
    const GestureBinding *draft;
    TriggerResult *result;
};
void execute_locked(int gesture, uint32_t generation, uint32_t trigger, const char *source,
                    const GestureBinding *draft, TriggerResult &result) {
    Dispatch ctx{generation,{},draft,&result};
    ctx.trace.source = source;
    ctx.trace.id = result.trigger_id = trigger ? trigger : rt::next_id();
    ctx.trace.gesture = gesture;
    const bool accepted = device_control_execute(generation, [](void *pointer) {
        Dispatch &d = *static_cast<Dispatch *>(pointer);
        auto &t = d.trace;
        auto &res = *d.result;
        GestureBinding binding;
        { Lock lock(state_mutex); binding = d.draft ? *d.draft : bindings[t.gesture]; }
        const Handler *handler = binding.app[0] ? handler_for(binding.app) : nullptr;
        if (handler) t.function = handler->name;
        t.light = binding.light.kind == LightKind::Pov ? APP_POV_name(binding.light.asset_id)
                                                       : light_effect_id(binding.light.kind);
        t.brightness = binding.light.brightness;
        t.duration = binding.light.duration_ms;
        rt::log("binding","binding",t,rt::Info,revision,binding.enabled,binding.light.colors[0]);
        if (config_error) res.outcome = "config_error";
        else if (!binding.enabled) res.outcome = "disabled";
        else {
            rt::dispatch(t);
            res.function_ok = true;
            if (binding.app[0]) {
                suppress_feedback_task.store(xTaskGetCurrentTaskHandle());
                res.function_ok = handler && handler->validate(binding.parameter) && handler->execute(binding.parameter);
                suppress_feedback_task.store(nullptr);
                rt::log("function",res.function_ok ? "accepted" : "function_failed",t,res.function_ok ? rt::Info : rt::Error);
            }
            res.light_ok = APP_light_execute(binding.light,res.function_ok);
            if (!res.light_ok) rt::log("light","light_failed",t,rt::Error);
            rt::dispatch({});
            res.outcome = !res.function_ok ? "function_failed" : !res.light_ok ? "light_failed" :
                !binding.app[0] && binding.light.kind == LightKind::None ? "no_action" : "executed";
        }
        device_control_record_result(t.gesture,-1,res.outcome,d.generation);
    }, &ctx);
    if (!accepted) device_control_record_result(gesture,-1,"blocked",generation);
    const bool ignored = !accepted || !strcmp(result.outcome,"disabled");
    rt::log("binding",result.outcome,ctx.trace,ignored ? rt::Warn :
        result.function_ok && result.light_ok ? rt::Info : rt::Error);
}
}
void APP_binding_execute(int32_t gesture, uint32_t generation, uint32_t trigger) {
    if (!ready || gesture < 0 || gesture >= int32_t(GESTURE_BINDING_COUNT)) return;
    Lock update(update_mutex);
    TriggerResult result;
    execute_locked(gesture,generation,trigger,generation ? "model" : "console",nullptr,result);
}
bool APP_binding_request(int gesture, uint32_t expected, const char *draft, TriggerResult &result, const char *&error) {
    error = "invalid_request";
    if (!ready || gesture < 0 || gesture >= int(GESTURE_BINDING_COUNT)) return false;
    GestureBinding row{};
    if (draft) {
        JsonDocument doc;
        if (deserializeJson(doc,draft) || !doc["id"].is<int>() || doc["id"].as<int>() != gesture ||
            !parse_row(doc.as<JsonObjectConst>(),row,error,true)) return false;
    }
    Lock update(update_mutex);
    if (revision != expected) { error = "revision_conflict"; return false; }
    if (config_error) { error = "config_error"; return false; }
    execute_locked(gesture,0,0,draft ? "preview" : "tool",draft ? &row : nullptr,result);
    error = strcmp(result.outcome,"blocked") ? nullptr : "busy";
    return !error;
}
size_t APP_binding_count() { return ready ? GESTURE_BINDING_COUNT : 0; }
uint32_t APP_binding_revision() { Lock lock(state_mutex); return revision; }
bool APP_binding_get(size_t index, GestureBinding *out) {
    if (!ready || !out || index >= GESTURE_BINDING_COUNT) return false;
    Lock lock(state_mutex); *out = bindings[index]; return true;
}
bool APP_binding_uses_app(const char *app) {
    if (!ready || config_error || !app || !*app) return false;
    Lock lock(state_mutex); for (const auto &b : bindings) if (b.enabled && !strcmp(b.app, app)) return true;
    return false;
}
void APP_binding_console(const char *args) {
    if (!ready) { DualSerial.println("Error: mappings unavailable"); return; }
    const char *cursor = args ? args : ""; char command[16]{};
    if (!consume(cursor, command, sizeof(command))) { DualSerial.println("map list | bind <0..12> <app> [parameter] | clear <id> | reset"); return; }
    Buffer candidate; if (!candidate.items) return;
    Lock update(update_mutex);
    if (config_error && strcmp(command, "list") && strcmp(command, "reset")) {
        DualSerial.printf("Error: %s; use map reset to recover\n", config_error); return;
    }
    { Lock state(state_mutex); memcpy(candidate.items, bindings, sizeof(bindings)); }
    if (!strcmp(command, "list") && blank(cursor)) {
        DualSerial.printf("Gesture bindings (%u):\n", unsigned(GESTURE_BINDING_COUNT));
        for (size_t i = 0; i < GESTURE_BINDING_COUNT; ++i) {
            const GestureBinding &b = candidate.items[i];
            if (!b.app[0]) DualSerial.printf("  [%u] <unbound>\n", unsigned(i));
            else if (!b.parameter[0]) DualSerial.printf("  [%u] %s\n", unsigned(i), b.app);
            else DualSerial.printf("  [%u] %s \"%s\"\n", unsigned(i), b.app, b.parameter);
        }
        return;
    }
    const char *error = nullptr;
    size_t changed_id = 0;
    if (!strcmp(command, "reset") && blank(cursor)) defaults(candidate.items);
    else {
        char id_text[8]{}; size_t id;
        if (!consume(cursor, id_text, sizeof(id_text)) || !parse_id(id_text, id)) { DualSerial.println("Error: gesture ID must be 0..12"); return; }
        changed_id = id;
        GestureBinding &b = candidate.items[id];
        if (!strcmp(command, "clear") && blank(cursor)) { b.app[0] = b.parameter[0] = 0; }
        else if (!strcmp(command, "bind")) {
            char app[GESTURE_APP_NAME_SIZE]{};
            if (!consume(cursor, app, sizeof(app))) { DualSerial.println("Error: missing app"); return; }
            if (*cursor) ++cursor;
            size_t length = strlen(cursor); while (length && (cursor[length - 1] == '\r' || cursor[length - 1] == '\n')) --length;
            if (length >= GESTURE_PARAMETER_SIZE) { DualSerial.println("Error: parameter too long"); return; }
            char parameter[GESTURE_PARAMETER_SIZE]{}; memcpy(parameter, cursor, length);
            if (!strcmp(app, "lumos") || !strcmp(app, "pov")) {
                if (!blank(parameter)) { DualSerial.println("Error: light app has no parameter"); return; }
                b.app[0] = b.parameter[0] = 0;
                b.light = light_effect_defaults(!strcmp(app, "lumos") ? LightKind::IlluminationToggle : LightKind::Pov);
            } else {
                copy_text(b.app, sizeof(b.app), !strcmp(app, "none") ? "" : app);
                copy_text(b.parameter, sizeof(b.parameter), parameter);
            }
        } else { DualSerial.println("Error: invalid map command"); return; }
        if (!valid_binding(b, error)) { DualSerial.printf("Error: %s\n", error); return; }
    }
    if (!commit(candidate.items, error)) DualSerial.printf("Error: %s\n", error);
    else {
        // These success lines are the existing Web Console command protocol.
        if (!strcmp(command, "reset")) DualSerial.println("Gesture mappings reset to defaults");
        else if (!strcmp(command, "clear")) DualSerial.printf("Cleared: gesture %u\n", unsigned(changed_id));
        else DualSerial.printf("Saved: gesture %u\n", unsigned(changed_id));
        DualSerial.printf("[Map] revision %lu\n", (unsigned long)revision);
    }
}
