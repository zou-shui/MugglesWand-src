#include "ImuStream.h"
#include "RuntimeLog.h"
#include "DeviceControl.h"
#include "DeviceIdentity.h"
#include "APP/APP_POV.h"
#include "Model/gesture_inference.h"
#include "Service/DualPrint.h"
#include "Service/EventBus.h"
#include <Arduino.h>
#include <ArduinoJson.h>
#include <esp_system.h>
#include <lwip/sockets.h>
#include <fcntl.h>
#include <errno.h>
#include <math.h>
#include <string.h>
#include <unistd.h>

namespace
{
constexpr uint16_t kPort = 8081;
constexpr size_t kLineBytes = 512;
constexpr uint32_t kLeaseMs = 10000;
struct Entry { uint64_t stream_id; GestureV2::Frame frame; };
QueueHandle_t samples = nullptr;
TaskHandle_t worker = nullptr;
portMUX_TYPE state_lock = portMUX_INITIALIZER_UNLOCKED;
struct Shared
{
    bool server = false, owner = false, pending = false, active = false, stop_needed = false;
    uint32_t epoch = 0, mode_epoch = 0, stop_epoch = 0, request_id = 0, dropped = 0;
    uint64_t stream_id = 0;
    int8_t mode = -1;
} shared;

Shared snapshot()
{
    portENTER_CRITICAL(&state_lock);
    Shared value = shared;
    portEXIT_CRITICAL(&state_lock);
    return value;
}

void end_lease(bool owner_lost)
{
    uint64_t session = 0;
    portENTER_CRITICAL(&state_lock);
    if (shared.active || shared.pending)
        session = shared.stream_id;
    shared.active = shared.pending = false;
    if (owner_lost)
        shared.owner = false;
    portEXIT_CRITICAL(&state_lock);
    if (session) {
        const char *error = nullptr;
        device_control_session_end(session, false, "capture_connection_lost", error);
    }
}

enum Kind { HELLO, STARTED, STOPPED, PONG, ERROR, FINISHED, ABORTED };
enum Error { BAD_COMMAND, BUSY, IMU_UNAVAILABLE, STALE_SESSION };
struct Reply { Kind kind; uint32_t id; uint64_t stream_id; Error error; };

size_t render_reply(const Reply &reply, char *out, size_t capacity)
{
    int n = 0;
    if (reply.kind == HELLO)
        return imu_stream_capabilities_json(out, capacity, true);
    if (reply.kind == ERROR)
    {
        const char *code = reply.error == BUSY ? "busy" : reply.error == IMU_UNAVAILABLE ? "imu_unavailable" : reply.error == STALE_SESSION ? "stale_session" : "bad_command";
        n = snprintf(out, capacity, "{\"type\":\"error\",\"id\":%lu,\"code\":\"%s\",\"message\":\"%s\"}\n", (unsigned long)reply.id, code, code);
    }
    else if (reply.kind == STARTED)
        n = snprintf(out, capacity, "{\"type\":\"started\",\"id\":%lu,\"stream_id\":\"%016llx\",\"session_id\":\"%016llx\"}\n", (unsigned long)reply.id, (unsigned long long)reply.stream_id, (unsigned long long)reply.stream_id);
    else if (reply.kind == FINISHED || reply.kind == ABORTED) {
        char state_json[1536]; JsonDocument status;
        if (device_control_state_json(state_json, sizeof(state_json))) deserializeJson(status, state_json);
        n = snprintf(out, capacity, "{\"type\":\"%s\",\"id\":%lu,\"session_id\":\"%016llx\",\"actual_mode\":\"%s\",\"recognition_enabled\":%s,\"resume_required\":%s}\n",
            reply.kind == FINISHED ? "finished" : "aborted", (unsigned long)reply.id,
            (unsigned long long)reply.stream_id, status["actual_mode"] | "stopped",
            (status["recognition_enabled"] | false) ? "true" : "false",
            (status["resume_required"] | false) ? "true" : "false");
    }
    else
        n = snprintf(out, capacity, "{\"type\":\"%s\",\"id\":%lu}\n", reply.kind == PONG ? "pong" : "stopped", (unsigned long)reply.id);
    return n > 0 && static_cast<size_t>(n) < capacity ? static_cast<size_t>(n) : 0;
}

// This task is the sole owner of every socket descriptor and every transmitted
// byte. No AsyncTCP callback can close/free a client while this task sends.
void stream_task(void *)
{
    int listener = -1, client = -1, rejected = -1;
    uint32_t seen_epoch = 0, last_rx = 0;
    uint32_t waiting_id = 0, stop_id = 0;
    uint64_t announced = 0;
    bool waiting_start = false, waiting_stop = false;
    Kind stop_kind = STOPPED;
    uint64_t stopping_session = 0;
    char input[kLineBytes], output[kLineBytes];
    size_t input_size = 0, output_size = 0, output_offset = 0;
    size_t rejected_offset = 0;
    uint32_t rejected_since = 0;
    const char busy_reply[] = "{\"type\":\"error\",\"code\":\"busy\",\"message\":\"busy\"}\n";
    Reply replies[8];
    size_t reply_read = 0, reply_count = 0;

    auto enqueue = [&](Kind kind, uint32_t id = 0, uint64_t sid = 0, Error error = BAD_COMMAND) {
        if (reply_count == 8)
            return false;
        replies[(reply_read + reply_count++) % 8] = Reply{kind, id, sid, error};
        return true;
    };
    auto close_client = [&]() {
        if (client >= 0)
        {
            shutdown(client, SHUT_RDWR);
            close(client);
            client = -1;
        }
        end_lease(true);
        input_size = output_size = output_offset = 0;
        reply_read = reply_count = 0;
        announced = 0;
        waiting_start = waiting_stop = false;
        xQueueReset(samples);
    };

    while (true)
    {
        Shared state = snapshot();
        if (!state.server || state.epoch != seen_epoch)
        {
            close_client();
            if (rejected >= 0) { close(rejected); rejected = -1; }
            seen_epoch = state.epoch;
        }
        if (!state.server && listener >= 0)
        {
            close(listener);
            listener = -1;
        }
        if (state.server && listener < 0)
        {
            listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            if (listener >= 0)
            {
                int yes = 1;
                setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
                if (fcntl(listener, F_SETFL, O_NONBLOCK) < 0)
                {
                    close(listener);
                    listener = -1;
                    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(50));
                    continue;
                }
                sockaddr_in address = {};
                address.sin_family = AF_INET;
                address.sin_addr.s_addr = htonl(INADDR_ANY);
                address.sin_port = htons(kPort);
                if (bind(listener, reinterpret_cast<sockaddr *>(&address), sizeof(address)) < 0 || listen(listener, 1) < 0)
                {
                    close(listener);
                    listener = -1;
                }
            }
        }
        if (listener >= 0)
        {
            int incoming = accept(listener, nullptr, nullptr);
            if (incoming >= 0)
            {
                if (fcntl(incoming, F_SETFL, O_NONBLOCK) < 0)
                {
                    close(incoming);
                    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(5));
                    continue;
                }
                if (client >= 0 || snapshot().stop_needed)
                {
                    // Busy connections never become sample producers or owners.
                    // Even this short error may be partially accepted by TCP.
                    if (rejected >= 0)
                        close(incoming);
                    else
                    {
                        rejected = incoming;
                        rejected_offset = 0;
                        rejected_since = millis();
                    }
                }
                else
                {
                    client = incoming;
                    last_rx = millis();
                    portENTER_CRITICAL(&state_lock);
                    shared.owner = true;
                    portEXIT_CRITICAL(&state_lock);
                    enqueue(HELLO);
                }
            }
        }
        if (rejected >= 0)
        {
            int sent = send(rejected, busy_reply + rejected_offset,
                            sizeof(busy_reply) - 1 - rejected_offset, 0);
            if (sent > 0) rejected_offset += static_cast<size_t>(sent);
            if (rejected_offset == sizeof(busy_reply) - 1 || millis() - rejected_since > 500 ||
                (sent < 0 && errno != EAGAIN && errno != EWOULDBLOCK))
            {
                close(rejected);
                rejected = -1;
            }
        }
        if (client >= 0)
        {
            char chunk[256];
            int received = recv(client, chunk, sizeof(chunk), 0);
            if (received == 0 || (received < 0 && errno != EAGAIN && errno != EWOULDBLOCK))
                close_client();
            else if (received > 0)
            {
                for (int i = 0; i < received && client >= 0; ++i)
                {
                    char c = chunk[i];
                    if (c == '\r')
                        continue;
                    if (c != '\n')
                    {
                        if (input_size >= sizeof(input) - 1)
                            close_client();
                        else
                            input[input_size++] = c;
                        continue;
                    }
                    input[input_size] = '\0';
                    JsonDocument document;
                    bool valid = !deserializeJson(document, input, input_size) && document.is<JsonObject>();
                    input_size = 0;
                    const char *type = valid ? document["type"].as<const char *>() : nullptr;
                    uint32_t id = document["id"].is<uint32_t>() ? document["id"].as<uint32_t>() : 0;
                    if (!type || (!document["protocol"].isNull() && document["protocol"].as<int>() != 2))
                    {
                        if (!enqueue(ERROR, id)) close_client();
                        continue;
                    }
                    last_rx = millis();
                    if (!strcmp(type, "ping"))
                    {
                        if (!enqueue(PONG, id)) close_client();
                    }
                    else if (!strcmp(type, "start"))
                    {
                        Shared current = snapshot();
                        if (current.active || current.pending || waiting_stop)
                        {
                            if (!enqueue(ERROR, id, 0, BUSY)) close_client();
                            continue;
                        }
                        xQueueReset(samples);
                        uint64_t sid = (static_cast<uint64_t>(esp_random()) << 32) | esp_random();
                        if (!sid) sid = 1;
                        portENTER_CRITICAL(&state_lock);
                        shared.pending = true;
                        shared.stream_id = sid;
                        shared.request_id = id;
                        shared.dropped = 0;
                        portEXIT_CRITICAL(&state_lock);
                        waiting_start = true;
                        waiting_id = id;
                        const char *purpose = document["purpose"].isNull() ? "capture" : document["purpose"].as<const char *>();
                        const char *owner = document["owner"].isNull() ? "legacy-client" : document["owner"].as<const char *>();
                        const char *error = nullptr;
                        if (!device_control_session_begin(purpose, owner, sid, error))
                        {
                            // No IMU command was delivered; leave its previous
                            // mode intact instead of sending an unrelated stop.
                            portENTER_CRITICAL(&state_lock);
                            shared.pending = false;
                            portEXIT_CRITICAL(&state_lock);
                            waiting_start = false;
                            enqueue(ERROR, id, 0, error && !strcmp(error,"busy") ? BUSY :
                                error && !strcmp(error,"imu_unavailable") ? IMU_UNAVAILABLE : BAD_COMMAND);
                        }
                    }
                    else if (!strcmp(type, "stop") || !strcmp(type, "finish") || !strcmp(type, "abort"))
                    {
                        Shared current = snapshot();
                        uint64_t sid = current.stream_id;
                        bool normal = !strcmp(type, "finish");
                        bool legacy = !strcmp(type, "stop");
                        const char *token = document["session_id"].is<const char *>() ? document["session_id"].as<const char *>() : nullptr;
                        char *end = nullptr;
                        uint64_t supplied = token && strlen(token) == 16 ? strtoull(token, &end, 16) : 0;
                        bool valid = legacy || (supplied && end && *end == '\0' && supplied == sid);
                        const char *error = nullptr;
                        if (!valid || !device_control_session_end(sid, normal, normal ? "session_finished" : "session_aborted", error)) {
                            enqueue(ERROR,id,0,STALE_SESSION); continue;
                        }
                        portENTER_CRITICAL(&state_lock);
                        shared.active = shared.pending = false;
                        portEXIT_CRITICAL(&state_lock);
                        waiting_start = false;
                        waiting_stop = true;
                        stop_id = id;
                        stopping_session = sid;
                        stop_kind = legacy ? STOPPED : normal ? FINISHED : ABORTED;
                        xQueueReset(samples);
                    }
                    else if (!enqueue(ERROR, id))
                        close_client();
                }
            }
        }

