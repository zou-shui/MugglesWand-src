#include "DeviceControl.h"
#include "RuntimeLog.h"
#include "DeviceControlState.h"
#include "Service/EventBus.h"
#include "Service/DualPrint.h"
#include "Model/gesture_inference.h"
#include "Service/AP.h"
#include "Service/NetworkHistory.h"
#include <WiFi.h>
#include <Arduino.h>
#include <ArduinoJson.h>
#include <AsyncJson.h>
#include <ESPAsyncWebServer.h>
#include <Preferences.h>
#include <esp_system.h>
#include <cmath>
#include <cstring>

namespace {
DeviceControlPolicy::State state;
SemaphoreHandle_t mutex = nullptr;
void (*cleanup_modes)() = nullptr;
char purpose[12] = {}, owner[48] = {}, reason[72] = "boot";
char suspended_name[16] = {};
bool settings_invalid = false;
bool dispatch_active = false;
uint32_t dispatch_generation = 0;
uint32_t action_epoch = 1;
void cancel_actions_locked() { if (++action_epoch == 0) ++action_epoch; }
struct Result { int gesture = -1; float confidence = 0; uint32_t generation = 0, at = 0; char outcome[32] = {}; } result;
struct SettingsRecord { uint32_t magic, revision; uint8_t recognition, debug, reserved[2]; uint32_t checksum; };
constexpr uint32_t kMagic = 0x34434457;
uint32_t checksum(const SettingsRecord &r) {
    const uint8_t *bytes = reinterpret_cast<const uint8_t *>(&r);
    uint32_t hash = 2166136261u;
    for (size_t i = 0; i < offsetof(SettingsRecord, checksum); ++i) hash = (hash ^ bytes[i]) * 16777619u;
    return hash;
}
struct Lock { Lock() { if (mutex) xSemaphoreTakeRecursive(mutex, portMAX_DELAY); } ~Lock() { if (mutex) xSemaphoreGiveRecursive(mutex); } };
void text(char *dst, size_t n, const char *src) { snprintf(dst, n, "%s", src ? src : ""); }
const char *mode_name(int8_t mode) {
    if (state.suspended) return suspended_name[0] ? suspended_name : "stopped";
    switch (mode) { case 1:return "view"; case 2:return "recognition"; case 3:return "mouse";
        case 4:return "knob"; case 5:return "pov"; case 6:return purpose[0] ? purpose : "capture"; default:return "stopped"; }
}
bool dispatch_locked(const char *why) {
    text(reason, sizeof(reason), why);
    gesture_inference_set_enabled(false); // Invalidate queued results immediately.
    if (!EventBus::publish(state.target < 0 ? EVENT_IMU_RESET_MUX : EVENT_IMU_SET_MUX,
                           state.target, static_cast<int32_t>(state.epoch))) {
        state.transitioning = false; state.resume_required = true;
        text(reason, sizeof(reason), "imu_command_queue_unavailable"); state.touch();
        return false;
    }
    return true;
}
bool save_settings(bool rec, bool debug, uint32_t revision) {
    SettingsRecord r = {kMagic, revision, static_cast<uint8_t>(rec), static_cast<uint8_t>(debug), {0,0}, 0};
    r.checksum = checksum(r);
    Preferences p;
    if (!p.begin("wand_control", false)) return false;
    bool ok = p.putBytes("settings", &r, sizeof(r)) == sizeof(r);
    SettingsRecord read = {};
    ok = ok && p.getBytes("settings", &read, sizeof(read)) == sizeof(read) && !memcmp(&r, &read, sizeof(r));
    p.end(); return ok;
}
void settings_object(JsonObject o) {
    o["api_version"] = 4; o["revision"] = state.settings_revision;
    o["recognition_enabled"] = state.recognition; o["debug_enabled"] = state.debug;
}
void state_object(JsonObject o) {
    o["api_version"] = 4; o["revision"] = state.revision; o["settings_revision"] = state.settings_revision;
    o["recognition_enabled"] = state.recognition; o["debug_enabled"] = state.debug;
    o["target_mode"] = mode_name(state.target); o["actual_mode"] = mode_name(state.actual); o["imu_mux"] = state.actual;
    o["transitioning"] = state.transitioning; o["recognition_running"] = state.recognizing();
    o["resume_required"] = state.resume_required; o["reason"] = reason;
    o["epoch"] = state.epoch;
    JsonObject network = o["network"].to<JsonObject>();
    bool connected = network_is_sta_connected();
    network["wifi_connected"] = connected; network["ap_enabled"] = ap_is_running();
    const auto radio = network_history().status();
    network["mode"] = radio.mode == net::Mode::AP ? "ap" : "sta";
    network["phase"] = net::phaseName(radio.phase);
    network["losses"] = radio.losses;
    network["reason_code"] = radio.lastReason;
    network["retries"] = radio.retries;
    network["boot_id"] = radio.boot;
    if (connected) network["ip"] = WiFi.localIP().toString();
    else if (ap_is_running()) network["ip"] = WiFi.softAPIP().toString();
    else network["ip"] = nullptr;
    if (connected) network["rssi"] = WiFi.RSSI(); else network["rssi"] = nullptr;
    JsonObject model = o["model"].to<JsonObject>();
    model["kind"] = gesture_model_kind(); model["bundle_hash"] = gesture_model_bundle_sha256();
    model["sha256"] = gesture_model_sha256(); model["preprocess"] = gesture_model_preprocess_name();
    model["preprocess_hash"] = gesture_model_preprocess_hash();
    model["trigger_threshold"] = gesture_inference_trigger_threshold();
    model["max_motion_ms"] = gesture_inference_max_motion_ms();
    if (state.session) { char id[17]; snprintf(id, sizeof(id), "%016llx", (unsigned long long)state.session);
        o["session_id"] = id; o["owner"] = owner; o["purpose"] = purpose; }
    else { o["session_id"] = nullptr; o["owner"] = nullptr; o["purpose"] = nullptr; }
    if (result.gesture >= 0) { JsonObject r = o["last_result"].to<JsonObject>(); r["gesture"] = result.gesture;
        r["confidence"] = result.confidence; r["outcome"] = result.outcome; r["generation"] = result.generation;
        r["at_ms"] = result.at; }
    else o["last_result"] = nullptr;
}
void response(AsyncWebServerRequest *request, int code = 200, const char *error = nullptr) {
    JsonDocument doc;
    { Lock lock; settings_object(doc["settings"].to<JsonObject>()); state_object(doc["state"].to<JsonObject>()); }
    if (error) doc["error"] = error;
    String body; serializeJson(doc, body);
    auto *reply = request->beginResponse(code, "application/json; charset=utf-8", body);
    reply->addHeader("Cache-Control", "no-store"); request->send(reply);
}
bool view_start(const char *&error) {
    Lock lock;
    if (state.session || state.suspended || state.transitioning || state.actual >= 3 || state.resume_required) { error = "busy_or_resume_required"; return false; }
    cancel_actions_locked(); state.request(1); dispatch_locked("view_started"); return true;
}
bool view_stop(const char *&error) {
    Lock lock;
    if (state.session || state.suspended || state.actual != 1) { error = "not_view_owner"; return false; }
    state.request(state.base()); dispatch_locked("view_finished"); return true;
}
}

