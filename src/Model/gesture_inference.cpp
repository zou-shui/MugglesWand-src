#include "Service/RuntimeLog.h"
#include "gesture_inference.h"
#include "Service/DualPrint.h"
#include "Service/EventBus.h"
#include "Service/DeviceControl.h"
#include "tensorflow/lite/micro/all_ops_resolver.h"
#include "tensorflow/lite/micro/micro_error_reporter.h"
#include "tensorflow/lite/micro/micro_interpreter.h"
#include "tensorflow/lite/schema/schema_generated.h"
#include "gesture_buffer.h"
#include "gesture_model.h" // 你的模型头文件
#include "gesture_model_profile.h"
#include "gesture_runtime_policy.h"
#include "Service/AP.h"
#include <esp_heap_caps.h>
#include <cmath>
#include <cstring>

#ifndef GESTURE_MODEL_SHA256
#define GESTURE_MODEL_SHA256 ""
#endif
#ifndef GESTURE_MODEL_BUNDLE_SHA256
#define GESTURE_MODEL_BUNDLE_SHA256 ""
#endif
#ifndef GESTURE_MODEL_KIND
#define GESTURE_MODEL_KIND "unknown"
#endif

constexpr int kNumClasses = 13; // 输出类别数

// 归一化参数（由训练脚本输出，必须与之一致）
constexpr float kMean[2] = {0.05884283f, -0.13447834f};
constexpr float kStd[2] = {1.54697472f, 2.16689735f};

TaskHandle_t inference_task_handle = NULL;

int gesture_model_preprocess_version() { return GESTURE_MODEL_PREPROCESS_VERSION; }
const char* gesture_model_preprocess_name() { return GESTURE_MODEL_PREPROCESS_NAME; }
const char* gesture_model_preprocess_hash() { return GESTURE_MODEL_PREPROCESS_HASH; }
const char* gesture_model_sha256() { return GESTURE_MODEL_SHA256; }
const char* gesture_model_bundle_sha256() { return GESTURE_MODEL_BUNDLE_SHA256; }
const char* gesture_model_kind() { return GESTURE_MODEL_KIND; }
uint32_t gesture_capture_max_motion_ms() { return GESTURE_MAX_MOTION_MS; }
uint32_t gesture_inference_max_motion_ms() {
    return gesture_model_preprocess_version() == 1 ? 1000 :
           gesture_model_preprocess_version() == 2 ? 3000 : GESTURE_MAX_MOTION_MS;
}
float gesture_inference_trigger_threshold() { return 0.6f; }
void gesture_inference_set_enabled(bool enabled) { setGestureBufferEnabled(enabled); }
bool gesture_inference_event_current(uint32_t generation) { return gestureGenerationIsCurrent(generation); }

namespace {
    GestureV2::Segmenter* v2_segmenter = nullptr;
    int v2_state = 0;
    GestureV3::Segmenter* v3_segmenter = nullptr;
    int v3_state = 0;
}

void gesture_inference_reset_v2()
{
    if (v2_segmenter != nullptr) v2_segmenter->reset();
    v2_state = 0;
}

int gesture_inference_v2_state() { return v2_state; }

void gesture_inference_reset_v3()
{
    if (v3_segmenter != nullptr) v3_segmenter->reset();
    v3_state = 0;
}
int gesture_inference_v3_state() { return v3_state; }
void gesture_inference_feed_v3(const GestureV2::Frame& frame)
{
    if (gesture_model_preprocess_version() != 3) return;
    if (v3_segmenter == nullptr) v3_segmenter = new GestureV3::Segmenter(GESTURE_MAX_MOTION_MS);
    GestureV3::Result result = v3_segmenter->feed(frame);
    v3_state = v3_segmenter->state();
    if (result.status == GestureV3::Status::Rejected)
        rt::log("segment",result.reason,rt::segment_trace(),rt::Error);
    if (result.status == GestureV3::Status::Complete)
    {
        v3_state = 4;
        if (!submitGestureWindow(v3_segmenter->prepared().features,rt::segment_id().load()))
            rt::log("segment","queue_failed",rt::segment_trace(),rt::Error);
    }
}