        state = snapshot();
        if (client >= 0 && millis() - last_rx > kLeaseMs)
            close_client();
        if (client >= 0 && waiting_start && state.active && device_control_session_started(state.stream_id))
        {
            if (!enqueue(STARTED, waiting_id, state.stream_id)) close_client();
            else { announced = state.stream_id; waiting_start = false; }
        }
        else if (client >= 0 && waiting_start && !state.pending && !state.active)
        {
            if (!enqueue(ERROR, waiting_id, 0, IMU_UNAVAILABLE)) close_client();
            waiting_start = false;
        }
        if (client >= 0 && waiting_stop && device_control_session_settled(stopping_session))
        {
            if (!enqueue(stop_kind, stop_id, stopping_session)) close_client();
            waiting_stop = false;
            announced = 0;
        }
        else if (client >= 0 && announced && !state.active && !waiting_stop)
        {
            if (!enqueue(STOPPED)) close_client();
            announced = 0;
        }

        if (client >= 0 && output_size == 0)
        {
            output_offset = 0;
            if (reply_count)
            {
                output_size = render_reply(replies[reply_read], output, sizeof(output));
                reply_read = (reply_read + 1) % 8;
                --reply_count;
            }
            else if (state.active && announced == state.stream_id)
            {
                Entry entry;
                if (xQueueReceive(samples, &entry, 0) == pdPASS && entry.stream_id == state.stream_id)
                {
                    const auto &f = entry.frame;
                    int n = snprintf(output, sizeof(output), "{\"type\":\"sample\",\"stream_id\":\"%016llx\",\"seq\":%lu,\"t_us\":%llu,\"gx\":%.9g,\"gz\":%.9g,\"dropped\":%lu,\"flags\":%lu}\n", (unsigned long long)entry.stream_id, (unsigned long)f.seq, (unsigned long long)f.t_us, (double)f.gx, (double)f.gz, (unsigned long)f.dropped, (unsigned long)f.flags);
                    if (n <= 0 || static_cast<size_t>(n) >= sizeof(output)) close_client();
                    else output_size = static_cast<size_t>(n);
                }
            }
        }
        if (client >= 0 && output_size)
        {
            int sent = send(client, output + output_offset, output_size - output_offset, 0);
            if (sent > 0)
            {
                output_offset += static_cast<size_t>(sent);
                if (output_offset == output_size)
                    output_offset = output_size = 0;
            }
            else if (sent < 0 && errno != EAGAIN && errno != EWOULDBLOCK)
                close_client();
        }
        // Socket calls are nonblocking; the producer never waits for this task.
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(5));
    }
}
} // namespace

