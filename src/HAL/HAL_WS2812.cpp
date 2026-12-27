#include "HAL.h"
#include "Service/RuntimeLog.h"
#include <Arduino.h>
#include "Config.h"
#include <FastLED.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/queue.h>

// 引入动画基类
#include "WS2812_Animation/AnimationBase.hpp"

// ==================== 静态硬件资源 ====================
static CRGB leds[WS2812_LED_COUNT];
static TaskHandle_t ws2812_task_handle = NULL;

// ==================== 图层指针 (线程安全队列间接控制) ====================
static AnimationBase *bg_layer = nullptr;      // 背景层（持续性，如充电、普通呼吸）
static AnimationBase *fx_layer = nullptr;      // 特效层（一次性，如魔法光流 Flow）
static AnimationBase *overlay_layer = nullptr; // 顶层覆盖（最高优先级，如手势指示灯）
static AnimationBase *exclusive_layer = nullptr; // POV owns all pixels temporarily.
static AnimationBase *illumination_layer = nullptr; // User persistent illumination.
static AnimationBase *mode_layer = nullptr; // Mouse/knob/POV waiting indicator.

// ==================== 多任务同步队列 ====================
typedef enum
{
    CMD_SET_BG,
    CMD_START_FX,
    CMD_SET_OVERLAY,
    CMD_SET_EXCLUSIVE,
    CMD_SET_ILLUMINATION,
    CMD_SET_MODE
} layer_cmd_type_t;

typedef struct
{
    layer_cmd_type_t type;
    AnimationBase *anim_ptr;
    rt::Trace trace;
} layer_cmd_t;

static QueueHandle_t layer_queue = NULL;

namespace {
struct Output {
    rt::Layer layer;
    rt::Trace trace;
    bool started = false;
    explicit Output(rt::Layer l) : layer(l) {}
    void release(AnimationBase *&anim, const char *reason, rt::Level level) {
        if (!anim) return;
        rt::log("light",reason,trace,level,layer);
        rt::layer(layer,trace,false);
        delete anim;
        anim = nullptr;
        started = false;
    }
    void replace(AnimationBase *&anim, const layer_cmd_t &cmd) {
        release(anim,cmd.anim_ptr ? "replaced" : "stopped",rt::Warn);
        anim = cmd.anim_ptr;
        trace = cmd.trace;
        if (anim) anim->init();
    }
    void render(AnimationBase *anim) {
        anim->update(leds,WS2812_LED_COUNT);
        if (!started) {
            started = true;
            rt::log("light","render",trace,rt::Info,layer);
            rt::layer(layer,trace,true);
        }
    }
};
Output fx(rt::Fx), pov_output(rt::Exclusive), illumination(rt::Illumination), indicator(rt::Indicator);
}

// ==================== 核心渲染任务循环 ====================
static void ws2812_task(void *pvParameters)
{
    (void)pvParameters;

    TickType_t xLastWakeTime = xTaskGetTickCount();
    const TickType_t xFrequency = pdMS_TO_TICKS(10); // 严格的 10ms 刷新周期（vTaskDelayUntil 锚定绝对时刻）

    // 用于记录当前硬件电源状态
    bool is_power_on = false;

    for (;;)
    {
        // 1. 检查是否有上层 APP / Service 发来的图层切换命令
        layer_cmd_t cmd;
        while (xQueueReceive(layer_queue, &cmd, 0) == pdTRUE)
        {
            switch (cmd.type)
            {
            case CMD_SET_BG:
                if (bg_layer)
                    delete bg_layer;
                bg_layer = cmd.anim_ptr;
                if (bg_layer)
                    bg_layer->init();
                break;

            case CMD_START_FX: fx.replace(fx_layer,cmd); break;
            case CMD_SET_OVERLAY:
                if (overlay_layer)
                    delete overlay_layer;
                overlay_layer = cmd.anim_ptr;
                if (overlay_layer)
                    overlay_layer->init();
                break;
            case CMD_SET_EXCLUSIVE: pov_output.replace(exclusive_layer,cmd); break;
            case CMD_SET_ILLUMINATION: illumination.replace(illumination_layer,cmd); break;
            case CMD_SET_MODE: indicator.replace(mode_layer,cmd); break;
            }
        }

        // 判断当前是否有任意一个图层在工作
        bool has_active_animation = (bg_layer || fx_layer || overlay_layer || exclusive_layer || illumination_layer || mode_layer);

        if (!has_active_animation)
        {
            // 如果所有图层都为空，且电源还开着 -> 关闭电源
            if (is_power_on)
            {
                pinMode(PIN_WS2812_EN, INPUT); // 关闭灯带电源
                is_power_on = false;
            }

            // 电源关闭期间，无需频繁执行后面的渲染和 show()，直接延时进入下一轮
            vTaskDelayUntil(&xLastWakeTime, xFrequency);
            continue;
        }
        else
        {
            // 如果有动画要播放，且当前电源是关着的 -> 开启电源
            if (!is_power_on)
            {
                pinMode(PIN_WS2812_EN, OUTPUT);
                digitalWrite(PIN_WS2812_EN, 0); // 对应 init 中的开启电源操作
                is_power_on = true;
            }
        }

        // 2. 彻底清除硬件缓冲区画布
        fill_solid(leds, WS2812_LED_COUNT, CRGB::Black);

        // 3. 【渲染第一层】 背景层
        if (bg_layer && !exclusive_layer)
        {
            bg_layer->update(leds, WS2812_LED_COUNT);
        }
        if (illumination_layer && !exclusive_layer)
            illumination.render(illumination_layer);

        // 4. 【渲染第二层】 特效层 (覆盖或混合)
        if (fx_layer && !exclusive_layer)
        {
            fx.render(fx_layer);
        }
        if (mode_layer && !exclusive_layer)
            indicator.render(mode_layer);

        // 5. 【渲染第三层】 顶层悬浮（强制覆盖，手势状态灯绝对可见）
        if (overlay_layer && !exclusive_layer)
        {
            overlay_layer->update(leds, WS2812_LED_COUNT);
            if (overlay_layer->finished())
            {
                delete overlay_layer;
                overlay_layer = nullptr;
            }
        }

        if (exclusive_layer) {
            pov_output.render(exclusive_layer);
        }
        FastLED.show();
        // Mark completion only after the last rendered frame was submitted.
        if (exclusive_layer && exclusive_layer->finished())
            pov_output.release(exclusive_layer,"completed",rt::Ok);
        if (fx_layer && fx_layer->finished())
            fx.release(fx_layer,"completed",rt::Ok);

        // 7. 绝对延时锁定帧率
        vTaskDelayUntil(&xLastWakeTime, xFrequency);
    }
}

