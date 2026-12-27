#pragma once

#include <Arduino.h>
#include <stdint.h>

// ==================== WiFi 网络管理接口 ====================
// 统一管理 AP / STA / ESP-NOW 的射频资源，以及 TCP/Web 服务。
// 开机时由 network_init() 根据 DeviceConfig 决定走 AP 还是 STA；
// Web/TCP 服务与 AP 射频解耦，两种模式下都可用。

// 启动网络：有 WiFi 配置则连接 STA，否则开 AP；同时启动 TCP/Web 服务
void network_init(void);

// 是否配置了 WiFi STA（SSID 非空）
bool network_is_sta_configured(void);

// Selected mode and confirmed IP are separate.
bool network_is_sta_enabled(void);
bool network_is_sta_connected(void);
void network_poll();
void network_select(bool sta, const char *source);
void network_print_summary();
class AsyncWebServer;
void network_register_routes(AsyncWebServer &server);

// 当前射频信道是否允许 ESP-NOW（ESP-NOW 依赖信道 1）
bool network_espnow_allowed(void);

// Stop normal networking until restart. OTA owns the radio after this point.
void network_suspend(const char *source = "ota");

// mDNS 主机名（STA 模式由 BLE 名称 + MAC 后缀生成；未启动时为空串）
const char *network_get_mdns_hostname(void);

// ==================== AP 控制接口 ====================
bool ap_is_running(void);
void ap_print(const char *buffer, size_t length);

// ==================== ESP-NOW 控制接口 ====================
void espnow_toggle(void);
bool espnow_is_running(void);
bool espnow_send_data(const uint8_t *data, size_t len);

void espnow_set_enabled(bool enabled);
