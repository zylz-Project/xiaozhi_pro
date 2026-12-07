#include "wifi_board.h"

#include "application.h"
#include "assets/lang_config.h"
#include "display.h"
#include "settings.h"
#include "system_info.h"
#if CONFIG_BOARD_TYPE_WZH_CRAWLPANDA || CONFIG_BOARD_TYPE_WZH_DINOSAUR || \
    CONFIG_BOARD_TYPE_WZH_TAILREDPANDA
#include "wzh/wzh_system_prompts.h"
#endif

#include <esp_log.h>
#include <esp_mac.h>
#include <esp_network.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <utility>

#include <material_symbols.h>
#include <ssid_manager.h>
#include <wifi_manager.h>
#include <wifi_station.h>
#ifdef CONFIG_USE_ESP_BLUFI_WIFI_PROVISIONING
#include "blufi.h"
#endif

static const char* TAG = "WifiBoard";

// Connection timeout in seconds (Kconfig, default 60).
static constexpr int CONNECT_TIMEOUT_SEC = CONFIG_WIFI_CONNECT_TIMEOUT_SEC;

WifiBoard::WifiBoard() {
    // Create connection timeout timer
    esp_timer_create_args_t timer_args = {.callback = OnWifiConnectTimeout,
                                          .arg = this,
                                          .dispatch_method = ESP_TIMER_TASK,
                                          .name = "wifi_connect_timer",
                                          .skip_unhandled_events = true};
    esp_timer_create(&timer_args, &connect_timer_);
}

WifiBoard::~WifiBoard() {
    if (connect_timer_) {
        esp_timer_stop(connect_timer_);
        esp_timer_delete(connect_timer_);
    }
}

std::string WifiBoard::GetBoardType() { return "wifi"; }

void WifiBoard::StartNetwork() {
    auto& wifi_manager = WifiManager::GetInstance();

    // Initialize WiFi manager
    WifiManagerConfig config;
    config.ssid_prefix = wifi_ssid_prefix_;
#if CONFIG_BOARD_TYPE_WZH_CRAWLPANDA || CONFIG_BOARD_TYPE_WZH_DINOSAUR || \
    CONFIG_BOARD_TYPE_WZH_TAILREDPANDA
    /* WZH 产品：用户配网页默认中文；睡眠开关对无屏玩具无效，隐藏以免
     * 用户困惑。OTA 地址不再出现在用户页面，改由开发者管理台维护。 */
    config.language = "zh-CN";
    config.show_sleep_config = false;
    // WZH products no longer expose the legacy :80 provisioning portal. The
    // station keeps reconnecting in the background; network changes are made
    // over BLE from the mini program, and :8080 stays available on the station
    // LAN as the developer console. The device does not own a SoftAP.
    config.persistent_portal = false;
    config.allow_config_ap = false;
    config.station_scan_min_interval_seconds = 5;
    config.station_scan_max_interval_seconds = 60;
#else
    config.language = Lang::CODE;
    config.show_sleep_config = true;
#endif
#if CONFIG_BOARD_TYPE_WZH_CRAWLPANDA || CONFIG_BOARD_TYPE_WZH_DINOSAUR || \
    CONFIG_BOARD_TYPE_WZH_TAILREDPANDA
    config.show_ota_config = false;
#else
    config.show_ota_config = true;
#endif

    // Set a DHCP hostname so the router shows a friendly name instead of "espressif".
    // Uses the same "<prefix>-<last 2 MAC bytes>" scheme as the config AP SSID.
    uint8_t mac[6];
    if (esp_read_mac(mac, ESP_MAC_WIFI_STA) == ESP_OK) {
        char hostname[32];
        snprintf(hostname, sizeof(hostname), "%s-%02X%02X", config.ssid_prefix.c_str(), mac[4],
                 mac[5]);
        config.station_hostname = hostname;
    }
    wifi_manager.Initialize(config);

    // Set unified event callback - forward to NetworkEvent with SSID data
    wifi_manager.SetEventCallback([this](WifiEvent event, const std::string& data) {
        switch (event) {
            case WifiEvent::Scanning:
#if CONFIG_BOARD_TYPE_WZH_CRAWLPANDA || CONFIG_BOARD_TYPE_WZH_DINOSAUR || \
    CONFIG_BOARD_TYPE_WZH_TAILREDPANDA
                if (!WifiManager::GetInstance().IsConnected())
#endif
                    OnNetworkEvent(NetworkEvent::Scanning);
                break;
            case WifiEvent::Connecting:
                OnNetworkEvent(NetworkEvent::Connecting, data);
                break;
            case WifiEvent::Connected:
                OnNetworkEvent(NetworkEvent::Connected, data);
                break;
            case WifiEvent::Disconnected:
                OnNetworkEvent(NetworkEvent::Disconnected);
                break;
            case WifiEvent::ConfigModeEnter:
                OnNetworkEvent(NetworkEvent::WifiConfigModeEnter);
                break;
            case WifiEvent::ConfigModeExit:
                OnNetworkEvent(NetworkEvent::WifiConfigModeExit);
                break;
        }
    });

#if CONFIG_BOARD_TYPE_WZH_CRAWLPANDA || CONFIG_BOARD_TYPE_WZH_DINOSAUR || \
    CONFIG_BOARD_TYPE_WZH_TAILREDPANDA
    // WZH products always boot straight into station mode. Missing credentials
    // are configured over BLE; never enter the legacy web provisioning flow or
    // block startup with a Wi-Fi setup prompt.
#if CONFIG_WZH_DINOSAUR_AT_DIAGNOSTIC
    if (!DeferWifiStationStart())
#endif
        wifi_manager.StartStation();
    // Start the BLE setup service after Wi-Fi initialization, even when the
    // dinosaur is still choosing a cloud transport.
    // The developer console still starts once the device has IP connectivity.
    OnNetworkStackReady();
    Application::GetInstance().SetDeviceState(kDeviceStateIdle);
    wzh::MarkStartupNetworkReady();
    return;
#else
    // Other boards retain the original exclusive provisioning path.
    TryWifiConnect();
#endif
}

