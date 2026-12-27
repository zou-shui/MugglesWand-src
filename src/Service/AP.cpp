// Exclusive AP/STA. Only the system service task can change radio ownership.
#include "Service/RuntimeLog.h"
#include "NetworkPolicy.h"
#include "NetworkHistory.h"
#include <esp_timer.h>
#include <esp_system.h>
#include <atomic>
#include "AP.h"
#include "AP_Web.h"
#include "ImuStream.h"
#include "Config.h"
#include "Service/Console.h"
#include "Service/DeviceConfig.h"
#include "Service/DualPrint.h"
#include "Service/EventBus.h"

#include <Arduino.h>
#include <AsyncTCP.h>
#include <ESPmDNS.h>
#include <WiFi.h>
#include <ctype.h>
#include <esp_heap_caps.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <string.h>

// ==================== 配置与常量定义 ====================
#define TCP_PORT 8080 // TCP 服务器监听端口
#define MAX_CLIENTS 2 // TCP Server 最大连接数

static const uint8_t broadcastMac[] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};

// ==================== 模块内部变量 ====================
static AsyncServer *tcpServer = nullptr;
static AsyncClient *clients[MAX_CLIENTS] = {nullptr};

static bool s_servers_started = false;
static std::atomic<bool> s_ap_started{false}, s_sta_enabled{false};
static std::atomic<bool> s_network_suspended{false}, s_espnow_ready{false}, s_espnow_enabled{false};
static std::atomic<bool> s_espnow_blocked{false};
static bool s_sta_configured = false;
static std::atomic<bool> s_online{false}, s_restart_ap{false};

static char s_sta_ssid[33];
static char s_sta_pass[64];
static char s_mdns_hostname[32];
static bool s_mdns_started = false;

// 串行化 AP/ESP-NOW 状态切换：双击切 AP 与堆内存自愈任务可能并发调用
static SemaphoreHandle_t s_net_mutex = nullptr;

static void net_lock(void)
{
    if (s_net_mutex != nullptr)
        xSemaphoreTake(s_net_mutex, portMAX_DELAY);
}

static void net_unlock(void)
{
    if (s_net_mutex != nullptr)
        xSemaphoreGive(s_net_mutex);
}

static void start_espnow(void);
static void stop_espnow(bool blocked_by_channel);
static void network_refresh_espnow_gate(void);
static void servers_start(void);
static void servers_stop(void);
static void build_mdns_hostname(void);
static void start_mdns(void);
static bool start_softap(void)
{
    char ssid[33];
    char pass[64];
    device_config_get_ap(ssid, sizeof(ssid), pass, sizeof(pass));
    if (!WiFi.softAP(ssid, pass, 1))
    {
        DualSerial.println("[Net] Failed to start softAP");
        return false;
    }

    return esp_wifi_set_channel(1, WIFI_SECOND_CHAN_NONE) == ESP_OK && uint32_t(WiFi.softAPIP()) != 0;
}

bool network_espnow_allowed()
{
    return !s_network_suspended && (s_ap_started || s_online) && WiFi.channel() == 1;
}

// 在 GOT_IP / AP 切换后重新评估 ESP-NOW 是否还能工作
static void network_refresh_espnow_gate(void)
{
    const bool allowed = network_espnow_allowed();

    if (s_espnow_enabled && !allowed)
    {
        DualSerial.printf("[Net] WiFi channel %u, stopping ESP-NOW (requires channel 1)\n",
                          (unsigned)WiFi.channel());
        stop_espnow(true);
    }
    else if (!s_espnow_enabled && s_espnow_blocked && allowed)
    {
        start_espnow();
    }
}