size_t imu_stream_capabilities_json(char *buffer, size_t capacity, bool hello)
{
    // TCP keeps its bounded 512-byte envelope. Full model identity belongs to
    // the read-only HTTP response, whose caller supplies a larger buffer.
    int n;
    char device_id[13];
    if (!device_identity_format(ESP.getEfuseMac(), device_id, sizeof(device_id))) return 0;
    if (hello)
        n = snprintf(buffer, capacity, "{\"type\":\"hello\",\"protocol\":2,\"device_control_version\":4,\"network_version\":1,\"session_finish\":true,\"capture_protocol\":2,\"capture_port\":8081,\"sample_hz\":100,\"max_motion_ms\":%lu,\"capture_max_motion_ms\":%lu,\"channels\":[\"gx\",\"gz\"],\"units\":\"rad/s\",\"capture_preprocess\":\"%s\",\"capture_preprocess_hash\":\"%s\",\"model_preprocess\":\"%s\",\"device_id\":\"%s\"}\n",
            (unsigned long)gesture_capture_max_motion_ms(), (unsigned long)gesture_capture_max_motion_ms(),
            GestureV3::profileName(), GestureV3::profileHash(), gesture_model_preprocess_name(), device_id);
    else
        n = snprintf(buffer, capacity, "{\"type\":\"capabilities\",\"runtime_version\":1,\"firmware\":\"4.4\",\"management_version\":1,\"model_install_version\":1,\"protocol\":2,\"device_control_version\":4,\"network_version\":1,\"session_finish\":true,\"capture_protocol\":2,\"capture_port\":8081,\"sample_hz\":100,\"max_motion_ms\":%lu,\"capture_max_motion_ms\":%lu,\"inference_max_motion_ms\":%lu,\"trigger_threshold\":%.6g,\"channels\":[\"gx\",\"gz\"],\"units\":\"rad/s\",\"supported_preprocess\":[\"legacy100-v1\",\"resample100-v2\",\"smooth100-v3\"],\"capture_preprocess\":\"%s\",\"capture_preprocess_hash\":\"%s\",\"model_preprocess\":\"%s\",\"model_preprocess_hash\":\"%s\",\"model_sha256\":\"%s\",\"model_bundle_sha256\":\"%s\",\"model_kind\":\"%s\",\"pov_library_sha256\":\"%s\",\"device_id\":\"%s\"}\n",
            (unsigned long)gesture_capture_max_motion_ms(), (unsigned long)gesture_capture_max_motion_ms(),
            (unsigned long)gesture_inference_max_motion_ms(), (double)gesture_inference_trigger_threshold(),
            GestureV3::profileName(), GestureV3::profileHash(), gesture_model_preprocess_name(),
            gesture_model_preprocess_hash(), gesture_model_sha256(), gesture_model_bundle_sha256(), gesture_model_kind(), APP_POV_library_hash(), device_id);
    return n > 0 && static_cast<size_t>(n) < capacity ? static_cast<size_t>(n) : 0;
}

