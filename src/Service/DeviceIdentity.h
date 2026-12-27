#pragma once

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

// Both normal and OTA HTTP services use the same eFuse representation. Keep
// leading zeroes and ignore the unused upper 16 bits of the 64-bit API result.
inline bool device_identity_format(uint64_t efuse_mac, char *out, size_t capacity)
{
    if (!out || capacity < 13) return false;
    return snprintf(out, capacity, "%012llx",
                    static_cast<unsigned long long>(efuse_mac & 0xFFFFFFFFFFFFULL)) == 12;
}

inline size_t device_ota_identity_json(char *out, size_t capacity, uint64_t efuse_mac,
                                       const char *model_bundle, const char *pov_library,
                                       uint32_t binding_revision)
{
    if (!out || !capacity || !model_bundle || !pov_library) return 0;
    char id[13];
    if (!device_identity_format(efuse_mac, id, sizeof(id))) return 0;
    int n = snprintf(out, capacity,
        "{\"api_version\":4,\"type\":\"ota_identity\",\"device_id\":\"%s\","
        "\"model_bundle_sha256\":\"%s\",\"pov_library_sha256\":\"%s\","
        "\"bindings_revision\":%lu}",
        id, model_bundle, pov_library, static_cast<unsigned long>(binding_revision));
    return n > 0 && static_cast<size_t>(n) < capacity ? static_cast<size_t>(n) : 0;
}
