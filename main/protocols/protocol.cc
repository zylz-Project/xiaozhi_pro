#include "protocol.h"
#include "assets.h"

#include <esp_log.h>
#include <cstdio>
#include <cstring>
#include <memory>
#include <utility>

#define TAG "Protocol"

std::string Protocol::BuildHelloMessage(const char* transport, int version, int frame_duration) {
    const auto capability = Assets::GetInstance().text_font_capability();
#if CONFIG_USE_SERVER_AEC
    constexpr const char* aec = "\"aec\":true,";
#else
    constexpr const char* aec = "";
#endif
    // The transports supply fixed names. A plain audio hello needs only the
    // outgoing string allocation, even while the network tasks are starting.
    char base[224];
    const int used = std::snprintf(
        base, sizeof(base),
        R"({"type":"hello","version":%d,"transport":"%s","features":{%s"mcp":true,"glyph_push":%s},"audio_params":{"format":"opus","sample_rate":16000,"channels":1,"frame_duration":%d}})",
        version, transport, aec, capability.glyph_push ? "true" : "false", frame_duration);
    if (used <= 0 || static_cast<size_t>(used) >= sizeof(base))
        return {};
    if (!capability.glyph_push)
        return std::string(base, used);

    std::unique_ptr<cJSON, decltype(&cJSON_Delete)> font(cJSON_CreateObject(), cJSON_Delete);
    if (!font || !cJSON_AddStringToObject(font.get(), "bundle", capability.bundle.c_str()) ||
        !cJSON_AddStringToObject(font.get(), "charset", capability.charset.c_str()) ||
        !cJSON_AddNumberToObject(font.get(), "size", capability.size) ||
        !cJSON_AddNumberToObject(font.get(), "bpp", capability.bpp))
        return {};
    std::unique_ptr<char, decltype(&cJSON_free)> json(cJSON_PrintUnformatted(font.get()),
                                                      cJSON_free);
    font.reset();
    if (!json)
        return {};
    constexpr char prefix[] = ",\"text_font\":";
    std::string message;
    message.reserve(used + sizeof(prefix) - 1 + std::strlen(json.get()));
    message.append(base, used - 1).append(prefix).append(json.get()).push_back('}');
    return message;
}

void Protocol::OnIncomingJson(std::function<void(const cJSON* root)> callback) {
    on_incoming_json_ = callback;
}

void Protocol::OnIncomingAudio(
    std::function<void(std::unique_ptr<AudioStreamPacket> packet)> callback) {
    on_incoming_audio_ = callback;
}

void Protocol::SetIncomingAudioFilter(std::function<bool()> filter) {
    incoming_audio_filter_ = std::move(filter);
}

bool Protocol::WantsIncomingAudio() const {
    return on_incoming_audio_ && (!incoming_audio_filter_ || incoming_audio_filter_());
}

void Protocol::OnAudioChannelOpened(std::function<void()> callback) {
    on_audio_channel_opened_ = callback;
}

void Protocol::OnAudioChannelClosed(std::function<void()> callback) {
    on_audio_channel_closed_ = callback;
}

void Protocol::OnNetworkError(std::function<void(const std::string& message)> callback) {
    on_network_error_ = callback;
}

void Protocol::OnConnected(std::function<void()> callback) { on_connected_ = callback; }

void Protocol::OnDisconnected(std::function<void()> callback) { on_disconnected_ = callback; }

std::string Protocol::session_id() const {
    std::lock_guard<std::mutex> lock(session_mutex_);
    return session_id_;
}

void Protocol::SetSessionId(std::string id) {
    std::lock_guard<std::mutex> lock(session_mutex_);
    session_id_ = std::move(id);
}

void Protocol::SetError(const std::string& message) {
    error_occurred_ = true;
    if (on_network_error_ != nullptr) {
        on_network_error_(message);
    }
}

void Protocol::SendAbortSpeaking(AbortReason reason) {
    std::string message = "{\"session_id\":\"" + session_id() + "\",\"type\":\"abort\"";
    if (reason == kAbortReasonWakeWordDetected) {
        message += ",\"reason\":\"wake_word_detected\"";
    }
    message += "}";
    SendText(message);
}

void Protocol::SendWakeWordDetected(const std::string& wake_word) { SendListenText(wake_word); }

bool Protocol::SendListenText(const std::string& text) {
    const auto id = session_id();
    auto json = std::unique_ptr<cJSON, decltype(&cJSON_Delete)>(cJSON_CreateObject(), cJSON_Delete);
    if (!json || !cJSON_AddStringToObject(json.get(), "session_id", id.c_str()) ||
        !cJSON_AddStringToObject(json.get(), "type", "listen") ||
        !cJSON_AddStringToObject(json.get(), "state", "detect") ||
        !cJSON_AddStringToObject(json.get(), "text", text.c_str())) {
        return false;
    }
    auto wire = std::unique_ptr<char, decltype(&cJSON_free)>(cJSON_PrintUnformatted(json.get()),
                                                             cJSON_free);
    return wire && SendText(wire.get());
}

void Protocol::SendStartListening(ListeningMode mode) {
    std::string message = "{\"session_id\":\"" + session_id() + "\"";
    message += ",\"type\":\"listen\",\"state\":\"start\"";
    if (mode == kListeningModeRealtime) {
        message += ",\"mode\":\"realtime\"";
    } else if (mode == kListeningModeAutoStop) {
        message += ",\"mode\":\"auto\"";
    } else {
        message += ",\"mode\":\"manual\"";
    }
    message += "}";
    SendText(message);
}

void Protocol::SendStopListening() {
    std::string message =
        "{\"session_id\":\"" + session_id() + "\",\"type\":\"listen\",\"state\":\"stop\"}";
    SendText(message);
}

void Protocol::SendMcpMessage(const std::string& payload) {
    std::string message =
        "{\"session_id\":\"" + session_id() + "\",\"type\":\"mcp\",\"payload\":" + payload + "}";
    SendText(message);
}

size_t Protocol::GetMcpWireOverhead() const {
    static constexpr char kPrefix[] = "{\"session_id\":\"";
    static constexpr char kMiddle[] = "\",\"type\":\"mcp\",\"payload\":";
    std::lock_guard<std::mutex> lock(session_mutex_);
    return sizeof(kPrefix) - 1 + session_id_.size() + sizeof(kMiddle) - 1 + 1;
}

bool Protocol::IsTimeout() const {
    const int kTimeoutSeconds = 120;
    auto now = std::chrono::steady_clock::now();
    auto duration =
        std::chrono::duration_cast<std::chrono::seconds>(now - last_incoming_time_.load());
    bool timeout = duration.count() > kTimeoutSeconds;
    if (timeout) {
        ESP_LOGE(TAG, "Channel timeout %ld seconds", (long)duration.count());
    }
    return timeout;
}