// ==================== 1. TCP/IP串口模块实现 ====================
// 回调：当网络收到数据时
static void handleData(void *arg, AsyncClient *client, void *data, size_t len)
{
    if (!console_submit((const char *)data, len))
    {
        DualSerial.println("[Net] TCP command rejected (empty, too long, or busy)");
    }
}
// 回调：当客户端断开连接时
static void handleDisconnect(void *arg, AsyncClient *client)
{
    // 清除对应槽位
    for (int i = 0; i < MAX_CLIENTS; i++)
    {
        if (clients[i] == client)
        {
            rt::log("console","tcp_disconnected");
            clients[i] = nullptr;
            DualSerial.printf("[Net] TCP Client disconnected from slot [%d]\n", i);
            break;
        }
    }
}
// 回调：当有新客户端连接时
static void handleNewClient(void *arg, AsyncClient *client)
{
    // 寻找空闲的插槽
    int freeIndex = -1;
    for (int i = 0; i < MAX_CLIENTS; i++)
    {
        // 如果插槽为空，或者原客户端已经断开连接
        if (clients[i] == nullptr || !clients[i]->connected())
        {
            freeIndex = i;
            break;
        }
    }

    // 如果没有空闲插槽，则拒绝连接
    if (freeIndex == -1)
    {
        DualSerial.println("[Net] TCP Connection limit reached, rejecting new connection.");
        client->close();
        return;
    }

    // 保存新客户端到空闲插槽
    rt::log("console","tcp_connected");
    clients[freeIndex] = client;

    // 为这个新客户端注册回调
    client->onData(&handleData, nullptr);
    client->onDisconnect(&handleDisconnect, nullptr);

    DualSerial.printf("[Net] TCP Client connected to slot [%d]\n", freeIndex);
}

// ==================== 低内存自愈 ====================
// ESP-IDF SoftAP 在客户端 802.11 省电模式下会偶发缓存单播帧却不置 TIM 位
// （IDFGH-18026），帧滞留到客户端重新关联才释放。下行流量持续时驱动缓冲
// 和 lwIP 重传会不断累积，内部堆耗尽后 WiFi 发不出包——表现为 AP 能搜到/
// 能关联，但网页打不开。
// 保底策略：堆到临界值后只重启 WiFi 射频回收驱动缓冲，HTTP/TCP 监听保留，
// 客户端会自动重连（不能停止 HTTP/TCP 服务：会丢 80 端口监听）。
//
// 阈值按“真的快分配不出缓冲”来定，而不是按 AP-only 时代的宽松值：
// APSTA + BLE + MQTT + 双 WebSocket 会让内部堆长期低于旧阈值，
// 32KB/16KB 在健康状态下也会持续误触发。lwIP pbuf 和 WiFi TX buffer
// 单块约 1.6KB，连续块 8KB 仍有充足余量。
//
// 该缺陷只影响 AP 客户端，因此只有 AP 上真的有客户端关联时才自愈。
#define AP_HEAP_GUARD_FREE_MIN (20 * 1024)
#define AP_HEAP_GUARD_LARGEST_MIN (8 * 1024)
#define AP_HEAP_GUARD_EMERGENCY_FREE (10 * 1024)
#define AP_HEAP_GUARD_EMERGENCY_LARGEST (4 * 1024)
#define AP_HEAP_GUARD_LOW_HOLD_MS 3000   // 低内存持续 3s 才动手
#define AP_HEAP_GUARD_RETRY_MIN_MS 10000 // 两次自愈的最小间隔
#define AP_HEAP_GUARD_RETRY_MAX_MS (5 * 60 * 1000)
#define AP_HEAP_GUARD_HEALTHY_MS 30000 // 恢复健康 30s 后重置退避

