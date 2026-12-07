#ifndef WIFI_BOARD_H
#define WIFI_BOARD_H

#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>
#include "board.h"

class WifiBoard : public Board {
protected:
    esp_timer_handle_t connect_timer_ = nullptr;
    bool in_config_mode_ = false;
    NetworkEventCallback network_event_callback_ = nullptr;
    // Config AP SSID and DHCP hostname prefix, used by StartNetwork().
    // Boards may change it in their constructor (defaults to "Xiaozhi").
    std::string wifi_ssid_prefix_ = "Xiaozhi";

    virtual std::string GetBoardJson() override;

    /**
     * Handle network event (called from WiFi manager callbacks)
     * @param event The network event type
     * @param data Additional data (e.g., SSID for Connecting/Connected events)
     */
    void OnNetworkEvent(NetworkEvent event, const std::string& data = "");

    /**
     * Start WiFi connection attempt
     */
    void TryWifiConnect();

    /**
     * Enter WiFi configuration mode
     */
    void StartWifiConfigMode();

    /**
     * WiFi connection timeout callback
     */
    static void OnWifiConnectTimeout(void* arg);

public:
    WifiBoard();
    virtual ~WifiBoard();

    virtual std::string GetBoardType() override;

    /**
     * Start network connection asynchronously
     * This function returns immediately. Network events are notified through the callback set by
     * SetNetworkEventCallback().
     */
    virtual void StartNetwork() override;

    virtual NetworkInterface* GetNetwork() override;
    bool IsNetworkAvailable() const override;
    bool HasSystemNetwork() const override;
#if CONFIG_WZH_DINOSAUR_AT_DIAGNOSTIC
    virtual bool DeferWifiStationStart() const { return false; }
#endif
    virtual void SetNetworkEventCallback(NetworkEventCallback callback) override;
    virtual const char* GetNetworkStateIcon() override;
    virtual void SetPowerSaveLevel(PowerSaveLevel level) override;
    virtual AudioCodec* GetAudioCodec() override { return nullptr; }
    virtual std::string GetDeviceStatusJson() override;

    /**
     * Enter WiFi configuration mode (thread-safe, can be called from any task)
     */
    void EnterWifiConfigMode();

    /**
     * Check if in WiFi config mode
     */
    bool IsInWifiConfigMode() const;
};

#endif  // WIFI_BOARD_H
