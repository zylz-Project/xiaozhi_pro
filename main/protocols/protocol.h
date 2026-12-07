#ifndef PROTOCOL_H
#define PROTOCOL_H

#include <cJSON.h>
#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "opus_stream_metadata.h"

struct AudioStreamPacket {
    int sample_rate = 0;
    int frame_duration = 0;
    uint32_t timestamp = 0;
    std::vector<uint8_t> payload;
    OpusStreamMetadata stream;  // Local-only; default network packets are unchanged.
    // Number of downlink packets missing immediately before this one. Only the
    // RTP-style UDP transport can know this; other transports leave it 0.
    uint8_t missing_before = 0;
};

struct BinaryProtocol2 {
    uint16_t version;
    uint16_t type;          // Message type (0: OPUS, 1: JSON)
    uint32_t reserved;      // Reserved for future use
    uint32_t timestamp;     // Timestamp in milliseconds (used for server-side AEC)
    uint32_t payload_size;  // Payload size in bytes
    uint8_t payload[];      // Payload data
} __attribute__((packed));

struct BinaryProtocol3 {
    uint8_t type;
    uint8_t reserved;
    uint16_t payload_size;
    uint8_t payload[];
} __attribute__((packed));

enum AbortReason { kAbortReasonNone, kAbortReasonWakeWordDetected };

enum ListeningMode {
    kListeningModeAutoStop,
    kListeningModeManualStop,
    kListeningModeRealtime  // 需要 AEC 支持
};

class Protocol {
public:
    virtual ~Protocol() = default;

    inline int server_sample_rate() const { return server_sample_rate_; }
    inline int server_frame_duration() const { return server_frame_duration_; }
    std::string session_id() const;

    void OnIncomingAudio(std::function<void(std::unique_ptr<AudioStreamPacket> packet)> callback);
    void SetIncomingAudioFilter(std::function<bool()> filter);
    void OnIncomingJson(std::function<void(const cJSON* root)> callback);
    void OnAudioChannelOpened(std::function<void()> callback);
    void OnAudioChannelClosed(std::function<void()> callback);
    void OnNetworkError(std::function<void(const std::string& message)> callback);
    void OnConnected(std::function<void()> callback);
    void OnDisconnected(std::function<void()> callback);

    virtual bool Start() = 0;
    // Protocols with a persistent control connection can lose it after Start().
    virtual bool IsReady() const { return true; }
    virtual void OnNetworkLost() {}
    virtual void OnNetworkReady() {}
    // Called on the application task. Returns true when the continuation was queued.
    virtual bool DeferUntilReconnectFinishes(std::function<void()>) { return false; }
    virtual bool OpenAudioChannel() = 0;
    virtual void CloseAudioChannel(bool send_goodbye = true) = 0;
    // Close connections before replacing this protocol on a transport switch.
    virtual void CloseTransport() { CloseAudioChannel(false); }
    virtual bool IsAudioChannelOpened() const = 0;
    virtual bool SendAudio(std::unique_ptr<AudioStreamPacket> packet) = 0;
    virtual void SendWakeWordDetected(const std::string& wake_word);
    bool SendListenText(const std::string& text);
    virtual void SendStartListening(ListeningMode mode);
    virtual void SendStopListening();
    virtual void SendAbortSpeaking(AbortReason reason);
    virtual void SendMcpMessage(const std::string& message);
    // Bytes added by SendMcpMessage() around the JSON-RPC payload. MCP pages
    // use this to keep the final modem write inside its payload limit.
    size_t GetMcpWireOverhead() const;

protected:
    bool WantsIncomingAudio() const;
    std::function<void(const cJSON* root)> on_incoming_json_;
    std::function<void(std::unique_ptr<AudioStreamPacket> packet)> on_incoming_audio_;
    std::function<bool()> incoming_audio_filter_;
    std::function<void()> on_audio_channel_opened_;
    std::function<void()> on_audio_channel_closed_;
    std::function<void(const std::string& message)> on_network_error_;
    std::function<void()> on_connected_;
    std::function<void()> on_disconnected_;

    int server_sample_rate_ = 24000;
    int server_frame_duration_ = 60;
    std::atomic<bool> error_occurred_{false};
    std::atomic<std::chrono::steady_clock::time_point> last_incoming_time_{};

    virtual bool SendText(const std::string& text) = 0;
    virtual void SetError(const std::string& message);
    virtual bool IsTimeout() const;
    void SetSessionId(std::string id);
    static std::string BuildHelloMessage(const char* transport, int version, int frame_duration);

private:
    mutable std::mutex session_mutex_;
    std::string session_id_;
};

#endif  // PROTOCOL_H
