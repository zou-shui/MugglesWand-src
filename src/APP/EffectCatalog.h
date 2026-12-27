#pragma once
#include "LightEffects.h"
#include <ArduinoJson.h>
bool APP_light_parse(JsonVariantConst value, LightEffect &out, const char *&error, bool require_asset = true);
void APP_light_write(JsonObject object, const LightEffect &effect);
size_t APP_effect_catalog_json(char *out, size_t capacity);