// ==================== HAL 层开放接口实现 ====================

void HAL::ws2812_init(void)
{
    // 默认先关闭灯带电源
    pinMode(PIN_WS2812_EN, INPUT);
    // 初始化 FastLED 物理外设
    FastLED.addLeds<WS2812, PIN_WS2812, GRB>(leds, WS2812_LED_COUNT);
    FastLED.setBrightness(255); // 默认全亮，交由动画层自己调节亮度
    FastLED.clear();

    // 创建命令通信队列 (深度为8，防突发堆积)
    layer_queue = xQueueCreate(16, sizeof(layer_cmd_t));
    if (layer_queue == NULL)
        return;

    // 创建渲染核心任务
    xTaskCreatePinnedToCore(
        ws2812_task,
        "WS2812_Engine_Task",
        4096,
        NULL,
        4,
        &ws2812_task_handle,
        1);
}

// 停止引擎并清理内存
void HAL::ws2812_stop(void)
{
    if (ws2812_task_handle != NULL)
    {
        vTaskDelete(ws2812_task_handle);
        ws2812_task_handle = NULL;
    }

    // 清理三大图层残余内存
    if (bg_layer)
    {
        delete bg_layer;
        bg_layer = nullptr;
    }
    if (fx_layer)
    {
        delete fx_layer;
        fx_layer = nullptr;
    }
    if (overlay_layer)
    {
        delete overlay_layer;
        overlay_layer = nullptr;
    }
    delete exclusive_layer;
    exclusive_layer = nullptr;
    delete illumination_layer;
    illumination_layer = nullptr;
    delete mode_layer;
    mode_layer = nullptr;

    if (layer_queue)
    {
        layer_cmd_t pending;
        while (xQueueReceive(layer_queue, &pending, 0) == pdTRUE) delete pending.anim_ptr;
        vQueueDelete(layer_queue);
        layer_queue = NULL;
    }

    FastLED.clear();

    // 关闭灯带电源
    pinMode(PIN_WS2812_EN, INPUT);
}

// ----------------- 图层异步推送 API -----------------

static bool submit_layer(layer_cmd_type_t type, AnimationBase *anim, rt::Trace trace=rt::current()) {
    layer_cmd_t cmd = {type,anim,trace};
    if (layer_queue && xQueueSend(layer_queue,&cmd,0) == pdTRUE) return true;
    rt::log("light","queue_failed",cmd.trace,rt::Error,type);
    delete anim;
    return false;
}
bool HAL::ws2812_set_background(AnimationBase *a) { return submit_layer(CMD_SET_BG,a); }
bool HAL::ws2812_start_fx(AnimationBase *a) { return submit_layer(CMD_START_FX,a); }
bool HAL::ws2812_set_overlay(AnimationBase *a) { return submit_layer(CMD_SET_OVERLAY,a); }
bool HAL::ws2812_start_exclusive(AnimationBase *a) { return submit_layer(CMD_SET_EXCLUSIVE,a); }
bool HAL::ws2812_set_illumination(AnimationBase *a) { return submit_layer(CMD_SET_ILLUMINATION,a); }
bool HAL::ws2812_set_mode_indicator(AnimationBase *a) { return submit_layer(CMD_SET_MODE,a); }
bool HAL::ws2812_button_fx(AnimationBase *a) {
    rt::Trace t;
    t.source="button";
    t.light="button_feedback";
    return submit_layer(CMD_START_FX,a,t);
}
