#include "APP_POV.h"
#include "APP_Lumos.h"
#include "APP_POVCatalog.h"
#include "HAL/HAL.h"
#include "HAL/WS2812_Animation/AnimPOV.hpp"
#include "Service/DualPrint.h"
#include "Service/EventBus.h"
#include "Service/DeviceControl.h"
#include <ArduinoJson.h>
#include <atomic>
#include <math.h>
#include <FastLED.h>

#include "Sweep.h"
#include "Service/RuntimeLog.h"

namespace {
std::atomic<bool> pov_mode_enabled{false};
std::atomic<uint32_t> completed_id{0}, interrupted_id{0};
Sweep sweep;
rt::Trace owner;
bool ready = false;
size_t pov_pattern = 0, active_pattern = 0;
bool pov_reverse = false, active_reverse = false;
uint8_t pov_brightness = 255, active_brightness = 255;

class OneSweep : public AnimPOV {
    uint32_t id;
public:
    OneSweep(const POVPatternInfo *p, bool reverse, uint8_t brightness, uint32_t token)
        : AnimPOV(p,reverse,brightness), id(token) {}
    ~OneSweep() override { (this->finished() ? completed_id : interrupted_id).store(id); }
};

void leave(const char *why, rt::Level level) {
    rt::log("pov",why,owner,level);
    APP_POV_cleanup();
    device_control_mode_exit(5);
}
void tick(void *) {
    if (!pov_mode_enabled) return;
    if (!ready) {
        ready = true;
        sweep.enter(millis());
        rt::pov(owner,"settling",sweep.start);
        rt::log("pov","settling",owner);
    }
    if (sweep.expired(millis())) leave("timeout",rt::Warn);
    else if (completed_id.load() == owner.id) leave("played_once",rt::Ok);
    else if (interrupted_id.load() == owner.id) leave("interrupted",rt::Warn);
}
}
void APP_POV_tick() {
    if (pov_mode_enabled) device_control_mode_execute(5,tick,nullptr);
}
const char *APP_POV_name(const char *id) {
    for (const auto &asset : kPovAssets) if (!strcmp(id,asset.id)) return asset.pattern.name;
    return "unknown_pov";
}
void APP_POV_set_params(uint8_t patternIndex, bool reverse)
{
    if (patternIndex >= POV_ASSET_COUNT)
    {
        DualSerial.printf("[POV] error, pattern index %d out of range (0~%d)\n",
                          patternIndex, (int)POV_ASSET_COUNT - 1);
        return;
    }

    pov_pattern = patternIndex;
    pov_reverse = reverse;

    // Legacy console changes only its advertised index/reverse fields.
    // Brightness remains untouched, including a value set through the GUI.
    const POVPatternInfo *p = &kPovAssets[pov_pattern].pattern;
    DualSerial.printf("[POV] params set pattern=%s rev=%d\n", p->name, reverse);
}

void APP_POV_mode_enter(void)
{
    if (pov_mode_enabled) return;
    if (!device_control_mode_enter(5, []() {
        ready = false;
        owner = rt::current();
        if (!owner.id) { owner.id = rt::next_id(); owner.source = "console"; }
        active_pattern = pov_pattern; active_reverse = pov_reverse; active_brightness = pov_brightness;
        owner.light = kPovAssets[active_pattern].pattern.name;
        owner.duration = kPovAssets[active_pattern].pattern.rows * 10;
        owner.brightness = active_brightness;
        pov_mode_enabled = true;
        rt::pov(owner,"entering",0);
        rt::log("pov","enter",owner);
    })) return;
    if (!APP_Lumos_mode_indicator(CRGB::Purple)) leave("indicator_failed",rt::Error);
}
void APP_POV_mode_exit(void) {
    if (pov_mode_enabled) leave("cancelled",rt::Warn);
}
bool APP_POV_in_mode(void) { return pov_mode_enabled; }

void APP_POV_on_imu_data(float linearX, float linearZ) {
    tick(nullptr);
    if (!pov_mode_enabled || !ready) return;
    const bool was_armed = sweep.armed;
    const bool fire = sweep.motion(millis(),sqrtf(linearX*linearX + linearZ*linearZ));
    if (sweep.armed != was_armed) {
        const char *phase = sweep.armed ? "armed" : "settling";
        rt::pov(owner,phase,sweep.start);
        rt::log("pov",phase,owner);
    }
    if (!fire) return;
    rt::Trace motion = owner; motion.source = "sweep";
    rt::log("pov","motion",motion);
    auto *anim = new (std::nothrow) OneSweep(&kPovAssets[active_pattern].pattern,
                                             active_reverse,active_brightness,owner.id);
    rt::dispatch(motion);
    const bool accepted = anim && HAL::ws2812_start_exclusive(anim);
    rt::dispatch({});
    if (!accepted) { leave("play_failed",rt::Error); return; }
    rt::pov(owner,"playing",sweep.start);
}

void APP_POV_list(void)
{
    DualSerial.println("POV patterns:");
    for (size_t i = 0; i < POV_ASSET_COUNT; i++)
    {
        DualSerial.printf("  [%d] %s (%d x %d)\n",
                          (unsigned)i, kPovAssets[i].pattern.name, kPovAssets[i].pattern.rows, kPovAssets[i].pattern.width);
    }
}

bool APP_POV_execute(const char *parameter)
{
    (void)parameter;
    APP_POV_mode_enter();
    return pov_mode_enabled;
}

bool APP_POV_asset_exists(const char *id) {
    if (!id) return false;
    for (size_t i = 0; i < POV_ASSET_COUNT; ++i) if (!strcmp(id, kPovAssets[i].id)) return true;
    return false;
}
bool APP_POV_select(const char *id, uint8_t brightness, bool reverse) {
    if (!id) return false;
    for (size_t i = 0; i < POV_ASSET_COUNT; ++i) if (!strcmp(id, kPovAssets[i].id)) {
        pov_pattern = i; pov_brightness = brightness; pov_reverse = reverse; return true;
    }
    return false;
}
bool APP_POV_start(const char *id, uint8_t brightness, bool reverse) {
    if (pov_mode_enabled || !APP_POV_select(id,brightness,reverse)) return false;
    APP_POV_mode_enter();
    return pov_mode_enabled;
}
void APP_POV_cleanup() {
    if (!pov_mode_enabled.exchange(false)) return;
    ready = false;
    rt::log("pov","exit",owner);
    rt::pov({},"idle",0);
    HAL::ws2812_start_exclusive(nullptr);
    APP_Lumos_clear_mode_indicator();
}
size_t APP_pov_catalog_json(char *out, size_t capacity) {
    JsonDocument doc; doc["schema_version"] = 1; doc["pov_library_sha256"] = POV_LIBRARY_SHA256;
    JsonArray assets = doc["assets"].to<JsonArray>();
    for (size_t i = 0; i < POV_ASSET_COUNT; ++i) {
        const PovAsset &a = kPovAssets[i]; JsonObject item = assets.add<JsonObject>();
        item["id"] = a.id; item["name"] = a.pattern.name; item["sha256"] = a.sha256; item["hash"] = a.sha256;
        item["builtin"] = a.builtin; item["direction"] = a.direction; item["brightness"] = a.brightness; item["default_brightness"] = a.brightness;
        item["rows"] = a.pattern.rows; item["width"] = a.pattern.width; item["duration_ms"] = a.pattern.rows * 10;
    }
    if (!out || capacity <= measureJson(doc)) return 0;
    return serializeJson(doc, out, capacity);
}
const char *APP_POV_library_hash() { return POV_LIBRARY_SHA256; }