static void ap_heap_guard_task(void *param)
{
    (void)param;
    uint32_t low_since = 0;
    uint32_t healthy_since = 0;
    uint32_t retry_interval_ms = 0;
    uint32_t next_restart_ms = 0;

    while (1)
    {
        vTaskDelay(pdMS_TO_TICKS(1000));
        if (!s_ap_started)
        {
            // 新一次 AP 会话从最小间隔重新开始
            low_since = 0;
            healthy_since = 0;
            retry_interval_ms = 0;
            next_restart_ms = 0;
            continue;
        }

        const uint32_t int_free =
            heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        const uint32_t largest =
            heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        const bool low = int_free < AP_HEAP_GUARD_FREE_MIN ||
                         largest < AP_HEAP_GUARD_LARGEST_MIN;

        if (!low)
        {
            low_since = 0;

            // 只有明显高于阈值才算健康，避免贴着阈值来回抖动时反复重置退避
            if (int_free >= AP_HEAP_GUARD_FREE_MIN + 4096 &&
                largest >= AP_HEAP_GUARD_LARGEST_MIN + 4096)
            {
                if (healthy_since == 0)
                    healthy_since = millis();
                else if (millis() - healthy_since >= AP_HEAP_GUARD_HEALTHY_MS)
                {
                    retry_interval_ms = 0;
                    next_restart_ms = 0;
                }
            }
            else
            {
                healthy_since = 0;
            }
            continue;
        }

        healthy_since = 0;

        // 没有 AP 客户端时这个缺陷不可能在起作用，重启射频只会打断 STA 页面
        const uint8_t stations = WiFi.softAPgetStationNum();
        if (stations == 0)
        {
            low_since = 0;
            continue;
        }

        if (low_since == 0)
            low_since = millis();

        // 非紧急情况要求低内存持续 3 秒，过滤页面加载等瞬时分配；
        // 已经逼近分配失败（连续块 <4KB 或空闲 <10KB）时立即处理。
        const bool emergency =
            int_free < AP_HEAP_GUARD_EMERGENCY_FREE ||
            largest < AP_HEAP_GUARD_EMERGENCY_LARGEST;
        if (!emergency && millis() - low_since < AP_HEAP_GUARD_LOW_HOLD_MS)
            continue;

        const uint32_t now = millis();
        if (next_restart_ms != 0 && (int32_t)(now - next_restart_ms) < 0)
            continue;

        // 重启后水位仍不恢复说明不是 AP 缓冲造成的：指数退避，避免无限重启
        retry_interval_ms = retry_interval_ms == 0
                                ? AP_HEAP_GUARD_RETRY_MIN_MS
                                : retry_interval_ms * 2;
        if (retry_interval_ms > AP_HEAP_GUARD_RETRY_MAX_MS)
            retry_interval_ms = AP_HEAP_GUARD_RETRY_MAX_MS;
        next_restart_ms = now + retry_interval_ms;
        low_since = now;

        DualSerial.printf("[Net] low heap (int=%uKB largest=%uKB sta=%u), "
                          "restarting WiFi RF (retry in %us)\n",
                          (unsigned)(int_free / 1024), (unsigned)(largest / 1024),
                          (unsigned)stations, (unsigned)(retry_interval_ms / 1000));
        s_restart_ap = true;
    }
}

// Web/TCP 服务与 AP 射频解耦：两种接入方式下都启动
static void servers_start(void)
{
    if (s_servers_started)
        return;

    if (tcpServer == nullptr)
    {
        tcpServer = new AsyncServer(TCP_PORT);
    }

    if (tcpServer != nullptr)
    {
        tcpServer->onClient(&handleNewClient, nullptr);
        tcpServer->begin();
    }
    else
    {
        DualSerial.println("[Net] Failed to create TCP server");
    }

    ap_web_start();
    imu_stream_server_start();
    s_servers_started = true;
}

static void servers_stop(void)
{
    if (!s_servers_started)
        return;

    for (int i = 0; i < MAX_CLIENTS; i++)
    {
        if (clients[i] != nullptr && clients[i]->connected())
        {
            clients[i]->close();
        }
        clients[i] = nullptr;
    }

    if (tcpServer != nullptr)
    {
        tcpServer->end();
    }

    ap_web_stop();
    imu_stream_server_stop();
    s_servers_started = false;
    DualSerial.println("[Net] TCP + Web servers stopped");
}

// The service task owns all ordinary transitions. The callback never waits on
// network I/O or invokes WiFi methods (the Arduino event loop is shared).
struct RadioEvent {
    uint32_t epoch;
    uint32_t at;
    arduino_event_id_t id;
    uint8_t reason;
};
static QueueHandle_t s_events = nullptr;
static std::atomic<uint32_t> s_epoch{0}, s_overflow{0};
static std::atomic<bool> s_ready{false};
static net::Policy policy;
static uint8_t s_cached_channel = 0;
static bool s_try_cached = false;

static net::History history;
net::History &network_history() { return history; }
static uint64_t uptime() { return esp_timer_get_time()/1000; }

