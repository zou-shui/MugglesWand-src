#include "ModelInstall.h"
#include "GesturePreprocessV3.h"
#include "gesture_inference.h"

#include <esp_heap_caps.h>
#include <esp_partition.h>
#include <mbedtls/sha256.h>
#include <cmath>
#include <cstdlib>
#include <cstring>

namespace ModelInstall {
namespace {

// The public min_spiffs layout reserves this space. Neither the old nor the
// new firmware mounts it. Never erase an unrecognized, nonempty slot.
constexpr size_t Sector = 4096;
constexpr size_t Slot = 65536;
constexpr uint32_t PartitionAddress = 0x3D0000;
constexpr uint32_t Owner = 0x31534D57; // WMS1
constexpr size_t RecordOffset = 16;
static_assert(MaxBodyBytes <= Slot - Sector, "Model body exceeds slot");

struct Record {
    uint32_t generation;
    uint32_t length;
    uint32_t generation_inverse;
    uint32_t length_inverse;
    uint8_t sha256[32];
};

const esp_partition_t *partition = nullptr;
bool writable = false;
int activeSlot = -1;
int loadSlot = -1;
uint32_t generation = 0;
bool tried[2] = {};
uint8_t *loadedBytes = nullptr;
Model loadedModel = {};
Model activeModel = {};
char pendingDigest[65] = {};

bool read(size_t offset, void *data, size_t length) {
    return esp_partition_read(partition, offset, data, length) == ESP_OK;
}

bool erased(size_t offset, size_t length) {
    uint8_t bytes[256];
    while (length) {
        const size_t count = length < sizeof(bytes) ? length : sizeof(bytes);
        if (!read(offset, bytes, count)) return false;
        for (size_t i = 0; i < count; ++i)
            if (bytes[i] != 0xff) return false;
        offset += count;
        length -= count;
    }
    return true;
}

bool owned_or_empty(int slot) {
    const size_t offset = slot * Slot;
    uint32_t owner;
    if (!read(offset, &owner, sizeof(owner))) return false;
    // A partially written/erased ownership word is reclaimable only if every
    // byte after it is erased. Payload writes follow the complete owner word.
    return owner == Owner ||
        ((owner & Owner) == Owner && erased(offset + sizeof(owner), Slot - sizeof(owner)));
}

bool record_at(int slot, Record &record) {
    const size_t offset = slot * Slot;
    uint32_t owner;
    return read(offset, &owner, sizeof(owner)) && owner == Owner &&
        read(offset + RecordOffset, &record, sizeof(record)) &&
        record.generation && record.generation != UINT32_MAX &&
        record.generation_inverse == ~record.generation &&
        record.length_inverse == ~record.length &&
        record.length > HeaderBytes && record.length <= MaxBodyBytes;
}

void hex(const uint8_t *bytes, char *out) {
    constexpr char Digits[] = "0123456789abcdef";
    for (size_t i = 0; i < 32; ++i) {
        out[i * 2] = Digits[bytes[i] >> 4];
        out[i * 2 + 1] = Digits[bytes[i] & 15];
    }
    out[64] = '\0';
}

bool unpack(const uint8_t *body, size_t length, const uint8_t *digest, Model &model) {
    if (length <= HeaderBytes || length > MaxBodyBytes || memcmp(body, "MWM1", 4)) return false;
    char profile[65];
    hex(body + 8, profile);
    if (strcmp(profile, GestureV3::profileHash())) return false;
    const uint32_t duration = uint32_t(body[4]) | uint32_t(body[5]) << 8 |
        uint32_t(body[6]) << 16 | uint32_t(body[7]) << 24;
    if (duration < 1000 || duration > 5000 || duration % 500) return false;

    memcpy(model.mean, body + 72, sizeof(model.mean));
    memcpy(model.stddev, body + 80, sizeof(model.stddev));
    for (size_t i = 0; i < 2; ++i)
        if (!std::isfinite(model.mean[i]) || !std::isfinite(model.stddev[i]) ||
            model.stddev[i] <= 0 || !std::isfinite(1.0f / model.stddev[i])) return false;

    model.motion_ms = duration;
    model.bytes = body + HeaderBytes;
    model.size = length - HeaderBytes;
    uint8_t modelDigest[32];
    if (mbedtls_sha256_ret(model.bytes, model.size, modelDigest, 0)) return false;
    hex(digest, model.install_sha256);
    hex(body + 40, model.bundle_sha256);
    hex(modelDigest, model.model_sha256);
    return true;
}

bool flash_digest(size_t offset, size_t size, uint8_t *digest) {
    uint8_t bytes[512];
    mbedtls_sha256_context context;
    mbedtls_sha256_init(&context);
    bool ok = mbedtls_sha256_starts_ret(&context, 0) == 0;
    while (ok && size) {
        const size_t count = size < sizeof(bytes) ? size : sizeof(bytes);
        ok = read(offset, bytes, count) && mbedtls_sha256_update_ret(&context, bytes, count) == 0;
        offset += count;
        size -= count;
    }
    ok = ok && mbedtls_sha256_finish_ret(&context, digest) == 0;
    mbedtls_sha256_free(&context);
    return ok;
}
}

void begin() {
    partition = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_SPIFFS, "spiffs");
    if (!partition || partition->address != PartitionAddress || partition->size != 2 * Slot || partition->encrypted) {
        partition = nullptr;
        return;
    }
    writable = owned_or_empty(0) && owned_or_empty(1);
}

