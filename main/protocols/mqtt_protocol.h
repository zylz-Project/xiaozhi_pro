#ifndef MQTT_PROTOCOL_H
#define MQTT_PROTOCOL_H

#include <esp_timer.h>
#include <cJSON.h>
#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>
#include <mqtt.h>
#include <psa/crypto.h>
#include <udp.h>
#include "protocol.h"

#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>

#define MQTT_PING_INTERVAL_SECONDS 90
#define MQTT_RECONNECT_INTERVAL_MS 60000
#define MQTT_DEFERRED_RETRY_MS 5000

#define MQTT_PROTOCOL_SERVER_HELLO_EVENT (1 << 0)
#define MQTT_PROTOCOL_DISCONNECTED_EVENT (1 << 1)

class MqttProtocol : public Protocol, public std::enable_shared_from_this<MqttProtocol> {
public:
    MqttProtocol();
    ~MqttProtocol();

    bool Start() override;
    bool IsReady() const override { return mqtt_connected_.load(); }
    void OnNetworkLost() override;
    void OnNetworkReady() override;
    bool DeferUntilReconnectFinishes(std::function<void()> resume) override;
    bool SendAudio(std::unique_ptr<AudioStreamPacket> packet) override;
    bool OpenAudioChannel() override;
    void CloseAudioChannel(bool send_goodbye = true) override;
    void CloseTransport() override;
    bool IsAudioChannelOpened() const override;

private:
    // Alive flag for safe scheduled callbacks - set to false in destructor
    std::shared_ptr<std::atomic<bool>> alive_ = std::make_shared<std::atomic<bool>>(true);

    EventGroupHandle_t event_group_handle_;

    std::string publish_topic_;

    mutable std::mutex channel_mutex_;
    std::mutex channel_open_mutex_;
    std::mutex crypto_mutex_;
    std::mutex mqtt_mutex_;
    std::atomic<bool> suspend_queued_{false};
    std::atomic<bool> mqtt_connected_{false};
    bool reconnect_running_ = false;  // Application task only.
    std::function<void()> reconnect_completion_;
    std::atomic<uint32_t> link_generation_{0};
    uint32_t mqtt_link_generation_ = 0;     // Protected by mqtt_mutex_.
    bool mqtt_transport_cellular_ = false;  // Protected by mqtt_mutex_.
    std::unique_ptr<Mqtt> mqtt_;
    // A sender keeps the transport alive while sending without the channel lock.
    std::shared_ptr<Udp> udp_;
    psa_key_id_t aes_key_id_ = PSA_KEY_ID_NULL;
    std::string aes_nonce_;
    std::string udp_server_;
    int udp_port_;
    uint32_t local_sequence_;
    uint32_t remote_sequence_;
    esp_timer_handle_t reconnect_timer_;

    bool StartMqttClient(bool report_error = false);
    void StartReconnectTask();
    bool IsMqttConnectedLocked();
    void DiscardStaleAudioChannel();
    void ScheduleCellularRecheck();
    void SuspendUnavailableMqtt();
    void ParseServerHello(const cJSON* root);
    bool DecodeHexString(const std::string& hex_string, std::string& decoded);
    bool CryptAesCtr(const uint8_t* input, size_t input_size, const uint8_t* nonce,
                     uint8_t* output);

    bool SendText(const std::string& text) override;
    std::string GetHelloMessage();
};

#endif  // MQTT_PROTOCOL_H
