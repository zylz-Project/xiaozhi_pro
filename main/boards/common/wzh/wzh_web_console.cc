#include "wzh_web_console.h"

#include <netinet/in.h>
#include <sys/socket.h>
#include "wzh_factory_reset.h"
#include "wzh_voice_services.h"
#include "wzh_web_assets.h"
#include "wzh_web_peer.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include <esp_app_desc.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_mac.h>
#include <esp_ota_ops.h>
#include <esp_random.h>
#include <esp_timer.h>
#include <esp_wifi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <nvs.h>

#include "application.h"
#include "audio_codec.h"
#include "board.h"
#include "system_info.h"
#include "voice_tts/voice_identity.h"
#include "wifi_manager.h"
#include "wzh_flash.h"

#define TAG "WzhWebConsole"

namespace wzh {
namespace {

constexpr int kConsolePort = 8080;
constexpr int kConsoleCtrlPort = 32769;
constexpr size_t kMaxBody = 1024;
constexpr size_t kMaxUpdateFiles = 32;

const char* StateName(DeviceState state) {
    switch (state) {
        case kDeviceStateIdle:
            return "idle";
        case kDeviceStateConnecting:
            return "connecting";
        case kDeviceStateListening:
            return "listening";
        case kDeviceStateSpeaking:
            return "speaking";
        case kDeviceStateStarting:
            return "starting";
        case kDeviceStateWifiConfiguring:
            return "wifi_configuring";
        case kDeviceStateActivating:
            return "activating";
        case kDeviceStateUpgrading:
            return "upgrading";
        case kDeviceStateAudioTesting:
            return "audio_testing";
        case kDeviceStateFatalError:
            return "fatal_error";
        default:
            return "unknown";
    }
}

const char* LayoutName(AudioStore::Layout layout) {
    switch (layout) {
        case AudioStore::Layout::kV3:
            return "v3";
        case AudioStore::Layout::kLegacy:
            return "v1/v2";
        case AudioStore::Layout::kUnreadable:
            return "unreadable";
        default:
            return "empty";
    }
}

const char* HttpStatusText(int status) {
    switch (status) {
        case 202:
            return "202 Accepted";
        case 400:
            return "400 Bad Request";
        case 403:
            return "403 Forbidden";
        case 404:
            return "404 Not Found";
        case 405:
            return "405 Method Not Allowed";
        case 409:
            return "409 Conflict";
        case 503:
            return "503 Service Unavailable";
        default:
            return "500 Internal Server Error";
    }
}

}  // namespace

WebConsole::WebConsole() = default;
WebConsole::~WebConsole() { Stop(); }

void WebConsole::Configure(Options options) {
    options_ = std::move(options);
    options_.begin_factory_reset = [this]() {
        auto& app = Application::GetInstance();
        const auto state = app.GetDeviceState();
        if ((state != kDeviceStateIdle && state != kDeviceStateListening &&
             state != kDeviceStateSpeaking && state != kDeviceStateConnecting) ||
            app.IsVoiceEnrollmentActive() || app.IsExternalVoicePreviewActive() ||
            Board::GetInstance().IsAudioMaintenanceActive() || VoiceManagementBusy() ||
            (options_.hub && options_.hub->job_running()) || !options_.player ||
            maintenance_active_.exchange(true))
            return false;
        factory_reset_prepared_.store(false);
        if (state != kDeviceStateIdle)
            app.StopInteraction();
        app.Schedule([this]() {
            if (options_.maintenance)
                options_.maintenance(true);
            if (options_.player)
                options_.player->SetMaintenance(true);
            factory_reset_prepared_.store(true);
        });
        return true;
    };
    options_.factory_reset_prepared = [this]() {
        return factory_reset_prepared_.load() && options_.player && options_.player->WorkerIdle() &&
               Application::GetInstance().GetDeviceState() == kDeviceStateIdle;
    };
    options_.end_factory_reset = [this]() {
        Application::GetInstance().Schedule([this]() {
            if (options_.player)
                options_.player->SetMaintenance(false);
            maintenance_active_.store(false);
            factory_reset_prepared_.store(false);
            if (options_.maintenance)
                options_.maintenance(false);
        });
    };
    factory_reset_ = std::make_unique<FactoryReset>(options_);
}

bool WebConsole::Start() {
    if (started_.load())
        return true;
    if (server_start_failed_.load())
        return false;
    // Starting the bootstrap and HTTP tasks at once needs two internal stacks.
    // Give user-facing audio and networking priority over the developer page.
    // Insufficient memory is transient; the idle tick can retry it safely.
    const size_t internal = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    const size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (internal < 48 * 1024 || largest < 12 * 1024) {
        const auto now = esp_timer_get_time();
        auto previous = last_start_deferral_us_.load();
        if ((!previous || now - previous >= 10000000) &&
            last_start_deferral_us_.compare_exchange_strong(previous, now)) {
            ESP_LOGI(TAG, "管理页等待内存恢复: internal=%u largest=%u",
                     static_cast<unsigned>(internal), static_cast<unsigned>(largest));
        }
        return false;
    }
    if (started_.exchange(true)) {
        return true;
    }
    if (xTaskCreate(StartTaskEntry, "wzh_console", 6144, this, 3, nullptr) != pdPASS) {
        started_.store(false);
        ESP_LOGE(TAG, "无法启动管理页任务");
        return false;
    }
    return true;
}

void WebConsole::Stop() {
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    started_.store(false);
    StopHttpServer();
    developer_.Lock();
}

void WebConsole::StartTaskEntry(void* arg) {
    static_cast<WebConsole*>(arg)->StartTask();
    vTaskDelete(nullptr);
}

void WebConsole::StartTask() {
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    if (!started_.load() || options_.store == nullptr) {
        started_.store(false);
        return;
    }
    if (WifiManager::GetInstance().IsConfigMode()) {
        // The provisioning portal owns WIFI_AP_DEF; retry on the next Connected event.
        started_.store(false);
        return;
    }
    if (options_.hub != nullptr) {
        // NVS/Wi-Fi are initialized by now; load server/token for the status page.
        options_.hub->EnsureInitialized();
    }
    if (!StartHttpServer()) {
        started_.store(false);
        return;
    }
    ESP_LOGI(TAG, "管理页服务已启动，端口=%d", kConsolePort);
}

esp_err_t WebConsole::GuardedDispatch(httpd_req_t* req) {
    auto* route = static_cast<RouteSlot*>(req->user_ctx);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    // The developer console is a LAN maintenance surface. Keep it off the open
    // device hotspot even after the user portal is gone; BLE is the setup path.
    uint32_t ip = 0;
    if (!WebPeerIpv4(httpd_req_to_sockfd(req), ip) || (ip & 0xffffff00U) == 0xc0a80400U)
        return httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "Forbidden");
    req->user_ctx = route->owner;
    if (req->method == HTTP_POST) {
        const size_t host_len = httpd_req_get_hdr_value_len(req, "Host");
        const size_t origin_len = httpd_req_get_hdr_value_len(req, "Origin");
        // Browsers always attach Origin to a cross-site POST; a missing Origin
        // is a CLI/tool request and cannot be a CSRF. Cookie auth is further
        // protected by SameSite=Strict.
        if (origin_len) {
            char host[128] = {}, origin[144] = {};
            const bool valid =
                host_len > 0 && host_len < sizeof(host) && origin_len < sizeof(origin) &&
                httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host)) == ESP_OK &&
                httpd_req_get_hdr_value_str(req, "Origin", origin, sizeof(origin)) == ESP_OK &&
                std::string(origin) == std::string("http://") + host;
            if (!valid) {
                req->user_ctx = route;
                return httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "Invalid origin");
            }
        }
    }
    // The console page and its read-only status/audio endpoints stay public on
    // the local network; every developer API except login/logout requires the
    // developer session token.
    const bool is_developer_uri = std::strncmp(req->uri, "/api/developer/", 15) == 0;
    const bool is_auth_uri = std::strcmp(req->uri, "/api/developer/login") == 0 ||
                             std::strcmp(req->uri, "/api/developer/logout") == 0;
    if (is_developer_uri && !is_auth_uri && !route->owner->RequireDeveloper(req)) {
        req->user_ctx = route;
        return ESP_OK;
    }
    if (req->method == HTTP_POST && !is_auth_uri &&
        (route->owner->maintenance_active() ||
         (route->owner->factory_reset_ && route->owner->factory_reset_->ResetActive()))) {
        req->user_ctx = route;
        httpd_resp_set_status(req, "503 Service Unavailable");
        return httpd_resp_send(req, "Maintenance active", HTTPD_RESP_USE_STRLEN);
    }
    const auto result = route->handler(req);
    req->user_ctx = route;
    return result;
}

