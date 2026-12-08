#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include <cJSON.h>
#include <freertos/FreeRTOS.h>
#include <freertos/message_buffer.h>
#include <freertos/task.h>
#include <nimble/nimble_npl.h>

struct ble_gap_event;
struct ble_gatt_access_ctxt;
struct ble_gatt_svc_def;

namespace voice_tts {
struct VoiceName;
}

namespace wzh {

class WebConsole;

// BLE transport for the mini program. Advertises the NUS service under the
// product name (prefix + last two MAC bytes) and exchanges newline-delimited
// JSON frames with a single connected phone.
class BleService {
public:
    struct Config {
        std::string name_prefix;   // e.g. "CrawlPanda"
        std::string product_id;    // e.g. "WZH-CP01"
        std::string product_name;  // e.g. "爬爬熊猫"
        std::string model;
        WebConsole* console = nullptr;
    };

    BleService() = default;
    ~BleService() = default;

    void Configure(Config config);
    bool Prepare();
    bool Start();
    bool started() const { return started_.load(); }

private:
    struct WifiResult {
        int request = 0;
        bool connected = false;
        bool cellular = false;
        std::string ssid;
        std::string message;
    };

    static void HostTask(void* arg);
    static void WorkerTask(void* arg);
    static void WifiConnectTask(void* arg);
    static void VoiceWatchTask(void* arg);
    static void ResetWatchTask(void* arg);
    static void OnSync();
    static void OnReset(int reason);
    static int GapEvent(struct ble_gap_event* event, void* arg);
    static int GattAccess(uint16_t conn_handle, uint16_t attr_handle,
                          struct ble_gatt_access_ctxt* ctxt, void* arg);
    static const struct ble_gatt_svc_def* ServiceTable();

    void StartAdvertising();
    void ScheduleAdvertising(uint32_t delay_ms = 0);
    void OnDisconnected();
    void HandleLine(const char* line);
    bool IsCurrentSession(uint32_t generation) const;

    void Notify(std::string_view payload, uint32_t generation);
    bool NotifyFragment(std::string_view bytes);  // Caller holds session_mutex_.
    void SendJson(cJSON* envelope, uint32_t generation);
    void SendResponse(int id, cJSON* data);
    void SendError(int id, int code, const char* message);
    void SendEvent(const char* event, cJSON* data, uint32_t generation);

    void HandleHello(int id);
    void HandleStatus(int id);
    void HandleChat(int id, bool start);
    void HandleSetVolume(int id, cJSON* data);
    void HandleSetVoice(int id, cJSON* data);
    void HandleAudition(int id, cJSON* data);
    void HandleVoiceList(int id);
    void HandleVoiceRename(int id, cJSON* data);
    void HandleVoiceDelete(int id, cJSON* data);
    void StartVoiceCommand(int id, const char* command, const std::string& voice_id,
                           const std::string& name);
    void HandleVoiceOperationStatus(int id, cJSON* data);
    void HandleVoiceRecord(int id, cJSON* data);
    void HandleUploadBegin(int id, cJSON* data);
    void HandleUploadChunk(int id, cJSON* data);
    void HandleUploadEnd(int id);
    void HandleUploadCancel(int id);
    void HandleWifiScan(int id);
    void HandleWifiStatus(int id);
    void HandleWifiConnect(int id, cJSON* data);
    void StartNetworkConnect(int id, std::string ssid, std::string password, bool cellular);
    void HandleResetFactory(int id, cJSON* data);

    cJSON* BuildStatusObject();
    cJSON* BuildDeviceObject();
    cJSON* BuildVoiceList();
    static cJSON* BuildWifiResult(const WifiResult& result);
    std::string CurrentVoiceId();
    std::string CurrentVoiceName(const std::string& id,
                                 const std::vector<voice_tts::VoiceName>& names);
    bool ResolveVoice(cJSON* data, std::string& id, std::string& name);
    void ReleaseUpload();  // Caller holds session_mutex_.

    Config config_;
    std::string adv_name_;
    std::atomic<bool> started_{false};
    std::atomic<bool> wifi_connecting_{false};
    bool prepared_ = false;
    TaskHandle_t worker_ = nullptr;
    TaskHandle_t host_ = nullptr;
    std::atomic<uint16_t> conn_handle_{0xFFFF};
    std::atomic<uint16_t> mtu_{23};
    uint8_t own_addr_type_ = 0;
    ble_npl_callout advertising_callout_{};
    bool advertising_callout_ready_ = false;
    bool mini_program_connected_ = false;  // NimBLE host only.
#if CONFIG_WZH_FACTORY_BLE
    std::string_view factory_adv_name_;
    bool factory_adv_next_ = false;
#endif
    MessageBufferHandle_t rx_messages_ = nullptr;
    char* rx_frame_storage_ = nullptr;
    // NimBLE host tags each write with its connection generation. The worker
    // discards fragments from an earlier connection even if handles are reused.
    std::atomic<uint32_t> rx_generation_{0};
    uint32_t request_generation_ = 0;  // BLE worker only.
    std::mutex tx_mutex_;

    // On disconnect, invalidate the session before any worker can send another
    // fragment or change connection-owned upload and Wi-Fi state.
    std::mutex session_mutex_;
    bool tx_needs_delimiter_ = false;
    WifiResult wifi_result_;
    uint8_t* upload_buffer_ = nullptr;
    size_t upload_size_ = 0;    // allocated bytes: 1 + name length + PCM bytes
    size_t upload_total_ = 0;   // PCM bytes expected
    size_t upload_offset_ = 0;  // PCM bytes received
    std::string upload_name_;
};

}  // namespace wzh
