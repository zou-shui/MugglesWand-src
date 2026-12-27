#include "RuntimeLog.h"
#include "DeviceControl.h"
#include "DeviceIdentity.h"
#include "DualPrint.h"
#include "Config.h"
#include "APP/GestureBinding.h"
#include "APP/APP_BLE_HID.h"
#include "APP/APP_POV.h"
#include <Arduino.h>
#include <ArduinoJson.h>
#include <AsyncJson.h>
#include <ESPAsyncWebServer.h>
#include <esp_heap_caps.h>
#include <atomic>
#include <mutex>

namespace rt {
namespace {
QueueHandle_t queue;
History history;
std::mutex history_mutex, action_mutex;
std::atomic<uint32_t> lost{0}, counter{0};
uint32_t boot_id;
char identity[13];
Ticket ticket;
uint32_t client_token = 0;
TriggerResult receipt;
portMUX_TYPE guard = portMUX_INITIALIZER_UNLOCKED;
TaskHandle_t owner;
Trace dispatch_trace;
struct View {
    Trace layers[4], painting;
    bool active[4] = {};
    const char *stage = "idle";
    uint32_t start = 0;
    Event last, prediction;
} view;
const char *levels[] = {"info","ok","warn","error"};

void store(Event event) {
    {
        std::lock_guard<std::mutex> lock(history_mutex);
        history.append(event);
        event.seq=history.newest;
    }
    if (!strcmp(event.category,"cnn") || !strcmp(event.category,"binding")) {
        portENTER_CRITICAL(&guard);
        if (!strcmp(event.category,"cnn")) view.prediction = event;
        else view.last = event;
        portEXIT_CRITICAL(&guard);
    }
    if (!device_control_debug_enabled() && event.level != Error) return;
    const auto &t = event.trace;
    if (!strcmp(event.category,"cnn"))
        DualSerial.printf("[CNN] #%lu gesture=%d score=%.6f threshold=%.3f time=%.2fms %s\n",
            (unsigned long)t.id,t.gesture,event.a/1e6,event.b/1e6,event.c/1e3,event.code);
    else
        DualSerial.printf("[%s] #%lu %s %s gesture=%d function=%s light=%s %u/255 %ums %s (%d,%d,%d) x%u\n",
            event.category,(unsigned long)t.id,t.source,event.code,t.gesture,t.function,t.light,
            t.brightness,t.duration,levels[event.level],event.a,event.b,event.c,event.count);
}
void worker(void *) {
    Event repeated;
    for (;;) {
        Event e;
        bool received = xQueueReceive(queue,&e,pdMS_TO_TICKS(250)) == pdTRUE;
        // Report the first failure immediately. Fold only uncorrelated,
        // consecutive identical errors; never edit an already-read sequence.
        if (received && !e.trace.id && e.level == Error && repeated.ms &&
            !strcmp(e.category,repeated.category) && !strcmp(e.code,repeated.code) &&
            e.a == repeated.a && e.b == repeated.b && e.c == repeated.c &&
            e.ms - repeated.ms < 2000 && repeated.count < UINT16_MAX) {
            ++repeated.count;
            continue;
        }
        if (repeated.count > 1) { --repeated.count; store(repeated); }
        repeated = Event{};
        if (!received) continue;
        if (e.level == Error && !e.trace.id) repeated = e;
        store(e);
    }
}
void describe(JsonObject o,const Trace &t) {
    o["trigger_id"]=t.id; o["source"]=t.source; o["gesture"]=t.gesture;
    o["function"]=t.function; o["light"]=t.light; o["brightness"]=t.brightness;
    o["duration_ms"]=t.duration;
}
void describe(JsonObject o,const Event &e) {
    describe(o,e.trace);
    o["seq"]=e.seq; o["ms"]=e.ms; o["category"]=e.category; o["code"]=e.code;
    o["level"]=levels[e.level]; o["count"]=e.count;
    o["a"]=e.a; o["b"]=e.b; o["c"]=e.c;
    if (!strcmp(e.category,"cnn")) {
        o["confidence"]=e.a/1e6; o["threshold"]=e.b/1e6; o["inference_ms"]=e.c/1e3;
    }
}
void reply(AsyncWebServerRequest *r, JsonDocument &doc, int code=200) {
    doc["device_id"]=identity; doc["boot_id"]=boot_id; doc["runtime_version"]=1;
    if (doc.overflowed()) { r->send(503,"application/json","{\"error\":\"low_memory\"}"); return; }
    String body; serializeJson(doc,body);
    auto *response=r->beginResponse(code,"application/json",body);
    response->addHeader("Cache-Control","no-store"); r->send(response);
}
void stats(JsonDocument &doc) {
    doc["capacity"]=history.capacity; doc["oldest"]=history.oldest(); doc["newest"]=history.newest;
    doc["dropped"]=lost.load(); doc["degraded"]=history.capacity < 256;
}
void events(AsyncWebServerRequest *r) {
    uint32_t after = r->hasParam("after") ? strtoul(r->getParam("after")->value().c_str(),nullptr,10) : 0;
    Event page[12]; size_t n=0;
    JsonDocument doc;
    {
        std::lock_guard<std::mutex> lock(history_mutex);
        stats(doc);
        if (after < history.oldest()-1) after = history.oldest()-1;
        while (after < history.newest && n<12) page[n++]=*history.find(++after);
    }
    auto rows=doc["events"].to<JsonArray>();
    for (size_t i=0;i<n;++i) describe(rows.add<JsonObject>(),page[i]);
    reply(r,doc);
}
void result(JsonObject o) {
    o["client_token"]=client_token; o["request_id"]=ticket.next-1;
    o["trigger_id"]=receipt.trigger_id; o["outcome"]=receipt.outcome;
    o["function_ok"]=receipt.function_ok; o["light_ok"]=receipt.light_ok;
}
void status(AsyncWebServerRequest *r) {
    JsonDocument doc;
    { std::lock_guard<std::mutex> lock(action_mutex);
      doc["next_request_id"]=ticket.next;
      if (client_token) result(doc["receipt"].to<JsonObject>()); }
    { std::lock_guard<std::mutex> lock(history_mutex); stats(doc); }
    View v;
    portENTER_CRITICAL(&guard); v=view; portEXIT_CRITICAL(&guard);
    const uint32_t now=millis();
    doc["event_bytes"]=sizeof(Event); doc["uptime_ms"]=now; doc["firmware"]=FIRMWARE_VER;
    doc["bindings_revision"]=APP_binding_revision();
    doc["debug_enabled"]=device_control_debug_enabled();
    doc["recognition_running"]=device_control_recognition_allowed();
    doc["mode"]=device_control_mode_active(5) ? "pov" : device_control_mode_active(4) ? "knob" :
        device_control_mode_active(3) ? "mouse" : device_control_recognition_allowed() ? "recognition" :
        device_control_manual_test_allowed() ? "idle" : "busy";
    if (v.prediction.trace.id) describe(doc["prediction"].to<JsonObject>(),v.prediction);
    if (v.last.trace.id) describe(doc["last"].to<JsonObject>(),v.last);
    auto layers=doc["layers"].to<JsonArray>();
    for (Layer i:{Exclusive,Indicator,Fx,Illumination}) {
        if (!v.active[i]) continue;
        auto item=layers.add<JsonObject>();
        describe(item,v.layers[i]);
        item["layer"]=int(i);
    }
    const char *phase="idle";
    if (v.painting.id) {
        phase=v.stage;
        describe(doc["current"].to<JsonObject>(),v.painting);
        if ((!strcmp(phase,"armed") || !strcmp(phase,"settling")) && now-v.start<10000)
            doc["remaining_ms"]=10000-(now-v.start);
    } else for (Layer i:{Exclusive,Indicator,Fx,Illumination}) {
        if (!v.active[i]) continue;
        phase=i==Indicator ? "indicator" : i==Illumination ? "illumination" : "playing";
        describe(doc["current"].to<JsonObject>(),v.layers[i]);
        break;
    }
    doc["phase"]=phase;
    reply(r,doc);
}
void action(AsyncWebServerRequest *r,JsonVariant &input,int type) {
    JsonDocument doc;
    auto fail=[&](const char *message,int code) {
        doc["error"]=message; reply(r,doc,code);
    };
    if (!input["device_id"].is<const char*>() || strcmp(input["device_id"],identity))
        return fail("wrong_device",409);
    if (!input["boot_id"].is<uint32_t>() || !input["request_id"].is<uint32_t>() ||
        !input["client_token"].is<uint32_t>() || !input["client_token"].as<uint32_t>() ||
        !input["expected_revision"].is<uint32_t>() || (type!=2 && !input["gesture"].is<int>()) ||
        (type==1 && !input["binding"].is<JsonObject>())) return fail("invalid_request",400);
    std::lock_guard<std::mutex> lock(action_mutex);
    if (!ticket.claim(boot_id,input["boot_id"],input["request_id"])) return fail("stale_request",409);
    client_token=input["client_token"]; receipt=TriggerResult{};
    const char *error=nullptr;
    uint32_t revision=input["expected_revision"];
    if (type==2) {
        if (!device_control_configuration_execute([](void *p) {
            // The control lock also excludes binding commits.
            if (APP_binding_revision()!=*static_cast<uint32_t *>(p)) return false;
            if (APP_POV_in_mode()) APP_POV_mode_exit();
            if (APP_ble_mouse_in_mode()) APP_ble_mouse_mode_exit();
            if (APP_ble_volume_in_mode()) APP_ble_volume_mode_exit();
            return APP_light_stop();
        },&revision)) error=revision!=APP_binding_revision() ? "revision_conflict" : "busy_or_stop_failed";
        else { receipt.outcome="stopped"; receipt.light_ok=true; }
        Trace t; t.source="tool";
        log("light","stop_request",t,error ? Error : Info);
    } else {
        String draft;
        if (type==1) serializeJson(input["binding"],draft);
        APP_binding_request(input["gesture"],revision,type==1 ? draft.c_str() : nullptr,receipt,error);
    }
    if (error) {
        receipt.outcome="blocked";
        log("system","request_denied",{},Warn,type);
        return fail(error,409);
    }
    result(doc.to<JsonObject>()); reply(r,doc);
}
} // namespace

uint32_t boot() { return boot_id; }
uint32_t next_id() { return ++counter; }
void dispatch(Trace t) {
    const auto task=xTaskGetCurrentTaskHandle();
    portENTER_CRITICAL(&guard);
    owner=t.id ? task : nullptr; dispatch_trace=t;
    portEXIT_CRITICAL(&guard);
}
Trace current() {
    const auto task=xTaskGetCurrentTaskHandle();
    Trace t;
    portENTER_CRITICAL(&guard);
    if (task==owner) t=dispatch_trace;
    portEXIT_CRITICAL(&guard);
    return t;
}
void layer(Layer i,Trace t,bool active) {
    portENTER_CRITICAL(&guard);
    view.layers[i]=t; view.active[i]=active;
    portEXIT_CRITICAL(&guard);
}
void pov(Trace t,const char *stage,uint32_t start) {
    portENTER_CRITICAL(&guard);
    view.painting=t; view.stage=stage; view.start=start;
    portEXIT_CRITICAL(&guard);
}
void log(const char *category,const char *code,Trace t,Level level,int32_t a,int32_t b,int32_t c) {
    Event e; e.trace=t; e.ms=millis(); e.category=category; e.code=code;
    e.level=level; e.a=a; e.b=b; e.c=c;
    if (!queue || xQueueSend(queue,&e,0)!=pdTRUE) ++lost;
}
void init() {
    boot_id=esp_random();
    device_identity_format(ESP.getEfuseMac(),identity,sizeof(identity));
    void *storage=heap_caps_malloc(256*sizeof(Event),MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
    if (storage) history.data=new (storage) Event[256];
    if (history.data) history.capacity=256;
    else {
        history.data=new (std::nothrow) Event[64];
        if (history.data) history.capacity=64;
    }
    queue=xQueueCreate(32,sizeof(Event));
    if (!queue || xTaskCreatePinnedToCore(worker,"RuntimeLog",4096,nullptr,1,nullptr,0)!=pdPASS) {
        if (queue) vQueueDelete(queue);
        queue=nullptr; history.capacity=0; return;
    }
    log("system","boot",{},Info,esp_reset_reason(),history.capacity,sizeof(Event));
}
void routes(AsyncWebServer &server) {
    server.on("/api/runtime/status",HTTP_GET,status);
    server.on("/api/runtime/events",HTTP_GET,events);
    const char *paths[]={"/api/gestures/trigger","/api/gestures/preview","/api/effects/stop"};
    for (int i=0;i<3;++i) {
        auto *h=new AsyncCallbackJsonWebHandler(paths[i],[i](AsyncWebServerRequest *r,JsonVariant &v){action(r,v,i);});
        h->setMethod(HTTP_POST); h->setMaxContentLength(4096); server.addHandler(h);
    }
}
} // namespace rt
