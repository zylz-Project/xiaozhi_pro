#include "wifi_station.h"
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <memory>

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_netif.h>
#include <esp_system.h>
#include <esp_wifi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>
#include <nvs.h>
#include "nvs_flash.h"
#include "ssid_manager.h"

#define TAG "WifiStation"
#define WIFI_EVENT_CONNECTED BIT0
#define WIFI_EVENT_STOPPED BIT1
#define WIFI_EVENT_USER_SCAN_DONE BIT3
#define MAX_RECONNECT_COUNT 5

namespace {
constexpr int64_t kScanWatchdogUs = 15'000'000;
constexpr int64_t kScanRetryUs = 500'000;
}  // namespace

WifiStation::WifiStation() {
    // Create the event group
    event_group_ = xEventGroupCreate();

    // 读取配置
    nvs_handle_t nvs;
    esp_err_t err = nvs_open("wifi", NVS_READONLY, &nvs);
    if (err != ESP_OK) {
        max_tx_power_ = 0;
        remember_bssid_ = 0;
    } else {
        err = nvs_get_i8(nvs, "max_tx_power", &max_tx_power_);
        if (err != ESP_OK) {
            max_tx_power_ = 0;
        }
        err = nvs_get_u8(nvs, "remember_bssid", &remember_bssid_);
        if (err != ESP_OK) {
            remember_bssid_ = 0;
        }
        nvs_close(nvs);
    }
}

WifiStation::~WifiStation() {
    Stop();
    if (event_group_) {
        vEventGroupDelete(event_group_);
        event_group_ = nullptr;
    }
}

void WifiStation::AddAuth(const std::string&& ssid, const std::string&& password) {
    auto& ssid_manager = SsidManager::GetInstance();
    ssid_manager.AddSsid(ssid, password);
}

void WifiStation::Stop() {
    ESP_LOGI(TAG, "Stopping WiFi station");
    {
        std::lock_guard<std::mutex> lock(scan_mutex_);
        scan_allowed_ = false;
    }

    // Unregister event handlers FIRST to prevent scan done from triggering connect
    if (instance_any_id_ != nullptr) {
        esp_event_handler_instance_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, instance_any_id_);
        instance_any_id_ = nullptr;
    }
    if (instance_got_ip_ != nullptr) {
        esp_event_handler_instance_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, instance_got_ip_);
        instance_got_ip_ = nullptr;
    }
    if (instance_lost_ip_ != nullptr) {
        esp_event_handler_instance_unregister(IP_EVENT, IP_EVENT_STA_LOST_IP, instance_lost_ip_);
        instance_lost_ip_ = nullptr;
    }

    // Stop timer
    if (timer_handle_ != nullptr) {
        esp_timer_stop(timer_handle_);
        esp_timer_delete(timer_handle_);
        timer_handle_ = nullptr;
    }

    {
        std::lock_guard<std::mutex> lock(scan_mutex_);
        if (scan_started_us_ != 0) {
            esp_wifi_scan_stop();
            scan_started_us_ = 0;
        }
    }
    user_scan_pending_.store(false);
    esp_wifi_disconnect();
    if (!persistent_ap_) {
        esp_wifi_stop();
    }

    if (station_netif_ != nullptr) {
        if (!persistent_ap_)
            esp_netif_destroy_default_wifi(station_netif_);
        station_netif_ = nullptr;
    }

    // Reset was_connected_ flag to prevent stale state from affecting subsequent sessions
    was_connected_ = false;
    associated_.store(false);

    // Clear connected bit
    xEventGroupClearBits(event_group_, WIFI_EVENT_CONNECTED);

    // Set stopped event AFTER cleanup is complete to unblock WaitForConnected
    // This ensures no race condition with subsequent WiFi operations
    xEventGroupSetBits(event_group_, WIFI_EVENT_STOPPED);
}

void WifiStation::OnScanBegin(std::function<void()> on_scan_begin) {
    on_scan_begin_ = on_scan_begin;
}

void WifiStation::OnConnect(std::function<void(const std::string& ssid)> on_connect) {
    on_connect_ = on_connect;
}

void WifiStation::OnConnected(std::function<void(const std::string& ssid)> on_connected) {
    on_connected_ = on_connected;
}

void WifiStation::OnDisconnected(std::function<void(int reason)> on_disconnected) {
    on_disconnected_ = on_disconnected;
}

