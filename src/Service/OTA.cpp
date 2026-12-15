/*
    OTA服务，用于通过WiFi进行固件更新
    HTTP 服务复用 AP_Web 的 AsyncWebServer，OTA 期间保持现有 AP/STA 状态，
    因此 Wi-Fi 局域网与魔杖热点都可访问 /update。
*/
#include <Arduino.h>
#include "OTA.h"
#include "HAL/HAL.h"
#include "HAL/WS2812_Animation/AnimProgress.hpp"
#include "HAL/WS2812_Animation/AnimBreathe.hpp"
#include "Service/AP.h"
#include "Service/AP_Web.h"
#include "Service/DeviceConfig.h"
#include "Service/DualPrint.h"
#include <ESPAsyncWebServer.h>
#include <ElegantOTA.h>

/************ OTA状态 ************/
static unsigned long ota_progress_millis = 0;
static uint8_t ota_progress_pct = 0; // OTA 进度百分比（0~100），供 AnimProgress 读取

/************ OTA回调 ************/
static void onOTAStart()
{
    DualSerial.println("[OTA] update started!");
    ota_progress_pct = 0;

    // 启动进度条动画
    HAL::ws2812_set_overlay(new AnimProgress(ota_progress_pct));
}

static void onOTAProgress(size_t current, size_t final)
{
    // 异步版 ElegantOTA 传入的 final 是本次 POST 的 Content-Length
    // （含约 200 字节 multipart 头部开销），可直接作为总量计算百分比。
    if (millis() - ota_progress_millis > 500)
    {
        ota_progress_millis = millis();
        if (final > 0)
        {
            uint8_t pct = (uint8_t)(((uint64_t)current * 100) / final);
            if (pct > 99) // 100% 留给 onOTAEnd 置位
                pct = 99;
            ota_progress_pct = pct;
        }
        DualSerial.printf("[OTA] Progress: %u / %u bytes (%u%%)\n",
                          (unsigned)current, (unsigned) final, ota_progress_pct);
    }
}

static void onOTAEnd(bool success)
{
    if (success)
    {
        DualSerial.println("[OTA] update finished successfully!");
        ota_progress_pct = 100; // 确保进度条显示完成状态
    }
    else
    {
        DualSerial.println("[OTA] update failed!");
    }
}

/************ OTA循环 ************/
static void OTA_loop(void *param)
{
    (void)param;
    while (1)
    {
        ElegantOTA.loop(); // 上传完成后按 ElegantOTA 的定时自动重启
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

/************ 入口信息 ************/
static void OTA_print_endpoints(const NetworkOtaInfo &net)
{
    if (net.ap_started)
    {
        char ap_ssid[33];
        char ap_password[64];
        device_config_get_ap(ap_ssid, sizeof(ap_ssid), ap_password, sizeof(ap_password));

        DualSerial.print("[OTA] AP SSID: ");
        DualSerial.println(ap_ssid);
        DualSerial.print("[OTA] AP Password: ");
        DualSerial.println(ap_password);
        DualSerial.printf("[OTA] AP URL: http://%s/update\n",
                          net.ap_ip.toString().c_str());
    }

    if (net.sta_connected)
    {
        DualSerial.printf("[OTA] WiFi URL: http://%s/update\n",
                          net.sta_ip.toString().c_str());
        const char *hostname = network_get_mdns_hostname();
        if (hostname[0] != '\0')
            DualSerial.printf("[OTA] mDNS URL: http://%s.local/update\n", hostname);
    }
    else if (network_is_sta_enabled())
    {
        DualSerial.println("[OTA] WiFi STA enabled but not connected");
    }

    if (!net.ap_started && !net.sta_connected)
        DualSerial.println("[OTA] No reachable network interface");
}

/************ OTA启动 ************/
void OTA_begin()
{
    static bool ota_running = false;

    const NetworkOtaInfo net = network_enter_ota();

    if (ota_running)
    {
        DualSerial.println("[OTA] Already running");
        OTA_print_endpoints(net);
        return;
    }
    ota_running = true;

    // 复用 AP_Web 的 80 端口服务，OTA 路由直接挂到现有 AsyncWebServer 上
    ap_web_start();

    AsyncWebServer *server = ap_web_server();
    ElegantOTA.begin(server);
    ElegantOTA.onStart(onOTAStart);
    ElegantOTA.onProgress(onOTAProgress);
    ElegantOTA.onEnd(onOTAEnd);

    DualSerial.println("[OTA] Ready");
    OTA_print_endpoints(net);

    HAL::ws2812_set_overlay(new AnimBreathe()); // OTA启动时显示呼吸动画，表示等待上传固件

    xTaskCreatePinnedToCore(
        OTA_loop,
        "OTA_loop",
        4096,
        NULL,
        4,
        NULL,
        0);
}
