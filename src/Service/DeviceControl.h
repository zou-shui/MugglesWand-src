#pragma once

#include <stddef.h>
#include <stdint.h>

class AsyncWebServer;

// Persistent preferences and temporary ownership are separate. Every IMU mode
// change goes through this module; a session never writes user preferences.
void device_control_init();
void device_control_boot();
bool device_control_recognition_allowed();
bool device_control_recognition_enabled();
bool device_control_debug_enabled();
uint32_t device_control_epoch();
// Cancellation token for accepted asynchronous actions. Entering a mode as
// part of the same function+light binding does not invalidate this token.
uint32_t device_control_action_epoch();

// APP modes: 3=mouse, 4=volume, 5=POV. Mode entry may be rejected while another
// owner, OTA, or an interrupted capture owns the sensor. Exit restores the
// latest saved recognition preference, never an unconditional mux=2.
bool device_control_mode_enter(int8_t mode, void (*activate)() = nullptr);
bool device_control_mode_active(int8_t mode);
bool device_control_mode_execute(int8_t mode, void (*callback)(void *), void *context);
void device_control_mode_exit(int8_t mode);
// Called before switching away from APP modes. The callback must clear APP
// state/lights without requesting another IMU transition.
void device_control_set_mode_cleanup(void (*cleanup)());
void device_control_bindings_changed();

// Results are informational; this call never executes a binding. generation=0
// denotes an explicit manual test, otherwise the inference generation is used.
void device_control_record_result(int gesture, float confidence,
                                  const char *outcome, uint32_t generation = 0);
bool device_control_manual_test_allowed();
bool device_control_configuration_allowed();
// Holds the control lock across durable commit and RAM publication. OTA waits
// for an in-flight commit; once suspended, no new commit callback can run.
bool device_control_configuration_execute(bool (*callback)(void *), void *context);
// Atomic gate + dispatch. The callback may call mode_enter/record_result, but
// must not block on network delivery. Settings cannot interrupt this boundary.
bool device_control_execute(uint32_t generation, void (*callback)(void *), void *context);

// Capture protocol 2 extension. purpose is capture, trial, or view. Session IDs
// are server generated. A clean finish restores the previous base state;
// abort/disconnect latches a runtime pause. Invalid/old IDs have no effect.
bool device_control_session_begin(const char *purpose, const char *owner,
                                  uint64_t &session_id, const char *&error);
bool device_control_session_end(uint64_t session_id, bool normal,
                                const char *reason, const char *&error);
bool device_control_session_current(uint64_t session_id);
bool device_control_session_started(uint64_t session_id);
bool device_control_session_settled(uint64_t session_id);

// HAL acknowledgement. Events carry the returned epoch in param2, so queued
// transitions from an older owner cannot overwrite a newer command.
bool device_control_transition_current(int8_t mode, uint32_t epoch);
void device_control_mode_applied(int8_t mode, uint32_t epoch, bool success);
void device_control_legacy_mode(int8_t mode);
void device_control_suspend(const char *reason);
void device_control_abort(const char *reason);
bool device_control_resume(const char *&error);

// Typed settings update; UINT32_MAX is reserved for explicit local commands.
bool device_control_set_settings(bool recognition, bool debug,
                                 uint32_t expected_revision, const char *&error);
size_t device_control_state_json(char *out, size_t capacity);
size_t device_control_settings_json(char *out, size_t capacity);
void device_control_register_routes(AsyncWebServer &server);