bool WifiStation::Start(bool scan_on_start) {
    scan_on_start_ = scan_on_start;
    associated_.store(false);
    last_disconnect_reason_.store(0);
    // Note: esp_netif_init() and esp_wifi_init() should be called once before calling this method
    // WiFi driver is initialized by WifiManager::Initialize() and kept alive

    // Clear stopped event bit so WaitForConnected works properly
    // Clear scan done bit so Stop() can wait for scan to complete
    xEventGroupClearBits(event_group_, WIFI_EVENT_STOPPED | WIFI_EVENT_USER_SCAN_DONE);

    // Create the default WiFi station interface
    station_netif_ = persistent_ap_ ? esp_netif_get_handle_from_ifkey("WIFI_STA_DEF")
                                    : esp_netif_create_default_wifi_sta();
    if (!station_netif_) {
        ESP_LOGE(TAG, "Unable to obtain station network interface");
        return false;
    }
    if (!hostname_.empty()) {
        esp_err_t err = esp_netif_set_hostname(station_netif_, hostname_.c_str());
        if (err == ESP_OK) {
            ESP_LOGI(TAG, "Station DHCP hostname: %s", hostname_.c_str());
        } else {
            ESP_LOGW(TAG, "Failed to set station DHCP hostname: %s", esp_err_to_name(err));
        }
    }

    if (esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                            &WifiStation::WifiEventHandler, this,
                                            &instance_any_id_) != ESP_OK ||
        esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                            &WifiStation::IpEventHandler, this,
                                            &instance_got_ip_) != ESP_OK)
        return false;
    if (esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_LOST_IP,
                                            &WifiStation::IpEventHandler, this,
                                            &instance_lost_ip_) != ESP_OK)
        return false;

    // Setup the timer to scan WiFi.
    // skip_unhandled_events = false so the timer can wake the CPU from light
    // sleep on its own; otherwise an idle device that failed to connect would
    // never retry the scan, because esp_timer_get_next_alarm_for_wake_up
    // (components/esp_timer/src/esp_timer.c) excludes timers with this flag
    // from light-sleep wakeup sources.
    esp_timer_create_args_t timer_args = {
        .callback = [](void* arg) { static_cast<WifiStation*>(arg)->StartScan(); },
        .arg = this,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "WiFiScanTimer",
        .skip_unhandled_events = false};
    if (esp_timer_create(&timer_args, &timer_handle_) != ESP_OK)
        return false;
    const auto mode = persistent_ap_ ? WIFI_MODE_APSTA : WIFI_MODE_STA;
    if (esp_wifi_set_mode(mode) != ESP_OK)
        return false;
    {
        std::lock_guard<std::mutex> lock(scan_mutex_);
        scan_allowed_ = true;
    }
    // The persistent portal already started the shared APSTA driver.
    if (!persistent_ap_ && esp_wifi_start() != ESP_OK)
        return false;
    if (max_tx_power_ != 0)
        esp_wifi_set_max_tx_power(max_tx_power_);
    if (persistent_ap_) {
        // STA_START may have fired before this handler was registered.
        StartScan();
    }
    return true;
}

bool WifiStation::ConnectNow(const std::string& ssid, const std::string& password) {
    if (timer_handle_ != nullptr) {
        esp_timer_stop(timer_handle_);
    }
    connect_queue_.clear();
    reconnect_count_ = 0;
    ssid_ = ssid;
    password_ = password;

    wifi_config_t wifi_config = {};
    // A 32-byte SSID is valid and must not be truncated; the zero-initialized
    // struct leaves the field NUL-terminated only when the SSID is shorter.
    strncpy(reinterpret_cast<char*>(wifi_config.sta.ssid), ssid.c_str(),
            sizeof(wifi_config.sta.ssid));
    strncpy(reinterpret_cast<char*>(wifi_config.sta.password), password.c_str(),
            sizeof(wifi_config.sta.password) - 1);
    wifi_config.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    wifi_config.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    // A trial has one deadline for all BSSIDs, so give alternate APs a
    // chance before that deadline when the strongest one fails its handshake.
    wifi_config.sta.failure_retry_cnt = std::min<uint8_t>(failure_retry_cnt_, 1);
    wifi_config.sta.listen_interval = 10;

    const esp_err_t configured = esp_wifi_set_config(WIFI_IF_STA, &wifi_config);
    if (configured != ESP_OK) {
        ESP_LOGW(TAG, "Failed to apply station config: %s", esp_err_to_name(configured));
        return false;
    }
    return esp_wifi_connect() == ESP_OK;
}