void WifiBoard::TryWifiConnect() {
    auto& ssid_manager = SsidManager::GetInstance();
    bool have_ssid = !ssid_manager.GetSsidList().empty();

    if (have_ssid) {
        // Start connection attempt with timeout
        ESP_LOGI(TAG, "Starting WiFi connection attempt");
        esp_timer_start_once(connect_timer_, CONNECT_TIMEOUT_SEC * 1000000ULL);
        WifiManager::GetInstance().StartStation();
    } else {
        // No SSID configured, enter config mode
        // Wait for the board version to be shown
        vTaskDelay(pdMS_TO_TICKS(1500));
        StartWifiConfigMode();
    }
}

void WifiBoard::OnNetworkEvent(NetworkEvent event, const std::string& data) {
    switch (event) {
        case NetworkEvent::Connected:
            // Stop timeout timer
            esp_timer_stop(connect_timer_);
#ifdef CONFIG_USE_ESP_BLUFI_WIFI_PROVISIONING
            // make sure blufi resources has been released
            Blufi::GetInstance().deinit();
#endif
            in_config_mode_ = false;
            ESP_LOGI(TAG, "Connected to WiFi: %s", data.c_str());
            break;
        case NetworkEvent::Scanning:
            ESP_LOGI(TAG, "WiFi scanning");
            break;
        case NetworkEvent::Connecting:
            ESP_LOGI(TAG, "WiFi connecting to %s", data.c_str());
            break;
        case NetworkEvent::Disconnected:
            ESP_LOGW(TAG, "WiFi disconnected");
            break;
        case NetworkEvent::WifiConfigModeEnter:
            ESP_LOGI(TAG, "WiFi config mode entered");
            in_config_mode_ = true;
            break;
        case NetworkEvent::WifiConfigModeExit:
            ESP_LOGI(TAG, "WiFi config mode exited");
            in_config_mode_ = false;
            // Try to connect with the new credentials
            TryWifiConnect();
            break;
        default:
            break;
    }

    // Notify external callback if set
    if (network_event_callback_) {
        network_event_callback_(event, data);
    }
}

void WifiBoard::SetNetworkEventCallback(NetworkEventCallback callback) {
    network_event_callback_ = std::move(callback);
}

void WifiBoard::OnWifiConnectTimeout(void* arg) {
#if CONFIG_BOARD_TYPE_WZH_CRAWLPANDA || CONFIG_BOARD_TYPE_WZH_DINOSAUR || \
    CONFIG_BOARD_TYPE_WZH_TAILREDPANDA
    (void)arg;
    ESP_LOGI(TAG, "Wi-Fi reconnect remains active; provisioning uses BLE");
#else
    auto* board = static_cast<WifiBoard*>(arg);
    ESP_LOGW(TAG, "WiFi connection timeout, entering config mode");

    WifiManager::GetInstance().StopStation();
    board->StartWifiConfigMode();
#endif
}

