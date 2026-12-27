#include "Service/RuntimeLog.h"
/*
    解析串口/网络终端输入的控制台命令。
    串口输入由 console_task 轮询收集，网络回调通过 console_submit() 投递，
    统一由 console_task 串行解析，再通过 EventBus 或 APP 映射模块执行。
*/
#include <Arduino.h>
#include "Console.h"
#include "AP.h"
#include "CrashReport.h"
#include "DeviceConfig.h"
#include "DualPrint.h"
#include "EventBus.h"
#include "APP/GestureBinding.h"
#include "Service/DeviceControl.h"
#include "APP/APP_EspNow.h"
#include "APP/APP_HomeAssistant.h"
#include "APP/APP_POV.h" // pov 命令的图案清单由 APP 层输出

#include <ctype.h>

#define CONSOLE_BUF_SIZE 256
#define CONSOLE_QUEUE_DEPTH 4

struct ConsoleCommand
{
    char text[CONSOLE_BUF_SIZE];
};

static char rx_buf[CONSOLE_BUF_SIZE];
static uint8_t rx_index = 0;
static QueueHandle_t command_queue = nullptr;

/************ 显示帮助信息 ************/
static void console_print_help()
{
    DualSerial.println("================= Wand Console =================");
    DualSerial.println("help           - Show command list");
    DualSerial.println("debug [on|off] - Save debug preference (on disables auto sleep)");
    DualSerial.println("info           - Show system information");
    DualSerial.println("reboot         - Restart device");
    DualSerial.println("sleep          - Enter deep sleep mode");
    DualSerial.println("shutdown       - Enter shutdown mode");
    DualSerial.println("ota            - Enter OTA mode");
    DualSerial.println("network ap     - Select hotspot (alias: ap)");
    DualSerial.println("network sta    - Select home WiFi (alias: wifi)");
    DualSerial.println("espnow         - Toggle ESP-NOW service on/off");
    DualSerial.println("ble            - Toggle BLE service on/off");
    DualSerial.println("inference      - Switch IMU to inference mode (push data to gesture buffer)");
    DualSerial.println("imu            - Switch IMU to real-time output mode (send data via AP&UART)");
    DualSerial.println("stop           - Stop IMU task and cut off data output");
    DualSerial.println("gesture <id>   - Simulate gesture detection event with specified ID");
    DualSerial.println("pov [id] [rev] - Set POV pattern params (type 'pov' for usage)");
    DualSerial.println("map            - Configure gesture mappings (type 'map' for usage)");
    DualSerial.println("config         - Configure AP/BLE/WiFi/MQTT (type 'config' for usage)");
    DualSerial.println("ha             - Show Home Assistant/MQTT status");
}

static bool match_command_name(const char *command, const char *name,
                               const char **arguments)
{
    while (*command != '\0' && isspace((unsigned char)*command))
        ++command;

    const char *start = command;
    while (*command != '\0' && !isspace((unsigned char)*command))
        ++command;

    size_t length = (size_t)(command - start);
    if (length != strlen(name) || strncmp(start, name, length) != 0)
        return false;

    *arguments = command;
    return true;
}

/************ 命令回显 ************/
static void console_print_echo(const char *cmd)
{
    while (cmd != nullptr && isspace((unsigned char)*cmd))
        ++cmd;

    if (cmd == nullptr || *cmd == '\0')
        return;

    const char *args = nullptr;
    if (match_command_name(cmd,"config",&args) || match_command_name(cmd,"map",&args)) return;
    const char *end = cmd + strlen(cmd);
    while (end > cmd && isspace((unsigned char)end[-1]))
        --end;

    DualSerial.print("\n> ");
    DualSerial.write((const uint8_t *)cmd, (size_t)(end - cmd));
    DualSerial.println();
}

