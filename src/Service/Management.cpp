// Control Center v1. Keep the original console protocol and NVS keys.
#include "Management.h"
#include "RuntimeLog.h"
#include "DeviceConfig.h"
#include "DeviceControl.h"
#include "DeviceIdentity.h"
#include "AP.h"
#include "BLE.h"
#include "EventBus.h"
#include "Config.h"
#include "HAL/HAL.h"
#include "APP/APP_EspNow.h"
#include "APP/APP_HomeAssistant.h"
#include <ArduinoJson.h>
#include <AsyncJson.h>
#include <ESPAsyncWebServer.h>
#include <esp_heap_caps.h>
#include <esp_system.h>
#include <esp_ota_ops.h>
#include <mutex>

namespace {
char device[13];
std::mutex requests;
uint32_t nextAction = 1;

void respond(AsyncWebServerRequest *r, JsonDocument &d, int code=200) {
    d["device_id"] = device;
    d["boot_id"] = rt::boot();
    d["management_version"] = 1;
    if (d.overflowed()) { r->send(503,"application/json","{\"error\":\"memory\"}"); return; }
    String text;
    serializeJson(d,text);
    auto *response = r->beginResponse(code,"application/json",text);
    response->addHeader("Cache-Control","no-store");
    r->send(response);
}
void reject(AsyncWebServerRequest *r,const char *reason,int status=409) {
    JsonDocument doc;
    doc["error"]=reason;
    respond(r,doc,status);
}
bool target(JsonVariantConst v) {
    return v["device_id"].is<const char*>() && !strcmp(v["device_id"],device)
        && v["boot_id"].is<uint32_t>() && v["boot_id"].as<uint32_t>()==rt::boot();
}

void telemetry(AsyncWebServerRequest *r) {
    JsonDocument d;
    d["firmware"]=FIRMWARE_VER;
    char elf[65]={};
    esp_ota_get_app_elf_sha256(elf,sizeof(elf));
    d["elf_sha256"]=elf;
    d["battery"]=HAL::MAX17048_getSOC();
    d["voltage"]=HAL::MAX17048_getVoltage();
    d["rate"]=HAL::MAX17048_getChangeRate();
    d["charging"]=HAL::power_getChargeStatus();
    d["temperature"]=temperatureRead();
    d["free_heap"]=heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    d["largest_block"]=heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    d["uptime_ms"]=millis();
    d["reset_reason"]=int(esp_reset_reason());
    d["ble"]=ble_is_enabled();
    d["ble_connected"]=ble_is_connected();
    d["keyboard"]=ble_keyboard_is_ready();
    d["espnow"]=espnow_is_running();
    d["espnow_allowed"]=network_espnow_allowed();
    d["wifi_configured"]=network_is_sta_configured();
    d["mqtt_configured"]=device_config_has_mqtt();
    d["mqtt_connected"]=APP_mqtt_connected();
    { std::lock_guard<std::mutex> lock(requests); d["next_action"]=nextAction; }
    respond(r,d);
}

// One explicit field per commit. Revision changes also cover console writes.
// Secret contents are left to the existing explicit config list command.
void config(AsyncWebServerRequest *r) {
    JsonDocument d;
    std::lock_guard<std::recursive_mutex> lock(device_config_mutex());
    char name[30],ap[33],wifi[33],password[64];
    DeviceMqttConfig mqtt;
    device_config_get_ble_name(name,sizeof(name));
    device_config_get_ap(ap,sizeof(ap),password,sizeof(password));
    d["ap_password_set"]=password[0]!=0;
    device_config_get_wifi(wifi,sizeof(wifi),password,sizeof(password));
    device_config_get_mqtt(&mqtt);
    d["wifi_password_set"]=password[0]!=0;
    d["mqtt_password_set"]=mqtt.pass[0]!=0;
    d["ble"]=name; d["ap"]=ap; d["wifi"]=wifi;
    d["mqtt"]=mqtt.host; d["mqtt-port"]=mqtt.port; d["mqtt-user"]=mqtt.user;
    d["revision"]=device_config_revision();
    respond(r,d);
}
struct Field { const char *name; bool (*set)(const char *); };
const Field fields[]={
    {"ble",device_config_set_ble_name},{"ap",device_config_set_ap_ssid},
    {"ap-pass",device_config_set_ap_pass},{"wifi",device_config_set_wifi_ssid},
    {"wifi-pass",device_config_set_wifi_pass},{"mqtt",device_config_set_mqtt_host},
    {"mqtt-port",device_config_set_mqtt_port},{"mqtt-user",device_config_set_mqtt_user},
    {"mqtt-pass",device_config_set_mqtt_pass}
};
void update(AsyncWebServerRequest *r,JsonVariant &v) {
    if (!target(v)) return reject(r,"wrong_device");
    if (!v["expected_revision"].is<uint32_t>() || !v["field"].is<const char*>() ||
        !v["value"].is<const char*>()) return reject(r,"invalid_request",400);
    const char *value=v["value"];
    if (strpbrk(value,"\r\n") || strlen(value)!=v["value"].as<JsonString>().size())
        return reject(r,"invalid_value",422);
    std::lock_guard<std::recursive_mutex> lock(device_config_mutex());
    if (v["expected_revision"].as<uint32_t>()!=device_config_revision())
        return reject(r,"revision_conflict");
    if (!device_control_configuration_allowed()) return reject(r,"busy");
    const char *key=v["field"];
    bool ok=false;
    if (!strcmp(key,"clear-wifi")) ok=device_config_clear_wifi();
    else if (!strcmp(key,"clear-mqtt")) ok=device_config_clear_mqtt();
    else if (!strcmp(key,"reset")) ok=device_config_reset();
    else for (const auto &item:fields) if (!strcmp(item.name,key)) {ok=item.set(value);break;}
    rt::log("config","device_config",{},ok?rt::Ok:rt::Error);
    if (!ok) return reject(r,"invalid_or_unsaved",422);
    config(r);
}

void control(AsyncWebServerRequest *r,JsonVariant &v) {
    if (!target(v)) return reject(r,"wrong_device");
    if (!v["action"].is<const char*>() || !v["request_id"].is<uint32_t>())
        return reject(r,"invalid_request",400);
    if (!device_control_configuration_allowed()) return reject(r,"busy");
    std::lock_guard<std::mutex> lock(requests);
    if (!nextAction || v["request_id"].as<uint32_t>()!=nextAction)
        return reject(r,"stale_request");
    const char *name=v["action"];
    EventID id=EVENT_NONE;
    int32_t arg=0;
    if (!strcmp(name,"ble") || !strcmp(name,"espnow")) {
        if (!v["enabled"].is<bool>()) return reject(r,"missing_target",422);
        arg=v["enabled"].as<bool>() ? 1 : -1;
        id=!strcmp(name,"ble") ? EVENT_SYS_BLE : EVENT_SYS_ESPNOW;
        if (id==EVENT_SYS_ESPNOW && arg==1 && !network_espnow_allowed())
            return reject(r,"channel_blocked");
    } else if (!strcmp(name,"sta")) {
        if (!network_is_sta_configured()) return reject(r,"wifi_not_configured");
        id=EVENT_SYS_WIFI;
    } else if (!strcmp(name,"ap")) id=EVENT_SYS_AP;
    else if (!strcmp(name,"sleep")) id=EVENT_SYS_SLEEP;
    else if (!strcmp(name,"shutdown")) id=EVENT_SYS_SHUTDOWN;
    else if (!strcmp(name,"reboot")) id=EVENT_SYS_REBOOT;
    else return reject(r,"unsupported_action",422);
    ++nextAction;
    if (!EventBus::publish(id,arg,1)) return reject(r,"queue_failed",503);
    JsonDocument d; d["accepted"]=true; d["request_id"]=nextAction-1;
    respond(r,d,202);
}
}
void management_routes(AsyncWebServer &server) {
    device_identity_format(ESP.getEfuseMac(),device,sizeof(device));
    server.on("/api/device/telemetry",HTTP_GET,telemetry);
    server.on("/api/device/config",HTTP_GET,config);
    auto *write=new AsyncCallbackJsonWebHandler("/api/device/config",update);
    write->setMethod(HTTP_PUT); write->setMaxContentLength(2048); server.addHandler(write);
    auto *action=new AsyncCallbackJsonWebHandler("/api/device/actions",control);
    action->setMethod(HTTP_POST); action->setMaxContentLength(1024); server.addHandler(action);
}