void gesture_inference_feed_v2(const GestureV2::Frame& frame)
{
    if (gesture_model_preprocess_version() != 2) return;
    if (v2_segmenter == nullptr) v2_segmenter = new GestureV2::Segmenter();
    GestureV2::Result result = v2_segmenter->feed(frame);
    v2_state = v2_segmenter->state();
    if (result.status != GestureV2::Status::Complete) return;
    GestureV2::Prepared prepared;
    const char* error = "";
    if (GestureV2::preprocess(result.frames.data(), result.frames.size(), false, prepared, error))
    {
        v2_state = 4;
        if (!submitGestureWindow(prepared.features,rt::segment_id().load()))
            rt::log("segment","queue_failed",rt::segment_trace(),rt::Error);
    }
}

int gesture_inference_num_classes()
{
    return kNumClasses;
}

namespace
{
    tflite::MicroErrorReporter error_reporter;
    const tflite::Model *model = nullptr;
    tflite::MicroInterpreter *interpreter = nullptr;
    TfLiteTensor *input = nullptr;
    TfLiteTensor *output = nullptr;

    // 50KB 张量区放内部 RAM 会挤占 WiFi/Web 的堆，优先使用 PSRAM。
    constexpr int kTensorArenaSize = 50 * 1024;
    uint8_t *tensor_arena = nullptr;
}

void handleGesture(int gesture_id, uint32_t generation, rt::Trace trace)
{
    // 处理手势事件，发布到事件总线
    if (!gestureGenerationIsCurrent(generation) ||
        !EventBus::publish(EVENT_GESTURE_DETECTED,gesture_id,static_cast<int32_t>(generation),trace.id))
        rt::log("binding","blocked",trace,rt::Warn);
}

void inference_task(void *pvParameters)
{
    // 初始化缓冲区
    initGestureBuffer();
    // 注册到缓冲区系统
    if (g_gesture_buffer.mutex == nullptr)
    {
        DualSerial.println("[CNN] Buffer mutex allocation failed");
        inference_task_handle = nullptr;
        vTaskDelete(nullptr);
        return;
    }
    xSemaphoreTake(g_gesture_buffer.mutex, portMAX_DELAY);
    g_gesture_buffer.inference_task = xTaskGetCurrentTaskHandle();
    xSemaphoreGive(g_gesture_buffer.mutex);

    while (1)
    {
        // 等待缓冲区准备好
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);

        float buffer[kWindowSize * kNumFeatures];
        uint32_t generation = 0;

        // 获取缓冲区
        uint32_t trigger = 0;
        while (acquireBuffer(buffer, generation, &trigger))
        {
            int64_t start_time = esp_timer_get_time();

            // 准备输入数据（归一化 + 量化）
            for (int i = 0; i < kWindowSize * kNumFeatures; i++)
            {
                int feature_idx = i % kNumFeatures;
                float normalized = (buffer[i] - kMean[feature_idx]) / kStd[feature_idx];

                // 量化
                int8_t quantized = gesture_model_preprocess_version() >= 2
                    ? GestureV2::quantize(normalized, input->params.scale, input->params.zero_point)
                    : static_cast<int8_t>(normalized / input->params.scale + input->params.zero_point);
                input->data.int8[i] = quantized;
            }

            // 运行推理
            if (interpreter->Invoke() != kTfLiteOk)
            {
                rt::log("model","invoke_failed",{},rt::Error);

                continue;
            }

            // 处理输出
            int8_t max_val = -128;
            int predicted_class = 0;
            float probabilities[kNumClasses]; // 用于存储反量化后的概率值

            for (int i = 0; i < kNumClasses; i++)
            {
                int8_t val = output->data.int8[i];

                // 反量化公式: real_value = (quantized_value - zero_point) * scale
                probabilities[i] = (val - output->params.zero_point) * output->params.scale;

                if (val > max_val)
                {
                    max_val = val;
                    predicted_class = i;
                }
            }

            int64_t end_time = esp_timer_get_time();
            float inference_time = (end_time - start_time) / 1000.0f; // ms
            float max_probability = probabilities[predicted_class];

            device_control_record_result(predicted_class, max_probability,
                max_probability >= gesture_inference_trigger_threshold() ? "recognized" : "below_threshold", generation);

            rt::Trace trace;
            trace.id = trigger ? trigger : rt::next_id();
            trace.source = "model";
            trace.gesture = predicted_class;
            const bool passed = max_probability >= gesture_inference_trigger_threshold();
            rt::log("cnn",passed ? "recognized" : "below_threshold",trace,passed ? rt::Info : rt::Warn,
                    lroundf(max_probability*1000000),lroundf(gesture_inference_trigger_threshold()*1000000),
                    lroundf(inference_time*1000));

            // 如果最大概率超过阈值，则触发手势事件
            if (max_probability >= gesture_inference_trigger_threshold())
            {
                handleGesture(predicted_class, generation,trace);
            }
        }
    }
}

