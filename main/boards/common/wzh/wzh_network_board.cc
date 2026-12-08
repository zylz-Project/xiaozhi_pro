#include "wzh_network_board.h"

#if CONFIG_WZH_DINOSAUR_AT_DIAGNOSTIC
#include "../../wzh_dinosaur/dinosaur_cellular.h"
#include "application.h"
#include "ssid_manager.h"
#include "wifi_manager.h"
#include "wzh_system_prompts.h"

#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <material_symbols.h>
#include <nvs.h>
#include <algorithm>
#include <cstring>
#include <utility>

namespace wzh {
namespace {
constexpr char TAG[] = "WzhNetwork";
constexpr int64_t kCellularRecoveryUs = 15'000'000;
}  // namespace

NetworkBoard::NetworkBoard() : cellular_(std::make_unique<DinosaurCellular>()) {}
NetworkBoard::~NetworkBoard() = default;

void NetworkBoard::StartNetwork() {
    const bool saved = LoadCellularPreference();
    cellular_saved_.store(saved);
    // The reference 270-degree build probes 4G on a fresh device. Existing
    // mini program Wi-Fi credentials retain their route until the user switches.
#if CONFIG_WZH_DINOSAUR_270_SERVO
    const bool start_cellular = saved || !SsidManager::GetInstance().HasSavedNetwork();
#else
    const bool start_cellular = saved;
#endif
    network_.store(start_cellular ? NetworkChoice::kCellular : NetworkChoice::kWifi);
    if (start_cellular)
        cellular_recovery_deadline_us_ = esp_timer_get_time() + kCellularRecoveryUs;
    cellular_->SetPaused(!start_cellular);
    WifiBoard::StartNetwork();
    if (!cellular_->Start(
            [this](NetworkEvent event, const std::string& data) {
                Application::GetInstance().Schedule([this, event, data]() {
                    if (UsesCellularNetwork() && !transport_trial_.load() &&
                        !IsNetworkShuttingDown() && event != NetworkEvent::ModemErrorInitFailed &&
                        !(event == NetworkEvent::Disconnected && cellular_->IsReady()))
                        ForwardNetworkEvent(event, data);
                });
            },
            [this, saved](bool detected) {
                if (!detected)
                    Application::GetInstance().Schedule([this, saved]() { FallbackToWifi(saved); });
            })) {
        FallbackToWifi(saved);
    }
}

bool NetworkBoard::DeferWifiStationStart() const { return UsesCellularNetwork(); }
bool NetworkBoard::UsesCellularNetwork() const {
    return network_.load() == NetworkChoice::kCellular;
}
bool NetworkBoard::HasCellularModem() const { return !cellular_->Absent(); }
bool NetworkBoard::IsNetworkProbing() const { return transport_trial_.load(); }
const char* NetworkBoard::GetCellularOfflineHint() const { return cellular_->GetOfflineHint(); }
void NetworkBoard::RequestNetworkRecheck() {
    if (UsesCellularNetwork())
        cellular_->RequestRecheck();
}
bool NetworkBoard::HasSavedCellularNetwork() const { return cellular_saved_.load(); }
bool NetworkBoard::ClearNetworkPreference() { return SaveCellularPreference(false); }
size_t NetworkBoard::GetProtocolPayloadLimit() const { return UsesCellularNetwork() ? 1024 : 0; }
bool NetworkBoard::IsNetworkAvailable() const {
    if (IsNetworkShuttingDown() || transport_trial_.load())
        return false;
    return UsesCellularNetwork() ? cellular_->IsReady() : WifiBoard::IsNetworkAvailable();
}
NetworkInterface* NetworkBoard::GetNetwork() {
    return UsesCellularNetwork() ? cellular_->GetNetwork() : WifiBoard::GetNetwork();
}

const char* NetworkBoard::ConnectCellularNetwork() {
    if (!HasCellularModem())
        return "设备未检测到 4G 模块";
    if (UsesCellularNetwork() && cellular_->IsReady() && HasSavedCellularNetwork())
        return nullptr;
    if (!BeginTransportTrial())
        return "设备正在启动或处理任务，请稍后重试";

    auto& wifi = WifiManager::GetInstance();
    wifi.StopStation();
    cellular_->SetPaused(false);
    const auto deadline = esp_timer_get_time() + 30'000'000;
    while (!cellular_->IsReady() && !IsNetworkShuttingDown() && esp_timer_get_time() < deadline) {
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    const bool ready = cellular_->IsReady() && !IsNetworkShuttingDown();
    const bool saved = ready && SaveCellularPreference(true);
    if (!saved && !UsesCellularNetwork()) {
        cellular_->SetPaused(true);
        wifi.StartStation();
    }
    CompleteTransportTrial(saved ? NetworkChoice::kCellular : network_.load());
    if (saved)
        return nullptr;
    return ready ? "4G 已连接，保存设置失败" : GetCellularOfflineHint();
}

bool NetworkBoard::BeginWifiNetworkTrial() {
    if (!BeginTransportTrial())
        return false;
    if (HasSavedCellularNetwork())
        wifi_trial_previous_networks_ = SsidManager::GetInstance().GetSsidList();
    if (UsesCellularNetwork())
        cellular_->SetPaused(true);
    return true;
}

bool NetworkBoard::FinishWifiNetworkTrial(bool connected) {
    const bool saved = connected && (!HasSavedCellularNetwork() || SaveCellularPreference(false));
    const bool restore_wifi = connected && !saved;
    const bool resume_cellular = UsesCellularNetwork() && !saved;
    auto& wifi = WifiManager::GetInstance();
    if (restore_wifi || resume_cellular)
        wifi.StopStation();
    if (restore_wifi &&
        !SsidManager::GetInstance().RestoreListChecked(wifi_trial_previous_networks_))
        ESP_LOGE(TAG, "Cannot restore Wi-Fi credentials after the network preference save failed");
    for (auto& entry : wifi_trial_previous_networks_)
        std::fill(entry.password.begin(), entry.password.end(), '\0');
    wifi_trial_previous_networks_.clear();
    if (resume_cellular)
        cellular_->SetPaused(false);
    else if (restore_wifi)
        wifi.StartStation();
    CompleteTransportTrial(saved ? NetworkChoice::kWifi : network_.load());
    return !connected || saved;
}

const char* NetworkBoard::GetNetworkStateIcon() {
    if (!UsesCellularNetwork())
        return WifiBoard::GetNetworkStateIcon();
    return cellular_->IsReady() ? MATERIAL_SYMBOLS_SIGNAL_CELLULAR_ALT
                                : MATERIAL_SYMBOLS_ANDROID_CELL_4_BAR_OFF;
}

bool NetworkBoard::LoadCellularPreference() {
    nvs_handle_t handle;
    if (nvs_open("dino_net", NVS_READONLY, &handle) != ESP_OK)
        return false;
    char value[16]{};
    size_t size = sizeof(value);
    const auto result = nvs_get_str(handle, "network", value, &size);
    nvs_close(handle);
    return result == ESP_OK && std::strcmp(value, "cellular") == 0;
}

bool NetworkBoard::SaveCellularPreference(bool cellular) {
    nvs_handle_t handle;
    auto result = nvs_open("dino_net", NVS_READWRITE, &handle);
    if (result == ESP_OK) {
        result = cellular ? nvs_set_str(handle, "network", "cellular")
                          : nvs_erase_key(handle, "network");
        if (!cellular && result == ESP_ERR_NVS_NOT_FOUND)
            result = ESP_OK;
        if (result == ESP_OK)
            result = nvs_commit(handle);
        nvs_close(handle);
    }
    if (result == ESP_OK)
        cellular_saved_.store(cellular);
    else
        ESP_LOGE(TAG, "Cannot save network preference: %s", esp_err_to_name(result));
    return result == ESP_OK;
}

bool NetworkBoard::BeginTransportTrial() {
    if (transport_trial_.exchange(true))
        return false;
    StaticSemaphore_t completion_storage;
    auto done = xSemaphoreCreateBinaryStatic(&completion_storage);
    bool prepared = false;
    Application::GetInstance().PrepareNetworkTransportSwitch([this, done, &prepared](bool ok) {
        if (ok && !IsNetworkShuttingDown()) {
            ForwardNetworkEvent(NetworkEvent::Disconnected);
            prepared = true;
        } else {
            transport_trial_.store(false);
        }
        xSemaphoreGive(done);
    });
    xSemaphoreTake(done, portMAX_DELAY);
    vSemaphoreDelete(done);
    return prepared;
}

void NetworkBoard::CompleteTransportTrial(NetworkChoice choice) {
    Application::GetInstance().Schedule([this, choice]() {
        network_.store(choice);
        transport_trial_.store(false);
        if (!IsNetworkAvailable()) {
            if (choice == NetworkChoice::kCellular)
                cellular_recovery_deadline_us_ = esp_timer_get_time() + kCellularRecoveryUs;
            return;
        }
        const auto name =
            choice == NetworkChoice::kCellular ? "4G" : WifiManager::GetInstance().GetSsid();
        ForwardNetworkEvent(NetworkEvent::Connected, name);
    });
}

void NetworkBoard::ForwardNetworkEvent(NetworkEvent event, const std::string& data) {
    if (UsesCellularNetwork() && event == NetworkEvent::Connected) {
        if (!cellular_->IsReady() || std::exchange(cellular_connected_reported_, true))
            return;
        cellular_recovery_deadline_us_ = 0;
    } else if (event == NetworkEvent::Disconnected) {
        cellular_connected_reported_ = false;
        if (UsesCellularNetwork() && cellular_recovery_deadline_us_ == 0)
            cellular_recovery_deadline_us_ = esp_timer_get_time() + kCellularRecoveryUs;
    }
    if (cloud_network_callback_)
        cloud_network_callback_(event, data);
}

void NetworkBoard::SetNetworkEventCallback(NetworkEventCallback callback) {
    cloud_network_callback_ = std::move(callback);
    WifiBoard::SetNetworkEventCallback([this](NetworkEvent event, const std::string& data) {
        if (!UsesCellularNetwork() && !transport_trial_.load() && !IsNetworkShuttingDown()) {
            if (cloud_network_callback_)
                cloud_network_callback_(event, data);
        }
    });
}

void NetworkBoard::FallbackToWifi(bool announce) {
    if (IsNetworkShuttingDown() || !UsesCellularNetwork() || cellular_->IsReady() ||
        transport_trial_.exchange(true))
        return;
    Application::GetInstance().PrepareNetworkTransportSwitch(
        [this, announce](bool prepared) {
            if (IsNetworkShuttingDown()) {
                transport_trial_.store(false);
                return;
            }
            if (cellular_->IsReady()) {
                // A PDP session may recover while the old protocol closes.
                if (prepared)
                    cellular_connected_reported_ = false;
                transport_trial_.store(false);
                ForwardNetworkEvent(NetworkEvent::Connected, "4G");
                return;
            }
            if (!prepared) {
                transport_trial_.store(false);
                cellular_recovery_deadline_us_ = esp_timer_get_time() + kCellularRecoveryUs;
                return;
            }
            const bool saved_wifi = SsidManager::GetInstance().HasSavedNetwork();
            if (!saved_wifi && !cellular_->Absent()) {
                // Credentials can be cleared while the previous protocol closes.
                transport_trial_.store(false);
                cellular_recovery_deadline_us_ = 0;
                AnnounceCellularFailure(false);
                return;
            }
            cellular_->SetPaused(true);
            cellular_connected_reported_ = false;
            cellular_recovery_deadline_us_ = 0;
            network_.store(NetworkChoice::kWifi);
            transport_trial_.store(false);
            ESP_LOGI(TAG, "4G unavailable; selecting Wi-Fi (saved network=%d)", saved_wifi);
            if (announce)
                AnnounceCellularFailure(saved_wifi);
            WifiManager::GetInstance().StartStation();
        },
        [this] { return !cellular_->IsReady(); });
}

void NetworkBoard::AnnounceCellularFailure(bool falling_back) {
    Application::GetInstance().Alert(
        "4G 暂不可用", falling_back ? "正在切换到 Wi-Fi" : "请用小程序配置 Wi-Fi", "warning", {});
    RequestInteractionPrompt(falling_back ? InteractionPrompt::kCellularToWifi
                                          : InteractionPrompt::kOfflineChat);
}

void NetworkBoard::OnNetworkTick() {
    if (!UsesCellularNetwork() || cellular_->IsReady() || transport_trial_.load() ||
        IsNetworkShuttingDown() || cellular_recovery_deadline_us_ == 0 ||
        esp_timer_get_time() < cellular_recovery_deadline_us_)
        return;
    cellular_recovery_deadline_us_ = 0;
    if (cellular_->Absent() || SsidManager::GetInstance().HasSavedNetwork())
        FallbackToWifi(HasSavedCellularNetwork() || !cellular_->Absent());
    else
        AnnounceCellularFailure(false);
}

}  // namespace wzh
#endif