/************ 命令解析（仅由 console_task 调用） ************/
static void console_parse(char *cmd)
{
    if (cmd == nullptr)
        return;

    console_print_echo(cmd);

    int32_t arg1 = 0, arg2 = 0;

    const char *map_arguments = nullptr;
    if (match_command_name(cmd, "map", &map_arguments))
    {
        rt::log("console","map");
        APP_binding_console(map_arguments);
        return;
    }

    const char *config_arguments = nullptr;
    if (match_command_name(cmd, "config", &config_arguments))
    {
        rt::log("console","config");
        device_config_console(config_arguments);
        return;
    }

    const char *ha_arguments = nullptr;
    if (match_command_name(cmd, "ha", &ha_arguments))
    {
        APP_HomeAssistant_console(ha_arguments);
        return;
    }

    // 使用 strtok 分割字符串
    char *token = strtok(cmd, " \r\n"); // 第一个单词是命令
    if (token == NULL)
        return;

    // Log the whitelisted verb only. Polls and free text stay out of history.
    for (const char *name : {"debug","reboot","sleep","shutdown","ota","network","ap","wifi","espnow","ble","inference","imu","stop","gesture","pov"})
        if (!strcmp(token,name)) { rt::log("console",name); break; }
    if (!strcmp(token, "debug"))
    {
        // 非正式调试子命令：debug crash 打印上次 panic 的 core dump 报告。
        // 故意不写进 help，也不触发 EVENT_SYS_DEBUG（不改变自动关机行为）。
        char *sub_command = strtok(NULL, " \r\n");
        if (sub_command != NULL && !strcmp(sub_command, "crash"))
            crash_report_print();
        else if (!sub_command || !strcmp(sub_command, "on") || !strcmp(sub_command, "off")) {
            const char *error = nullptr;
            if (!device_control_set_settings(device_control_recognition_enabled(),
                    !sub_command || !strcmp(sub_command, "on"), UINT32_MAX, error))
                DualSerial.printf("[Control] %s\n", error);
            else EventBus::publish(EVENT_SYS_DEBUG);
        } else DualSerial.println("Usage: debug [on|off]");
    }
    else if (!strcmp(token, "info"))
    {
        EventBus::publish(EVENT_SYS_INFO);
    }
    else if (!strcmp(token, "reboot"))
    {
        EventBus::publish(EVENT_SYS_REBOOT);
    }
    else if (!strcmp(token, "sleep"))
    {
        EventBus::publish(EVENT_SYS_SLEEP);
    }
    else if (!strcmp(token, "shutdown"))
    {
        EventBus::publish(EVENT_SYS_SHUTDOWN);
    }

    else if (!strcmp(token, "ota"))
    {
        EventBus::publish(EVENT_SYS_OTA);
    }
    else if (!strcmp(token, "network") || !strcmp(token, "ap") || !strcmp(token, "wifi"))
    {
        const bool legacy = strcmp(token, "network") != 0;
        const char *mode = legacy ? token : strtok(nullptr, " \r\n");
        if (!mode || strtok(nullptr, " \r\n")) DualSerial.println("Usage: network ap|sta");
        else if (!strcmp(mode, "ap")) EventBus::publish(EVENT_SYS_AP);
        else if (!strcmp(mode, legacy ? "wifi" : "sta")) EventBus::publish(EVENT_SYS_WIFI);
        else DualSerial.println("Usage: network ap|sta");
    }
    else if (!strcmp(token, "espnow"))
    {
        // 无 espnow 绑定时开机不会初始化心跳，手动开启需补上
        if (!espnow_is_running())
            APP_espnow_ensure_heartbeat();
        EventBus::publish(EVENT_SYS_ESPNOW);
    }
    else if (!strcmp(token, "ble"))
    {
        EventBus::publish(EVENT_SYS_BLE);
    }

    else if (!strcmp(token, "inference"))
    {
        const char *error = nullptr;
        if (device_control_set_settings(true, device_control_debug_enabled(), UINT32_MAX, error))
            device_control_resume(error);
        if (error) DualSerial.printf("[Control] %s\n", error);
    }
    else if (!strcmp(token, "imu"))
    {
        device_control_legacy_mode(1);
    }
    else if (!strcmp(token, "stop"))
    {
        device_control_abort("console_stop");
    }

    else if (!strcmp(token, "gesture"))
    {
        token = strtok(NULL, " \r\n"); // 第二个单词是参数1
        if (token != NULL)
        {
            char *end = nullptr;
            long number = strtol(token,&end,10);
            if (*end || number < 0 || number > 12) {
                rt::log("console","invalid_gesture",{},rt::Warn);
                DualSerial.println("Error: gesture ID must be 0..12");
                return;
            }
            arg1 = number;
            if (!device_control_manual_test_allowed()) {
                DualSerial.println("[Control] Function test unavailable during capture, pause or transition");
                return;
            }
            if (arg1<0 || arg1>=13 || !EventBus::publish(EVENT_GESTURE_DETECTED, arg1)) {
                rt::log("console","blocked",{},rt::Warn); return;
            }
            DualSerial.printf("Gesture %d triggered\n", arg1);
        }
        else
        {
            DualSerial.println("Error: gesture command requires an ID argument");
        }
    }

    else if (!strcmp(token, "pov"))
    {
        // 无参数: 由 APP 层打印图案清单与用法
        token = strtok(NULL, " \r\n");
        if (token == NULL)
        {
            APP_POV_list();
            DualSerial.println("Usage: pov <index> [reverse 0/1]");
            DualSerial.println("Note: this command sets params for next trigger");
            return;
        }

        // 索引越界检查与钳制由 APP 层 (APP_POV_set_params) 完成
        arg1 = atoi(token);
        token = strtok(NULL, " \r\n");
        arg2 = (token != NULL) ? atoi(token) : 0; // reverse, 默认 0

        EventBus::publish(EVENT_POV_SET, arg1, arg2);
    }

    else if (!strcmp(token, "help"))
    {
        console_print_help();
        return;
    }
    else
    {
        DualSerial.println("Unknown command");
        return;
    }
}