static void refresh_status()
{
    auto &state = history.live;
    state.phase = policy.phase;
    state.mode = policy.mode;
    state.wait = policy.wait(millis());
    state.overflow = s_overflow.load();
    state.clients = s_ap_started ? WiFi.softAPgetStationNum() : 0;
    state.ip = s_ap_started ? uint32_t(WiFi.softAPIP()) : s_online ? uint32_t(WiFi.localIP()) : 0;
    if (s_online || s_ap_started) state.channel = WiFi.channel();
    if (s_online) {
        int rssi = WiFi.RSSI();
        if (rssi < 0 && rssi >= -127) state.rssi = rssi;
    }
}
static void record(const char *kind, uint8_t reason=0, uint32_t duration=0,
                   int32_t result=0, uint64_t at=0)
{
    refresh_status();
    const bool trouble = reason || result || strstr(kind,"failed") || strstr(kind,"lost") ||
                         strstr(kind,"timeout") || !strcmp(kind,"sta_disconnected");
    rt::log("network",kind,{},trouble ? rt::Warn : rt::Info,
            reason, history.live.rssi, duration ? duration : history.live.wait);
    history.append(at ? at : uptime(), kind,
        heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
        heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
        reason, duration, result);
}
void network_print_summary()
{
    auto status = history.status();
    DualSerial.printf("[Net] %s %s, retries=%lu losses=%lu last=%s (%u) recovery=%lums\n",
        status.mode == net::Mode::STA ? "STA" : "AP", net::phaseName(status.phase),
        (unsigned long)status.retries, (unsigned long)status.losses, status.lastLoss,
        (unsigned)status.lastReason, (unsigned long)status.recovery);
}

static void on_wifi_event(arduino_event_t *event)
{
    const auto id = event->event_id;
    if (id != ARDUINO_EVENT_WIFI_STA_DISCONNECTED && id != ARDUINO_EVENT_WIFI_STA_GOT_IP &&
        id != ARDUINO_EVENT_WIFI_STA_LOST_IP && id != ARDUINO_EVENT_WIFI_AP_STOP &&
        id != ARDUINO_EVENT_WIFI_AP_STACONNECTED && id != ARDUINO_EVENT_WIFI_AP_STADISCONNECTED)
        return;
    RadioEvent item{s_epoch.load(), millis(), id, 0};
    if (id == ARDUINO_EVENT_WIFI_STA_DISCONNECTED)
        item.reason = event->event_info.wifi_sta_disconnected.reason;
    if (s_events && !xQueueSend(s_events, &item, 0)) ++s_overflow;
}

static void close_sessions()
{
    imu_stream_disconnect();
    ap_web_close_all();
    for (auto &client : clients) {
        if (client && client->connected()) client->close();
        client = nullptr;
    }
    if (s_mdns_started) {
        MDNS.end();
        s_mdns_started = false;
    }
}

static bool valid_ip()
{
    wifi_ap_record_t ap{};
    return WiFi.getMode() == WIFI_MODE_STA && WiFi.status() == WL_CONNECTED &&
           uint32_t(WiFi.localIP()) != 0 && esp_wifi_sta_get_ap_info(&ap) == ESP_OK;
}

static void failed(uint32_t now, const char *why, uint8_t reason = 0, int32_t result = 0)
{
    const bool online = policy.phase == net::Phase::Online;
    if (!policy.fail(now)) return;
    s_epoch = policy.epoch;
    s_online = false;
    s_ap_started = false;
    s_try_cached = false;
    if (s_espnow_enabled) stop_espnow(true);
    const uint64_t at = uptime() - uint32_t(millis() - now);
    if (online && policy.mode == net::Mode::STA) {
        ++history.live.losses;
        history.live.outage = at;
        history.live.lastReason = reason;
        history.live.lastLoss = why;
    }
    record(why, reason, 0, result, at);
    if (online) close_sessions();
    // Even with autoReconnect disabled Arduino can retry the first loss
    // before delivering our callback. Cancel that attempt before backoff.
    if (WiFi.getMode() & WIFI_MODE_STA) esp_wifi_disconnect();
    if (policy.mode == net::Mode::AP && WiFi.getMode() != WIFI_MODE_NULL)
        WiFi.mode(WIFI_OFF);
    DualSerial.printf("[Net] %s reason=%u, retry in %lu ms\n", why, unsigned(reason),
                      (unsigned long)policy.delay);
}