void inference_stop()
{
    gesture_inference_set_enabled(false);
    if (inference_task_handle != NULL)
    {
        if (g_gesture_buffer.mutex != nullptr)
        {
            xSemaphoreTake(g_gesture_buffer.mutex, portMAX_DELAY);
            g_gesture_buffer.inference_task = nullptr;
            g_gesture_buffer.data_ready = false;
            // Delete while holding the mailbox lock, so the task cannot be
            // terminated in acquireBuffer() while it owns that same lock.
            vTaskDelete(inference_task_handle);
            inference_task_handle = NULL;
            xSemaphoreGive(g_gesture_buffer.mutex);
        }
        else
        {
            vTaskDelete(inference_task_handle);
            inference_task_handle = NULL;
        }
    }
}

void inference_start()
{
    if (inference_task_handle != NULL)
    {
        DualSerial.println("[CNN] Task already running");
        return;
    }

    if (interpreter == nullptr || input == nullptr || output == nullptr)
    {
        DualSerial.println("[CNN] Not initialized");
        return;
    }

    xTaskCreatePinnedToCore(
        inference_task,
        "Inference",
        8192,
        NULL,
        1,
        &inference_task_handle,
        1);
}

void inference_init()
{
    // Initialize the mailbox before creating the consumer and IMU tasks.
    initGestureBuffer();
    if (interpreter != nullptr)
    {
        DualSerial.println("[CNN] Already initialized");
        return;
    }
    if ((gesture_model_preprocess_version() != 1 && gesture_model_preprocess_version() != 2 && gesture_model_preprocess_version() != 3) ||
        (gesture_model_preprocess_version() == 2 &&
         strcmp(gesture_model_preprocess_hash(), GestureV2::profileHash()) != 0) ||
        (gesture_model_preprocess_version() == 3 &&
         strcmp(gesture_model_preprocess_hash(), GestureV3::profileHash()) != 0))
    {
        DualSerial.println("[CNN] Model preprocessing profile mismatch");
        return;
    }

    // 初始化TFLite
    model = tflite::GetModel(gesture_model_tflite);
    if (model->version() != TFLITE_SCHEMA_VERSION)
    {
        DualSerial.println("Model version mismatch!");
        return;
    }

    if (tensor_arena == nullptr)
    {
        // TFLite 要求 16 字节对齐；优先 PSRAM，不可用时回退内部 RAM
        tensor_arena = (uint8_t *)heap_caps_aligned_alloc(16, kTensorArenaSize, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        bool in_psram = (tensor_arena != nullptr);
        if (tensor_arena == nullptr)
        {
            tensor_arena = (uint8_t *)heap_caps_aligned_alloc(16, kTensorArenaSize, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        }
        if (tensor_arena == nullptr)
        {
            DualSerial.println("[CNN] Tensor arena alloc failed!");
            return;
        }
        DualSerial.printf("[CNN] Tensor arena %uKB in %s\n",
                          (unsigned)(kTensorArenaSize / 1024), in_psram ? "PSRAM" : "internal");
    }

    static tflite::AllOpsResolver resolver;
    static tflite::MicroInterpreter static_interpreter(
        model, resolver, tensor_arena, kTensorArenaSize, &error_reporter);
    interpreter = &static_interpreter;

    // 分配张量
    if (interpreter->AllocateTensors() != kTfLiteOk)
    {
        DualSerial.println("AllocateTensors failed!");
        return;
    }

    // 获取输入输出张量
    input = interpreter->input(0);
    output = interpreter->output(0);
    if (input->type != kTfLiteInt8 || output->type != kTfLiteInt8 ||
        input->dims->size != 3 || input->dims->data[0] != 1 ||
        input->dims->data[1] != kWindowSize || input->dims->data[2] != kNumFeatures ||
        output->dims->size != 2 || output->dims->data[0] != 1 || output->dims->data[1] != kNumClasses ||
        !std::isfinite(input->params.scale) || input->params.scale <= 0 ||
        !std::isfinite(output->params.scale) || output->params.scale <= 0)
    {
        DualSerial.println("[CNN] Model tensor interface mismatch");
        input = output = nullptr;
    }
}
