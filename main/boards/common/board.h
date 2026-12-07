#ifndef BOARD_H
#define BOARD_H

#include <http.h>
#include <mqtt.h>
#include <network_interface.h>
#include <udp.h>
#include <web_socket.h>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

#include "assets.h"
#include "backlight.h"
#include "camera.h"
#include "led/led.h"

struct ConversationWaitClips;

/**
 * Network events for unified callback
 */
enum class NetworkEvent {
    Scanning,             // Network is scanning (WiFi scanning, etc.)
    Connecting,           // Network is connecting (data: SSID/network name)
    Connected,            // Network connected successfully (data: SSID/network name)
    Disconnected,         // Network disconnected
    WifiConfigModeEnter,  // Entered WiFi configuration mode
    WifiConfigModeExit,   // Exited WiFi configuration mode
    // Cellular modem specific events
    ModemDetecting,        // Detecting modem (baud rate, module type)
    ModemErrorNoSim,       // No SIM card detected
    ModemErrorRegDenied,   // Network registration denied
    ModemErrorInitFailed,  // Modem initialization failed
    ModemErrorTimeout      // Operation timeout
};

// Power save level enumeration
enum class PowerSaveLevel {
    LOW_POWER,    // Maximum power saving (lowest power consumption)
    BALANCED,     // Medium power saving (balanced)
    PERFORMANCE,  // No power saving (maximum power consumption / full performance)
};

// Network event callback type (event, data)
// data contains additional info like SSID for Connecting/Connected events
using NetworkEventCallback = std::function<void(NetworkEvent event, const std::string& data)>;

#if CONFIG_WZH_FACTORY_BLE
struct FactoryWritePowerStatus {
    int voltage_mv = 0;
    int minimum_mv = 0;
    bool shutting_down = false;

    bool ready() const { return !shutting_down && minimum_mv > 0 && voltage_mv >= minimum_mv; }
};
#endif

void* create_board();
class AudioCodec;
class Display;
class ExternalTts;
class VoiceEnrollment;
class Board {
private:
    Board(const Board&) = delete;             // 禁用拷贝构造函数
    Board& operator=(const Board&) = delete;  // 禁用赋值操作

protected:
    Board();
    std::string GenerateUuid();

    // 软件生成的设备唯一标识
    std::string uuid_;

public:
    static Board& GetInstance() {
        static Board* instance = static_cast<Board*>(create_board());
        return *instance;
    }

    virtual ~Board() = default;
    virtual std::string GetBoardType() = 0;
    virtual std::string GetUuid() { return uuid_; }
    virtual Backlight* GetBacklight() { return nullptr; }
    virtual Led* GetLed();
    virtual AudioCodec* GetAudioCodec() = 0;
    virtual void OnAudioServiceReady() {}
    virtual bool GetTemperature(float& esp32temp);
    virtual Display* GetDisplay();
    virtual Camera* GetCamera();
    virtual bool SupportsLocalInteraction() const { return false; }
    virtual bool TriggerOnboardingFeedback(uint8_t step) {
        (void)step;
        return false;
    }
    virtual bool IsOnboardingFeedbackPending() const { return false; }
    virtual bool IsOnboardingBlockingConversation() const { return false; }
    // A deferred service is configured but connects only when a conversation opens.
    virtual void OnProtocolServiceAvailable(bool connected) { (void)connected; }
    virtual void OnProtocolServiceUnavailable() {}
    // Optional bundled exit cue; empty keeps the application's default sound.
    virtual std::string_view GetConversationExitSound() const { return {}; }
#if CONFIG_WZH_CONVERSATION_WAIT_SOUND
    virtual const ConversationWaitClips* GetConversationWaitClips() const { return nullptr; }
#endif
    virtual void OnConversationChannelOpened() {}
    // Optional, bounded lookup for trusted bundled source loudness calibration.
    virtual int16_t GetAudioSourceGainQ8(const uint8_t*, size_t) const { return 0; }
    virtual ExternalTts* GetExternalTts() { return nullptr; }
    virtual VoiceEnrollment* GetVoiceEnrollment() { return nullptr; }
    virtual void SetVoiceEnrollmentRecording(bool) {}
    virtual bool KeepAudioOutputEnabled() const { return false; }
#if CONFIG_WZH_FACTORY_BLE
    virtual FactoryWritePowerStatus GetFactoryWritePowerStatus() const { return {}; }
#endif
    virtual bool IsAudioMaintenanceActive() { return false; }
    virtual bool IsLocalPlaybackPending() const { return false; }
#if CONFIG_USE_VOICE_BARGE_IN
    // Boards may request a longer local speech candidate, in 16 kHz samples.
    virtual size_t GetBargeInMinimumSpeechSamples() const { return 0; }
    virtual size_t GetBargeInSpeechGapSamples() const {
#if CONFIG_WZH_DIALOGUE_PARITY
        return 2880;
#else
        return 1920;
#endif
    }
#endif
#if CONFIG_BOARD_TYPE_WZH_DINOSAUR
    // Diagnostic only: commanded movement is not physical position feedback.
    virtual bool GetBargeInServoDiagnostics(bool& powered, int64_t& last_command_us) const {
        powered = false;
        last_command_us = 0;
        return false;
    }
#endif
    // Return true when the board consumes a recognized phrase locally.
    virtual bool HandleLocalVoiceCommand(const std::string&) { return false; }
    virtual NetworkInterface* GetNetwork() = 0;
    virtual bool IsNetworkAvailable() const { return true; }
    virtual bool UsesCellularNetwork() const { return false; }
    virtual size_t GetProtocolPayloadLimit() const { return 0; }
    virtual bool HasSystemNetwork() const { return IsNetworkAvailable(); }
    virtual bool IsNetworkProbing() const { return false; }
    virtual const char* GetCellularOfflineHint() const { return nullptr; }
    virtual void RequestNetworkRecheck() {}
    virtual bool HasCellularModem() const { return false; }
    virtual bool HasSavedCellularNetwork() const { return false; }
    // BLE provisioning runs these hooks off the application task.
    virtual const char* ConnectCellularNetwork() { return "设备未检测到 4G 模块"; }
    virtual bool BeginWifiNetworkTrial() { return true; }
    virtual bool FinishWifiNetworkTrial(bool) { return true; }
    virtual bool ClearNetworkPreference() { return true; }
    virtual void StartNetwork() = 0;
    // Called after the network driver is initialized and the station is
    // started. Boards use it to bring up services that need the Wi-Fi stack
    // (SoftAP console, BLE transport) without racing StartStation().
    virtual void OnNetworkStackReady() {}
    // Called on the application task after initial network activation finishes.
    virtual void OnActivationDone() {}
    // Network deadlines continue to run while the device is interacting.
    virtual void OnNetworkTick() {}
    // Periodic idle maintenance after a network connection is available.
    virtual void OnNetworkIdleTick() {}
    virtual void SetNetworkEventCallback(NetworkEventCallback callback) { (void)callback; }
    virtual const char* GetNetworkStateIcon() = 0;
    virtual bool GetBatteryLevel(int& level, bool& charging, bool& discharging);
    virtual std::string GetSystemInfoJson();
    virtual void SetPowerSaveLevel(PowerSaveLevel level) = 0;
    virtual std::string GetBoardJson() = 0;
    virtual std::string GetDeviceStatusJson() = 0;
};

#define DECLARE_BOARD(BOARD_CLASS_NAME) \
    void* create_board() { return new BOARD_CLASS_NAME(); }

#endif  // BOARD_H