/************ 外部命令提交 ************/
bool console_submit(const char *command, size_t length)
{
    if (command_queue == nullptr || command == nullptr || length == 0)
        return false;

    // 网络消息可能包含行尾，去除后再检查固件缓冲区容量
    while (length > 0 &&
           (command[length - 1] == '\0' || command[length - 1] == '\r' ||
            command[length - 1] == '\n'))
    {
        --length;
    }

    if (length == 0 || length >= CONSOLE_BUF_SIZE)
        return false;

    ConsoleCommand queued = {};
    memcpy(queued.text, command, length);
    queued.text[length] = '\0';

    // 不阻塞 AsyncTCP 回调；队列满时由调用方反馈错误
    return xQueueSend(command_queue, &queued, 0) == pdPASS;
}

/************ Console Task ************/
static void console_task(void *param)
{
    bool rx_overflow = false;

    while (1)
    {
        ConsoleCommand queued;
        while (command_queue != nullptr &&
               xQueueReceive(command_queue, &queued, 0) == pdPASS)
        {
            console_parse(queued.text);
        }

        while (Serial.available())
        {
            char c = Serial.read();

            // Enter
            if (c == '\n' || c == '\r')
            {
                rx_buf[rx_index] = 0;

                if (rx_overflow)
                {
                    DualSerial.printf("Error: command exceeds %u bytes\n",
                                      CONSOLE_BUF_SIZE - 1);
                }
                else if (rx_index > 0)
                {
                    console_parse(rx_buf);
                }

                rx_index = 0;
                rx_overflow = false;
            }
            else
            {
                if (rx_index < CONSOLE_BUF_SIZE - 1)
                {
                    rx_buf[rx_index++] = c;
                }
                else
                {
                    rx_overflow = true;
                }
            }
        }

        vTaskDelay(10);
    }
}

/************ Init ************/
void console_init()
{
    command_queue = xQueueCreate(CONSOLE_QUEUE_DEPTH, sizeof(ConsoleCommand));
    if (command_queue == nullptr)
    {
        DualSerial.println("[Console] Failed to create command queue");
    }

    xTaskCreatePinnedToCore(
        console_task,
        "console_task",
        6144,
        NULL,
        2,
        NULL,
        0);
}