void WifiBoard::StartWifiConfigMode() {
#if CONFIG_BOARD_TYPE_WZH_CRAWLPANDA || CONFIG_BOARD_TYPE_WZH_DINOSAUR || \
    CONFIG_BOARD_TYPE_WZH_TAILREDPANDA
    ESP_LOGI(TAG, "Wi-Fi configuration is available through the mini program");
#else
    in_config_mode_ = true;
    // Transition to wifi configuring state
    Application::GetInstance().SetDeviceState(kDeviceStateWifiConfiguring);
#ifdef CONFIG_USE_HOTSPOT_WIFI_PROVISIONING
    auto& wifi_manager = WifiManager::GetInstance();

    wifi_manager.StartConfigAp();

    // Show config prompt after a short delay
    Application::GetInstance().Schedule([&wifi_manager]() {
        std::string hint = Lang::Strings::CONNECT_TO_HOTSPOT;
        hint += wifi_manager.GetApSsid();
        hint += Lang::Strings::ACCESS_VIA_BROWSER;
        hint += wifi_manager.GetApWebUrl();

        Application::GetInstance().Alert(Lang::Strings::WIFI_CONFIG_MODE, hint.c_str(), "gear",
                                         Lang::Sounds::OGG_WIFICONFIG);
    });
#elif CONFIG_USE_ESP_BLUFI_WIFI_PROVISIONING
    auto& blufi = Blufi::GetInstance();
    // initialize esp-blufi protocol
    blufi.init();
#endif
#endif
}

void WifiBoard::EnterWifiConfigMode() {
#if CONFIG_BOARD_TYPE_WZH_CRAWLPANDA || CONFIG_BOARD_TYPE_WZH_DINOSAUR || \
    CONFIG_BOARD_TYPE_WZH_TAILREDPANDA
    ESP_LOGI(TAG, "Wi-Fi configuration is available through the mini program");
#else
    ESP_LOGI(TAG, "EnterWifiConfigMode called");
    GetDisplay()->ShowNotification(Lang::Strings::ENTERING_WIFI_CONFIG_MODE);

    auto& app = Application::GetInstance();
    auto state = app.GetDeviceState();

    if (state == kDeviceStateSpeaking || state == kDeviceStateListening ||
        state == kDeviceStateIdle) {
        // Reset protocol (close audio channel, reset protocol)
        Application::GetInstance().ResetProtocol();

        xTaskCreate(
            [](void* arg) {
                auto* board = static_cast<WifiBoard*>(arg);

                // Wait for 1 second to allow speaking to finish gracefully
                vTaskDelay(pdMS_TO_TICKS(1000));

                // Stop any ongoing connection attempt
                esp_timer_stop(board->connect_timer_);
                WifiManager::GetInstance().StopStation();

                // Enter config mode
                board->StartWifiConfigMode();

                vTaskDelete(NULL);
            },
            "wifi_cfg_delay", 4096, this, 2, NULL);
        return;
    }

    if (state != kDeviceStateStarting) {
        ESP_LOGE(TAG,
                 "EnterWifiConfigMode called but device state is not starting or speaking, device "
                 "state: %d",
                 state);
        return;
    }

    // Stop any ongoing connection attempt
    esp_timer_stop(connect_timer_);
    WifiManager::GetInstance().StopStation();

    StartWifiConfigMode();
#endif
}

bool WifiBoard::IsInWifiConfigMode() const { return WifiManager::GetInstance().IsConfigMode(); }

bool WifiBoard::IsNetworkAvailable() const { return HasSystemNetwork(); }
bool WifiBoard::HasSystemNetwork() const { return WifiManager::GetInstance().IsConnected(); }

NetworkInterface* WifiBoard::GetNetwork() {
    static EspNetwork network;
    return &network;
}

const char* WifiBoard::GetNetworkStateIcon() {
    auto& wifi = WifiManager::GetInstance();

    if (wifi.IsConfigMode()) {
        return MATERIAL_SYMBOLS_WIFI;
    }
    if (!wifi.IsConnected()) {
        return MATERIAL_SYMBOLS_WIFI_OFF;
    }

    int rssi = wifi.GetRssi();
    if (rssi >= -65) {
        return MATERIAL_SYMBOLS_WIFI;
    } else if (rssi >= -75) {
        return MATERIAL_SYMBOLS_WIFI_2_BAR;
    }
    return MATERIAL_SYMBOLS_WIFI_1_BAR;
}