static void sta_online(uint32_t now)
{
    if (!policy.up(now)) return;
    s_online = true;
    s_try_cached = false;
    const uint8_t channel = WiFi.channel();
    if (channel >= 1 && channel <= 14 && channel != s_cached_channel &&
        device_config_set_wifi_channel(channel)) s_cached_channel = channel;
    if (history.live.outage) {
        history.live.recovery = uptime()-history.live.outage;
        history.live.outage = 0;
        record("recovered", 0, history.live.recovery);
    } else record("got_ip");
    start_mdns();
    network_refresh_espnow_gate();
    DualSerial.printf("[Net] STA online IP %s, ch %u, RSSI %d dBm\n",
                      WiFi.localIP().toString().c_str(), unsigned(channel), (int)WiFi.RSSI());
}

static void start_attempt(uint32_t now)
{
    if (!policy.start(now)) return;
    if (policy.failures) ++history.live.retries;
    record(policy.mode == net::Mode::AP ? "ap_start" :
           s_try_cached ? "sta_cached" : "sta_scan");
    s_epoch = policy.epoch;
    WiFi.setAutoReconnect(false);
    if (policy.mode == net::Mode::AP) {
        if (!WiFi.mode(WIFI_AP) || !start_softap() || WiFi.getMode() != WIFI_MODE_AP) {
            failed(now, "ap_start_failed");
            return;
        }
        s_ap_started = true;
        policy.up(now);
        record("ap_ready");
        network_refresh_espnow_gate();
        DualSerial.printf("[Net] AP ready: %s\n", WiFi.softAPIP().toString().c_str());
        return;
    }
    if (!WiFi.mode(WIFI_STA)) {
        failed(now, "sta_mode_failed");
        return;
    }
    if (!s_mdns_hostname[0]) build_mdns_hostname();
    WiFi.setHostname(s_mdns_hostname);
    // configure without starting another connection if an old SDK attempt
    // is still winding down. begin(false) returns the last status (which can
    // be stale), so check the installed config and the actual connect result.
    const uint8_t channel = s_try_cached ? s_cached_channel : 0;
    WiFi.begin(s_sta_ssid, s_sta_pass, channel, nullptr, false);
    wifi_config_t config{};
    if (esp_wifi_get_config(WIFI_IF_STA, &config) != ESP_OK ||
        strncmp((char *)config.sta.ssid, s_sta_ssid, sizeof(config.sta.ssid)) ||
        strncmp((char *)config.sta.password, s_sta_pass, sizeof(config.sta.password)) ||
        config.sta.channel != channel) {
        failed(now, "config_failed");
        return;
    }
    if (valid_ip()) sta_online(now);
    else {
        const int result = esp_wifi_connect();
        if (result != ESP_OK) failed(now, "connect_failed", 0, result);
        else record("connect_requested");
    }
}

