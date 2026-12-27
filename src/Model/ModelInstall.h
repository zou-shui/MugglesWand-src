#pragma once

#include <stddef.h>
#include <stdint.h>

namespace ModelInstall {
constexpr size_t HeaderBytes = 88;
constexpr size_t MaxModelBytes = 56 * 1024;
constexpr size_t MaxBodyBytes = HeaderBytes + MaxModelBytes;

struct Model {
    const uint8_t *bytes;
    size_t size;
    uint32_t motion_ms;
    float mean[2];
    float stddev[2];
    char model_sha256[65];
    char bundle_sha256[65];
    char install_sha256[65];
};

enum class Result { Active, Pending, Busy, Invalid, Incompatible, Unavailable };

void begin();
bool load(Model &model);
void loaded(bool accepted);
const Model *active();
const char *pending();
bool available();
bool valid_digest(const char *hex);
Result stage(const uint8_t *body, size_t length, const char *expected);
}
