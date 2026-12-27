#include "Service/RuntimeLog.h"
#include "gesture_inference.h"
#include "ModelInstall.h"
#include "Service/DualPrint.h"
#include "Service/EventBus.h"
#include "Service/DeviceControl.h"
#include "tensorflow/lite/micro/all_ops_resolver.h"
#include "tensorflow/lite/micro/micro_error_reporter.h"
#include "tensorflow/lite/micro/micro_interpreter.h"
#include "tensorflow/lite/schema/schema_generated.h"
#include "tensorflow/lite/schema/schema_utils.h"
#include <new>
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

int gesture_model_preprocess_version() { return ModelInstall::active() ? 3 : GESTURE_MODEL_PREPROCESS_VERSION; }
const char* gesture_model_preprocess_name() { return ModelInstall::active() ? GestureV3::profileName() : GESTURE_MODEL_PREPROCESS_NAME; }
const char* gesture_model_preprocess_hash() { return ModelInstall::active() ? GestureV3::profileHash() : GESTURE_MODEL_PREPROCESS_HASH; }
const char* gesture_model_sha256() { auto model = ModelInstall::active(); return model ? model->model_sha256 : GESTURE_MODEL_SHA256; }
const char* gesture_model_bundle_sha256() { auto model = ModelInstall::active(); return model ? model->bundle_sha256 : GESTURE_MODEL_BUNDLE_SHA256; }
const char* gesture_model_kind() { return ModelInstall::active() ? "personal" : GESTURE_MODEL_KIND; }
uint32_t gesture_capture_max_motion_ms() { return GESTURE_MAX_MOTION_MS; }
uint32_t gesture_inference_max_motion_ms() {
    if (auto model = ModelInstall::active()) return model->motion_ms;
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
    if (v3_segmenter == nullptr) v3_segmenter = new GestureV3::Segmenter(gesture_inference_max_motion_ms());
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
    class SilentModelReporter : public tflite::ErrorReporter {
        int Report(const char *, va_list) override { return 0; }
    };
    tflite::MicroErrorReporter error_reporter;
    SilentModelReporter personal_reporter;
    tflite::AllOpsResolver resolver;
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

            const auto *active = ModelInstall::active();
            const float *mean = active ? active->mean : kMean;
            const float *stddev = active ? active->stddev : kStd;
            // 准备输入数据（归一化 + 量化）
            for (int i = 0; i < kWindowSize * kNumFeatures; i++)
            {
                int feature_idx = i % kNumFeatures;
                float normalized = (buffer[i] - mean[feature_idx]) / stddev[feature_idx];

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

namespace {
bool valid_io(const TfLiteTensor *in, const TfLiteTensor *out) {
    return in && out && in->dims && out->dims && in->data.int8 && out->data.int8 &&
        in->type == kTfLiteInt8 && out->type == kTfLiteInt8 &&
        in->dims->size == 3 && in->dims->data[0] == 1 &&
        in->dims->data[1] == kWindowSize && in->dims->data[2] == kNumFeatures &&
        out->dims->size == 2 && out->dims->data[0] == 1 && out->dims->data[1] == kNumClasses &&
        in->bytes == kWindowSize * kNumFeatures && out->bytes == kNumClasses &&
        std::isfinite(in->params.scale) && in->params.scale > 0 &&
        std::isfinite(out->params.scale) && out->params.scale > 0 &&
        in->params.zero_point >= -128 && in->params.zero_point <= 127 &&
        out->params.zero_point >= -128 && out->params.zero_point <= 127;
}

bool init_interpreter(tflite::MicroInterpreter &runtime, TfLiteTensor *&in, TfLiteTensor *&out) {
    if (runtime.AllocateTensors() != kTfLiteOk || runtime.inputs_size() != 1 || runtime.outputs_size() != 1)
        return false;
    in = runtime.input(0);
    out = runtime.output(0);
    return valid_io(in, out);
}

bool supported_op(tflite::BuiltinOperator code) {
    switch (code) {
    case tflite::BuiltinOperator_ADD:
    case tflite::BuiltinOperator_CONV_2D:
    case tflite::BuiltinOperator_EXPAND_DIMS:
    case tflite::BuiltinOperator_FULLY_CONNECTED:
    case tflite::BuiltinOperator_MAX_POOL_2D:
    case tflite::BuiltinOperator_MUL:
    case tflite::BuiltinOperator_PACK:
    case tflite::BuiltinOperator_RESHAPE:
    case tflite::BuiltinOperator_SHAPE:
    case tflite::BuiltinOperator_SOFTMAX:
    case tflite::BuiltinOperator_STRIDED_SLICE:
        return true;
    default:
        return false;
    }
}

bool valid_graph(const uint8_t *bytes, size_t size) {
    if (size < 8) return false;
    flatbuffers::Verifier verifier(bytes, size, 32, 2048);
    if (!tflite::VerifyModelBuffer(verifier)) return false;
    const auto *model = tflite::GetModel(bytes);
    const auto *codes = model->operator_codes();
    const auto *buffers = model->buffers();
    const auto *graphs = model->subgraphs();
    if (model->version() != TFLITE_SCHEMA_VERSION || !graphs || graphs->size() != 1 ||
        !buffers || !codes || !codes->size() || codes->size() > 16) return false;

    const auto *graph = graphs->Get(0);
    const auto *tensors = graph->tensors();
    const auto *ops = graph->operators();
    if (!tensors || !ops || !tensors->size() || tensors->size() > 64 ||
        !ops->size() || ops->size() > 32) return false;

    const auto indices_fit = [tensors](const flatbuffers::Vector<int32_t> *indices) {
        if (!indices || indices->size() > 8) return false;
        for (int32_t idx : *indices)
            if (idx < 0 || uint32_t(idx) >= tensors->size()) return false;
        return true;
    };
    if (!indices_fit(graph->inputs()) || !indices_fit(graph->outputs()) ||
        graph->inputs()->size() != 1 || graph->outputs()->size() != 1) return false;

    for (const auto *tensor : *tensors) {
        if ((tensor->type() != tflite::TensorType_INT8 && tensor->type() != tflite::TensorType_INT32) ||
            tensor->is_variable() || tensor->sparsity() || tensor->buffer() >= buffers->size()) return false;
        const auto *shape = tensor->shape();
        if (shape && shape->size() > 4) return false;
        size_t elements = 1;
        if (shape) for (int32_t dim : *shape) {
            if (dim <= 0 || size_t(dim) > 8192 / elements) return false;
            elements *= size_t(dim);
        }
        const auto *data = buffers->Get(tensor->buffer())->data();
        const size_t width = tensor->type() == tflite::TensorType_INT8 ? 1 : 4;
        if (data && data->size() && data->size() != elements * width) return false;
        const auto *quantization = tensor->quantization();
        if (!quantization) continue;
        const auto *scale = quantization->scale();
        const auto *zero = quantization->zero_point();
        if ((scale == nullptr) != (zero == nullptr)) return false;
        if (!scale) continue;
        if (scale->size() != zero->size() || !scale->size()) return false;
        if (scale->size() > 1) {
            const int32_t dim = quantization->quantized_dimension();
            if (!shape || dim < 0 || uint32_t(dim) >= shape->size() ||
                scale->size() != uint32_t(shape->Get(dim))) return false;
        }
        for (float value : *scale)
            if (!std::isfinite(value) || value <= 0) return false;
        for (int64_t value : *zero)
            if (value < -128 || value > 127) return false;
    }
    for (const auto *op : *ops)
        if (op->opcode_index() >= codes->size() ||
            !supported_op(tflite::GetBuiltinCode(codes->Get(op->opcode_index()))) ||
            !indices_fit(op->inputs()) || !indices_fit(op->outputs())) return false;
    return true;
}

bool probe(tflite::MicroInterpreter &runtime, TfLiteTensor *&in, TfLiteTensor *&out) {
    if (!init_interpreter(runtime, in, out)) return false;
    memset(in->data.int8, in->params.zero_point, in->bytes);
    return runtime.Invoke() == kTfLiteOk;
}
}

bool gesture_inference_validate_model(const uint8_t *bytes, size_t size, bool &resources) {
    if (!valid_graph(bytes, size)) return false;
    auto *arena = static_cast<uint8_t *>(heap_caps_aligned_alloc(
        16, kTensorArenaSize, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!arena) { resources = false; return false; }
    bool accepted;
    {
        // Keep validation independent of the live interpreter and its arena.
        SilentModelReporter probe_reporter;
        tflite::MicroInterpreter runtime(tflite::GetModel(bytes), resolver, arena, kTensorArenaSize, &probe_reporter);
        TfLiteTensor *probe_in = nullptr, *probe_out = nullptr;
        accepted = probe(runtime, probe_in, probe_out);
    }
    free(arena);
    return accepted;
}

void inference_init()
{
    initGestureBuffer();
    if (interpreter != nullptr) return;

    ModelInstall::begin();
    tensor_arena = static_cast<uint8_t *>(heap_caps_aligned_alloc(16, kTensorArenaSize, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!tensor_arena)
        tensor_arena = static_cast<uint8_t *>(heap_caps_aligned_alloc(16, kTensorArenaSize, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    if (!tensor_arena) {
        DualSerial.println("[CNN] Tensor arena alloc failed!");
        return;
    }

    ModelInstall::Model stored = {};
    while (ModelInstall::load(stored)) {
        if (valid_graph(stored.bytes, stored.size)) {
            auto *candidate = new (std::nothrow) tflite::MicroInterpreter(
                tflite::GetModel(stored.bytes), resolver, tensor_arena, kTensorArenaSize, &personal_reporter);
            if (candidate && probe(*candidate, input, output)) {
                interpreter = candidate;
                ModelInstall::loaded(true);
                return;
            }
            delete candidate;
            input = output = nullptr;
        }
        ModelInstall::loaded(false);
    }

    const auto *model = tflite::GetModel(gesture_model_tflite);
    if (model->version() != TFLITE_SCHEMA_VERSION ||
        (gesture_model_preprocess_version() != 1 && gesture_model_preprocess_version() != 2 && gesture_model_preprocess_version() != 3) ||
        (gesture_model_preprocess_version() == 2 && strcmp(gesture_model_preprocess_hash(), GestureV2::profileHash())) ||
        (gesture_model_preprocess_version() == 3 && strcmp(gesture_model_preprocess_hash(), GestureV3::profileHash()))) {
        DualSerial.println("[CNN] Built-in model profile mismatch");
        return;
    }

    static tflite::MicroInterpreter builtin(model, resolver, tensor_arena, kTensorArenaSize, &error_reporter);
    if (init_interpreter(builtin, input, output)) interpreter = &builtin;
    else {
        input = output = nullptr;
        DualSerial.println("[CNN] Built-in model allocation or tensor check failed");
    }
}