bool WifiStation::WaitForConnected(int timeout_ms) {
    // Wait for either connected or stopped event
    auto bits = xEventGroupWaitBits(event_group_, WIFI_EVENT_CONNECTED | WIFI_EVENT_STOPPED,
                                    pdFALSE, pdFALSE, timeout_ms / portTICK_PERIOD_MS);
    // Return true only if connected (not if stopped)
    return (bits & WIFI_EVENT_CONNECTED) != 0;
}

esp_err_t WifiStation::StartScan() {
    std::unique_lock<std::mutex> request_lock(user_scan_mutex_, std::try_to_lock);
    std::lock_guard<std::mutex> lock(scan_mutex_);
    if (user_scan_pending_.load()) {
        if (!request_lock.owns_lock() || !ScanTimedOut()) {
            if (scan_allowed_ && scan_on_start_ && !IsConnected() && timer_handle_)
                esp_timer_start_once(timer_handle_, kScanRetryUs);
            return ESP_OK;
        }
        user_scan_pending_.store(false);
    }
    return StartScanLocked();
}

bool WifiStation::ScanTimedOut() const {
    return scan_started_us_ != 0 && esp_timer_get_time() - scan_started_us_ >= kScanWatchdogUs;
}

esp_err_t WifiStation::StartScanLocked() {
    if (!scan_allowed_)
        return ESP_ERR_INVALID_STATE;
    if (scan_started_us_ != 0 && !ScanTimedOut())
        return ESP_OK;
    if (scan_started_us_ != 0)
        ESP_LOGW(TAG, "Wi-Fi scan watchdog expired; starting another scan");
    const auto result = esp_wifi_scan_start(nullptr, false);
    scan_started_us_ = result == ESP_OK ? std::max<int64_t>(1, esp_timer_get_time()) : 0;
    if (scan_on_start_ && !IsConnected() && timer_handle_) {
        esp_timer_stop(timer_handle_);
        esp_timer_start_once(timer_handle_, result == ESP_OK ? kScanWatchdogUs : kScanRetryUs);
    }
    return result;
}

esp_err_t WifiStation::ScanNetworks(std::vector<wifi_ap_record_t>& records, int timeout_ms) {
    std::unique_lock<std::mutex> request_lock(user_scan_mutex_, std::try_to_lock);
    if (!request_lock.owns_lock())
        return ESP_ERR_INVALID_STATE;
    records.clear();
    {
        std::lock_guard<std::mutex> lock(scan_mutex_);
        if (!scan_allowed_ || (user_scan_pending_.load() && !ScanTimedOut()))
            return ESP_ERR_INVALID_STATE;
        xEventGroupClearBits(event_group_, WIFI_EVENT_USER_SCAN_DONE);
        user_scan_pending_.store(true);
        const auto result = StartScanLocked();
        if (result != ESP_OK) {
            user_scan_pending_.store(false);
            return result;
        }
    }
    const EventBits_t bits =
        xEventGroupWaitBits(event_group_, WIFI_EVENT_USER_SCAN_DONE | WIFI_EVENT_STOPPED, pdFALSE,
                            pdFALSE, pdMS_TO_TICKS(timeout_ms));
    if (!(bits & WIFI_EVENT_USER_SCAN_DONE)) {
        // A late result belongs to this request until the scan watchdog expires.
        return (bits & WIFI_EVENT_STOPPED) ? ESP_ERR_INVALID_STATE : ESP_ERR_TIMEOUT;
    }
    std::lock_guard<std::mutex> result_lock(user_scan_result_mutex_);
    records = user_scan_results_;
    return user_scan_error_;
}