static void poll_locked(uint32_t now)
{
    if (s_network_suspended) return;
    const bool sta = policy.mode == net::Mode::STA;
    if (!sta && (WiFi.getMode() & WIFI_MODE_STA)) {
        // A delayed framework retry must not leave STA enabled in AP mode.
        WiFi.setAutoReconnect(false);
        esp_wifi_disconnect();
        if (!WiFi.mode(WIFI_AP)) WiFi.mode(WIFI_OFF);
        record("stale_retry_cancelled");
    }
    RadioEvent item;
    while (s_events && xQueueReceive(s_events, &item, 0)) {
        if (!policy.accepts(item.epoch)) {
            if (item.id == ARDUINO_EVENT_WIFI_STA_DISCONNECTED && item.reason)
                record("previous_attempt", item.reason, 0, 0, uptime()-uint32_t(millis()-item.at));
            continue;
        }
        if (!sta && item.id == ARDUINO_EVENT_WIFI_AP_STOP && !uint32_t(WiFi.softAPIP()))
            failed(item.at, "ap_lost");
        if (!sta && (item.id == ARDUINO_EVENT_WIFI_AP_STACONNECTED ||
                     item.id == ARDUINO_EVENT_WIFI_AP_STADISCONNECTED))
            record(item.id == ARDUINO_EVENT_WIFI_AP_STACONNECTED ? "client_join" : "client_leave");
        if (sta && (item.id == ARDUINO_EVENT_WIFI_STA_DISCONNECTED ||
                    item.id == ARDUINO_EVENT_WIFI_STA_LOST_IP)) {
            const char *kind = item.id == ARDUINO_EVENT_WIFI_STA_LOST_IP ?
                                "lost_ip" : "sta_disconnected";
            if (item.reason == WIFI_REASON_ASSOC_LEAVE && policy.phase == net::Phase::Starting)
                record("previous_attempt", item.reason);
            else if (!valid_ip()) failed(item.at, kind, item.reason);
            else {
                // The driver already recovered between two service ticks.
                uint32_t duration = millis()-item.at;
                if (policy.phase == net::Phase::Online) {
                    ++history.live.losses;
                    history.live.lastLoss = kind;
                    history.live.lastReason = item.reason;
                    history.live.recovery = duration;
                    close_sessions();
                    start_mdns();
                    network_refresh_espnow_gate();
                }
                record("driver_recovered", item.reason, duration);
            }
        }
    }
    if (!sta && s_restart_ap.exchange(false) && s_ap_started)
        failed(now, "ap_heap_recovery");
    if (policy.phase == net::Phase::Online) {
        policy.stable(now);
        if (sta && !valid_ip()) failed(now, "link_lost");
        if (!sta && (WiFi.getMode() != WIFI_MODE_AP || !uint32_t(WiFi.softAPIP())))
            failed(now, "ap_lost");
    }
    if (sta && policy.phase == net::Phase::Starting) {
        if (valid_ip()) sta_online(now);
        else if (policy.expired(now)) failed(now, "connect_timeout");
    }
    start_attempt(millis());
}

void network_poll()
{
    if (!s_ready || s_network_suspended) return;
    net_lock();
    poll_locked(millis());
    refresh_status();
    history.publish();
    net_unlock();
}

void network_init()
{
    s_net_mutex = xSemaphoreCreateMutex();
    s_events = xQueueCreate(64, sizeof(RadioEvent));
    net_lock();
    s_sta_configured = device_config_has_wifi();
    if (s_sta_configured) {
        device_config_get_wifi(s_sta_ssid, sizeof(s_sta_ssid), s_sta_pass, sizeof(s_sta_pass));
        s_try_cached = device_config_get_wifi_channel(&s_cached_channel);
    }
    WiFi.onEvent(on_wifi_event);
    policy.boot(s_sta_configured, millis());
    s_sta_enabled = policy.mode == net::Mode::STA;
    history.live.configured = s_sta_configured;
    history.live.boot = rt::boot();
    if (!s_events) ++s_overflow;
    record("boot");
    start_attempt(millis());
    servers_start();
    xTaskCreatePinnedToCore(ap_heap_guard_task, "ap_heap_guard", 3072, nullptr, 1, nullptr, 0);
    s_ready = true;
    net_unlock();
}

bool network_is_sta_configured() { return s_sta_configured; }
bool network_is_sta_enabled() { return s_sta_enabled && !s_network_suspended; }
bool network_is_sta_connected() { return network_is_sta_enabled() && s_online; }
const char *network_get_mdns_hostname() { return s_mdns_hostname; }
bool ap_is_running() { return s_ap_started && !s_network_suspended; }