void device_control_init() {
    if (!mutex) mutex = xSemaphoreCreateRecursiveMutex();
    Lock lock; Preferences p;
    if (p.begin("wand_control", true)) {
        if (p.getBytesLength("settings")) {
            SettingsRecord r = {};
            if (p.getBytes("settings", &r, sizeof(r)) == sizeof(r) && r.magic == kMagic && r.revision &&
                r.recognition <= 1 && r.debug <= 1 && r.checksum == checksum(r)) {
                state.recognition = r.recognition; state.debug = r.debug; state.settings_revision = r.revision;
            } else { state.recognition = false; settings_invalid = true; text(reason, sizeof(reason), "settings_invalid"); }
        }
        p.end();
    }
}
void device_control_boot() { Lock lock; state.request(state.base()); dispatch_locked(settings_invalid ? "settings_invalid" : "boot_preference"); }
bool device_control_recognition_allowed() { Lock lock; return state.recognizing(); }
bool device_control_recognition_enabled() { Lock lock; return state.recognition; }
bool device_control_debug_enabled() { Lock lock; return state.debug; }
uint32_t device_control_epoch() { Lock lock; return state.epoch; }
uint32_t device_control_action_epoch() { Lock lock; return action_epoch; }
void device_control_set_mode_cleanup(void (*callback)()) { Lock lock; cleanup_modes = callback; }
void device_control_bindings_changed() {
    Lock lock;
    if (cleanup_modes) cleanup_modes();
    cancel_actions_locked();
    gesture_inference_set_enabled(false);
    if (!state.session && !state.suspended) {
        state.request(state.actual == 1 ? 1 : state.base());
        dispatch_locked("bindings_changed");
    } else state.touch();
}
bool device_control_mode_enter(int8_t mode, void (*activate)()) {
    Lock lock;
    if (mode < 3 || mode > 5 || state.session || state.suspended || state.resume_required || state.transitioning || state.actual >= 3) return false;
    auto previous = state;
    if (activate) activate();
    state.request(mode);
    if (dispatch_locked("gesture_mode")) return true;
    if (cleanup_modes) cleanup_modes();
    state = previous; state.touch();
    gesture_inference_set_enabled(state.recognizing());
    return false;
}
bool device_control_mode_active(int8_t mode) { Lock lock; return !state.transitioning && !state.suspended && !state.session && !state.resume_required && state.actual == mode; }
bool device_control_mode_execute(int8_t mode, void (*callback)(void *), void *context) {
    Lock lock;
    if (!callback || !device_control_mode_active(mode)) return false;
    callback(context); return true;
}
void device_control_mode_exit(int8_t mode) {
    Lock lock;
    if ((state.actual != mode && state.target != mode) || state.session || state.suspended) return;
    cancel_actions_locked();
    state.request(state.base()); dispatch_locked("mode_finished");
}
void device_control_record_result(int gesture, float confidence, const char *outcome, uint32_t generation) {
    Lock lock;
    if (generation && !(dispatch_active && dispatch_generation == generation) &&
        (!state.recognizing() || !gesture_inference_event_current(generation))) return;
    if (confidence >= 0 && std::isfinite(confidence)) result.confidence = confidence;
    else if (result.gesture != gesture || result.generation != generation) result.confidence = 0;
    result.gesture = gesture;
    result.generation = generation; result.at = millis(); text(result.outcome, sizeof(result.outcome), outcome);
    state.touch();
}
bool device_control_manual_test_allowed() { Lock lock; return !state.session && !state.suspended && !state.resume_required && !state.transitioning; }
bool device_control_configuration_allowed() { Lock lock; return !state.session && !state.suspended && !state.transitioning; }
bool device_control_configuration_execute(bool (*callback)(void *), void *context) {
    Lock lock;
    if (!callback || !device_control_configuration_allowed()) return false;
    return callback(context);
}
bool device_control_execute(uint32_t generation, void (*callback)(void *), void *context) {
    Lock lock;
    if (!callback || (generation ? (!state.recognizing() || !gesture_inference_event_current(generation))
        : (state.session || state.suspended || state.resume_required || state.transitioning || state.actual == 1 || state.actual >= 3))) return false;
    bool previous_active = dispatch_active; uint32_t previous_generation = dispatch_generation;
    dispatch_active = true; dispatch_generation = generation;
    callback(context);
    dispatch_active = previous_active; dispatch_generation = previous_generation;
    return true;
}
bool device_control_session_begin(const char *kind, const char *who, uint64_t &id, const char *&error) {
    if (!kind || (strcmp(kind,"capture") && strcmp(kind,"trial") && strcmp(kind,"view")) ||
        !who || !*who || strlen(who) >= sizeof(owner)) { error = "bad_session_parameters"; return false; }
    Lock lock; if (!id) id = (static_cast<uint64_t>(esp_random()) << 32) | esp_random(); if (!id) id = 1;
    auto previous = state;
    if (!state.begin(id)) { error = "busy"; return false; }
    cancel_actions_locked();
    text(purpose, sizeof(purpose), kind); text(owner, sizeof(owner), who);
    if (dispatch_locked("temporary_session")) return true;
    state = previous; state.touch();
    gesture_inference_set_enabled(state.recognizing());
    error = "imu_unavailable"; return false;
}
bool device_control_session_end(uint64_t id, bool normal, const char *why, const char *&error) {
    Lock lock;
    if (!state.end(id, normal)) { error = "stale_session"; return false; }
    rt::log("imu",normal ? "session_finished" : "session_interrupted",{},normal ? rt::Ok : rt::Warn);
    dispatch_locked(why ? why : normal ? "session_finished" : "session_interrupted"); return true;
}
bool device_control_session_current(uint64_t id) { Lock lock; return id && state.session == id; }
bool device_control_session_started(uint64_t id) { Lock lock; return state.session == id && id && state.actual == 6 && !state.transitioning; }
bool device_control_session_settled(uint64_t id) { Lock lock; return id && state.ended_session == id && !state.transitioning; }
bool device_control_transition_current(int8_t mode, uint32_t epoch) { Lock lock; return epoch && state.epoch == epoch && state.target == mode; }
void device_control_mode_applied(int8_t mode, uint32_t epoch, bool ok) {
    Lock lock;
    if (!state.applied(mode, epoch, ok)) return;
    rt::log("imu","mode",{},ok ? rt::Ok : rt::Error,mode,epoch);
    if (!ok && cleanup_modes) cleanup_modes();
    if (!ok) text(reason, sizeof(reason), "imu_unavailable");
    if (ok && mode == 2 && state.recognizing()) gesture_inference_set_enabled(true);
    // A distinct event cancels stale idle timers even when no frames follow.
    EventBus::publish(EVENT_IMU_STATUS_CHANGED, -1, state.actual);
}
void device_control_abort(const char *why) {
    Lock lock;
    if (cleanup_modes) cleanup_modes(); cancel_actions_locked(); state.abort(); dispatch_locked(why ? why : "interrupted");
}
void device_control_suspend(const char *why) {
    Lock lock;
    if (cleanup_modes) cleanup_modes(); cancel_actions_locked(); state.abort(); state.suspended = true;
    text(suspended_name, sizeof(suspended_name), why); dispatch_locked(why);
}
bool device_control_resume(const char *&error) {
    Lock lock;
    if (!state.resume()) { error = "busy"; return false; }
    dispatch_locked("user_resume"); return true;
}
bool device_control_set_settings(bool recognition, bool debug, uint32_t expected, const char *&error) {
    Lock lock;
    if (expected != UINT32_MAX && expected != state.settings_revision) { error = "revision_conflict"; return false; }
    if (state.recognition == recognition && state.debug == debug) return true;
    uint32_t next = state.settings_revision + 1; if (!next) next = 1;
    if (!save_settings(recognition, debug, next)) { rt::log("config","settings",{},rt::Error); error = "settings_save_failed"; return false; }
    settings_invalid = false;
    bool rec_changed = state.recognition != recognition;
    if (rec_changed && !recognition) cancel_actions_locked();
    if (rec_changed && cleanup_modes && (!recognition || state.actual >= 3 || state.target >= 3)) cleanup_modes();
    uint32_t epoch = state.epoch;
    state.preferences(recognition, debug);
    rt::log("config","settings",{},rt::Ok,recognition,debug,next);
    if (state.epoch != epoch) dispatch_locked("settings_changed");
    EventBus::publish(EVENT_DEVICE_SETTINGS_CHANGED);
    return true;
}
void device_control_legacy_mode(int8_t mode) {
    const char *error = nullptr;
    if (mode == 1) view_start(error);
    else if (mode == 2) device_control_resume(error);
    else if (mode >= 3 && mode <= 5) device_control_mode_enter(mode);
    else device_control_abort("legacy_stop");
    if (error) DualSerial.printf("[Control] %s\n", error);
}
size_t device_control_state_json(char *out, size_t capacity) {
    Lock lock; JsonDocument doc; state_object(doc.to<JsonObject>());
    if (measureJson(doc) + 1 > capacity) return 0;
    return serializeJson(doc, out, capacity);
}
size_t device_control_settings_json(char *out, size_t capacity) {
    Lock lock; JsonDocument doc; settings_object(doc.to<JsonObject>());
    if (measureJson(doc) + 1 > capacity) return 0;
    return serializeJson(doc, out, capacity);
}
void device_control_register_routes(AsyncWebServer &server) {
    server.on("/api/device/state", HTTP_GET, [](AsyncWebServerRequest *r) {
        char out[1536]; size_t n = device_control_state_json(out, sizeof(out));
        auto *reply = r->beginResponse(n ? 200 : 503, "application/json", n ? out : "{\"error\":\"unavailable\"}");
        reply->addHeader("Cache-Control", "no-store"); r->send(reply);
    });
    server.on("/api/device/settings", HTTP_GET, [](AsyncWebServerRequest *r) {
        char out[256]; size_t n = device_control_settings_json(out, sizeof(out));
        auto *reply = r->beginResponse(n ? 200 : 503, "application/json", n ? out : "{\"error\":\"unavailable\"}");
        reply->addHeader("Cache-Control", "no-store"); r->send(reply);
    });
    auto *settings = new AsyncCallbackJsonWebHandler("/api/device/settings", [](AsyncWebServerRequest *r, JsonVariant &json) {
        if (!json.is<JsonObject>() || !json["recognition_enabled"].is<bool>() || !json["debug_enabled"].is<bool>() ||
            !json["expected_revision"].is<uint32_t>() || json["expected_revision"].as<uint32_t>() == UINT32_MAX) {
            response(r, 400, "invalid_settings"); return;
        }
        const char *error = nullptr;
        bool ok = device_control_set_settings(json["recognition_enabled"], json["debug_enabled"], json["expected_revision"], error);
        response(r, ok ? 200 : !strcmp(error,"revision_conflict") ? 409 : 503, error);
    });
    settings->setMethod(HTTP_PUT); settings->setMaxContentLength(512); server.addHandler(settings);
    auto *control = new AsyncCallbackJsonWebHandler("/api/device/control", [](AsyncWebServerRequest *r, JsonVariant &json) {
        const char *action = json["action"].is<const char *>() ? json["action"].as<const char *>() : nullptr;
        if (!json.is<JsonObject>() || !action) { response(r, 400, "invalid_control"); return; }
        Lock control_lock;
        if (!json["expected_revision"].isNull()) {
            bool match; { Lock lock; match = json["expected_revision"].is<uint32_t>() && json["expected_revision"].as<uint32_t>() == state.revision; }
            if (!match) { response(r,409,"revision_conflict"); return; }
        }
        const char *error = nullptr; bool ok = false;
        if (!strcmp(action,"resume")) ok = device_control_resume(error);
        else if (!strcmp(action,"view_start")) ok = view_start(error);
        else if (!strcmp(action,"view_stop")) ok = view_stop(error);
        else if (!strcmp(action,"abort")) { device_control_abort("user_abort"); ok = true; }
        else { response(r,400,"unknown_action"); return; }
        response(r,ok ? 200 : 409,error);
    });
    control->setMethod(HTTP_POST); control->setMaxContentLength(512); server.addHandler(control);
}