void WifiStation::CompleteUserScan(bool succeeded) {
    uint16_t count = 0;
    esp_err_t err = succeeded ? esp_wifi_scan_get_ap_num(&count) : ESP_FAIL;
    count = std::min<uint16_t>(count, 32);
    std::vector<wifi_ap_record_t> records(count);
    if (err == ESP_OK && count > 0) {
        err = esp_wifi_scan_get_ap_records(&count, records.data());
        records.resize(err == ESP_OK ? count : 0);
        if (err != ESP_OK)
            esp_wifi_clear_ap_list();
    } else {
        esp_wifi_clear_ap_list();
    }
    {
        std::lock_guard<std::mutex> lock(user_scan_result_mutex_);
        user_scan_results_ = std::move(records);
        user_scan_error_ = err;
    }
    user_scan_pending_.store(false);
    xEventGroupSetBits(event_group_, WIFI_EVENT_USER_SCAN_DONE);
}

void WifiStation::HandleScanResult(bool succeeded) {
    std::unique_lock<std::mutex> scan_lock(scan_mutex_);
    if (!scan_allowed_ || scan_started_us_ == 0) {
        esp_wifi_clear_ap_list();
        return;
    }
    scan_started_us_ = 0;
    if (timer_handle_)
        esp_timer_stop(timer_handle_);
    if (user_scan_pending_.load()) {
        CompleteUserScan(succeeded);
        if (scan_on_start_ && !IsConnected() && timer_handle_ &&
            SsidManager::GetInstance().HasSavedNetwork())
            esp_timer_start_once(timer_handle_, scan_current_interval_microseconds_);
        return;
    }

    uint16_t ap_num = 0;
    bool have_results = succeeded && esp_wifi_scan_get_ap_num(&ap_num) == ESP_OK;
    if (persistent_ap_)
        ap_num = std::min<uint16_t>(ap_num, 32);
    const size_t bytes = ap_num * sizeof(wifi_ap_record_t);
    void* storage = nullptr;
    if (have_results && bytes) {
        storage = heap_caps_malloc_prefer(bytes, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT,
                                          MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    std::unique_ptr<wifi_ap_record_t, decltype(&std::free)> ap_records(
        static_cast<wifi_ap_record_t*>(storage), std::free);
    if (ap_num && !ap_records) {
        ESP_LOGW(TAG, "Unable to allocate Wi-Fi scan results");
    }
    if (ap_num &&
        (!ap_records || esp_wifi_scan_get_ap_records(&ap_num, ap_records.get()) != ESP_OK))
        have_results = false;
    if (!have_results || !ap_num) {
        esp_wifi_clear_ap_list();
        ap_num = 0;
    }
    scan_lock.unlock();
    if (persistent_ap_ && have_results && on_scan_results_) {
        std::vector<wifi_ap_record_t> snapshot;
        if (ap_records && ap_num)
            snapshot.assign(ap_records.get(), ap_records.get() + ap_num);
        on_scan_results_(snapshot);
    }
    if (IsConnected())
        return;

    auto& ssid_manager = SsidManager::GetInstance();
    auto ssid_list = ssid_manager.GetSsidList();
    for (int i = 0; i < ap_num; i++) {
        const auto& ap_record = ap_records.get()[i];
        auto it =
            std::find_if(ssid_list.begin(), ssid_list.end(), [ap_record](const SsidItem& item) {
                return strcmp((char*)ap_record.ssid, item.ssid.c_str()) == 0;
            });
        if (it != ssid_list.end()) {
            ESP_LOGI(TAG,
                     "Found AP: %s, BSSID: %02x:%02x:%02x:%02x:%02x:%02x, RSSI: %d, Channel: %d, "
                     "Authmode: %d",
                     (char*)ap_record.ssid, ap_record.bssid[0], ap_record.bssid[1],
                     ap_record.bssid[2], ap_record.bssid[3], ap_record.bssid[4], ap_record.bssid[5],
                     ap_record.rssi, ap_record.primary, ap_record.authmode);
            WifiApRecord record = {.ssid = it->ssid,
                                   .password = it->password,
                                   .channel = ap_record.primary,
                                   .authmode = ap_record.authmode,
                                   .bssid = {0}};
            memcpy(record.bssid, ap_record.bssid, 6);
            connect_queue_.push_back(record);
        }
    }
    ap_records.reset();

    if (connect_queue_.empty()) {
        ESP_LOGI(TAG, "No AP found, next scan in %d seconds",
                 scan_current_interval_microseconds_ / 1000 / 1000);
        esp_timer_start_once(timer_handle_, scan_current_interval_microseconds_);
        UpdateScanInterval();
        return;
    }

    StartConnect();
}

void WifiStation::StartConnect() {
    auto ap_record = connect_queue_.front();
    connect_queue_.erase(connect_queue_.begin());
    ssid_ = ap_record.ssid;
    password_ = ap_record.password;

    if (on_connect_) {
        on_connect_(ssid_);
    }

    wifi_config_t wifi_config;
    bzero(&wifi_config, sizeof(wifi_config));
    strcpy((char*)wifi_config.sta.ssid, ap_record.ssid.c_str());
    strcpy((char*)wifi_config.sta.password, ap_record.password.c_str());

    if (remember_bssid_) {
        // Explicit opt-in: pin to this exact AP (BSSID + channel) for the fastest
        // reconnect. This intentionally disables roaming between same-SSID APs.
        wifi_config.sta.channel = ap_record.channel;
        memcpy(wifi_config.sta.bssid, ap_record.bssid, 6);
        wifi_config.sta.bssid_set = true;
    } else {
        // Default: do not lock a BSSID. Ask the driver to scan every channel and
        // connect to the same-SSID AP with the strongest signal, instead of the
        // first match found by the default fast scan (which may be a weaker
        // same-name hotspot). Because no BSSID is pinned, a later reconnect (e.g.
        // after moving to another room) will scan again and roam to whichever AP
        // is strongest at that time.
        wifi_config.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
        wifi_config.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
        // Retry the strongest AP this many times before falling back to a weaker
        // same-SSID AP. Requires WIFI_ALL_CHANNEL_SCAN (set above). Without this
        // the driver gives up after a single auth failure and immediately moves on,
        // which is why we saw it connect to a -79 dBm AP even though a -73 dBm one
        // was available (the stronger AP rejected the first attempt).
        wifi_config.sta.failure_retry_cnt = failure_retry_cnt_;
    }
    wifi_config.sta.listen_interval = 10;
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));

    reconnect_count_ = 0;
    ESP_ERROR_CHECK(esp_wifi_connect());
}

