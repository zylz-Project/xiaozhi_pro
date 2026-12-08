#include "wzh_factory_reset.h"

#include <esp_log.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <nvs.h>
#include <algorithm>

#include "board.h"
#include "ssid_manager.h"
#include "voice_tts/voice_manager.h"
#include "voice_tts/voice_reservation.h"
#include "wzh_factory_reset_policy.h"
#include "wzh_onboarding.h"
#include "wzh_onboarding_store.h"

namespace wzh {
namespace {
uint64_t Now() { return static_cast<uint64_t>(esp_timer_get_time()) / 1000; }

bool ClearOnboarding() {
    StopOnboarding();
    const auto deadline = Now() + 8000;
    while (IsOnboardingWorkerRunning() && Now() < deadline)
        vTaskDelay(pdMS_TO_TICKS(20));
    if (IsOnboardingWorkerRunning())
        return false;
    // Clear the portal-era flag before resetting the resumable guide.
    nvs_handle_t handle;
    if (nvs_open("wzh_web", NVS_READWRITE, &handle) != ESP_OK)
        return false;
    auto result = nvs_erase_key(handle, "setup_guide");
    if (result == ESP_OK)
        result = nvs_commit(handle);
    nvs_close(handle);
    return (result == ESP_OK || result == ESP_ERR_NVS_NOT_FOUND) && ResetOnboardingProgress();
}

bool ClearSavedNetworks() {
    auto& networks = SsidManager::GetInstance();
    auto previous = networks.GetSsidList();
    const bool wifi_cleared = networks.ClearChecked();
    const bool cleared = wifi_cleared && Board::GetInstance().ClearNetworkPreference();
    if (wifi_cleared && !cleared && !networks.RestoreListChecked(previous))
        ESP_LOGE("WzhReset", "Cannot restore Wi-Fi credentials after reset failed");
    for (auto& entry : previous)
        std::fill(entry.password.begin(), entry.password.end(), '\0');
    return cleared;
}
}  // namespace

void FactoryReset::ResetTask(void* arg) {
    static_cast<FactoryReset*>(arg)->RunReset();
    vTaskDelete(nullptr);
}

void FactoryReset::RunReset() {
    using Phase = FactoryResetPolicy::Phase;
    FactoryResetPolicy::Operations operations;
    operations.validate = [this]() {
        const auto deadline = Now() + 5000;
        while (options_.factory_reset_prepared && !options_.factory_reset_prepared() &&
               Now() < deadline)
            vTaskDelay(pdMS_TO_TICKS(20));
        return options_.factory_reset_prepared && options_.factory_reset_prepared();
    };
    operations.reset_voices = [this]() -> const char* {
        auto progress = [this](size_t current, size_t total) {
            std::lock_guard<std::mutex> lock(mutex_);
            reset_phase_ = "deleting_cloud";
            reset_current_ = current;
            reset_total_ = total;
        };
        auto local = [this]() {
            std::lock_guard<std::mutex> lock(mutex_);
            reset_phase_ = "clearing_local";
        };
        const auto status = voice_tts::ResetManagedVoices(
            []() { return !Board::GetInstance().IsNetworkAvailable(); }, progress, local);
        using Voice = voice_tts::VoiceOperation;
        switch (status) {
            case Voice::kOk:
                return nullptr;
            case Voice::kBusy:
                return "RESET_VOICE_BUSY";
            case Voice::kConfig:
                return "RESET_VOICE_CONFIG";
            case Voice::kCancelled:
                return "RESET_VOICE_OFFLINE";
            case Voice::kNetwork:
                return "RESET_VOICE_CLOUD_FAILED";
            case Voice::kUncertain:
                return "RESET_VOICE_UNCERTAIN";
            default:
                return "RESET_VOICE_SAVE_FAILED";
        }
    };
    operations.clear_onboarding = ClearOnboarding;
    operations.clear_wifi = ClearSavedNetworks;
    operations.report = [this](const FactoryResetPolicy::Progress& progress) {
        std::lock_guard<std::mutex> lock(mutex_);
        switch (progress.phase) {
            case Phase::kChecking:
                reset_phase_ = "checking";
                break;
            case Phase::kCheckingVoiceRecords:
                reset_phase_ = "checking";
                break;
            case Phase::kClearingOnboarding:
                reset_phase_ = "clearing_onboarding";
                break;
            case Phase::kClearingWifi:
                reset_phase_ = "clearing_wifi";
                break;
            case Phase::kDone:
                reset_phase_ = "rebooting";
                break;
            case Phase::kFailed:
                reset_phase_ = "failed";
                break;
        }
        reset_error_ = progress.error;
    };
    const bool ok = FactoryResetPolicy::Run(operations);
    if (ok) {
        vTaskDelay(pdMS_TO_TICKS(1200));
        esp_restart();
    }
    // The reset stopped the tutorial worker before clearing NVS. If it failed
    // before the reboot, the machine keeps running, so give the tutorial back.
    ResumeOnboardingAfterAbort();
    voice_tts::EndVoiceReset();
    if (options_.end_factory_reset)
        options_.end_factory_reset();
    reset_running_.store(false);
}

void FactoryReset::FactoryResetStatus(cJSON* out) {
    std::string phase, error_code;
    size_t current, total;
    uint32_t request;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        phase = reset_phase_;
        error_code = reset_error_;
        current = reset_current_;
        total = reset_total_;
        request = reset_request_;
    }
    cJSON_AddBoolToObject(out, "ok", true);
    cJSON_AddNumberToObject(out, "request", request);
    cJSON_AddStringToObject(out, "phase", phase.c_str());
    cJSON_AddNumberToObject(out, "current", current);
    cJSON_AddNumberToObject(out, "total", total);
    if (!error_code.empty()) {
        auto* error = cJSON_AddObjectToObject(out, "error");
        if (error) {
            cJSON_AddStringToObject(error, "code", error_code.c_str());
            const char* message = "恢复失败，已保留 Wi-Fi，请重试。";
            if (error_code == "RESET_NOT_ALLOWED")
                message = "设备未能暂停当前操作，已保留 Wi-Fi，请稍后重试。";
            else if (error_code == "RESET_VOICE_BUSY")
                message = "语音服务正在处理，已保留 Wi-Fi，请稍后重试。";
            else if (error_code == "RESET_VOICE_CONFIG")
                message = "有待清理的复刻音色，已保留 Wi-Fi。请检查语音服务 Key 后重试。";
            else if (error_code == "RESET_VOICE_OFFLINE")
                message = "清理复刻音色需要联网，已保留 Wi-Fi。请恢复网络后重试。";
            else if (error_code == "RESET_VOICE_CLOUD_FAILED")
                message = "云端音色清理失败，已保留 Wi-Fi。请检查语音服务后重试。";
            else if (error_code == "RESET_VOICE_UNCERTAIN")
                message = "仍有待确认的音色创建，已保留 Wi-Fi。请稍后重试。";
            else if (error_code == "RESET_VOICE_SAVE_FAILED")
                message = "本地音色记录处理失败，已保留 Wi-Fi，请重试。";
            else if (error_code == "RESET_ONBOARDING_FAILED")
                message = "新手教程进度清理失败，已保留 Wi-Fi，请重试。";
            else if (error_code == "RESET_WIFI_FAILED")
                message = "Wi-Fi 凭据清理失败，请重试。";
            else if (error_code == "RESET_UNAVAILABLE")
                message = "设备暂时无法启动恢复任务，请稍后重试。";
            cJSON_AddStringToObject(error, "message", message);
        }
    }
}

