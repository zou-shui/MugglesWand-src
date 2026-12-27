#pragma once
#include "GesturePreprocess.h"
#include "GesturePreprocessV3.h"

void inference_init();
void inference_start();
void inference_stop();

// 返回模型实际输出的手势类别数。
int gesture_inference_num_classes();
void gesture_inference_feed_v2(const GestureV2::Frame& frame);
void gesture_inference_reset_v2();
int gesture_inference_v2_state();
int gesture_model_preprocess_version();
const char* gesture_model_preprocess_name();
const char* gesture_model_preprocess_hash();
void gesture_inference_set_enabled(bool enabled);
bool gesture_inference_event_current(uint32_t generation);
void gesture_inference_feed_v3(const GestureV2::Frame& frame);
void gesture_inference_reset_v3();
int gesture_inference_v3_state();
const char* gesture_model_sha256();
const char* gesture_model_bundle_sha256();
const char* gesture_model_kind();
uint32_t gesture_capture_max_motion_ms();
uint32_t gesture_inference_max_motion_ms();
float gesture_inference_trigger_threshold();
bool gesture_inference_validate_model(const uint8_t *bytes, size_t size, bool &resources);