int8_t WifiStation::GetRssi() {
    // Check if connected first
    if (!IsConnected()) {
        return 0;  // Return 0 if not connected
    }

    // Get station info
    wifi_ap_record_t ap_info;
    esp_err_t err = esp_wifi_sta_get_ap_info(&ap_info);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Failed to get AP info: %s", esp_err_to_name(err));
        return 0;
    }
    return ap_info.rssi;
}

uint8_t WifiStation::GetChannel() {
    // Check if connected first
    if (!IsConnected()) {
        return 0;  // Return 0 if not connected
    }

    // Get station info
    wifi_ap_record_t ap_info;
    esp_err_t err = esp_wifi_sta_get_ap_info(&ap_info);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Failed to get AP info: %s", esp_err_to_name(err));
        return 0;
    }
    return ap_info.primary;
}

bool WifiStation::IsConnected() { return xEventGroupGetBits(event_group_) & WIFI_EVENT_CONNECTED; }

void WifiStation::SetScanIntervalRange(int min_interval_seconds, int max_interval_seconds) {
    scan_min_interval_microseconds_ = min_interval_seconds * 1000 * 1000;
    scan_max_interval_microseconds_ = max_interval_seconds * 1000 * 1000;
    scan_current_interval_microseconds_ = scan_min_interval_microseconds_;
}

void WifiStation::SetPowerSaveLevel(WifiPowerSaveLevel level) {
    wifi_ps_type_t ps_type;
    switch (level) {
        case WifiPowerSaveLevel::LOW_POWER:
            ps_type = WIFI_PS_MAX_MODEM;  // Maximum power saving
            ESP_LOGI(TAG, "Setting WiFi power save level: LOW_POWER (MAX_MODEM)");
            break;
        case WifiPowerSaveLevel::BALANCED:
            ps_type = WIFI_PS_MIN_MODEM;  // Minimum power saving
            ESP_LOGI(TAG, "Setting WiFi power save level: BALANCED (MIN_MODEM)");
            break;
        case WifiPowerSaveLevel::PERFORMANCE:
        default:
            ps_type = WIFI_PS_NONE;  // No power saving
            ESP_LOGI(TAG, "Setting WiFi power save level: PERFORMANCE (NONE)");
            break;
    }
    ESP_ERROR_CHECK(esp_wifi_set_ps(ps_type));
}

