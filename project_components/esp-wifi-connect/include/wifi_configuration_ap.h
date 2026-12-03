#ifndef _WIFI_CONFIGURATION_AP_H_
#define _WIFI_CONFIGURATION_AP_H_

#include <atomic>
#include <cstdlib>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <esp_event.h>
#include <esp_http_server.h>
#include <esp_netif.h>
#include <esp_timer.h>
#include <esp_wifi_types_generic.h>

#include "dns_server.h"
#include "sdkconfig.h"

/**
 * WifiConfigurationAp - WiFi configuration access point
 *
 * Creates a WiFi hotspot with a captive portal for configuring WiFi credentials.
 * Note: WiFi driver must be initialized before using this class.
 */
class WifiConfigurationAp {
public:
    struct PortalAccessPoint {
        char ssid[sizeof(wifi_ap_record_t::ssid) + 1];
        int8_t rssi;
        wifi_auth_mode_t authmode;
    };

    WifiConfigurationAp();
    ~WifiConfigurationAp();

    // Delete copy constructor and assignment operator
    WifiConfigurationAp(const WifiConfigurationAp&) = delete;
    WifiConfigurationAp& operator=(const WifiConfigurationAp&) = delete;

    void SetSsidPrefix(const std::string&& ssid_prefix);
    void SetSsidPrefix(const std::string& ssid_prefix);
    void SetLanguage(const std::string&& language);
    void SetLanguage(const std::string& language);
    void SetShowOtaConfig(bool show) { show_ota_config_ = show; }
    void SetShowSleepConfig(bool show) { show_sleep_config_ = show; }
    void SetPersistentMode(bool enabled) { persistent_mode_ = enabled; }
    void UpdateAccessPoints(const wifi_ap_record_t* records, size_t count);
    // Returns the completion time (ms since boot) of the snapshot visited under the cache lock.
    uint64_t VisitAccessPoints(const std::function<bool(const PortalAccessPoint&)>& visitor);
    // Last disconnect reason observed while a portal credential trial was
    // running; 0 when the trial timed out or no reason was reported.
    int LastConnectFailureReason() const { return last_failure_reason_.load(); }
    void SetWebServerRegistrar(std::function<bool(httpd_handle_t, WifiConfigurationAp*)> cb) {
        web_server_registrar_ = std::move(cb);
    }
    bool Start();
    void Stop();
#if !CONFIG_IDF_TARGET_ESP32P4
    void StartSmartConfig();
#endif
    bool ConnectToWifi(const std::string& ssid, const std::string& password);
    void Save(const std::string& ssid, const std::string& password);
    std::string GetSsid();
    std::string GetWebServerUrl();

    /**
     * Set callback for when exit is requested from config mode
     * This is called when user requests to exit config mode (e.g., via /exit endpoint)
     */
    void OnExitRequested(std::function<void()> callback);

private:
    std::mutex mutex_;
    std::unique_ptr<DnsServer> dns_server_;
    httpd_handle_t server_ = NULL;
    EventGroupHandle_t event_group_;
    std::string ssid_prefix_;
    std::string language_;
    esp_event_handler_instance_t instance_any_id_;
    esp_event_handler_instance_t instance_got_ip_;
    esp_timer_handle_t scan_timer_ = nullptr;
    std::atomic<bool> is_connecting_{false};
    std::atomic<int> last_failure_reason_{0};
    std::string candidate_ssid_;
    bool persistent_mode_ = false;
    esp_netif_t* ap_netif_ = nullptr;
    std::vector<wifi_ap_record_t> ap_records_;
    std::unique_ptr<PortalAccessPoint[], decltype(&std::free)> portal_access_points_{
        nullptr, std::free};
    size_t portal_access_point_count_ = 0;
    size_t portal_access_point_capacity_ = 0;
    uint64_t portal_scan_completed_ms_ = 0;

    // 高级配置项
    std::string ota_url_;
    int8_t max_tx_power_;
    bool remember_bssid_;
    bool sleep_mode_;
    bool show_ota_config_ = false;
    bool show_sleep_config_ = false;

    // Callbacks
    std::function<void()> on_exit_requested_;
    std::function<bool(httpd_handle_t, WifiConfigurationAp*)> web_server_registrar_;

    void StartAccessPoint();
    void StartWebServer();

    // Event handlers
    static void WifiEventHandler(void* arg, esp_event_base_t event_base, int32_t event_id,
                                 void* event_data);
    static void IpEventHandler(void* arg, esp_event_base_t event_base, int32_t event_id,
                               void* event_data);
#if !CONFIG_IDF_TARGET_ESP32P4
    static void SmartConfigEventHandler(void* arg, esp_event_base_t event_base, int32_t event_id,
                                        void* event_data);
    esp_event_handler_instance_t sc_event_instance_ = nullptr;
#endif
};

#endif  // _WIFI_CONFIGURATION_AP_H_