void network_select(bool sta, const char *source)
{
    if (!s_ready || s_network_suspended) return;
    net_lock();
    if (sta && !s_sta_configured) record("missing_config");
    if (!policy.select(sta ? net::Mode::STA : net::Mode::AP, millis())) {
        DualSerial.println(sta && !s_sta_configured ?
            "[Net] No home Wi-Fi configured. Configure and reboot first." : "[Net] Already in requested mode");
        net_unlock();
        return;
    }
    s_epoch = policy.epoch;
    s_online = false;
    s_ap_started = false;
    s_restart_ap = false;
    s_sta_enabled = sta;
    history.live.source = !strcmp(source, "button") ? "button" : "console";
    history.live.outage = 0;
    history.live.channel = 0;
    record(history.live.source);
    DualSerial.printf("[Net] %s -> %s\n",source,sta ? "STA" : "AP");
    close_sessions();
    if (s_espnow_enabled) stop_espnow(true);
    WiFi.setAutoReconnect(false);
    if (WiFi.getMode() & WIFI_MODE_STA) esp_wifi_disconnect();
    s_try_cached = sta && s_cached_channel != 0;
    start_attempt(millis());
    net_unlock();
}

void network_suspend(const char *source)
{
    if (s_network_suspended) return;
    net_lock();
    s_network_suspended = true;
    policy.suspend();
    s_epoch = policy.epoch;
    s_online = false;
    s_sta_enabled = s_ap_started = false;
    record(source);
    servers_stop();
    if (s_mdns_started) { MDNS.end(); s_mdns_started = false; }
    if (s_espnow_enabled) stop_espnow(false);
    WiFi.setAutoReconnect(false);
    if (WiFi.getMode() & WIFI_MODE_STA) esp_wifi_disconnect();
    WiFi.mode(WIFI_OFF);
    DualSerial.printf("[Net] suspended for %s\n", source);
    net_unlock();
}

void ap_print(const char *buffer, size_t length)
{
    if (!s_servers_started)
        return;

    for (int i = 0; i < MAX_CLIENTS; i++)
    {
        if (clients[i] && clients[i]->connected())
        {
            clients[i]->add(buffer, length);
            clients[i]->send();
        }
    }

    ap_web_print(buffer, length); // 同时广播到 WebSocket 客户端
}

// ==================== 4. ESP-NOW 模块实现 ====================
// Keep one packet outstanding, including the 30 ms broadcast heartbeat.
// Otherwise its callback could be reported as a gesture acknowledgement.
static std::atomic<bool> tx_busy{false};
static rt::Trace tx_owner;
static void OnDataSent(const uint8_t *, esp_now_send_status_t status) {
    if (!tx_busy.load()) return;
    auto t = tx_owner;
    if (t.id) rt::log("espnow",status == ESP_NOW_SEND_SUCCESS ? "sent_unconfirmed" : "send_failed",
                      t,status == ESP_NOW_SEND_SUCCESS ? rt::Warn : rt::Error,status);
    tx_busy = false;
}

static void start_espnow(void)
{
    if (s_network_suspended || s_espnow_enabled)
        return;

    if (!network_espnow_allowed())
    {
        if (s_sta_enabled && WiFi.status() == WL_CONNECTED)
        {
            DualSerial.printf("[Net] ESP-NOW disabled: WiFi channel %u (requires channel 1)\n",
                              (unsigned)WiFi.channel());
        }
        rt::log("espnow","channel_blocked",{},rt::Warn,WiFi.channel());
        s_espnow_blocked = true;
        return;
    }

    s_espnow_enabled = true;
    if (esp_now_init() != ESP_OK)
    {
        rt::log("espnow","init_failed",{},rt::Error);
        DualSerial.println("[Net] ESP-NOW Init Failed!");
        s_espnow_enabled = false; // init 失败回滚 flag
        return;
    }

    esp_now_register_send_cb(OnDataSent);

    // 添加广播 Target
    esp_now_peer_info_t peerInfo;
    memset(&peerInfo, 0, sizeof(peerInfo));
    memcpy(peerInfo.peer_addr, broadcastMac, 6);
    peerInfo.ifidx = s_ap_started ? WIFI_IF_AP : WIFI_IF_STA;
    peerInfo.channel = 0;
    peerInfo.encrypt = false;
    if (esp_now_add_peer(&peerInfo) != ESP_OK)
    {
        rt::log("espnow","peer_failed",{},rt::Error);
        DualSerial.println("[Net] ESP-NOW add broadcast peer failed");
        stop_espnow(true);
        return;
    }

    rt::log("espnow","started");
    s_espnow_ready = true;
    s_espnow_blocked = false;
    DualSerial.println("[Net] ESP-NOW Started");
}

