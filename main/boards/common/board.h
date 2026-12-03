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

struct NetworkTransportSwitchStatus {
    enum class State : uint8_t { kIdle, kPending, kSucceeded, kFailed };

    State state = State::kIdle;
    bool cellular = false;
    uint32_t id = 0;
};

struct FactoryWritePowerStatus {
    int voltage_mv = 0;
    int minimum_mv = 0;
    bool shutting_down = false;

    bool ready() const { return !shutting_down && minimum_mv > 0 && voltage_mv >= minimum_mv; }
};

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
    // Called once after the audio service and its playback tasks start.
    virtual void OnAudioServiceReady() {}
    virtual bool GetTemperature(float& esp32temp);
    virtual Display* GetDisplay();
    virtual Camera* GetCamera();
    virtual bool SupportsLocalInteraction() const { return false; }
    // Optional, non-blocking tutorial feedback using the board's existing library.
    virtual bool TriggerOnboardingFeedback(uint8_t) { return false; }
    virtual bool IsOnboardingFeedbackPending() const { return false; }
    // Optional bundled exit cue; empty keeps the application's default sound.
    virtual std::string_view GetConversationExitSound() const { return {}; }
#if CONFIG_WZH_CONVERSATION_WAIT_SOUND
    virtual const ConversationWaitClips* GetConversationWaitClips() const { return nullptr; }
#endif
    // Optional, bounded lookup for trusted bundled source loudness calibration.
    virtual int16_t GetAudioSourceGainQ8(const uint8_t*, size_t) const { return 0; }
    virtual ExternalTts* GetExternalTts() { return nullptr; }
    virtual VoiceEnrollment* GetVoiceEnrollment() { return nullptr; }
    virtual void SetVoiceEnrollmentRecording(bool) {}
    virtual bool KeepAudioOutputEnabled() const { return false; }
    virtual bool IsAudioMaintenanceActive() { return false; }
    virtual FactoryWritePowerStatus GetFactoryWritePowerStatus() const { return {}; }
    virtual bool IsLocalPlaybackPending() { return false; }
    // Optional notification; implementations must not block the protocol callback.
    virtual void OnConversationChannelOpened() {}
#if CONFIG_USE_VOICE_BARGE_IN
    // Boards may request a longer local speech candidate, in 16 kHz samples.
    virtual size_t GetBargeInMinimumSpeechSamples() const { return 0; }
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
    // Unknown transports retain the existing behavior until they expose link status.
    virtual bool IsNetworkAvailable() const { return true; }
    // Indicates that the selected cloud transport uses a cellular modem.
    virtual bool UsesCellularNetwork() const { return false; }
    // Cached explanation for the selected, offline cellular connection.
    virtual const char* GetCellularOfflineHint() const { return nullptr; }
    // Largest single control message the selected transport can carry.
    // Zero means the transport has no board-specific limit.
    virtual size_t GetProtocolPayloadLimit() const { return 0; }
    // Accept a runtime transport request. Physical link readiness is reported
    // separately by IsNetworkAvailable().
    virtual bool SelectNetworkTransport(bool cellular) { (void)cellular; return false; }
    virtual NetworkTransportSwitchStatus GetNetworkTransportSwitchStatus() const { return {}; }
    // True before boot selection or while the selected transport is changing.
    virtual bool IsNetworkProbing() const { return false; }
    virtual bool CanSwitchNetworkTransport() const { return false; }
    // True when this board detected compatible modem hardware.
    virtual bool HasModemTransport() const { return false; }
    // Request an asynchronous link check after persistent transport failures.
    virtual void RequestNetworkRecheck() {}
    // ESP-IDF socket clients need a real IP interface (not an AT-only modem).
    virtual bool HasSystemNetwork() const { return IsNetworkAvailable(); }
    virtual void StartNetwork() = 0;
    // Persistent-portal hook: called right after the always-on hotspot is up so
    // the developer console can serve the hotspot even without a station link.
    virtual void OnLocalPortalReady() {}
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