esp_err_t WebConsole::GuardedError(httpd_req_t* req, httpd_err_code_t error) {
    uint32_t ip = 0;
    if (!WebPeerIpv4(httpd_req_to_sockfd(req), ip) || (ip & 0xffffff00U) == 0xc0a80400U)
        return httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "Forbidden");
    return httpd_resp_send_err(req, error, nullptr);
}

bool WebConsole::StartHttpServer() {
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = kConsolePort;
    config.ctrl_port = kConsoleCtrlPort;
    config.max_uri_handlers = kMaxRoutes;
    config.recv_wait_timeout = 3;
    config.stack_size = 8192;
    config.lru_purge_enable = true;
    config.uri_match_fn = httpd_uri_match_wildcard;

    const esp_err_t start_error = httpd_start(&server_, &config);
    if (start_error != ESP_OK) {
        // Some IDF failure paths have already opened sockets without exposing a
        // handle to close. Retrying can permanently conflict with the listener.
        // Keep BLE and user functions running; a reboot allows a fresh attempt.
        server_start_failed_.store(true);
        ESP_LOGE(TAG, "启动管理页 HTTP 服务失败 (%s)，本次开机不再重试",
                 esp_err_to_name(start_error));
        server_ = nullptr;
        return false;
    }

    if (httpd_register_err_handler(server_, HTTPD_404_NOT_FOUND, GuardedError) != ESP_OK ||
        httpd_register_err_handler(server_, HTTPD_405_METHOD_NOT_ALLOWED, GuardedError) != ESP_OK) {
        httpd_stop(server_);
        server_ = nullptr;
        return false;
    }
    route_count_ = 0;
    auto add = [this](const char* uri, httpd_method_t method, esp_err_t (*handler)(httpd_req_t*)) {
        if (route_count_ >= routes_.size())
            return false;
        auto& route = routes_[route_count_++];
        route = {this, handler};
        httpd_uri_t entry = {};
        entry.uri = uri;
        entry.method = method;
        entry.handler = GuardedDispatch;
        entry.user_ctx = &route;
        return httpd_register_uri_handler(server_, &entry) == ESP_OK;
    };

    const bool ok =
        add("/", HTTP_GET, HandleRoot) && add("/api/status", HTTP_GET, HandleStatus) &&
        add("/api/audio", HTTP_GET, HandleAudio) && add("/api/audio/play", HTTP_POST, HandlePlay) &&
        add("/api/audio/stop", HTTP_POST, HandleStop) &&
        add("/api/chat/toggle", HTTP_POST, HandleChat) &&
        add("/api/hub/status", HTTP_GET, HandleHubStatus) &&
        add("/api/hub/check", HTTP_POST, HandleHubCheck) &&
        add("/api/hub/diff", HTTP_GET, HandleHubDiff) &&
        add("/api/hub/update", HTTP_POST, HandleHubUpdate) &&
        add("/api/developer/login", HTTP_POST, HandleDeveloperLogin) &&
        add("/api/developer/logout", HTTP_POST, HandleDeveloperLogout) &&
        add("/api/developer/status", HTTP_GET, HandleDeveloperStatus) &&
        add("/api/developer/volume", HTTP_POST, HandleDeveloperVolume) &&
        add("/api/developer/touch/sw4", HTTP_POST, HandleDeveloperTouchSw4) &&
        add("/api/developer/ota", HTTP_GET, HandleDeveloperOta) &&
        add("/api/developer/ota", HTTP_POST, HandleDeveloperOta) &&
        add("/api/developer/factory-reset", HTTP_GET, HandleDeveloperFactoryReset) &&
        add("/api/developer/factory-reset", HTTP_POST, HandleDeveloperFactoryReset) &&
        add("/api/developer/voice-config", HTTP_POST, HandleDeveloperVoiceConfig) &&
        add("/api/developer/voice-preview/status", HTTP_GET, HandleDeveloperVoicePreviewStatus) &&
        add("/api/developer/voice-manage", HTTP_POST, HandleDeveloperVoiceManage) &&
        add("/api/developer/voice-upload", HTTP_POST, HandleDeveloperVoiceUpload) &&
        add("/api/developer/center", HTTP_POST, HandleDeveloperCenter) &&
        add("/api/developer/demo", HTTP_POST, HandleDeveloperDemo) &&
        add("/api/developer/flash/erase", HTTP_POST, HandleDeveloperErase) &&
        add("/*", HTTP_GET, HandleAsset);
    if (!ok) {
        ESP_LOGE(TAG, "注册管理页路由失败");
        httpd_stop(server_);
        server_ = nullptr;
    }
    return ok;
}

void WebConsole::StopHttpServer() {
    if (server_ != nullptr) {
        httpd_stop(server_);
        server_ = nullptr;
    }
}

bool WebConsole::ReadJsonBody(httpd_req_t* req, cJSON** root) {
    *root = nullptr;
    if (req->content_len <= 0 || req->content_len > static_cast<int>(kMaxBody)) {
        return false;
    }
    std::string body(static_cast<size_t>(req->content_len), '\0');
    size_t received = 0;
    const int64_t deadline = esp_timer_get_time() + 6000000;
    while (received < body.size()) {
        if (esp_timer_get_time() > deadline)
            return false;
        const int count = httpd_req_recv(req, body.data() + received, body.size() - received);
        if (count == HTTPD_SOCK_ERR_TIMEOUT)
            continue;
        if (count <= 0)
            return false;
        received += count;
    }
    const char* end = nullptr;
    *root = cJSON_ParseWithLengthOpts(body.c_str(), body.size() + 1, &end, true);
    if (!cJSON_IsObject(*root) || end != body.c_str() + body.size()) {
        cJSON_Delete(*root);
        *root = nullptr;
        return false;
    }
    return true;
}