void imu_stream_server_start()
{
    if (!samples)
        samples = xQueueCreate(128, sizeof(Entry));
    if (!samples)
        return;
    if (!worker && xTaskCreatePinnedToCore(stream_task, "IMU_Stream", 6144, nullptr, 2, &worker, 0) != pdPASS)
        return;
    portENTER_CRITICAL(&state_lock);
    shared.server = true;
    portEXIT_CRITICAL(&state_lock);
    xTaskNotifyGive(worker);
}

void imu_stream_server_stop()
{
    end_lease(true);
    portENTER_CRITICAL(&state_lock);
    shared.server = false;
    ++shared.epoch;
    portEXIT_CRITICAL(&state_lock);
    if (worker) xTaskNotifyGive(worker);
}

void imu_stream_disconnect()
{
    end_lease(true);
    portENTER_CRITICAL(&state_lock);
    ++shared.epoch;
    portEXIT_CRITICAL(&state_lock);
    if (worker) xTaskNotifyGive(worker);
}

bool imu_stream_on_mode_changed(int8_t mode)
{
    portENTER_CRITICAL(&state_lock);
    bool allowed = mode != 6 || (shared.server && shared.owner && shared.pending && !shared.stop_needed);
    shared.mode = mode;
    ++shared.mode_epoch;
    if (mode == 6 && allowed)
    {
        shared.pending = false;
        shared.active = true;
    }
    else
    {
        shared.pending = shared.active = false;
        if (mode == -1) shared.stop_needed = false;
    }
    portEXIT_CRITICAL(&state_lock);
    if (worker) xTaskNotifyGive(worker);
    return allowed;
}

void imu_stream_publish(const GestureV2::Frame &frame)
{
    if (!samples || !isfinite(frame.gx) || !isfinite(frame.gz))
        return;
    Shared state = snapshot();
    if (!state.active)
        return;
    Entry entry{state.stream_id, frame};
    entry.frame.dropped = state.dropped;
    if (xQueueSend(samples, &entry, 0) != pdPASS)
    {
        portENTER_CRITICAL(&state_lock);
        if (shared.stream_id == state.stream_id) ++shared.dropped;
        portEXIT_CRITICAL(&state_lock);
        rt::log("imu","queue_failed",{},rt::Error);
    }
    else if (worker)
        xTaskNotifyGive(worker);
}
