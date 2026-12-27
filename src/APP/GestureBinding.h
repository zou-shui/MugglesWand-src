#pragma once
#include <stddef.h>
#include <stdint.h>
#include "LightEffects.h"

constexpr size_t GESTURE_APP_NAME_SIZE = 16;
constexpr size_t GESTURE_PARAMETER_SIZE = 128;
constexpr size_t GESTURE_BINDING_COUNT = 13;
struct GestureBinding {
    char app[GESTURE_APP_NAME_SIZE]; // Empty = function none; retained for HA compatibility.
    char parameter[GESTURE_PARAMETER_SIZE];
    bool enabled;
    LightEffect light;
};
void APP_binding_init();
void APP_binding_execute(int32_t gesture, uint32_t generation = 0, uint32_t trigger = 0);
struct TriggerResult {
    const char *outcome = "blocked";
    bool function_ok = false, light_ok = false;
    uint32_t trigger_id = 0;
};
bool APP_binding_request(int gesture, uint32_t revision, const char *draft, TriggerResult &result, const char *&error);
size_t APP_binding_count();
uint32_t APP_binding_revision();
bool APP_binding_get(size_t index, GestureBinding *out);
bool APP_binding_uses_app(const char *app);
void APP_binding_console(const char *args);

// GET /api/gesture-bindings -> {schema_version:2,revision,bindings:[13 entries]}.
// PUT {expected_revision,bindings:[{id:0..12,enabled,function:{type,parameter},
// light:{type,params}}]}. All validation and durable storage precede publication.
// GET config_error is null normally. A corrupt existing record is retained and
// blocks dispatch; explicit map reset or a valid PUT with reset:true recovers.
size_t APP_binding_json(char *out, size_t capacity);
bool APP_binding_update_json(const char *json, size_t length, const char *&error);
// Legacy execute APIs can still be called directly. During a binding dispatch,
// their old one-shot feedback is suppressed in favour of its explicit light.
bool APP_binding_feedback_enabled();