esp_err_t WebConsole::SendJson(httpd_req_t* req, cJSON* root, const char* status) {
    char* text = cJSON_PrintUnformatted(root);
    if (text == nullptr) {
        return ESP_FAIL;
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    if (status != nullptr) {
        httpd_resp_set_status(req, status);
    }
    const esp_err_t err = httpd_resp_send(req, text, HTTPD_RESP_USE_STRLEN);
    cJSON_free(text);
    return err;
}

esp_err_t WebConsole::SendError(httpd_req_t* req, int status, const char* code) {
    cJSON* root = cJSON_CreateObject();
    if (root == nullptr) {
        return httpd_resp_send_500(req);
    }
    cJSON_AddBoolToObject(root, "ok", false);
    cJSON_AddStringToObject(root, "error", code);
    const esp_err_t err = SendJson(req, root, HttpStatusText(status));
    cJSON_Delete(root);
    return err;
}

void WebConsole::BuildStatus(cJSON* root, bool include_voice) {
    AddStatus(root, include_voice);
    AddHubStatus(root);
    if (include_voice && options_.voice_status_extra)
        options_.voice_status_extra(root);
}

void WebConsole::AddStatus(cJSON* root, bool diagnostics) {
    auto& app = Application::GetInstance();
    auto& board = Board::GetInstance();
    cJSON_AddStringToObject(root, "product", options_.product_name.c_str());
    cJSON_AddStringToObject(root, "build", options_.build_name.c_str());
    cJSON_AddStringToObject(root, "version", esp_app_get_description()->version);
    cJSON_AddNumberToObject(root, "uptime_s",
                            static_cast<double>(esp_timer_get_time()) / 1000000.0);
    cJSON_AddStringToObject(root, "state", StateName(app.GetDeviceState()));

    int level = 0;
    bool charging = false;
    bool discharging = false;
    cJSON* battery = cJSON_AddObjectToObject(root, "battery");
    if (battery != nullptr) {
        const bool available = board.GetBatteryLevel(level, charging, discharging);
        cJSON_AddBoolToObject(battery, "available", available);
        if (available) {
            cJSON_AddNumberToObject(battery, "level", level);
            cJSON_AddBoolToObject(battery, "charging", charging);
            cJSON_AddBoolToObject(battery, "discharging", discharging);
        }
    }
    float temperature = 0.0f;
    if (board.GetTemperature(temperature)) {
        cJSON_AddNumberToObject(root, "temperature_c", temperature);
    }

    auto& wifi = WifiManager::GetInstance();
    const bool wifi_connected = wifi.IsConnected();
    if (diagnostics) {
        const bool cellular = board.UsesCellularNetwork();
        const char* transport = cellular ? "cellular" : "wifi";
        cJSON_AddStringToObject(root, "transport",
                                board.IsNetworkProbing() ? "probing" : transport);
        cJSON_AddBoolToObject(root, "network_available", board.IsNetworkAvailable());
#if CONFIG_WZH_DINOSAUR_AT_DIAGNOSTIC
        if (cellular)
            cJSON_AddBoolToObject(root, "cellular_server_connected",
                                  app.IsCellularServerConnected());
#endif
        if (options_.sensor_status)
            options_.sensor_status(root);
    }
    cJSON* wifi_json = cJSON_AddObjectToObject(root, "wifi");
    if (wifi_json != nullptr) {
        cJSON_AddBoolToObject(wifi_json, "connected", wifi_connected);
        cJSON_AddStringToObject(wifi_json, "ssid", wifi.GetSsid().c_str());
        cJSON_AddStringToObject(wifi_json, "ip", wifi.GetIpAddress().c_str());
        cJSON_AddNumberToObject(wifi_json, "rssi", wifi.GetRssi());
        if (wifi_connected)
            cJSON_AddNumberToObject(wifi_json, "channel", wifi.GetChannel());
    }

    if (options_.store != nullptr) {
        auto* store = options_.store;
        cJSON* flash = cJSON_AddObjectToObject(root, "flash");
        if (flash != nullptr) {
            cJSON_AddStringToObject(flash, "type", wzh_flash_type_name());
            const auto directory = store->GetDirectoryStatus();
            cJSON_AddStringToObject(flash, "layout", LayoutName(directory.layout));
            if (directory.file_count >= 0)
                cJSON_AddNumberToObject(flash, "files", directory.file_count);
            cJSON_AddNumberToObject(flash, "used", static_cast<double>(store->used_bytes()));
            cJSON_AddNumberToObject(flash, "free", static_cast<double>(store->free_bytes()));
            cJSON_AddNumberToObject(flash, "capacity", static_cast<double>(store->capacity()));
            cJSON_AddBoolToObject(flash, "writing", store->IsWriting());
        }
    }

    cJSON* audio = cJSON_AddObjectToObject(root, "audio");
    if (audio != nullptr && options_.player != nullptr) {
        const auto motion = options_.player->GetMotionData();
        cJSON_AddBoolToObject(audio, "playing", options_.player->Playing());
        cJSON_AddNumberToObject(audio, "elapsed_ms", motion.elapsed_ms);
        cJSON_AddNumberToObject(audio, "duration_ms", motion.duration_ms);
        cJSON_AddStringToObject(audio, "current", options_.player->CurrentName().c_str());
        cJSON_AddNumberToObject(audio, "index", motion.sound_index);
        cJSON_AddNumberToObject(audio, "level", options_.player->GetTtsMotionData().level);
        cJSON_AddNumberToObject(audio, "attack", options_.player->GetTtsMotionData().attack);
    }

    auto* codec = board.GetAudioCodec();
    if (audio != nullptr && codec != nullptr) {
        cJSON_AddNumberToObject(audio, "volume", codec->output_volume());
        cJSON_AddBoolToObject(audio, "wake_running", app.GetAudioService().IsWakeWordRunning());
        cJSON_AddBoolToObject(audio, "input_enabled", codec->input_enabled());
        cJSON_AddBoolToObject(audio, "speaker_enabled", codec->output_enabled());
        cJSON_AddBoolToObject(audio, "capture_running",
                              app.GetAudioService().IsAudioProcessorRunning());
        cJSON_AddBoolToObject(audio, "playback_idle", app.GetAudioService().IsPlaybackIdle());
        const auto buffer = app.GetAudioService().GetPlaybackBufferStatus();
        cJSON_AddNumberToObject(audio, "decode_packets", buffer.decode_packets);
        cJSON_AddNumberToObject(audio, "pcm_frames", buffer.pcm_frames);
        cJSON_AddNumberToObject(audio, "buffered_ms", buffer.buffered_ms);
        cJSON_AddNumberToObject(audio, "rebuffer_count", buffer.rebuffer_count);
        cJSON_AddNumberToObject(audio, "queue_full_count", buffer.queue_full_count);
    }
    cJSON_AddBoolToObject(root, "maintenance", maintenance_active_.load());
    if (options_.status_extra) {
        options_.status_extra(root);
    }
}

void WebConsole::AddHubStatus(cJSON* root) {
    cJSON* hub_json = cJSON_AddObjectToObject(root, "hub");
    if (hub_json == nullptr) {
        return;
    }
    auto* hub = options_.hub;
    if (hub == nullptr) {
        cJSON_AddBoolToObject(hub_json, "available", false);
        return;
    }
    cJSON_AddBoolToObject(hub_json, "available", true);
    cJSON_AddStringToObject(hub_json, "status", AudioHub::StatusName(hub->status()));
    cJSON_AddBoolToObject(hub_json, "manual", true);
    cJSON_AddBoolToObject(hub_json, "activated", hub->activated());
    cJSON_AddStringToObject(hub_json, "device_id", hub->device_id().c_str());
    cJSON_AddStringToObject(hub_json, "revision", hub->revision().c_str());
    cJSON_AddStringToObject(hub_json, "activation_code",
                            hub->activated() ? "" : hub->activation_code().c_str());
    cJSON_AddBoolToObject(hub_json, "job_running", hub->job_running());
    cJSON_AddBoolToObject(hub_json, "job_ok", hub->job_ok());
    cJSON_AddStringToObject(hub_json, "job_message", hub->job_message().c_str());
    cJSON_AddBoolToObject(hub_json, "has_diff", hub->has_diff());
    cJSON_AddStringToObject(hub_json, "checked_revision", hub->checked_revision().c_str());
}

esp_err_t WebConsole::HandleRoot(httpd_req_t* req) { return SendWebAsset(req, "developer.html"); }

esp_err_t WebConsole::HandleAsset(httpd_req_t* req) {
    const std::string_view uri(req->uri);
    if (uri == "/favicon.ico") {
        httpd_resp_set_status(req, "204 No Content");
        return httpd_resp_send(req, nullptr, 0);
    }
    if (uri.rfind("/css/", 0) != 0 && uri.rfind("/js/", 0) != 0 && uri.rfind("/assets/", 0) != 0)
        return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Not found");
    return SendWebAsset(req, uri.substr(0, uri.find('?')).substr(1));
}

esp_err_t WebConsole::HandleStatus(httpd_req_t* req) {
    auto* self = static_cast<WebConsole*>(req->user_ctx);
    cJSON* root = cJSON_CreateObject();
    if (root == nullptr) {
        return httpd_resp_send_500(req);
    }
    self->AddStatus(root);
    const esp_err_t err = SendJson(req, root);
    cJSON_Delete(root);
    return err;
}

esp_err_t WebConsole::HandleAudio(httpd_req_t* req) {
    auto* self = static_cast<WebConsole*>(req->user_ctx);
    if (self->options_.store == nullptr) {
        return SendError(req, 500, "flash_unavailable");
    }
    auto* store = self->options_.store;
    cJSON* root = cJSON_CreateObject();
    if (root == nullptr) {
        return httpd_resp_send_500(req);
    }
    cJSON_AddStringToObject(root, "flash_type", wzh_flash_type_name());
    cJSON_AddStringToObject(root, "layout", LayoutName(store->GetDirectoryStatus().layout));
    cJSON_AddNumberToObject(root, "used", static_cast<double>(store->used_bytes()));
    cJSON_AddNumberToObject(root, "free", static_cast<double>(store->free_bytes()));
    cJSON_AddBoolToObject(root, "writing", store->IsWriting());
    cJSON* pairs = cJSON_AddArrayToObject(root, "paired");
    if (pairs) {
        for (size_t i = 0; i < user_pair_count; ++i) {
            const auto& pair = user_pairs[i];
            cJSON* item = cJSON_CreateObject();
            if (!item)
                continue;
            cJSON_AddNumberToObject(item, "index", kUserPairIndexBase + i);
            cJSON_AddStringToObject(item, "name", pair.name);
            cJSON_AddStringToObject(item, "category", "animal");
            cJSON_AddBoolToObject(item, "paired", true);
            cJSON_AddStringToObject(item, "source", "firmware_user_pair");
            cJSON_AddNumberToObject(item, "size", pair.audio_size);
            cJSON_AddNumberToObject(item, "duration_ms", pair.audio_ms);
            cJSON_AddNumberToObject(item, "motion_ms", pair.motion_ms);
            cJSON_AddNumberToObject(item, "motion_frames", pair.frame_count);
            cJSON_AddItemToArray(pairs, item);
        }
    }
    cJSON* files = cJSON_AddArrayToObject(root, "files");
    if (files != nullptr) {
        const auto snapshot = store->Snapshot();
        for (size_t i = 0; i < snapshot.size(); ++i) {
            const auto& file = snapshot[i];
            cJSON* item = cJSON_CreateObject();
            if (item == nullptr) {
                continue;
            }
            cJSON_AddNumberToObject(item, "index", static_cast<double>(i));
            cJSON_AddStringToObject(item, "name", file.name);
            cJSON_AddStringToObject(item, "category", file.category);
            cJSON_AddNumberToObject(item, "size", file.size);
            cJSON_AddNumberToObject(item, "duration_ms", file.duration_ms);
            cJSON_AddItemToArray(files, item);
        }
    }
    const esp_err_t err = SendJson(req, root);
    cJSON_Delete(root);
    return err;
}

esp_err_t WebConsole::HandlePlay(httpd_req_t* req) {
    auto* self = static_cast<WebConsole*>(req->user_ctx);
    if (self->maintenance_active())
        return SendError(req, 409, "maintenance_active");
    if (self->options_.store == nullptr || self->options_.player == nullptr) {
        return SendError(req, 500, "audio_unavailable");
    }
    cJSON* root = nullptr;
    if (!ReadJsonBody(req, &root)) {
        return SendError(req, 400, "invalid_json");
    }
    int target = -1;
    cJSON* name = cJSON_GetObjectItem(root, "name");
    cJSON* index = cJSON_GetObjectItem(root, "index");
    if (cJSON_IsString(name) && name->valuestring != nullptr) {
        target = self->options_.player->FindSoundIndex(name->valuestring);
    } else if (cJSON_IsNumber(index) && std::isfinite(index->valuedouble) &&
               index->valuedouble >= 0 && index->valuedouble < 32 + user_pair_count &&
               std::floor(index->valuedouble) == index->valuedouble) {
        target = static_cast<int>(index->valuedouble);
    }
    cJSON_Delete(root);
    if (target < 0) {
        return SendError(req, 404, "not_found");
    }
    if (!self->options_.player->PlayIndex(target)) {
        return SendError(req, 409, "busy_or_conversation");
    }
    cJSON* out = cJSON_CreateObject();
    if (out == nullptr) {
        return httpd_resp_send_500(req);
    }
    cJSON_AddBoolToObject(out, "ok", true);
    cJSON_AddNumberToObject(out, "index", target);
    const esp_err_t err = SendJson(req, out, "202 Accepted");
    cJSON_Delete(out);
    return err;
}

esp_err_t WebConsole::HandleStop(httpd_req_t* req) {
    auto* self = static_cast<WebConsole*>(req->user_ctx);
    if (Application::GetInstance().GetDeviceState() != kDeviceStateIdle ||
        self->maintenance_active())
        return SendError(req, 409, "busy_or_conversation");
    // Serialize with conversation entry and recheck the local owner on the main
    // task. Stopping an absent preview must never reset a cloud reply decoder.
    Application::GetInstance().Schedule([self]() {
        if (Application::GetInstance().GetDeviceState() == kDeviceStateIdle &&
            !self->maintenance_active() && self->options_.player != nullptr &&
            self->options_.player->Playing())
            self->options_.player->StopPlayback();
    });
    cJSON* out = cJSON_CreateObject();
    if (out == nullptr) {
        return httpd_resp_send_500(req);
    }
    cJSON_AddBoolToObject(out, "ok", true);
    const esp_err_t err = SendJson(req, out);
    cJSON_Delete(out);
    return err;
}

esp_err_t WebConsole::HandleChat(httpd_req_t* req) {
    auto* self = static_cast<WebConsole*>(req->user_ctx);
    if (self->maintenance_active())
        return SendError(req, 409, "maintenance_active");
    if (Board::GetInstance().IsOnboardingBlockingConversation())
        return SendError(req, 409, "tutorial_active");
    Application::GetInstance().ToggleConversation();
    cJSON* out = cJSON_CreateObject();
    if (out == nullptr) {
        return httpd_resp_send_500(req);
    }
    cJSON_AddBoolToObject(out, "ok", true);
    const esp_err_t err = SendJson(req, out);
    cJSON_Delete(out);
    return err;
}

esp_err_t WebConsole::HandleHubStatus(httpd_req_t* req) {
    auto* self = static_cast<WebConsole*>(req->user_ctx);
    if (!self->RequireDeveloper(req))
        return ESP_OK;
    cJSON* root = cJSON_CreateObject();
    if (root == nullptr) {
        return httpd_resp_send_500(req);
    }
    self->AddHubStatus(root);
    const esp_err_t err = SendJson(req, root);
    cJSON_Delete(root);
    return err;
}

esp_err_t WebConsole::HandleHubCheck(httpd_req_t* req) {
    auto* self = static_cast<WebConsole*>(req->user_ctx);
    if (!self->RequireDeveloper(req))
        return ESP_OK;
    if (self->maintenance_active())
        return SendError(req, 409, "maintenance_active");
    if (self->options_.hub == nullptr || !self->options_.hub->RequestCheck()) {
        return SendError(req, 409, "job_running_or_unavailable");
    }
    cJSON* out = cJSON_CreateObject();
    if (out == nullptr) {
        return httpd_resp_send_500(req);
    }
    cJSON_AddBoolToObject(out, "ok", true);
    const esp_err_t err = SendJson(req, out, "202 Accepted");
    cJSON_Delete(out);
    return err;
}

esp_err_t WebConsole::HandleHubDiff(httpd_req_t* req) {
    auto* self = static_cast<WebConsole*>(req->user_ctx);
    if (!self->RequireDeveloper(req))
        return ESP_OK;
    cJSON* root = cJSON_CreateObject();
    if (root == nullptr) {
        return httpd_resp_send_500(req);
    }
    auto* hub = self->options_.hub;
    const bool ready = hub != nullptr && hub->has_diff();
    cJSON_AddBoolToObject(root, "ready", ready);
    if (ready) {
        cJSON_AddStringToObject(root, "revision", hub->checked_revision().c_str());
        cJSON* items = cJSON_AddArrayToObject(root, "items");
        if (items != nullptr) {
            for (const auto& entry : hub->diff()) {
                cJSON* item = cJSON_CreateObject();
                if (item == nullptr) {
                    continue;
                }
                cJSON_AddStringToObject(item, "name", entry.name.c_str());
                cJSON_AddStringToObject(item, "state", entry.state.c_str());
                cJSON_AddStringToObject(item, "category", entry.category.c_str());
                cJSON_AddNumberToObject(item, "local", entry.local_size);
                cJSON_AddNumberToObject(item, "remote", entry.remote_size);
                cJSON_AddItemToArray(items, item);
            }
        }
    }
    const esp_err_t err = SendJson(req, root);
    cJSON_Delete(root);
    return err;
}

esp_err_t WebConsole::HandleHubUpdate(httpd_req_t* req) {
    auto* self = static_cast<WebConsole*>(req->user_ctx);
    if (!self->RequireDeveloper(req))
        return ESP_OK;
    if (self->maintenance_active())
        return SendError(req, 409, "maintenance_active");
    if (self->options_.hub == nullptr) {
        return SendError(req, 409, "hub_unavailable");
    }
    cJSON* root = nullptr;
    if (!ReadJsonBody(req, &root)) {
        return SendError(req, 400, "invalid_json");
    }
    std::vector<std::string> names;
    cJSON* items = cJSON_GetObjectItem(root, "names");
    const int count = cJSON_IsArray(items) ? cJSON_GetArraySize(items) : 0;
    bool valid = count > 0 && count <= static_cast<int>(kMaxUpdateFiles);
    for (int i = 0; valid && i < count; ++i) {
        const auto* item = cJSON_GetArrayItem(items, i);
        valid = cJSON_IsString(item) && item->valuestring != nullptr &&
                item->valuestring[0] != '\0' && std::strlen(item->valuestring) < 64;
        if (valid) {
            valid = std::find(names.begin(), names.end(), item->valuestring) == names.end();
            if (valid)
                names.emplace_back(item->valuestring);
        }
    }
    cJSON_Delete(root);
    if (!valid)
        return SendError(req, 400, "invalid_selection");
    if (!self->options_.hub->RequestUpdate(names)) {
        return SendError(req, 409, "job_running_or_unavailable");
    }
    cJSON* out = cJSON_CreateObject();
    if (out == nullptr) {
        return httpd_resp_send_500(req);
    }
    cJSON_AddBoolToObject(out, "ok", true);
    cJSON_AddNumberToObject(out, "count", static_cast<double>(names.size()));
    const esp_err_t err = SendJson(req, out, "202 Accepted");
    cJSON_Delete(out);
    return err;
}

bool WebConsole::RequireDeveloper(httpd_req_t* req) {
    char token[33] = {};
    const size_t size = httpd_req_get_hdr_value_len(req, "X-Developer-Token");
    bool valid = size == 32 && httpd_req_get_hdr_value_str(req, "X-Developer-Token", token,
                                                           sizeof(token)) == ESP_OK;
    if (!valid) {
        const size_t cookie_len = httpd_req_get_hdr_value_len(req, "Cookie");
        if (cookie_len && cookie_len <= 512) {
            std::string cookie(cookie_len + 1, '\0');
            if (httpd_req_get_hdr_value_str(req, "Cookie", cookie.data(), cookie.size()) ==
                ESP_OK) {
                size_t pos = 0;
                while (pos < cookie_len) {
                    while (pos < cookie_len && (cookie[pos] == ' ' || cookie[pos] == ';'))
                        ++pos;
                    const auto end = cookie.find(';', pos);
                    const auto part = std::string_view(cookie).substr(
                        pos, end == std::string::npos ? cookie_len - pos : end - pos);
                    if (part.size() == 41 && part.substr(0, 9) == "dev_sess=") {
                        std::memcpy(token, part.data() + 9, 32);
                        valid = true;
                        break;
                    }
                    if (end == std::string::npos)
                        break;
                    pos = end + 1;
                }
            }
        }
    }
    if (!valid || !developer_.Check(token, esp_timer_get_time() / 1000)) {
        SendError(req, 403, "developer_locked");
        return false;
    }
    return true;
}

esp_err_t WebConsole::HandleDeveloperLogin(httpd_req_t* req) {
    auto* self = static_cast<WebConsole*>(req->user_ctx);
    cJSON* body = nullptr;
    if (!ReadJsonBody(req, &body))
        return SendError(req, 400, "invalid_json");
    const auto* password = cJSON_GetObjectItem(body, "password");
    std::array<uint8_t, 16> random{};
    esp_fill_random(random.data(), random.size());
    const bool ok =
        cJSON_IsString(password) &&
        self->developer_.Unlock(password->valuestring, random, esp_timer_get_time() / 1000);
    cJSON_Delete(body);
    if (!ok && self->developer_.IsLocked(esp_timer_get_time() / 1000)) {
        httpd_resp_set_hdr(req, "Retry-After", "60");
        httpd_resp_set_status(req, "429 Too Many Requests");
        return httpd_resp_send(req, "{\"ok\":false,\"error\":\"rate_limited\"}",
                               HTTPD_RESP_USE_STRLEN);
    }
    if (!ok)
        return SendError(req, 403, "invalid_password");
    cJSON* out = cJSON_CreateObject();
    if (!out)
        return httpd_resp_send_500(req);
    const std::string cookie = std::string("dev_sess=") + self->developer_.token() +
                               "; HttpOnly; SameSite=Strict; Path=/; Max-Age=1800";
    httpd_resp_set_hdr(req, "Set-Cookie", cookie.c_str());
    cJSON_AddStringToObject(out, "token", self->developer_.token());
    cJSON_AddNumberToObject(out, "expires_in_s", DeveloperSession::kLifetimeMs / 1000);
    const auto result = SendJson(req, out);
    cJSON_Delete(out);
    return result;
}

esp_err_t WebConsole::HandleDeveloperLogout(httpd_req_t* req) {
    auto* self = static_cast<WebConsole*>(req->user_ctx);
    if (!self->RequireDeveloper(req))
        return ESP_OK;
    self->developer_.Lock();
    httpd_resp_set_hdr(req, "Set-Cookie",
                       "dev_sess=; HttpOnly; SameSite=Strict; Path=/; Max-Age=0");
    return httpd_resp_send(req, "{\"ok\":true}", HTTPD_RESP_USE_STRLEN);
}

esp_err_t WebConsole::HandleDeveloperStatus(httpd_req_t* req) {
    auto* self = static_cast<WebConsole*>(req->user_ctx);
    if (!self->RequireDeveloper(req))
        return ESP_OK;
    cJSON* out = cJSON_CreateObject();
    if (!out)
        return httpd_resp_send_500(req);
    self->BuildStatus(out);
    const auto* app_desc = esp_app_get_description();
    multi_heap_info_t internal_heap{};
    multi_heap_info_t psram_heap{};
    heap_caps_get_info(&internal_heap, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    heap_caps_get_info(&psram_heap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    cJSON_AddNumberToObject(out, "heap_free", heap_caps_get_free_size(MALLOC_CAP_8BIT));
    cJSON_AddNumberToObject(out, "heap_internal", internal_heap.total_free_bytes);
    cJSON_AddNumberToObject(out, "heap_internal_min", internal_heap.minimum_free_bytes);
    cJSON_AddNumberToObject(out, "heap_internal_largest", internal_heap.largest_free_block);
    cJSON_AddNumberToObject(out, "heap_psram", psram_heap.total_free_bytes);
    cJSON_AddNumberToObject(out, "heap_psram_min", psram_heap.minimum_free_bytes);
    cJSON_AddNumberToObject(out, "heap_psram_largest", psram_heap.largest_free_block);
    cJSON_AddStringToObject(out, "compiled", app_desc->date);
    cJSON_AddStringToObject(out, "compiled_time", app_desc->time);
    cJSON_AddStringToObject(out, "idf_version", app_desc->idf_ver);
    cJSON_AddStringToObject(out, "chip", SystemInfo::GetChipModelName().c_str());
    cJSON_AddStringToObject(out, "sta_mac", SystemInfo::GetMacAddress().c_str());
    cJSON_AddNumberToObject(out, "flash_bytes", SystemInfo::GetFlashSize());
    cJSON_AddNumberToObject(out, "psram_bytes", heap_caps_get_total_size(MALLOC_CAP_SPIRAM));
    if (const auto* running = esp_ota_get_running_partition()) {
        cJSON_AddStringToObject(out, "app_partition", running->label);
        cJSON_AddNumberToObject(out, "app_partition_bytes", running->size);
    }
    nvs_stats_t nvs_stats{};
    if (nvs_get_stats(nullptr, &nvs_stats) == ESP_OK) {
        cJSON_AddNumberToObject(out, "nvs_used_entries", nvs_stats.used_entries);
        cJSON_AddNumberToObject(out, "nvs_total_entries", nvs_stats.total_entries);
    }
    if (self->options_.has_ali_key && self->options_.ali_voice) {
        cJSON_AddBoolToObject(out, "ali_key_configured", self->options_.has_ali_key());
        cJSON_AddStringToObject(out, "ali_voice_id", self->options_.ali_voice().c_str());
        if (self->options_.previous_ali_voice)
            cJSON_AddStringToObject(out, "ali_previous_voice_id",
                                    self->options_.previous_ali_voice().c_str());
        if (self->options_.voice_enrollment_status)
            cJSON_AddStringToObject(out, "voice_enrollment_status",
                                    self->options_.voice_enrollment_status());
        if (self->options_.voice_enrollment_failure)
            cJSON_AddStringToObject(out, "voice_enrollment_failure",
                                    self->options_.voice_enrollment_failure());
        if (self->options_.voice_preview_status)
            cJSON_AddStringToObject(out, "voice_preview_status",
                                    self->options_.voice_preview_status());
    }
    cJSON* job = cJSON_AddObjectToObject(out, "erase");
    if (job) {
        std::lock_guard<std::mutex> lock(self->job_mutex_);
        cJSON_AddBoolToObject(job, "running", self->maintenance_active());
        cJSON_AddBoolToObject(job, "ok", self->erase_ok_);
        cJSON_AddStringToObject(job, "message", self->erase_message_.c_str());
    }
    const auto result = SendJson(req, out);
    cJSON_Delete(out);
    return result;
}

esp_err_t WebConsole::HandleDeveloperVoicePreviewStatus(httpd_req_t* req) {
    auto* self = static_cast<WebConsole*>(req->user_ctx);
    if (!self->RequireDeveloper(req))
        return ESP_OK;
    if (!self->options_.voice_preview_status)
        return SendError(req, 404, "voice_management_not_supported");
    cJSON* out = cJSON_CreateObject();
    if (!out)
        return httpd_resp_send_500(req);
    cJSON_AddBoolToObject(out, "ok", true);
    cJSON_AddStringToObject(out, "phase", self->options_.voice_preview_status());
    const auto result = SendJson(req, out);
    cJSON_Delete(out);
    return result;
}

esp_err_t WebConsole::HandleDeveloperVoiceManage(httpd_req_t* req) {
    auto* self = static_cast<WebConsole*>(req->user_ctx);
    if (!self->RequireDeveloper(req))
        return ESP_OK;
    if (!self->options_.voice_command)
        return SendError(req, 404, "voice_management_not_supported");
    cJSON* body = nullptr;
    if (!ReadJsonBody(req, &body))
        return SendError(req, 400, "invalid_json");
    const auto* action = cJSON_GetObjectItemCaseSensitive(body, "action");
    const auto* id = cJSON_GetObjectItemCaseSensitive(body, "id");
    const auto* name = cJSON_GetObjectItemCaseSensitive(body, "name");
    unsigned actions = 0, ids = 0, names = 0;
    for (const cJSON* field = body->child; field; field = field->next) {
        if (!field->string)
            continue;
        if (std::strcmp(field->string, "action") == 0)
            ++actions;
        else if (std::strcmp(field->string, "id") == 0)
            ++ids;
        else if (std::strcmp(field->string, "name") == 0)
            ++names;
    }
    bool valid = cJSON_IsObject(body) && actions == 1 && ids <= 1 && names <= 1 &&
                 cJSON_IsString(action) && action->valuestring &&
                 (!id || (cJSON_IsString(id) && id->valuestring)) &&
                 (!name || (cJSON_IsString(name) && name->valuestring));
    const uint32_t request =
        valid ? self->options_.voice_command(action->valuestring, id ? id->valuestring : "",
                                             name ? name->valuestring : "")
              : 0;
    cJSON_Delete(body);
    if (!request)
        return SendError(req, valid ? 409 : 400, "voice_management_unavailable");
    cJSON* out = cJSON_CreateObject();
    if (!out)
        return httpd_resp_send_500(req);
    cJSON_AddBoolToObject(out, "ok", true);
    cJSON_AddNumberToObject(out, "request", request);
    const auto result = SendJson(req, out, HttpStatusText(202));
    cJSON_Delete(out);
    return result;
}

esp_err_t WebConsole::HandleDeveloperVoiceUpload(httpd_req_t* req) {
    auto* self = static_cast<WebConsole*>(req->user_ctx);
    if (!self->RequireDeveloper(req))
        return ESP_OK;
    if (!self->options_.voice_upload)
        return SendError(req, 404, "voice_management_not_supported");
    constexpr size_t kMaxUpload = 20 * 16000 * 2 + 49;
    if (req->content_len <= 0 || static_cast<size_t>(req->content_len) > kMaxUpload)
        return SendError(req, 400, "invalid_audio_length");
    const size_t size = static_cast<size_t>(req->content_len);
    auto* data = static_cast<uint8_t*>(heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!data)
        return SendError(req, 500, "audio_memory_unavailable");
    size_t offset = 0;
    const int64_t deadline = esp_timer_get_time() + 30000000;
    while (offset < size && esp_timer_get_time() < deadline) {
        const int count = httpd_req_recv(req, reinterpret_cast<char*>(data + offset),
                                         std::min<size_t>(4096, size - offset));
        if (count == HTTPD_SOCK_ERR_TIMEOUT)
            continue;
        if (count <= 0)
            break;
        offset += static_cast<size_t>(count);
    }
    const uint32_t request = offset == size ? self->options_.voice_upload(data, size) : 0;
    if (request == 0) {
        heap_caps_free(data);
        return SendError(req, 400, "voice_upload_rejected");
    }
    char response[48];
    std::snprintf(response, sizeof(response), "{\"ok\":true,\"request\":%lu}",
                  static_cast<unsigned long>(request));
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_status(req, HttpStatusText(202));
    return httpd_resp_send(req, response, HTTPD_RESP_USE_STRLEN);
}

esp_err_t WebConsole::HandleDeveloperVoiceConfig(httpd_req_t* req) {
    auto* self = static_cast<WebConsole*>(req->user_ctx);
    if (!self->RequireDeveloper(req))
        return ESP_OK;
    cJSON* body = nullptr;
    if (!ReadJsonBody(req, &body))
        return SendError(req, 400, "invalid_json");
    const auto* kind = cJSON_GetObjectItemCaseSensitive(body, "kind");
    const auto* value = cJSON_GetObjectItemCaseSensitive(body, "value");
    unsigned fields = 0, kinds = 0, values = 0;
    for (const cJSON* field = body->child; field; field = field->next) {
        ++fields;
        if (field->string && std::strcmp(field->string, "kind") == 0)
            ++kinds;
        if (field->string && std::strcmp(field->string, "value") == 0)
            ++values;
    }
    bool valid = cJSON_IsObject(body) && fields == 2 && kinds == 1 && values == 1 &&
                 cJSON_IsString(kind) && cJSON_IsString(value) && kind->valuestring &&
                 value->valuestring && std::strlen(value->valuestring) <= 256;
    if (valid && std::strcmp(kind->valuestring, "ali_preview") == 0 &&
        value->valuestring[0] == '\0' && self->options_.preview_ali_voice) {
        cJSON_Delete(body);
        const auto voice = self->options_.ali_voice ? self->options_.ali_voice() : "";
        if (voice.empty() || voice == voice_tts::kNativeVoiceId)
            return SendError(req, 409, "voice_preview_native");
        if (!self->options_.has_ali_key || !self->options_.has_ali_key())
            return SendError(req, 409, "voice_preview_no_key");
        if (!self->options_.preview_ali_voice())
            return SendError(req, 409, "voice_preview_busy");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_set_status(req, HttpStatusText(202));
        return httpd_resp_send(req, "{\"ok\":true}", HTTPD_RESP_USE_STRLEN);
    }
    bool saved = false;
    if (valid && std::strcmp(kind->valuestring, "ali_key") == 0 && self->options_.save_ali_key)
        saved = self->options_.save_ali_key(value->valuestring);
    else if (valid && std::strcmp(kind->valuestring, "device_record") == 0 &&
             self->options_.voice_device_record)
        saved = self->options_.voice_device_record(value->valuestring);
    else if (valid && std::strcmp(kind->valuestring, "ali_voice") == 0 &&
             self->options_.save_ali_voice)
        saved = self->options_.save_ali_voice(value->valuestring);
    else if (valid && std::strcmp(kind->valuestring, "ali_restore") == 0 &&
             value->valuestring[0] == '\0' && self->options_.restore_ali_voice)
        saved = self->options_.restore_ali_voice();
    else if (valid && std::strcmp(kind->valuestring, "voice_cancel") == 0 &&
             value->valuestring[0] == '\0' && self->options_.cancel_voice)
        saved = self->options_.cancel_voice();
    cJSON_Delete(body);
    if (!valid || !saved)
        return SendError(req, 400, "voice_config_failed");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, "{\"ok\":true}", HTTPD_RESP_USE_STRLEN);
}

esp_err_t WebConsole::HandleDeveloperTouchSw4(httpd_req_t* req) {
    auto* self = static_cast<WebConsole*>(req->user_ctx);
    if (!self->RequireDeveloper(req))
        return ESP_OK;
    if (!self->options_.set_touch_sw4_isolated)
        return SendError(req, 404, "touch_isolation_unavailable");
    cJSON* body = nullptr;
    if (!ReadJsonBody(req, &body))
        return SendError(req, 400, "invalid_json");
    const auto* value = cJSON_GetObjectItemCaseSensitive(body, "isolated");
    const bool valid = cJSON_IsBool(value) && value == body->child && !value->next;
    const bool isolated = cJSON_IsTrue(value);
    cJSON_Delete(body);
    if (!valid)
        return SendError(req, 400, "invalid_touch_isolation");
    if (!self->options_.set_touch_sw4_isolated(isolated))
        return SendError(req, 500, "touch_isolation_save_failed");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, isolated ? "{\"isolated\":true}" : "{\"isolated\":false}",
                           HTTPD_RESP_USE_STRLEN);
}

esp_err_t WebConsole::HandleDeveloperVolume(httpd_req_t* req) {
    auto* self = static_cast<WebConsole*>(req->user_ctx);
    if (!self->RequireDeveloper(req))
        return ESP_OK;
    cJSON* body = nullptr;
    if (!ReadJsonBody(req, &body))
        return SendError(req, 400, "invalid_json");
    const auto* value = cJSON_GetObjectItem(body, "volume");
    const bool valid = cJSON_IsNumber(value) && std::isfinite(value->valuedouble) &&
                       value->valuedouble >= 0 && value->valuedouble <= 100 &&
                       std::floor(value->valuedouble) == value->valuedouble;
    const int volume = valid ? static_cast<int>(value->valuedouble) : 0;
    cJSON_Delete(body);
    if (!valid)
        return SendError(req, 400, "invalid_volume");
    if (self->maintenance_active())
        return SendError(req, 409, "maintenance_active");
    Application::GetInstance().Schedule([volume]() {
        if (auto* codec = Board::GetInstance().GetAudioCodec())
            codec->SetOutputVolume(volume);
    });
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_status(req, "202 Accepted");
    return httpd_resp_send(req, "{\"accepted\":true}", HTTPD_RESP_USE_STRLEN);
}

esp_err_t WebConsole::HandleDeveloperOta(httpd_req_t* req) {
    auto* self = static_cast<WebConsole*>(req->user_ctx);
    if (!self->RequireDeveloper(req))
        return ESP_OK;
    if (req->method == HTTP_GET) {
        nvs_handle_t nvs = 0;
        char value[256] = {};
        size_t size = sizeof(value);
        if (nvs_open("wifi", NVS_READONLY, &nvs) == ESP_OK) {
            if (nvs_get_str(nvs, "ota_url", value, &size) != ESP_OK)
                value[0] = 0;
            nvs_close(nvs);
        }
        cJSON* out = cJSON_CreateObject();
        if (!out)
            return httpd_resp_send_500(req);
        cJSON_AddBoolToObject(out, "ok", true);
        cJSON_AddStringToObject(out, "url", value);
        auto result = SendJson(req, out);
        cJSON_Delete(out);
        return result;
    }
    cJSON* body = nullptr;
    if (!ReadJsonBody(req, &body))
        return SendError(req, 400, "invalid_json");
    const auto* item = cJSON_GetObjectItemCaseSensitive(body, "url");
    const std::string url = cJSON_IsString(item) && item->valuestring ? item->valuestring : "";
    const bool valid =
        cJSON_IsString(item) && url.size() < 256 &&
        (url.empty() || url.rfind("https://", 0) == 0 || url.rfind("http://", 0) == 0) &&
        url.find_first_of("\r\n \t") == std::string::npos;
    cJSON_Delete(body);
    if (!valid)
        return SendError(req, 400, "invalid_url");
    nvs_handle_t nvs = 0;
    if (nvs_open("wifi", NVS_READWRITE, &nvs) != ESP_OK)
        return SendError(req, 500, "save_failed");
    auto result =
        url.empty() ? nvs_erase_key(nvs, "ota_url") : nvs_set_str(nvs, "ota_url", url.c_str());
    if (result == ESP_ERR_NVS_NOT_FOUND && url.empty())
        result = ESP_OK;
    if (result == ESP_OK)
        result = nvs_commit(nvs);
    nvs_close(nvs);
    if (result != ESP_OK)
        return SendError(req, 500, "save_failed");
    return httpd_resp_send(req, "{\"ok\":true}", HTTPD_RESP_USE_STRLEN);
}

bool WebConsole::StartFactoryReset(std::string& code, std::string& message, uint32_t* request) {
    if (!factory_reset_) {
        code = "RESET_UNAVAILABLE";
        message = "恢复出厂服务不可用";
        return false;
    }
    return factory_reset_->StartFactoryReset(code, message, request);
}

void WebConsole::FactoryResetStatus(cJSON* out) {
    if (factory_reset_)
        factory_reset_->FactoryResetStatus(out);
}

esp_err_t WebConsole::HandleDeveloperFactoryReset(httpd_req_t* req) {
    auto* self = static_cast<WebConsole*>(req->user_ctx);
    if (!self->RequireDeveloper(req))
        return ESP_OK;
    if (!self->factory_reset_)
        return SendError(req, 409, "reset_unavailable");
    if (req->method == HTTP_GET) {
        cJSON* out = cJSON_CreateObject();
        if (!out)
            return httpd_resp_send_500(req);
        self->FactoryResetStatus(out);
        const auto result = SendJson(req, out);
        cJSON_Delete(out);
        return result;
    }
    cJSON* body = nullptr;
    ReadJsonBody(req, &body);
    std::unique_ptr<cJSON, decltype(&cJSON_Delete)> input(body, cJSON_Delete);
    const auto* confirm = cJSON_GetObjectItem(input.get(), "confirm");
    std::string phrase = cJSON_IsString(confirm) ? confirm->valuestring : "";
    const auto first = phrase.find_first_not_of(" \t\r\n");
    const auto last = phrase.find_last_not_of(" \t\r\n");
    std::string code;
    std::string message;
    const char* status = "202 Accepted";
    if (first == std::string::npos ||
        phrase.substr(first, last - first + 1) != "确定恢复出厂设置") {
        status = "400 Bad Request";
        code = "INVALID_CONFIRMATION";
        message = "请输入完整的确认文字";
    } else if (!self->StartFactoryReset(code, message)) {
        status = HttpStatusText(code == "RESET_UNAVAILABLE" ? 503 : 409);
    }
    std::unique_ptr<cJSON, decltype(&cJSON_Delete)> out(cJSON_CreateObject(), cJSON_Delete);
    if (!out)
        return httpd_resp_send_500(req);
    cJSON_AddBoolToObject(out.get(), "ok", code.empty());
    if (!code.empty()) {
        auto* error = cJSON_AddObjectToObject(out.get(), "error");
        if (error) {
            cJSON_AddStringToObject(error, "code", code.c_str());
            cJSON_AddStringToObject(error, "message", message.c_str());
        }
    }
    return SendJson(req, out.get(), status);
}

esp_err_t WebConsole::HandleDeveloperCenter(httpd_req_t* req) {
    auto* self = static_cast<WebConsole*>(req->user_ctx);
    if (!self->RequireDeveloper(req))
        return ESP_OK;
    if (self->maintenance_active() ||
        Application::GetInstance().GetDeviceState() != kDeviceStateIdle)
        return SendError(req, 409, "busy_or_conversation");
    if (!self->options_.center)
        return SendError(req, 409, "center_unavailable");
    Application::GetInstance().Schedule([self]() {
        if (!self->maintenance_active() &&
            Application::GetInstance().GetDeviceState() == kDeviceStateIdle) {
            if (self->options_.player && self->options_.player->Playing())
                self->options_.player->StopPlayback();
            self->options_.center();
        }
    });
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_status(req, "202 Accepted");
    return httpd_resp_send(req, "{\"accepted\":true}", HTTPD_RESP_USE_STRLEN);
}

esp_err_t WebConsole::HandleDeveloperDemo(httpd_req_t* req) {
    auto* self = static_cast<WebConsole*>(req->user_ctx);
    if (!self->RequireDeveloper(req))
        return ESP_OK;
    if (self->maintenance_active() ||
        Application::GetInstance().GetDeviceState() != kDeviceStateIdle ||
        self->options_.player == nullptr || self->options_.player->Playing() ||
        self->options_.store == nullptr || self->options_.store->IsWriting())
        return SendError(req, 409, "busy_or_conversation");
    if (self->options_.store->file_count() == 0 && user_pair_count == 0)
        return SendError(req, 404, "audio_library_empty");
    Application::GetInstance().Schedule([self]() {
        if (!self->maintenance_active() &&
            Application::GetInstance().GetDeviceState() == kDeviceStateIdle)
            self->options_.player->PlayAutonomousSound(false);
    });
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_status(req, "202 Accepted");
    return httpd_resp_send(req, "{\"accepted\":true}", HTTPD_RESP_USE_STRLEN);
}

esp_err_t WebConsole::HandleDeveloperErase(httpd_req_t* req) {
    auto* self = static_cast<WebConsole*>(req->user_ctx);
    if (!self->RequireDeveloper(req))
        return ESP_OK;
    cJSON* body = nullptr;
    if (!ReadJsonBody(req, &body))
        return SendError(req, 400, "invalid_json");
    const auto* confirm = cJSON_GetObjectItem(body, "confirm");
    const bool confirmed =
        cJSON_IsString(confirm) && std::strcmp(confirm->valuestring, "ERASE") == 0;
    cJSON_Delete(body);
    if (!confirmed)
        return SendError(req, 400, "erase_confirmation_required");
    if (self->options_.store == nullptr || self->options_.store->capacity() == 0 ||
        self->options_.player == nullptr || !self->options_.maintenance)
        return SendError(req, 409, "flash_unavailable");
    if (Application::GetInstance().GetDeviceState() != kDeviceStateIdle ||
        self->options_.store->IsWriting() ||
        (self->options_.hub && self->options_.hub->job_running()))
        return SendError(req, 409, "busy_or_conversation");
    int battery = 0;
    bool charging = false, discharging = false;
    const bool battery_available =
        self->options_.live_battery_level
            ? self->options_.live_battery_level(battery)
            : Board::GetInstance().GetBatteryLevel(battery, charging, discharging);
    if (battery_available && battery <= 15 && !charging)
        return SendError(req, 409, "low_battery");
    if (self->maintenance_active_.exchange(true))
        return SendError(req, 409, "maintenance_active");
    {
        std::lock_guard<std::mutex> lock(self->job_mutex_);
        self->erase_ok_ = false;
        self->erase_message_ = "等待音频和动作停止…";
    }
    // The main task serializes the final idle check with button/wake entry.
    Application::GetInstance().Schedule([self]() { self->StartErase(); });
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_status(req, "202 Accepted");
    return httpd_resp_send(req, "{\"accepted\":true}", HTTPD_RESP_USE_STRLEN);
}

void WebConsole::StartErase() {
    if (Application::GetInstance().GetDeviceState() != kDeviceStateIdle ||
        options_.store->IsWriting()) {
        FinishErase(false, "设备正忙，未执行擦除");
        return;
    }
    if (options_.hub != nullptr) {
        if (!options_.hub->BeginLocalMaintenance()) {
            FinishErase(false, "Audio Hub 正在工作，未执行擦除");
            return;
        }
        hub_maintenance_reserved_.store(true);
    }
    options_.maintenance(true);
    options_.player->SetMaintenance(true);
    if (xTaskCreate(EraseTaskEntry, "wzh_dev_erase", 6144, this, 1, nullptr) != pdPASS)
        FinishErase(false, "无法启动擦除任务，未执行擦除");
}

void WebConsole::EraseTaskEntry(void* arg) {
    static_cast<WebConsole*>(arg)->EraseTask();
    vTaskDelete(nullptr);
}

void WebConsole::EraseTask() {
    const int64_t deadline = esp_timer_get_time() + 2000000;
    while (!options_.player->WorkerIdle() && esp_timer_get_time() < deadline)
        vTaskDelay(pdMS_TO_TICKS(20));
    if (!options_.player->WorkerIdle()) {
        FinishErase(false, "音频任务尚未停止，未执行擦除，请稍后重试");
        return;
    }
    {
        std::lock_guard<std::mutex> lock(job_mutex_);
        erase_message_ = "正在擦除外置音频 Flash，请保持供电；完成前无法取消";
    }
    std::string error;
    const bool ok = options_.store->EraseAll(&error);
    FinishErase(ok, ok ? "外置音频 Flash 已清空，可手动重新导入音频" : error);
}

void WebConsole::FinishErase(bool ok, const std::string& message) {
    if (hub_maintenance_reserved_.exchange(false))
        options_.hub->EndLocalMaintenance(ok);
    if (options_.player)
        options_.player->SetMaintenance(false);
    {
        std::lock_guard<std::mutex> lock(job_mutex_);
        erase_ok_ = ok;
        erase_message_ = message;
    }
    maintenance_active_.store(false);
    Application::GetInstance().Schedule([this]() {
        if (options_.maintenance)
            options_.maintenance(false);
    });
}

}  // namespace wzh
