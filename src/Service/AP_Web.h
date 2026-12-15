#pragma once

#include <Arduino.h>

class AsyncWebServer;

// AP Web 服务控制接口
void ap_web_start(void);

// 获取现有 HTTP/WebSocket 服务器实例（供 OTA 模块挂载路由）
AsyncWebServer *ap_web_server(void);

// 向所有 WebSocket 客户端广播日志数据
void ap_web_print(const char *buffer, size_t length);

// 关闭 AP 侧 WebSocket 客户端（保留 HTTP 监听和 STA 侧连接）
void ap_web_close_all(void);
