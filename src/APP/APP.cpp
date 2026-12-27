#include "APP.h"
#include "APP_Lumos.h"
#include "APP_BLE_HID.h"
#include "APP_HomeAssistant.h"
#include "APP_EspNow.h"
#include "APP_POV.h"
#include "GestureBinding.h"
#include "OPT_WandHeater.h"
#include "Service/EventBus.h"
#include "Model/gesture_inference.h"
#include "Service/DeviceControl.h"

QueueHandle_t app_queue = NULL;

static void app_task(void *pvParameters)
{
    SystemEvent event;

    while (1)
    {
        APP_POV_tick();
        if (xQueueReceive(app_queue, &event, pdMS_TO_TICKS(25)))
        {
            switch (event.id)
            {
            case EVENT_GESTURE_DETECTED:
                // Manual console triggers use generation 0. A queued model
                // result from before capture/stop must not execute a binding.
                APP_binding_execute(event.param1.i32, static_cast<uint32_t>(event.param2.i32), event.trigger_id);
                break;

            case EVENT_BTN_SHORT_PRESS:
                if (1 == event.param1.i32) device_control_configuration_execute([](void *) {
                    // 单击退出当前所有开启的模式（与各模块的模式状态保持一致）
                    if (APP_ble_mouse_in_mode())
                        APP_ble_mouse_mode_exit();
                    if (APP_ble_volume_in_mode())
                        APP_ble_volume_mode_exit();
                    if (APP_POV_in_mode())
                        APP_POV_mode_exit();
                    return true;
                },nullptr);
                break;

            case EVENT_IMU_DATA_UPDATED:
                // 数据语义由各模式的 mux 决定：3=角速度 / 4=修正角度 / 5=线性加速度
                // The check and side effect share DeviceControl's lock, so an
                // OFF acknowledgement cannot precede a late mouse/POV action.
                device_control_mode_execute(3, [](void *context) {
                    const SystemEvent &data = *static_cast<SystemEvent *>(context);
                    if (APP_ble_mouse_in_mode()) APP_ble_mouse_move(data.param1.f32, data.param2.f32);
                }, &event);
                device_control_mode_execute(4, [](void *context) {
                    const SystemEvent &data = *static_cast<SystemEvent *>(context);
                    if (APP_ble_volume_in_mode()) APP_ble_volume_knob(data.param1.f32);
                }, &event);
                device_control_mode_execute(5, [](void *context) {
                    const SystemEvent &data = *static_cast<SystemEvent *>(context);
                    if (APP_POV_in_mode()) APP_POV_on_imu_data(data.param1.f32, data.param2.f32);
                }, &event);
                break;

            case EVENT_POV_SET:
                // 参数设置事件：修改下一次光绘触发时的图案/方向
                // param1: 图案索引, param2: reverse (0/1)
                APP_POV_set_params((uint8_t)event.param1.i32, event.param2.i32 != 0);
                break;

            case EVENT_MAP_CHANGED:
                // 映射变化后按需补启 ESP-NOW（不会自动关闭）
                APP_espnow_sync();
                break;

            default:
                break;
            }
        }
    }
}

void APP_init()
{
    device_control_set_mode_cleanup([]() {
        APP_ble_modes_cleanup();
        APP_POV_cleanup();
        APP_light_stop_transient();
    });
    app_queue = xQueueCreate(16, sizeof(SystemEvent)); // 深度16，容纳高频鼠标数据
    EventBus::subscribe(EVENT_GESTURE_DETECTED, app_queue);
    EventBus::subscribe(EVENT_BTN_SHORT_PRESS, app_queue);
    EventBus::subscribe(EVENT_IMU_DATA_UPDATED, app_queue);
    EventBus::subscribe(EVENT_POV_SET, app_queue);
    EventBus::subscribe(EVENT_MAP_CHANGED, app_queue);

    APP_espnow_init();
    APP_ble_keyboard_init();
    APP_HomeAssistant_init();
    OPT_WandHeater_init(); // 可选模块：灯带加热助手（OPT = Optional），编译开关见 OPT_WandHeater.h

    xTaskCreatePinnedToCore(
        app_task,
        "app_task",
        4096,
        NULL,
        2,
        NULL,
        1);
}