static void stop_espnow(bool blocked_by_channel)
{
    const bool was_running = s_espnow_enabled || s_espnow_ready;

    s_espnow_ready = false;
    s_espnow_enabled = false;
    s_espnow_blocked = blocked_by_channel;

    if (was_running)
    {
        esp_now_deinit();
        if (tx_busy && tx_owner.id) rt::log("espnow","interrupted",tx_owner,rt::Warn);
        tx_busy = false;
        rt::log("espnow","stopped");
        DualSerial.println("[Net] ESP-NOW Stopped");
    }
}

void espnow_toggle(void)
{
    net_lock();

    if (s_network_suspended)
    {
        DualSerial.println("[Net] ESP-NOW toggle ignored (network suspended)");
        net_unlock();
        return;
    }

    if (s_espnow_enabled)
    {
        stop_espnow(false);
        net_unlock();
        return;
    }

    if (!network_espnow_allowed())
    {
        if (s_sta_enabled && WiFi.status() == WL_CONNECTED)
        {
            DualSerial.printf("[Net] ESP-NOW requires WiFi channel 1 (current %u)\n",
                              (unsigned)WiFi.channel());
        }
        // 记录本次启动请求，等 WiFi 回到信道 1 时由 network_refresh_espnow_gate 补启
        rt::log("espnow","channel_blocked",{},rt::Warn,WiFi.channel());
        s_espnow_blocked = true;
        net_unlock();
        return;
    }

    start_espnow();
    net_unlock();
}

bool espnow_is_running(void)
{
    return s_espnow_enabled;
}

// 通用底层发送接口：把具体的数据内容与长度完全解耦给外部
bool espnow_send_data(const uint8_t *data, size_t len)
{
    auto t = rt::current();
    if (!s_espnow_ready || !data || !len || tx_busy.exchange(true)) {
        if (t.id) rt::log("espnow",!s_espnow_ready ? (s_espnow_blocked ? "channel_blocked" : "offline") : "busy",t,rt::Error);
        return false;
    }
    tx_owner = t;
    auto err = esp_now_send(broadcastMac,data,len);
    if (err != ESP_OK) tx_busy = false;
    if (t.id) rt::log("espnow",err == ESP_OK ? "submitted" : "send_failed",t,err == ESP_OK ? rt::Info : rt::Error,err);
    return err == ESP_OK;
}

// ==================== 5. mDNS 与 WiFi 事件 ====================
static void build_mdns_hostname(void)
{
    char device_name[30] = {};
    device_config_get_ble_name(device_name, sizeof(device_name));

    char base[24] = {};
    size_t out = 0;
    for (const char *p = device_name; *p != '\0' && out + 1 < sizeof(base); ++p)
    {
        const char c = (char)tolower((unsigned char)*p);
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))
        {
            base[out++] = c;
        }
        else if (out > 0 && base[out - 1] != '-')
        {
            base[out++] = '-';
        }
    }
    while (out > 0 && base[out - 1] == '-')
        --out;

    if (out == 0)
    {
        const char *fallback = "muggles-wand";
        for (size_t i = 0; fallback[i] != '\0' && out + 1 < sizeof(base); ++i)
            base[out++] = fallback[i];
    }
    base[out] = '\0';

    uint8_t mac[6] = {};
    WiFi.macAddress(mac);
    snprintf(s_mdns_hostname, sizeof(s_mdns_hostname), "%s-%02x%02x%02x",
             base, mac[3], mac[4], mac[5]);
}

static void start_mdns(void)
{
    if (s_mdns_started || s_mdns_hostname[0] == '\0')
        return;

    if (MDNS.begin(s_mdns_hostname))
    {
        MDNS.addService("http", "tcp", 80);
        s_mdns_started = true;
    }
}

void espnow_set_enabled(bool enabled) {
    net_lock();
    if (!s_network_suspended) {
        if (enabled) start_espnow();
        else stop_espnow(false);
    }
    net_unlock();
}
