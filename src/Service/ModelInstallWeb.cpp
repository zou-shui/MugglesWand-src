#include "ModelInstallWeb.h"
#include "DeviceControl.h"
#include "DeviceIdentity.h"
#include "RuntimeLog.h"
#include "Model/ModelInstall.h"
#include "Model/gesture_inference.h"
#include <ArduinoJson.h>
#include <ESPAsyncWebServer.h>
#include <esp_heap_caps.h>
#include <cstdlib>
#include <cstring>
#include <mutex>

namespace {
constexpr char Route[] = "/api/device/model";
char device[13];
std::mutex mutex;

struct Upload {
    AsyncWebServerRequest *owner;
    uint8_t *bytes;
    size_t used;
};
Upload upload = {};

void release() {
    free(upload.bytes);
    upload = {};
}

const char *header(AsyncWebServerRequest *r, const char *name) {
    auto *value = r->getHeader(name);
    return value ? value->value().c_str() : "";
}

void reply(AsyncWebServerRequest *r, int code, const char *error = nullptr) {
    JsonDocument doc;
    doc["device_id"] = device;
    doc["boot_id"] = rt::boot();
    if (error) doc["error"] = error;
    else {
        std::lock_guard<std::mutex> lock(mutex);
        const auto *active = ModelInstall::active();
        doc["model_install_version"] = 1;
        doc["storage_available"] = ModelInstall::available();
        doc["max_model_bytes"] = ModelInstall::MaxModelBytes;
        doc["active_model_install_sha256"] = active ? active->install_sha256 : "";
        doc["pending_model_install_sha256"] = ModelInstall::pending();
        doc["active_model_sha256"] = gesture_model_sha256();
        doc["active_model_bundle_sha256"] = gesture_model_bundle_sha256();
        doc["active_model_kind"] = gesture_model_kind();
    }
    String body;
    if (doc.overflowed() || !serializeJson(doc, body)) {
        r->send(503, "application/json", "{\"error\":\"memory\"}");
        return;
    }
    auto *response = r->beginResponse(code, "application/json", body);
    response->addHeader("Cache-Control", "no-store");
    r->send(response);
}

int validate_request(AsyncWebServerRequest *r) {
    if (r->contentType() != "application/octet-stream") return 415;
    const size_t length = r->contentLength();
    if (length > ModelInstall::MaxBodyBytes) return 413;
    char number[16];
    snprintf(number, sizeof(number), "%u", unsigned(length));
    if (length <= ModelInstall::HeaderBytes || strcmp(number, header(r, "Content-Length")) ||
        r->hasHeader("Transfer-Encoding") || !ModelInstall::valid_digest(header(r, "X-Wand-Model-SHA256"))) return 400;
    snprintf(number, sizeof(number), "%lu", (unsigned long)rt::boot());
    if (strcmp(device, header(r, "X-Wand-Device-Id")) || strcmp(number, header(r, "X-Wand-Boot-Id"))) return 409;
    if (!ModelInstall::available()) return 503;
    return 200;
}

void receive(AsyncWebServerRequest *r, uint8_t *bytes, size_t count, size_t index, size_t total) {
    if (validate_request(r) != 200 || total != r->contentLength()) return;
    std::lock_guard<std::mutex> lock(mutex);
    if (!index && !upload.owner && device_control_configuration_allowed()) {
        upload.owner = r;
        upload.bytes = static_cast<uint8_t *>(heap_caps_aligned_alloc(16, total, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        r->client()->setRxTimeout(10);
        r->onDisconnect([r] {
            std::lock_guard<std::mutex> lock(mutex);
            if (upload.owner == r) release();
        });
    }
    if (upload.owner != r || !upload.bytes || index != upload.used || index > total || count > total - index) return;
    memcpy(upload.bytes + index, bytes, count);
    upload.used += count;
}

void install(AsyncWebServerRequest *r) {
    switch (validate_request(r)) {
    case 415: return reply(r, 415, "unsupported_media_type");
    case 413: return reply(r, 413, "model_too_large");
    case 409: return reply(r, 409, "wrong_device");
    case 400: return reply(r, 400, "invalid_request");
    case 503: return reply(r, 503, "storage_unavailable");
    }

    struct Attempt {
        const char *sha256;
        ModelInstall::Result result;
    } attempt{header(r, "X-Wand-Model-SHA256"), ModelInstall::Result::Busy};
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (upload.owner == r) {
            if (!upload.bytes) attempt.result = ModelInstall::Result::Unavailable;
            else if (upload.used != r->contentLength()) attempt.result = ModelInstall::Result::Invalid;
            else device_control_configuration_execute([](void *context) {
                auto &install = *static_cast<Attempt *>(context);
                install.result = ModelInstall::stage(upload.bytes, upload.used, install.sha256);
                return true;
            }, &attempt);
            release();
        }
    }

    switch (attempt.result) {
    case ModelInstall::Result::Active: return reply(r, 200);
    case ModelInstall::Result::Pending: return reply(r, 202);
    case ModelInstall::Result::Busy: return reply(r, 409, "busy_or_pending");
    case ModelInstall::Result::Invalid: return reply(r, 400, "invalid_payload");
    case ModelInstall::Result::Incompatible: return reply(r, 422, "incompatible_model");
    case ModelInstall::Result::Unavailable: return reply(r, 503, "storage_or_memory_unavailable");
    }
}
}

void model_install_routes(AsyncWebServer &server) {
    if (!device_identity_format(ESP.getEfuseMac(), device, sizeof(device))) return;
    server.on(Route, HTTP_GET, [](AsyncWebServerRequest *r) { reply(r, 200); });
    server.on(Route, HTTP_POST, install, nullptr, receive);
}