std::string WifiBoard::GetBoardJson() {
    auto& wifi = WifiManager::GetInstance();
    auto root = std::unique_ptr<cJSON, decltype(&cJSON_Delete)>(cJSON_CreateObject(), cJSON_Delete);
    if (!root)
        return "{}";
    cJSON_AddStringToObject(root.get(), "type", BOARD_TYPE);
    cJSON_AddStringToObject(root.get(), "name", BOARD_NAME);
    cJSON_AddStringToObject(root.get(), "manufacturer", BOARD_MANUFACTURER);

#if CONFIG_WZH_DINOSAUR_AT_DIAGNOSTIC
    if (UsesCellularNetwork()) {
        cJSON_AddStringToObject(root.get(), "network", "cellular");
    } else
#endif
        if (!wifi.IsConfigMode()) {
        cJSON_AddStringToObject(root.get(), "ssid", wifi.GetSsid().c_str());
        cJSON_AddNumberToObject(root.get(), "rssi", wifi.GetRssi());
        cJSON_AddNumberToObject(root.get(), "channel", wifi.GetChannel());
        cJSON_AddStringToObject(root.get(), "ip", wifi.GetIpAddress().c_str());
    }

    cJSON_AddStringToObject(root.get(), "mac", SystemInfo::GetMacAddress().c_str());
    auto json = std::unique_ptr<char, decltype(&cJSON_free)>(cJSON_PrintUnformatted(root.get()),
                                                             cJSON_free);
    return json ? json.get() : "{}";
}

void WifiBoard::SetPowerSaveLevel(PowerSaveLevel level) {
    WifiPowerSaveLevel wifi_level;
    switch (level) {
        case PowerSaveLevel::LOW_POWER:
            wifi_level = WifiPowerSaveLevel::LOW_POWER;
            break;
        case PowerSaveLevel::BALANCED:
            wifi_level = WifiPowerSaveLevel::BALANCED;
            break;
        case PowerSaveLevel::PERFORMANCE:
        default:
            wifi_level = WifiPowerSaveLevel::PERFORMANCE;
            break;
    }
    WifiManager::GetInstance().SetPowerSaveLevel(wifi_level);
}

std::string WifiBoard::GetDeviceStatusJson() {
    auto& board = Board::GetInstance();
    auto root = cJSON_CreateObject();

    // Audio speaker
    auto audio_speaker = cJSON_CreateObject();
    if (auto codec = board.GetAudioCodec()) {
        cJSON_AddNumberToObject(audio_speaker, "volume", codec->output_volume());
    }
    cJSON_AddItemToObject(root, "audio_speaker", audio_speaker);

    // Screen
    auto screen = cJSON_CreateObject();
    if (auto backlight = board.GetBacklight()) {
        cJSON_AddNumberToObject(screen, "brightness", backlight->brightness());
    }
    if (auto display = board.GetDisplay(); display && display->height() > 64) {
        if (auto theme = display->GetTheme()) {
            cJSON_AddStringToObject(screen, "theme", theme->name().c_str());
        }
    }
    cJSON_AddItemToObject(root, "screen", screen);

    // Battery
    int level = 0;
    bool charging = false, discharging = false;
    if (board.GetBatteryLevel(level, charging, discharging)) {
        auto battery = cJSON_CreateObject();
        cJSON_AddNumberToObject(battery, "level", level);
        cJSON_AddBoolToObject(battery, "charging", charging);
        cJSON_AddItemToObject(root, "battery", battery);
    }

    // Network
    auto network = cJSON_CreateObject();
#if CONFIG_WZH_DINOSAUR_AT_DIAGNOSTIC
    if (UsesCellularNetwork()) {
        cJSON_AddStringToObject(network, "type", "cellular");
        cJSON_AddBoolToObject(network, "connected", IsNetworkAvailable());
    } else
#endif
    {
        auto& wifi = WifiManager::GetInstance();
        cJSON_AddStringToObject(network, "type", "wifi");
        cJSON_AddStringToObject(network, "ssid", wifi.GetSsid().c_str());
        int rssi = wifi.GetRssi();
        const char* signal = rssi >= -60 ? "strong" : (rssi >= -70 ? "medium" : "weak");
        cJSON_AddStringToObject(network, "signal", signal);
    }
    cJSON_AddItemToObject(root, "network", network);

    // Chip temperature
    float temp = 0.0f;
    if (board.GetTemperature(temp)) {
        auto chip = cJSON_CreateObject();
        cJSON_AddNumberToObject(chip, "temperature", temp);
        cJSON_AddItemToObject(root, "chip", chip);
    }

    auto str = cJSON_PrintUnformatted(root);
    std::string result(str);
    cJSON_free(str);
    cJSON_Delete(root);
    return result;
}
