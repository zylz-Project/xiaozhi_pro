#ifndef WZH_WEB_CONSOLE_H_
#define WZH_WEB_CONSOLE_H_

#include <array>
#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <esp_http_server.h>
#include <esp_netif.h>
#include <cJSON.h>

#include "wzh_audio_hub.h"
#include "wzh_audio_player.h"
#include "wzh_audio_store.h"
#include "wzh_developer_session.h"

namespace wzh {
class FactoryReset;

// Developer console on the local station network. User controls use BLE.
class WebConsole {
public:
    struct Options {
        AudioStore* store = nullptr;
        AudioPlayer* player = nullptr;
        AudioHub* hub = nullptr;
        std::string product_name;
        std::string build_name;
        // Board-specific status fields (conversation, servo power, ...).
        std::function<void(cJSON*)> status_extra;
        std::function<void(cJSON*)> sensor_status;
        std::function<void(bool)> maintenance;
        std::function<bool(int&)> live_battery_level;
        std::function<bool()> center;
        std::function<bool(bool)> set_touch_sw4_isolated;
        // Optional board-specific credential storage; never include the key in status.
        std::function<bool(const std::string&)> save_ali_key;
        std::function<bool()> has_ali_key;
        std::function<bool(const std::string&)> save_ali_voice;
        std::function<std::string()> ali_voice;
        std::function<std::string()> previous_ali_voice;
        std::function<bool()> restore_ali_voice;
        std::function<const char*()> voice_enrollment_status;
        std::function<const char*()> voice_enrollment_failure;
        std::function<bool()> preview_ali_voice;
        std::function<bool()> cancel_voice;
        std::function<const char*()> voice_preview_status;
        std::function<uint32_t(const std::string&, const std::string&, const std::string&)>
            voice_command;
        std::function<uint32_t(uint8_t*, size_t)> voice_upload;
        std::function<bool(const std::string&)> voice_device_record;
        std::function<void(cJSON*)> voice_status_extra;
        std::function<bool()> begin_factory_reset;
        std::function<bool()> factory_reset_prepared;
        std::function<void()> end_factory_reset;
    };

    WebConsole();
    ~WebConsole();

    void Configure(Options options);
    bool Start();
    void Stop();
    bool started() const { return started_.load(); }
    bool maintenance_active() const { return maintenance_active_.load(); }

    // BLE requests the compact status without the LAN telemetry or voice catalog.
    void BuildStatus(cJSON* root, bool include_voice = true);

    // Non-HTTP entry points for factory reset, shared with the BLE transport.
    // StartFactoryReset does not validate a confirmation string; callers own
    // that policy. On failure it returns false and fills code/message.
    bool StartFactoryReset(std::string& code, std::string& message, uint32_t* request = nullptr);
    void FactoryResetStatus(cJSON* out);

private:
    static void StartTaskEntry(void* arg);
    void StartTask();
    bool StartHttpServer();
    void StopHttpServer();

    static constexpr size_t kMaxRoutes = 27;
    struct RouteSlot {
        WebConsole* owner = nullptr;
        esp_err_t (*handler)(httpd_req_t*) = nullptr;
    };
    static esp_err_t GuardedDispatch(httpd_req_t* req);
    static esp_err_t GuardedError(httpd_req_t* req, httpd_err_code_t error);
    static esp_err_t HandleRoot(httpd_req_t* req);
    static esp_err_t HandleAsset(httpd_req_t* req);
    static esp_err_t HandleStatus(httpd_req_t* req);
    static esp_err_t HandleAudio(httpd_req_t* req);
    static esp_err_t HandlePlay(httpd_req_t* req);
    static esp_err_t HandleStop(httpd_req_t* req);
    static esp_err_t HandleChat(httpd_req_t* req);
    static esp_err_t HandleHubStatus(httpd_req_t* req);
    static esp_err_t HandleHubCheck(httpd_req_t* req);
    static esp_err_t HandleHubDiff(httpd_req_t* req);
    static esp_err_t HandleHubUpdate(httpd_req_t* req);
    static esp_err_t HandleDeveloperLogin(httpd_req_t* req);
    static esp_err_t HandleDeveloperLogout(httpd_req_t* req);
    static esp_err_t HandleDeveloperStatus(httpd_req_t* req);
    static esp_err_t HandleDeveloperVolume(httpd_req_t* req);
    static esp_err_t HandleDeveloperTouchSw4(httpd_req_t* req);
    static esp_err_t HandleDeveloperOta(httpd_req_t* req);
    static esp_err_t HandleDeveloperFactoryReset(httpd_req_t* req);
    static esp_err_t HandleDeveloperVoiceConfig(httpd_req_t* req);
    static esp_err_t HandleDeveloperVoicePreviewStatus(httpd_req_t* req);
    static esp_err_t HandleDeveloperVoiceManage(httpd_req_t* req);
    static esp_err_t HandleDeveloperVoiceUpload(httpd_req_t* req);
    static esp_err_t HandleDeveloperCenter(httpd_req_t* req);
    static esp_err_t HandleDeveloperDemo(httpd_req_t* req);
    static esp_err_t HandleDeveloperErase(httpd_req_t* req);
    bool RequireDeveloper(httpd_req_t* req);
    void StartErase();
    static void EraseTaskEntry(void* arg);
    void EraseTask();
    void FinishErase(bool ok, const std::string& message);

    static bool ReadJsonBody(httpd_req_t* req, cJSON** root);
    static esp_err_t SendJson(httpd_req_t* req, cJSON* root, const char* status = nullptr);
    static esp_err_t SendError(httpd_req_t* req, int status, const char* code);
    void AddStatus(cJSON* root, bool diagnostics = true);
    void AddHubStatus(cJSON* root);

    Options options_;
    std::unique_ptr<FactoryReset> factory_reset_;
    std::array<RouteSlot, kMaxRoutes> routes_{};
    size_t route_count_ = 0;
    std::mutex lifecycle_mutex_;
    std::atomic<bool> started_{false};
    // IDF 6.0.2 can leave listener sockets open when httpd_start fails after
    // creating them. Do not repeatedly create bootstrap tasks in that state.
    std::atomic<bool> server_start_failed_{false};
    std::atomic<int64_t> last_start_deferral_us_{0};
    httpd_handle_t server_ = nullptr;
    DeveloperSession developer_;
    std::atomic<bool> maintenance_active_{false};
    std::atomic<bool> factory_reset_prepared_{false};
    std::atomic<bool> hub_maintenance_reserved_{false};
    std::mutex job_mutex_;
    bool erase_ok_ = false;
    std::string erase_message_ = "尚未执行擦除";
};

}  // namespace wzh

#endif  // WZH_WEB_CONSOLE_H_
