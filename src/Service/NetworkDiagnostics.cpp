#include "NetworkHistory.h"
#include "DeviceIdentity.h"
#include <Arduino.h>
#include <ArduinoJson.h>
#include <ESPAsyncWebServer.h>
#include <WiFi.h>
#include <esp_timer.h>
#include <esp_system.h>

namespace {
const char *mode(net::Mode m) { return m == net::Mode::AP ? "ap" : "sta"; }
void reason(JsonObject obj, uint8_t code) {
    obj["reason_code"] = code;
    if (!code) { obj["reason_name"] = nullptr; return; }
    const char *name = WiFi.disconnectReasonName(static_cast<wifi_err_reason_t>(code));
    obj["reason_name"] = name ? name : "UNKNOWN";
}

void common(JsonObject obj, const net::Status &s) {
    char id[13];
    device_identity_format(ESP.getEfuseMac(), id, sizeof(id));
    obj["device_id"] = String(id);
    obj["boot_id"] = s.boot;
    obj["uptime_ms"] = esp_timer_get_time()/1000;
    obj["latest_seq"] = s.seq;
    obj["network_version"] = 1;
    obj["queue_overflow"] = s.overflow;
}
void respond(AsyncWebServerRequest *request, JsonDocument &doc) {
    String body;
    if (doc.overflowed() || !body.reserve(measureJson(doc)+1) ||
        serializeJson(doc,body) != measureJson(doc)) {
        request->send(503,"application/json","{\"error\":\"busy\"}");
        return;
    }
    auto *reply = request->beginResponse(200,"application/json",body);
    reply->addHeader("Cache-Control","no-store");
    request->send(reply);
}
void status(AsyncWebServerRequest *request) {
    const auto s = network_history().status();
    JsonDocument doc;
    auto info = doc.to<JsonObject>();
    common(info,s);
    info["mode"] = mode(s.mode);
    info["source"] = s.source;
    info["phase"] = net::phaseName(s.phase);
    info["configured"] = s.configured;
    info["auto_retry"] = s.mode == net::Mode::STA && s.phase != net::Phase::Suspended;
    info["connected"] = s.mode == net::Mode::STA && s.phase == net::Phase::Online;
    info["ap_started"] = s.mode == net::Mode::AP && s.phase == net::Phase::Online;
    info["clients"] = s.clients;
    info["channel"] = s.channel;
    if (s.ip) info["ip"] = IPAddress(s.ip).toString(); else info["ip"] = nullptr;
    if (s.rssi) info["last_rssi"] = s.rssi; else info["last_rssi"] = nullptr;
    info["retry_ms"] = s.wait;
    info["retries"] = s.retries;
    info["losses"] = s.losses;
    info["last_loss"] = s.lastLoss;
    info["recovery_ms"] = s.recovery;
    info["outage_ms"] = s.outage ? esp_timer_get_time()/1000 - s.outage : 0;
    info["reset_reason"] = (int)esp_reset_reason();
    reason(info,s.lastReason);
    respond(request,doc);
}
void events(AsyncWebServerRequest *request) {
    uint32_t after = 0;
    if (const auto *param = request->getParam("after")) {
        const String &v = param->value();
        if (v.isEmpty() || v.length()>10 || strspn(v.c_str(),"0123456789")!=v.length() ||
            strtoull(v.c_str(),nullptr,10)>UINT32_MAX) {
            request->send(400,"application/json","{\"error\":\"invalid_cursor\"}"); return;
        }
        after = strtoul(v.c_str(),nullptr,10);
    }
    net::Page page;
    network_history().page(after,page);
    JsonDocument doc;
    common(doc.to<JsonObject>(), page.status);
    doc["oldest_seq"] = page.oldest;
    JsonArray rows = doc["events"].to<JsonArray>();
    for (unsigned i=0; i<page.count; ++i) {
        const auto &e = page.events[i];
        auto o = rows.add<JsonObject>();
        o["seq"]=e.seq; o["at_ms"]=e.at; o["kind"]=e.kind; o["mode"]=mode(e.mode);
        o["channel"]=e.channel; o["clients"]=e.clients;
        if (e.rssi) o["last_rssi"]=e.rssi; else o["last_rssi"]=nullptr;
        o["retry_ms"]=e.delay; o["duration_ms"]=e.duration; o["result"]=e.result;
        o["free_heap"]=e.freeHeap; o["largest_block"]=e.largest;
        reason(o,e.reason);
    }
    respond(request,doc);
}
}
void network_register_routes(AsyncWebServer &server) {
    server.on("/api/network/status",HTTP_GET,status);
    server.on("/api/network/events",HTTP_GET,events);
}