void WifiStation::UpdateScanInterval() {
    // Apply exponential backoff: double the interval, up to max
    if (scan_current_interval_microseconds_ < scan_max_interval_microseconds_) {
        scan_current_interval_microseconds_ *= 2;
        if (scan_current_interval_microseconds_ > scan_max_interval_microseconds_) {
            scan_current_interval_microseconds_ = scan_max_interval_microseconds_;
        }
    }
}

// Static event handler functions
void WifiStation::WifiEventHandler(void* arg, esp_event_base_t event_base, int32_t event_id,
                                   void* event_data) {
    auto* this_ = static_cast<WifiStation*>(arg);
    if (event_id == WIFI_EVENT_STA_START) {
        if (!this_->scan_on_start_)
            return;
        if (this_->persistent_ap_)
            return;  // Start() scans after creating the retry timer.
        if (this_->StartScan() != ESP_OK)
            return;
        if (this_->on_scan_begin_) {
            this_->on_scan_begin_();
        }
    } else if (event_id == WIFI_EVENT_SCAN_DONE) {
        const auto* scan = static_cast<const wifi_event_sta_scan_done_t*>(event_data);
        this_->HandleScanResult(scan && scan->status == 0);
    } else if (event_id == WIFI_EVENT_STA_DISCONNECTED) {
        xEventGroupClearBits(this_->event_group_, WIFI_EVENT_CONNECTED);

        // Notify disconnected callback only once when transitioning from connected to disconnected
        bool was_connected = this_->was_connected_;
        this_->was_connected_ = false;
        wifi_event_sta_disconnected_t* event =
            static_cast<wifi_event_sta_disconnected_t*>(event_data);
        this_->last_disconnect_reason_.store(event->reason);
        this_->associated_.store(false);
        ESP_LOGI(TAG, "WiFi disconnected, reason: %d", event->reason);
        if (was_connected && this_->on_disconnected_) {
            this_->on_disconnected_(event->reason);
        }

        if (this_->reconnect_count_ < MAX_RECONNECT_COUNT) {
            esp_wifi_connect();
            this_->reconnect_count_++;
            ESP_LOGI(TAG, "Reconnecting %s (attempt %d / %d)", this_->ssid_.c_str(),
                     this_->reconnect_count_, MAX_RECONNECT_COUNT);
            return;
        }

        if (!this_->connect_queue_.empty()) {
            this_->StartConnect();
            return;
        }

        ESP_LOGI(TAG, "No more AP to connect, next scan in %d seconds",
                 this_->scan_current_interval_microseconds_ / 1000 / 1000);
        esp_timer_start_once(this_->timer_handle_, this_->scan_current_interval_microseconds_);
        this_->UpdateScanInterval();
    } else if (event_id == WIFI_EVENT_STA_CONNECTED) {
        this_->associated_.store(true);
    }
}

void WifiStation::IpEventHandler(void* arg, esp_event_base_t event_base, int32_t event_id,
                                 void* event_data) {
    auto* this_ = static_cast<WifiStation*>(arg);
    if (event_id == IP_EVENT_STA_LOST_IP) {
        xEventGroupClearBits(this_->event_group_, WIFI_EVENT_CONNECTED);
        this_->ip_address_.clear();
        const bool was_connected = this_->was_connected_;
        this_->was_connected_ = false;
        if (was_connected) {
            if (this_->on_disconnected_)
                this_->on_disconnected_(-1);
            // Restart DHCP only if the station had been online.
            esp_wifi_disconnect();
        }
        return;
    }
    auto* event = static_cast<ip_event_got_ip_t*>(event_data);

    char ip_address[16];
    esp_ip4addr_ntoa(&event->ip_info.ip, ip_address, sizeof(ip_address));
    this_->ip_address_ = ip_address;
    ESP_LOGI(TAG, "Got IP: %s", this_->ip_address_.c_str());

    xEventGroupSetBits(this_->event_group_, WIFI_EVENT_CONNECTED);
    this_->was_connected_ = true;  // Mark as connected for disconnect notification
    if (this_->on_connected_) {
        this_->on_connected_(this_->ssid_);
    }
    this_->connect_queue_.clear();
    this_->reconnect_count_ = 0;

    // Reset scan interval to minimum for fast reconnect if disconnected later
    this_->scan_current_interval_microseconds_ = this_->scan_min_interval_microseconds_;
}