bool available() { return writable; }
const Model *active() { return activeSlot >= 0 ? &activeModel : nullptr; }
const char *pending() { return pendingDigest; }

bool valid_digest(const char *hex) {
    return hex && strlen(hex) == 64 && strspn(hex, "0123456789abcdef") == 64;
}

bool load(Model &model) {
    if (!partition) return false;
    Record records[2] = {};
    for (int i = 0; i < 2; ++i) {
        if (record_at(i, records[i])) {
            if (records[i].generation > generation) generation = records[i].generation;
        } else records[i] = {};
    }
    for (int i = 0; i < 2; ++i) {
        int slot = -1;
        for (int j = 0; j < 2; ++j)
            if (!tried[j] && records[j].generation &&
                (slot < 0 || records[j].generation > records[slot].generation)) slot = j;
        if (slot < 0) break;
        tried[slot] = true;
        const auto &record = records[slot];
        const size_t bytes = record.length;
        auto *body = static_cast<uint8_t *>(heap_caps_aligned_alloc(16, bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (!body) return false;
        uint8_t digest[32];
        if (read(slot * Slot + Sector, body, bytes) &&
            !mbedtls_sha256_ret(body, bytes, digest, 0) && !memcmp(digest, record.sha256, sizeof(digest)) &&
            unpack(body, bytes, digest, loadedModel)) {
            loadSlot = slot;
            loadedBytes = body;
            model = loadedModel;
            return true;
        }
        free(body);
    }
    return false;
}

void loaded(bool accepted) {
    if (accepted) {
        activeSlot = loadSlot;
        activeModel = loadedModel;
        // A verified committed record proves this area was claimed by the
        // installer. The other slot remains reclaimable after a torn erase.
        writable = true;
    } else {
        free(loadedBytes);
        loadedBytes = nullptr;
    }
}

Result stage(const uint8_t *body, size_t length, const char *expected) {
    if (!writable) return Result::Unavailable;
    if (!valid_digest(expected) || length <= HeaderBytes || length > MaxBodyBytes) return Result::Invalid;
    uint8_t digest[32];
    if (mbedtls_sha256_ret(body, length, digest, 0)) return Result::Unavailable;
    char actual[65];
    hex(digest, actual);
    if (strcmp(actual, expected)) return Result::Invalid;
    if (active() && !strcmp(actual, active()->install_sha256)) return Result::Active;
    if (pendingDigest[0]) return !strcmp(actual, pendingDigest) ? Result::Pending : Result::Busy;

    Model model = {};
    if (!unpack(body, length, digest, model)) return Result::Incompatible;
    bool resources = true;
    if (!gesture_inference_validate_model(model.bytes, model.size, resources))
        return resources ? Result::Incompatible : Result::Unavailable;

    const int slot = activeSlot == 0 ? 1 : 0;
    const size_t offset = slot * Slot;
    const uint32_t size = length;
    if (generation >= UINT32_MAX - 1 || (activeSlot < 0 && !owned_or_empty(slot))) return Result::Unavailable;
    Record record = {generation + 1, size, ~(generation + 1), ~size, {}};
    memcpy(record.sha256, digest, sizeof(digest));
    uint8_t readback[32];
    Record receipt;

    // Keep ownership intact while erasing payload. Write the commit record
    // only after the complete new payload has been written and read back.
    if (esp_partition_erase_range(partition, offset + Sector, Slot - Sector) != ESP_OK ||
        esp_partition_erase_range(partition, offset, Sector) != ESP_OK ||
        esp_partition_write(partition, offset, &Owner, sizeof(Owner)) != ESP_OK ||
        esp_partition_write(partition, offset + Sector, body, length) != ESP_OK ||
        !flash_digest(offset + Sector, length, readback) || memcmp(digest, readback, sizeof(digest)) ||
        esp_partition_write(partition, offset + RecordOffset, &record, sizeof(record)) != ESP_OK ||
        !record_at(slot, receipt) || memcmp(&receipt, &record, sizeof(record))) return Result::Unavailable;

    generation = record.generation;
    memcpy(pendingDigest, actual, sizeof(pendingDigest));
    return Result::Pending;
}
}