bool FactoryReset::StartFactoryReset(std::string& code, std::string& message, uint32_t* request) {
    bool expected = false;
    if (!reset_running_.compare_exchange_strong(expected, true)) {
        code = "RESET_BUSY";
        message = "恢复出厂正在进行";
        return false;
    }
    if (!voice_tts::BeginVoiceReset()) {
        reset_running_.store(false);
        code = "VOICE_BUSY";
        message = "声音服务正在处理，请稍后重试";
        return false;
    }
    if (!options_.begin_factory_reset || !options_.begin_factory_reset()) {
        voice_tts::EndVoiceReset();
        reset_running_.store(false);
        code = "RESET_BUSY";
        message = "设备正在忙，请稍后重试";
        return false;
    }
    uint32_t started_request;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        reset_phase_ = "checking";
        reset_error_.clear();
        reset_current_ = reset_total_ = 0;
        started_request = ++reset_request_;
    }
    if (xTaskCreate(ResetTask, "wzh_reset", 12288, this, 2, nullptr) != pdPASS) {
        code = "RESET_UNAVAILABLE";
        message = "设备忙，请稍后重试";
        {
            std::lock_guard<std::mutex> lock(mutex_);
            reset_phase_ = "failed";
            reset_error_ = code;
        }
        voice_tts::EndVoiceReset();
        if (options_.end_factory_reset)
            options_.end_factory_reset();
        reset_running_.store(false);
        return false;
    }
    if (request)
        *request = started_request;
    code.clear();
    message.clear();
    return true;
}

}  // namespace wzh
