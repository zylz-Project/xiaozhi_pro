#include "wzh_ble_service.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <string>
#include <utility>
#include <vector>

#include <esp_app_desc.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_mac.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <esp_wifi.h>
#include <cJSON.h>

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "host/ble_att.h"
#include "host/ble_gap.h"
#include "host/ble_gatt.h"
#include "host/ble_hs.h"
#include "host/ble_hs_mbuf.h"
#include "host/ble_store.h"
#include "host/util/util.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"

#include "application.h"
#include "audio_codec.h"
#include "board.h"
#include "ssid_manager.h"
#include "voice_tts/voice_config.h"
#include "voice_tts/voice_identity.h"
#include "voice_tts/voice_manager.h"
#include "voice_tts/voice_names.h"
#include "voice_tts/voice_web.h"
#include "wifi_manager.h"
#include "wzh_ble_frame.h"
#include "wzh_ble_rx_stream.h"
#if CONFIG_WZH_FACTORY_BLE
#include "wzh_factory_ble.h"
#endif
#include "wzh_idle_power.h"
#include "wzh_onboarding.h"
#include "wzh_onboarding_store.h"
#include "wzh_system_prompts.h"
#include "wzh_voice_services.h"
#include "wzh_web_console.h"

extern "C" void ble_store_config_init(void);

namespace {

const char* const kTag = "WzhBle";

constexpr uint16_t kPreferredMtu = 247;
constexpr uint32_t kAdvertisingRetryMs = 500;
struct RxFragment {
    uint32_t generation;
    uint8_t bytes[512];
};
constexpr size_t kMaxChunkBytes = 2048;
constexpr int kVoiceCapacity = 10;
constexpr int kMinPcmBytes = 160000;  // 5 s at 16 kHz mono PCM16
constexpr int kMaxPcmBytes = 640000;  // 20 s

// Nordic UART Service: 6E400001-B5A3-F393-E0A9-E50E24DCCA9E.
const ble_uuid128_t kServiceUuid = {{BLE_UUID_TYPE_128},
                                    {0x9e, 0xca, 0xdc, 0x24, 0x0e, 0xe5, 0xa9, 0xe0, 0x93, 0xf3,
                                     0xa3, 0xb5, 0x01, 0x00, 0x40, 0x6e}};
const ble_uuid128_t kRxUuid = {{BLE_UUID_TYPE_128},
                               {0x9e, 0xca, 0xdc, 0x24, 0x0e, 0xe5, 0xa9, 0xe0, 0x93, 0xf3, 0xa3,
                                0xb5, 0x02, 0x00, 0x40, 0x6e}};
const ble_uuid128_t kTxUuid = {{BLE_UUID_TYPE_128},
                               {0x9e, 0xca, 0xdc, 0x24, 0x0e, 0xe5, 0xa9, 0xe0, 0x93, 0xf3, 0xa3,
                                0xb5, 0x03, 0x00, 0x40, 0x6e}};

uint16_t g_rx_value_handle = 0;
uint16_t g_tx_value_handle = 0;
wzh::BleService* g_instance = nullptr;

int Base64Value(char c) {
    if (c >= 'A' && c <= 'Z')
        return c - 'A';
    if (c >= 'a' && c <= 'z')
        return c - 'a' + 26;
    if (c >= '0' && c <= '9')
        return c - '0' + 52;
    if (c == '+')
        return 62;
    if (c == '/')
        return 63;
    return -1;
}

bool Base64Decode(std::string_view input, uint8_t* output, size_t capacity, size_t& written) {
    written = 0;
    if (input.empty() || input.size() % 4 != 0)
        return false;
    for (size_t i = 0; i < input.size(); i += 4) {
        const int a = Base64Value(input[i]);
        const int b = Base64Value(input[i + 1]);
        const int c = Base64Value(input[i + 2]);
        const int d = Base64Value(input[i + 3]);
        if (a < 0 || b < 0)
            return false;
        size_t bytes = 3;
        if (c < 0 || d < 0) {
            if (i + 4 != input.size() || input[i + 3] != '=')
                return false;
            if (c >= 0 && (c & 3) == 0)
                bytes = 2;
            else if (input[i + 2] == '=' && (b & 15) == 0)
                bytes = 1;
            else
                return false;
        }
        if (bytes > capacity - written)
            return false;
        output[written++] = static_cast<uint8_t>((a << 2) | (b >> 4));
        if (bytes > 1)
            output[written++] = static_cast<uint8_t>((b << 4) | (c >> 2));
        if (bytes > 2)
            output[written++] = static_cast<uint8_t>((c << 6) | d);
    }
    return true;
}

std::string JsonString(cJSON* object, const char* key) {
    if (object == nullptr)
        return {};
    cJSON* item = cJSON_GetObjectItem(object, key);
    if (!cJSON_IsString(item) || item->valuestring == nullptr)
        return {};
    return item->valuestring;
}

int JsonInt(cJSON* object, const char* key, int fallback) {
    if (object == nullptr)
        return fallback;
    cJSON* item = cJSON_GetObjectItem(object, key);
    return cJSON_IsNumber(item) ? item->valueint : fallback;
}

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
        case kDeviceStateUpgrading:
            return "upgrading";
        case kDeviceStateActivating:
            return "activating";
        case kDeviceStateAudioTesting:
            return "audio_testing";
        case kDeviceStateFatalError:
            return "fatal_error";
        default:
            return "idle";
    }
}

const char* SignalText(int rssi) {
    if (rssi >= 0)
        return "未获取";
    if (rssi >= -55)
        return "强";
    if (rssi >= -70)
        return "中";
    return "弱";
}

int SignalBars(int rssi) {
    if (rssi >= 0)
        return 0;
    if (rssi >= -55)
        return 4;
    if (rssi >= -67)
        return 3;
    if (rssi >= -78)
        return 2;
    return 1;
}

std::string BandText(int channel) { return channel > 14 ? "5G" : "2.4G"; }

std::string RuntimeText(int minutes) {
    if (minutes <= 0)
        return "0m";
    char buffer[32];
    snprintf(buffer, sizeof(buffer), "%dh%02d", minutes / 60, minutes % 60);
    return buffer;
}

using voice_tts::VoiceOperation;

int VoiceErrorCode(VoiceOperation result) {
    switch (result) {
        case VoiceOperation::kOk:
            return 0;
        case VoiceOperation::kBusy:
            return 1010;
        case VoiceOperation::kInvalid:
            return 1003;
        case VoiceOperation::kConfig:
            return 1014;
        case VoiceOperation::kNetwork:
            return 1005;
        case VoiceOperation::kFull:
            return 1007;
        case VoiceOperation::kCancelled:
            return 1000;
        case VoiceOperation::kUncertain:
            return 1009;
        case VoiceOperation::kSave:
            return 1000;
        default:
            return 1000;
    }
}

struct WifiConnectArgs {
    wzh::BleService* service;
    std::string ssid;
    std::string password;
    uint32_t generation;
    int request;
    bool cellular;
};

struct SessionWatchArgs {
    wzh::BleService* service;
    uint32_t generation;
    uint32_t request;
};

struct VoiceWatchArgs {
    SessionWatchArgs session;
    std::string name;
};

}  // namespace

namespace wzh {

void BleService::Configure(Config config) { config_ = std::move(config); }

bool BleService::Prepare() {
    if (prepared_)
        return true;

    // NimBLE emits one INFO log for every notification. Keep warnings and
    // errors while avoiding serial traffic that competes with real-time work.
    esp_log_level_set("NimBLE", ESP_LOG_WARN);

    uint8_t mac[6] = {};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    char suffix[8];
    snprintf(suffix, sizeof(suffix), "%02X%02X", mac[4], mac[5]);
    const std::string prefix = config_.name_prefix.empty() ? "WZH" : config_.name_prefix;
    adv_name_ = prefix + "-" + suffix;

    if (rx_messages_ == nullptr) {
        bool external = false;
        rx_messages_ = CreateBleRxBuffer(8192, external);
        if (rx_messages_ != nullptr) {
            ESP_LOGI(kTag, "BLE 接收缓冲: %s, capacity=8192", external ? "PSRAM" : "internal");
        }
    }
    if (rx_messages_ == nullptr) {
        ESP_LOGE(kTag, "BLE 接收缓冲创建失败");
        return false;
    }

    // The controller uses internal DMA memory and may assert inside the radio
    // task if an allocation fails. Refuse late/low-memory initialization.
    constexpr uint32_t kControllerCaps = MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA;
    const size_t free_dma = heap_caps_get_free_size(kControllerCaps);
    const size_t largest_dma = heap_caps_get_largest_free_block(kControllerCaps);
    ESP_LOGI(kTag, "BLE 初始化前 DMA 内存: free=%u largest=%u", static_cast<unsigned>(free_dma),
             static_cast<unsigned>(largest_dma));
    if (free_dma < 80 * 1024 || largest_dma < 32 * 1024) {
        ESP_LOGE(kTag, "BLE 未初始化：内部 DMA 内存不足，保持设备运行");
        return false;
    }

    if (rx_frame_storage_ == nullptr) {
        rx_frame_storage_ = static_cast<char*>(
            heap_caps_malloc(BleFrame::kMaxBytes + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (rx_frame_storage_ == nullptr) {
            ESP_LOGE(kTag, "BLE 帧缓冲 PSRAM 不足");
            return false;
        }
    }

    // This worker can write NVS, so its stack must remain in internal RAM.
    if (xTaskCreate(WorkerTask, "wzh_ble", 8192, this, 4, &worker_) != pdPASS) {
        ESP_LOGE(kTag, "BLE 工作任务创建失败 (internal=%u internal_largest=%u)",
                 static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                 static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)));
        return false;
    }

    g_instance = this;
    esp_err_t err = nimble_port_init();
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "NimBLE 初始化失败: %s (total=%u internal=%u internal_largest=%u)",
                 esp_err_to_name(err), static_cast<unsigned>(esp_get_free_heap_size()),
                 static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                 static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)));
        g_instance = nullptr;
        vTaskDelete(worker_);
        worker_ = nullptr;
        return false;
    }

    ble_hs_cfg.reset_cb = OnReset;
    ble_hs_cfg.sync_cb = OnSync;
    ble_hs_cfg.store_status_cb = ble_store_util_status_rr;
    ble_hs_cfg.sm_io_cap = BLE_SM_IO_CAP_NO_IO;
    ble_hs_cfg.sm_bonding = 0;
    ble_hs_cfg.sm_mitm = 0;
    ble_hs_cfg.sm_sc = 0;

    ble_svc_gap_init();
    ble_svc_gatt_init();
    const struct ble_gatt_svc_def* services = ServiceTable();
    ble_gatts_count_cfg(services);
    ble_gatts_add_svcs(services);
#if CONFIG_WZH_FACTORY_BLE
    factory_adv_name_ = RegisterFactoryBle();
    if (!factory_adv_name_.empty()) {
        ble_hs_cfg.sm_bonding = 1;
        ble_hs_cfg.sm_sc = 1;
        ble_hs_cfg.sm_our_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
        ble_hs_cfg.sm_their_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    }
#endif
    ble_svc_gap_device_name_set(adv_name_.c_str());
    ble_att_set_preferred_mtu(kPreferredMtu);
    ble_store_config_init();
    // Reserve the NimBLE host stack while internal memory is available, but
    // do not run the host or advertise until the rest of the board is ready.
    if (xTaskCreatePinnedToCore(HostTask, "nimble_host", NIMBLE_HS_STACK_SIZE, nullptr,
                                configMAX_PRIORITIES - 4, &host_, NIMBLE_CORE) != pdPASS) {
        ESP_LOGE(kTag, "NimBLE 主机任务创建失败 (internal=%u internal_largest=%u)",
                 static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                 static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)));
#if CONFIG_WZH_FACTORY_BLE
        StopFactoryBleBeforeHost();
        factory_adv_name_ = {};
#endif
        nimble_port_deinit();
        g_instance = nullptr;
        vTaskDelete(worker_);
        worker_ = nullptr;
        return false;
    }
    advertising_callout_ready_ =
        ble_npl_callout_init(
            &advertising_callout_, nimble_port_get_dflt_eventq(),
            [](ble_npl_event* event) {
                static_cast<BleService*>(ble_npl_event_get_arg(event))->StartAdvertising();
            },
            this) == 0;
    if (!advertising_callout_ready_)
        ESP_LOGW(kTag, "BLE 广播重试定时器创建失败");
    prepared_ = true;
    ESP_LOGI(kTag, "BLE 控制器已预初始化");
    return true;
}

bool BleService::Start() {
    if (!prepared_) {
        ESP_LOGE(kTag, "BLE 未启动：控制器未在启动早期准备好");
        return false;
    }
    if (started_.exchange(true))
        return true;

    xTaskNotifyGive(host_);

    ESP_LOGI(kTag, "BLE 已启动，广播名=%s", adv_name_.c_str());
    return true;
}

const struct ble_gatt_svc_def* BleService::ServiceTable() {
    static const struct ble_gatt_chr_def characteristics[] = {
        {&kRxUuid.u, &BleService::GattAccess, nullptr, nullptr,
         BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP, 0, &g_rx_value_handle, nullptr},
        {&kTxUuid.u, &BleService::GattAccess, nullptr, nullptr, BLE_GATT_CHR_F_NOTIFY, 0,
         &g_tx_value_handle, nullptr},
        {nullptr, nullptr, nullptr, nullptr, 0, 0, nullptr, nullptr},
    };
    static const struct ble_gatt_svc_def services[] = {
        {BLE_GATT_SVC_TYPE_PRIMARY, &kServiceUuid.u, nullptr, characteristics},
        {0, nullptr, nullptr, nullptr},
    };
    return services;
}

void BleService::HostTask(void*) {
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    nimble_port_run();
    vTaskDelete(nullptr);
}

void BleService::OnReset(int reason) {
    ESP_LOGW(kTag, "NimBLE 复位，reason=%d", reason);
    if (auto* self = g_instance) {
        if (self->advertising_callout_ready_)
            ble_npl_callout_stop(&self->advertising_callout_);
        if (self->conn_handle_.load() != 0xFFFF)
            self->OnDisconnected();
    }
}

void BleService::OnSync() {
    auto* self = g_instance;
    if (self == nullptr)
        return;
    int rc = ble_hs_util_ensure_addr(0);
    if (rc != 0) {
        ESP_LOGE(kTag, "BLE 地址初始化失败: %d", rc);
        return;
    }
    rc = ble_hs_id_infer_auto(0, &self->own_addr_type_);
    if (rc != 0) {
        ESP_LOGE(kTag, "BLE 地址类型推断失败: %d", rc);
        return;
    }
    self->ScheduleAdvertising();
}

void BleService::ScheduleAdvertising(uint32_t delay_ms) {
    if (!advertising_callout_ready_) {
        if (delay_ms == 0)
            StartAdvertising();
        return;
    }
    const auto ticks = std::max<ble_npl_time_t>(1, ble_npl_time_ms_to_ticks32(delay_ms));
    if (ble_npl_callout_reset(&advertising_callout_, ticks) != BLE_NPL_OK)
        ESP_LOGW(kTag, "BLE 广播重试定时器启动失败");
}

void BleService::StartAdvertising() {
    if (!started_.load() || conn_handle_.load() != 0xFFFF || !ble_hs_synced() ||
        ble_gap_adv_active())
        return;

    ble_hs_adv_fields fields = {};
    fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    std::string_view name = adv_name_;
    int duration = BLE_HS_FOREVER;
    ble_hs_adv_fields response = {};
    response.uuids128 = &kServiceUuid;
    response.num_uuids128 = 1;
    response.uuids128_is_complete = 1;
#if CONFIG_WZH_FACTORY_BLE
    if (!factory_adv_name_.empty()) {
        // Both scanners expect their full product name in the primary packet.
        // Alternate names on the same address; either client uses the same GATT host.
        duration = 1500;
        if (factory_adv_next_) {
            name = factory_adv_name_;
            response.uuids128 = &FactoryBleUuid();
        }
    }
#endif
    fields.name = reinterpret_cast<const uint8_t*>(name.data());
    fields.name_len = static_cast<uint8_t>(name.size());
    fields.name_is_complete = 1;
    fields.tx_pwr_lvl_is_present = 1;
    fields.tx_pwr_lvl = BLE_HS_ADV_TX_PWR_LVL_AUTO;

    int rc = ble_gap_adv_rsp_set_fields(&response);
    if (rc == 0)
        rc = ble_gap_adv_set_fields(&fields);
    if (rc != 0) {
        ESP_LOGW(kTag, "BLE 广播字段设置失败: %d", rc);
        ScheduleAdvertising(kAdvertisingRetryMs);
        return;
    }

    ble_gap_adv_params params = {};
    params.conn_mode = BLE_GAP_CONN_MODE_UND;
    params.disc_mode = BLE_GAP_DISC_MODE_GEN;
    rc = ble_gap_adv_start(own_addr_type_, nullptr, duration, &params, GapEvent, this);
    if (rc != 0 && rc != BLE_HS_EALREADY) {
        ESP_LOGW(kTag, "BLE 广播启动失败: %d", rc);
        ScheduleAdvertising(kAdvertisingRetryMs);
    } else if (rc == 0) {
#if CONFIG_WZH_FACTORY_BLE
        if (!factory_adv_name_.empty()) {
            factory_adv_next_ = !factory_adv_next_;
            return;
        }
#endif
        ESP_LOGI(kTag, "BLE 广播已启动，名称=%s", adv_name_.c_str());
    }
}

void BleService::OnDisconnected() {
    {
        std::lock_guard lock(session_mutex_);
        conn_handle_.store(0xFFFF);
        rx_generation_.fetch_add(1);
        tx_needs_delimiter_ = false;
        ReleaseUpload();
        wifi_result_ = {};
    }
#if CONFIG_WZH_FACTORY_BLE
    ResetFactoryBleConnection();
    factory_adv_next_ = false;
#endif
    if (mini_program_connected_) {
        mini_program_connected_ = false;
        NotifyOnboarding(OnboardingEvent::kBleDisconnected);
    }
}

int BleService::GapEvent(struct ble_gap_event* event, void* arg) {
    auto* self = static_cast<BleService*>(arg);
    if (self == nullptr)
        return 0;

    switch (event->type) {
        case BLE_GAP_EVENT_CONNECT:
            if (event->connect.status == 0) {
                std::lock_guard lock(self->session_mutex_);
                self->mtu_.store(23);
                self->conn_handle_.store(event->connect.conn_handle);
                ESP_LOGI(kTag, "手机已连接，conn=%u", event->connect.conn_handle);
            } else {
                self->ScheduleAdvertising();
            }
            break;
        case BLE_GAP_EVENT_DISCONNECT:
            ESP_LOGI(kTag, "手机断开，reason=%d", event->disconnect.reason);
            self->OnDisconnected();
            self->ScheduleAdvertising();
            break;
        case BLE_GAP_EVENT_ADV_COMPLETE:
            self->ScheduleAdvertising();
            break;
        case BLE_GAP_EVENT_MTU:
            self->mtu_.store(event->mtu.value);
            ESP_LOGI(kTag, "MTU=%u", event->mtu.value);
            break;
        case BLE_GAP_EVENT_SUBSCRIBE:
            if (event->subscribe.conn_handle == self->conn_handle_.load() &&
                event->subscribe.attr_handle == g_tx_value_handle && event->subscribe.cur_notify &&
                !self->mini_program_connected_) {
                self->mini_program_connected_ = true;
                NotifyOnboarding(OnboardingEvent::kBleConnected);
            }
            ESP_LOGI(kTag, "通知订阅=%d handle=%u", event->subscribe.cur_notify,
                     event->subscribe.attr_handle);
            break;
#if CONFIG_WZH_FACTORY_BLE
        case BLE_GAP_EVENT_REPEAT_PAIRING: {
            // BlueZ may have removed its local bond and need to pair again.
            ble_gap_conn_desc desc{};
            if (!self->factory_adv_name_.empty() &&
                ble_gap_conn_find(event->repeat_pairing.conn_handle, &desc) == 0 &&
                ble_store_util_delete_peer(&desc.peer_id_addr) == 0) {
                return BLE_GAP_REPEAT_PAIRING_RETRY;
            }
            return BLE_GAP_REPEAT_PAIRING_IGNORE;
        }
#endif
        default:
            break;
    }
    return 0;
}

int BleService::GattAccess(uint16_t conn_handle, uint16_t, struct ble_gatt_access_ctxt* ctxt,
                           void*) {
    auto* self = g_instance;
    if (self == nullptr || ctxt == nullptr || conn_handle != self->conn_handle_.load() ||
        ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) {
        return BLE_ATT_ERR_UNLIKELY;
    }

    RxFragment fragment;
    fragment.generation = self->rx_generation_.load();
    uint16_t length = 0;
    const int result =
        ble_hs_mbuf_to_flat(ctxt->om, fragment.bytes, sizeof(fragment.bytes), &length);
    if (result != 0)
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    if (length == 0)
        return 0;
    const size_t bytes = offsetof(RxFragment, bytes) + length;
    // A GATT write is accepted in full or rejected in full. In particular a
    // retry after a full queue must not append half of the same fragment twice.
    if (xMessageBufferSend(self->rx_messages_, &fragment, bytes, 0) != bytes)
        return BLE_ATT_ERR_INSUFFICIENT_RES;
    return 0;
}

void BleService::WorkerTask(void* arg) {
    auto* self = static_cast<BleService*>(arg);
    BleFrame frame(self->rx_frame_storage_);
    uint32_t generation = self->rx_generation_.load();
    RxFragment fragment;
    while (true) {
        const size_t received =
            xMessageBufferReceive(self->rx_messages_, &fragment, sizeof(fragment), portMAX_DELAY);
        const auto current = self->rx_generation_.load();
        if (current != generation) {
            frame.Reset();
            generation = current;
        }
        self->request_generation_ = generation;
        constexpr auto kHeaderBytes = offsetof(RxFragment, bytes);
        if (received <= kHeaderBytes || fragment.generation != generation)
            continue;
        for (size_t index = 0; index < received - kHeaderBytes; ++index) {
            if (generation != self->rx_generation_.load() || self->conn_handle_.load() == 0xFFFF)
                break;
            switch (frame.Feed(fragment.bytes[index])) {
                case BleFrame::Result::kReady:
                    self->HandleLine(self->rx_frame_storage_);
                    break;
                case BleFrame::Result::kRejected:
                    self->SendError(0, 1001, "帧过长或格式错误");
                    break;
                case BleFrame::Result::kPending:
                    break;
            }
        }
        // Allow the host to process writes even when several frames arrived together.
        taskYIELD();
    }
}

void BleService::ReleaseUpload() {
    if (upload_buffer_ != nullptr) {
        free(upload_buffer_);
        upload_buffer_ = nullptr;
    }
    upload_size_ = 0;
    upload_total_ = 0;
    upload_offset_ = 0;
    upload_name_.clear();
}

bool BleService::IsCurrentSession(uint32_t generation) const {
    return started_.load() && conn_handle_.load() != 0xFFFF && generation == rx_generation_.load();
}

void BleService::Notify(std::string_view payload, uint32_t generation) {
    std::lock_guard tx_lock(tx_mutex_);
    if (!IsCurrentSession(generation))
        return;

    uint16_t mtu = mtu_.load();
    size_t fragment = mtu > 3 ? static_cast<size_t>(mtu - 3) : 20;
    if (fragment > 244)
        fragment = 244;
    if (fragment == 0)
        fragment = 20;

    for (size_t offset = 0; offset < payload.size(); offset += fragment) {
        const size_t length = std::min(fragment, payload.size() - offset);
        {
            // GAP callbacks publish the connection and generation under this
            // lock. Keep the handle valid through this notification attempt.
            std::lock_guard session_lock(session_mutex_);
            if (!IsCurrentSession(generation))
                return;
            // A failed notification can leave half a JSON frame at the phone.
            // NUL makes that line invalid even if only its newline was lost.
            if (offset == 0 && tx_needs_delimiter_ && !NotifyFragment(std::string_view("\0\n", 2)))
                return;
            tx_needs_delimiter_ = true;
            if (!NotifyFragment(payload.substr(offset, length)))
                return;
            tx_needs_delimiter_ = offset + length < payload.size();
        }
        if (offset + length < payload.size()) {
            vTaskDelay(pdMS_TO_TICKS(8));
        }
    }
}

bool BleService::NotifyFragment(std::string_view bytes) {
    auto* packet = ble_hs_mbuf_from_flat(bytes.data(), bytes.size());
    if (packet == nullptr) {
        ESP_LOGW(kTag, "BLE 通知缓冲不足");
        return false;
    }
    const int rc = ble_gatts_notify_custom(conn_handle_.load(), g_tx_value_handle, packet);
    if (rc != 0)
        ESP_LOGW(kTag, "BLE 通知失败: %d", rc);
    return rc == 0;
}

void BleService::SendJson(cJSON* envelope, uint32_t generation) {
    char* text = IsCurrentSession(generation) ? cJSON_PrintUnformatted(envelope) : nullptr;
    cJSON_Delete(envelope);
    if (text != nullptr) {
        // Reuse the terminating byte for the wire delimiter instead of making
        // a second copy of the response just to add a newline.
        const size_t length = std::strlen(text);
        text[length] = '\n';
        Notify(std::string_view(text, length + 1), generation);
        cJSON_free(text);
    }
}

void BleService::SendResponse(int id, cJSON* data) {
    cJSON* out = cJSON_CreateObject();
    cJSON_AddNumberToObject(out, "id", id);
    cJSON_AddBoolToObject(out, "ok", 1);
    cJSON_AddItemToObject(out, "data", data != nullptr ? data : cJSON_CreateObject());
    SendJson(out, request_generation_);
}

void BleService::SendError(int id, int code, const char* message) {
    cJSON* out = cJSON_CreateObject();
    cJSON_AddNumberToObject(out, "id", id);
    cJSON_AddBoolToObject(out, "ok", 0);
    cJSON* error = cJSON_CreateObject();
    cJSON_AddNumberToObject(error, "code", code);
    cJSON_AddStringToObject(error, "message", message != nullptr ? message : "");
    cJSON_AddItemToObject(out, "error", error);
    SendJson(out, request_generation_);
}

void BleService::SendEvent(const char* event, cJSON* data, uint32_t generation) {
    cJSON* out = cJSON_CreateObject();
    cJSON_AddStringToObject(out, "event", event);
    cJSON_AddItemToObject(out, "data", data != nullptr ? data : cJSON_CreateObject());
    SendJson(out, generation);
}

void BleService::HandleLine(const char* line) {
    cJSON* root = cJSON_ParseWithOpts(line, nullptr, true);
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        SendError(0, 1001, "帧格式错误");
        return;
    }
    int id = JsonInt(root, "id", 0);
    std::string op = JsonString(root, "op");
    cJSON* data = cJSON_GetObjectItem(root, "data");
    if (data != nullptr && !cJSON_IsObject(data))
        data = nullptr;

#if CONFIG_WZH_IDLE_POWER_ENABLE
    // Status polling and transport keepalives do not count as interaction.
    if (op == "chat_start" || op == "chat_stop" || op == "set_volume" || op == "set_voice" ||
        op == "audition" || op == "audition_stop" || op == "voice_restore" ||
        op == "voice_record" || op == "voice_upload_begin" || op == "voice_upload_chunk" ||
        op == "wifi_scan" || op == "wifi_connect" || op == "cellular_connect" ||
        op == "reset_factory") {
        NotifyIdleInteraction();
    }
#endif
    if (op.empty()) {
        SendError(id, 1002, "未知操作");
    } else if (op == "hello") {
        HandleHello(id);
    } else if (op == "ping") {
        cJSON* out = cJSON_CreateObject();
        cJSON_AddBoolToObject(out, "pong", 1);
        cJSON_AddNumberToObject(out, "uptime", esp_timer_get_time() / 1000000);
        SendResponse(id, out);
    } else if (op == "get_status") {
        HandleStatus(id);
    } else if (op == "chat_start") {
        HandleChat(id, true);
    } else if (op == "chat_stop") {
        HandleChat(id, false);
    } else if (op == "set_volume") {
        HandleSetVolume(id, data);
    } else if (op == "set_voice") {
        HandleSetVoice(id, data);
    } else if (op == "voice_restore") {
        auto& app = Application::GetInstance();
        if (Board::GetInstance().IsAudioMaintenanceActive() || VoiceManagementBusy() ||
            app.IsVoiceEnrollmentActive() || app.IsExternalVoicePreviewActive()) {
            SendError(id, 1010, "声音服务正在处理，请稍后重试");
        } else {
            auto result = voice_tts::RestoreManagedVoice();
            if (result == VoiceOperation::kOk)
                SendResponse(id, BuildVoiceList());
            else
                SendError(id, VoiceErrorCode(result), "暂无可切回的音色或保存失败");
        }
    } else if (op == "audition") {
        HandleAudition(id, data);
    } else if (op == "audition_status") {
        auto& app = Application::GetInstance();
        cJSON* out = cJSON_CreateObject();
        cJSON_AddNumberToObject(out, "request", app.ExternalVoicePreviewRequest());
        cJSON_AddStringToObject(out, "status", app.ExternalVoicePreviewStatus());
        SendResponse(id, out);
    } else if (op == "audition_stop") {
        const auto* request = cJSON_GetObjectItem(data, "request");
        if (!cJSON_IsNumber(request) ||
            !(request->valuedouble >= 1 && request->valuedouble <= UINT32_MAX) ||
            request->valuedouble != static_cast<uint32_t>(request->valuedouble) ||
            !Application::GetInstance().RequestCancelExternalVoicePreview(
                static_cast<uint32_t>(request->valuedouble))) {
            SendError(id, 1010, "这次试听已结束");
        } else {
            cJSON* out = cJSON_CreateObject();
            cJSON_AddBoolToObject(out, "accepted", true);
            SendResponse(id, out);
        }
    } else if (op == "voice_list") {
        HandleVoiceList(id);
    } else if (op == "voice_rename") {
        HandleVoiceRename(id, data);
    } else if (op == "voice_delete") {
        HandleVoiceDelete(id, data);
    } else if (op == "voice_operation_status") {
        HandleVoiceOperationStatus(id, data);
    } else if (op == "voice_record") {
        HandleVoiceRecord(id, data);
    } else if (op == "voice_record_cancel") {
        const auto* item = cJSON_GetObjectItemCaseSensitive(data, "request");
        constexpr double kMaxRequest = UINT32_MAX;
        if (!cJSON_IsNumber(item) || !(item->valuedouble > 0 && item->valuedouble <= kMaxRequest) ||
            item->valuedouble != static_cast<uint32_t>(item->valuedouble)) {
            SendError(id, 1003, "录音编号无效");
        } else if (!Application::GetInstance().RequestCancelDeviceVoiceEnrollment(
                       static_cast<uint32_t>(item->valuedouble))) {
            SendError(id, 1010, "录音已结束或正在生成音色");
        } else {
            SendResponse(id, nullptr);
        }
    } else if (op == "voice_record_status") {
        auto& app = Application::GetInstance();
        cJSON* out = cJSON_CreateObject();
        const char* status = app.DeviceVoiceEnrollmentStatus();
        cJSON_AddStringToObject(out, "status", status);
        cJSON_AddNumberToObject(out, "request", app.DeviceVoiceEnrollmentRequest());
        const char* reason = app.DeviceVoiceEnrollmentFailure();
        if (reason != nullptr && reason[0] != '\0')
            cJSON_AddStringToObject(out, "reason", reason);
        SendResponse(id, out);
    } else if (op == "voice_upload_begin") {
        HandleUploadBegin(id, data);
    } else if (op == "voice_upload_chunk") {
        HandleUploadChunk(id, data);
    } else if (op == "voice_upload_end") {
        HandleUploadEnd(id);
    } else if (op == "voice_upload_cancel") {
        HandleUploadCancel(id);
    } else if (op == "wifi_scan") {
        HandleWifiScan(id);
    } else if (op == "wifi_status") {
        HandleWifiStatus(id);
    } else if (op == "wifi_connect") {
        HandleWifiConnect(id, data);
    } else if (op == "cellular_connect") {
        if (Board::GetInstance().HasCellularModem())
            StartNetworkConnect(id, {}, {}, true);
        else
            SendError(id, 1005, "设备未检测到 4G 模块");
    } else if (op == "guide_complete") {
        const auto* epoch = cJSON_GetObjectItemCaseSensitive(data, "epoch");
        if (!cJSON_IsNumber(epoch) ||
            !(epoch->valuedouble >= 0 && epoch->valuedouble <= UINT32_MAX) ||
            epoch->valuedouble != static_cast<uint32_t>(epoch->valuedouble)) {
            SendError(id, 1003, "引导会话无效，请重新连接设备");
        } else if (!MarkMiniProgramGuideDone(static_cast<uint32_t>(epoch->valuedouble))) {
            SendError(id, 1011, "设备未保存引导状态，请重试");
        } else {
            SendResponse(id, nullptr);
        }
    } else if (op == "reset_factory") {
        HandleResetFactory(id, data);
    } else if (op == "reset_status") {
        if (config_.console == nullptr) {
            SendError(id, 1011, "恢复出厂服务不可用");
        } else {
            cJSON* out = cJSON_CreateObject();
            config_.console->FactoryResetStatus(out);
            SendResponse(id, out);
        }
    } else if (op == "voice_create") {
        SendError(id, 1003, "请通过 voice_upload_begin/chunk/end 上传音频");
    } else {
        SendError(id, 1002, "未知操作");
    }

    cJSON_Delete(root);
}

void BleService::HandleHello(int id) {
    cJSON* out = cJSON_CreateObject();
    cJSON_AddItemToObject(out, "device", BuildDeviceObject());
    cJSON_AddItemToObject(out, "status", BuildStatusObject());
    cJSON* auth = cJSON_CreateObject();
    cJSON_AddBoolToObject(auth, "required", 0);
    cJSON_AddItemToObject(out, "auth", auth);
    SendResponse(id, out);
}

void BleService::HandleStatus(int id) { SendResponse(id, BuildStatusObject()); }

void BleService::HandleChat(int id, bool start) {
    auto& app = Application::GetInstance();
    if (start) {
        if (OnboardingBlocksConversation()) {
            SendError(id, 1010, "首次使用引导进行中，请先完成引导");
            return;
        }
        const auto state = app.GetDeviceState();
        if (Board::GetInstance().IsAudioMaintenanceActive() ||
            (state != kDeviceStateIdle && state != kDeviceStateConnecting &&
             state != kDeviceStateListening && state != kDeviceStateSpeaking)) {
            SendError(id, 1010, "设备当前无法开始对话，请稍后重试");
            return;
        }
        app.StartConversation();
    } else {
        app.StopInteraction(true);
    }
    cJSON* out = cJSON_CreateObject();
    cJSON_AddStringToObject(out, "state", StateName(app.GetDeviceState()));
    SendResponse(id, out);
}

void BleService::HandleSetVolume(int id, cJSON* data) {
    if (data == nullptr) {
        SendError(id, 1003, "缺少音量参数");
        return;
    }
    int volume = JsonInt(data, "volume", -1);
    if (volume < 0 || volume > 100) {
        SendError(id, 1003, "音量需在 0 到 100 之间");
        return;
    }
    AudioCodec* codec = Board::GetInstance().GetAudioCodec();
    if (codec == nullptr) {
        SendError(id, 1000, "音频服务不可用");
        return;
    }
    codec->SetOutputVolume(volume);
    cJSON* out = cJSON_CreateObject();
    cJSON_AddNumberToObject(out, "volume", volume);
    SendResponse(id, out);
}

void BleService::HandleSetVoice(int id, cJSON* data) {
    std::string voice_id;
    std::string voice_name;
    if (!ResolveVoice(data, voice_id, voice_name)) {
        SendError(id, 1008, "音色不存在");
        return;
    }
    auto& app = Application::GetInstance();
    if (VoiceManagementBusy() || app.IsVoiceEnrollmentActive() ||
        app.IsExternalVoicePreviewActive()) {
        SendError(id, 1010, "声音服务正在处理，请稍后重试");
        return;
    }
    VoiceOperation result = voice_tts::SelectKnownVoice(voice_id, []() { return false; });
    if (result != VoiceOperation::kOk) {
        SendError(id, VoiceErrorCode(result), "切换音色失败");
        return;
    }
    cJSON* out = cJSON_CreateObject();
    cJSON_AddStringToObject(out, "id", voice_id.c_str());
    cJSON_AddStringToObject(out, "name", voice_name.c_str());
    SendResponse(id, out);
}

void BleService::HandleAudition(int id, cJSON* data) {
    std::string voice_id;
    std::string voice_name;
    if (!ResolveVoice(data, voice_id, voice_name)) {
        SendError(id, 1008, "音色不存在");
        return;
    }
    if (voice_id == voice_tts::kNativeVoiceId) {
        SendError(id, 1010, "小智原声会在正常对话中播放");
        return;
    }
    auto& app = Application::GetInstance();
    if (app.GetDeviceState() != kDeviceStateIdle) {
        SendError(id, 1010, "设备正在对话或连接中");
        return;
    }
    if (!app.RequestExternalVoicePreview(voice_id)) {
        SendError(id, 1010, "试听暂不可用");
        return;
    }
    cJSON* out = cJSON_CreateObject();
    cJSON_AddBoolToObject(out, "accepted", 1);
    cJSON_AddNumberToObject(out, "request", app.ExternalVoicePreviewRequest());
    SendResponse(id, out);
}

void BleService::HandleVoiceList(int id) {
    if (VoiceManagementBusy()) {
        SendError(id, 1010, "声音服务正在处理，请稍后重试");
        return;
    }
    SendResponse(id, BuildVoiceList());
}

void BleService::HandleVoiceRename(int id, cJSON* data) {
    std::string voice_id = JsonString(data, "id");
    std::string name = JsonString(data, "name");
    if (voice_id.empty() || !voice_tts::IsValidVoiceName(name)) {
        SendError(id, 1003, "音色名称不合法");
        return;
    }
    if (cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(data, "statusPoll"))) {
        StartVoiceCommand(id, "rename", voice_id, name);
        return;
    }
    VoiceOperation result = voice_tts::RenameManagedVoice(voice_id, name);
    if (result != VoiceOperation::kOk) {
        SendError(id, VoiceErrorCode(result), "重命名失败");
        return;
    }
    cJSON* out = cJSON_CreateObject();
    cJSON_AddStringToObject(out, "id", voice_id.c_str());
    cJSON_AddStringToObject(out, "name", name.c_str());
    SendResponse(id, out);
}

void BleService::HandleVoiceDelete(int id, cJSON* data) {
    std::string voice_id = JsonString(data, "id");
    if (voice_id.empty()) {
        SendError(id, 1003, "缺少音色 id");
        return;
    }
    if (cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(data, "statusPoll"))) {
        StartVoiceCommand(id, "delete", voice_id, {});
        return;
    }
    VoiceOperation result = voice_tts::DeleteManagedVoice(voice_id, true);
    if (result != VoiceOperation::kOk) {
        SendError(id, VoiceErrorCode(result), "删除失败");
        return;
    }
    cJSON* out = cJSON_CreateObject();
    cJSON_AddStringToObject(out, "id", voice_id.c_str());
    SendResponse(id, out);
}

void BleService::StartVoiceCommand(int id, const char* command, const std::string& voice_id,
                                   const std::string& name) {
    const uint32_t request = VoiceManagement().Command(command, voice_id, name);
    if (request == 0) {
        SendError(id, 1010, "声音服务正在处理，请稍后重试");
        return;
    }
    cJSON* out = cJSON_CreateObject();
    cJSON_AddBoolToObject(out, "accepted", true);
    cJSON_AddNumberToObject(out, "request", request);
    SendResponse(id, out);
}

void BleService::HandleVoiceOperationStatus(int id, cJSON* data) {
    const auto* item = cJSON_GetObjectItemCaseSensitive(data, "request");
    if (!cJSON_IsNumber(item) ||
        !(item->valuedouble > 0 && item->valuedouble <= static_cast<double>(UINT32_MAX)) ||
        item->valuedouble != static_cast<uint32_t>(item->valuedouble)) {
        SendError(id, 1003, "音色操作编号无效");
        return;
    }
    const auto request = static_cast<uint32_t>(item->valuedouble);
    const char* status = VoiceManagement().OperationStatus(request);
    if (!status) {
        SendError(id, 1008, "音色操作结果已失效，请刷新音色列表");
        return;
    }
    cJSON* out = cJSON_CreateObject();
    cJSON_AddNumberToObject(out, "request", request);
    cJSON_AddStringToObject(out, "status", status);
    SendResponse(id, out);
}

void BleService::HandleVoiceRecord(int id, cJSON* data) {
    std::string name = JsonString(data, "name");
    if (!voice_tts::IsValidVoiceName(name)) {
        SendError(id, 1003, "音色名称不合法");
        return;
    }
    auto& app = Application::GetInstance();
    if (VoiceManagementBusy() || app.IsVoiceEnrollmentActive() ||
        app.IsExternalVoicePreviewActive()) {
        SendError(id, 1010, "声音服务正在处理，请稍后重试");
        return;
    }
    if (!app.RequestDeviceVoiceEnrollment(name)) {
        SendError(id, 1010, "设备当前无法录音");
        return;
    }
    const uint32_t request = app.DeviceVoiceEnrollmentRequest();
    // New clients poll the authoritative status and do not need an extra
    // internal-RAM task for the entire cloud operation. Keep events for old clients.
    if (!cJSON_IsTrue(data == nullptr ? nullptr
                                      : cJSON_GetObjectItemCaseSensitive(data, "statusPoll"))) {
        auto* args = new (std::nothrow) VoiceWatchArgs{{this, request_generation_, request}, name};
        if (!args || xTaskCreate(
                         [](void* arg) {
                             VoiceWatchTask(arg);
                             vTaskDelete(nullptr);
                         },
                         "wzh_ble_voice", 3072, args, 3, nullptr) != pdPASS) {
            delete args;
            ESP_LOGW(kTag, "录音状态任务创建失败");
        }
    }
    cJSON* out = cJSON_CreateObject();
    cJSON_AddBoolToObject(out, "accepted", 1);
    cJSON_AddNumberToObject(out, "request", request);
    cJSON_AddStringToObject(out, "name", name.c_str());
    SendResponse(id, out);
}

void BleService::HandleUploadBegin(int id, cJSON* data) {
    std::string name = JsonString(data, "name");
    int bytes = JsonInt(data, "bytes", 0);
    if (!voice_tts::IsValidVoiceName(name)) {
        SendError(id, 1003, "音色名称不合法");
        return;
    }
    if (bytes < kMinPcmBytes || bytes > kMaxPcmBytes || (bytes % 2) != 0) {
        SendError(id, 1003, "音频长度需为 5 到 20 秒的 16k 单声道 PCM");
        return;
    }
    if (VoiceManagementBusy()) {
        SendError(id, 1010, "声音服务正在处理，请稍后重试");
        return;
    }

    int error = 0;
    {
        std::lock_guard lock(session_mutex_);
        if (!IsCurrentSession(request_generation_))
            return;
        if (upload_buffer_ != nullptr) {
            error = 1010;
        } else {
            const size_t size = 1 + name.size() + static_cast<size_t>(bytes);
            upload_buffer_ =
                static_cast<uint8_t*>(heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
            if (upload_buffer_ == nullptr) {
                error = 1000;
            } else {
                upload_buffer_[0] = static_cast<uint8_t>(name.size());
                memcpy(upload_buffer_ + 1, name.data(), name.size());
                upload_size_ = size;
                upload_total_ = static_cast<size_t>(bytes);
                upload_offset_ = 0;
                upload_name_ = std::move(name);
            }
        }
    }
    if (error != 0) {
        SendError(id, error, error == 1010 ? "已有上传任务进行中" : "设备内存不足");
        return;
    }

    cJSON* out = cJSON_CreateObject();
    cJSON_AddNumberToObject(out, "bytes", bytes);
    cJSON_AddNumberToObject(out, "chunkLimit", kMaxChunkBytes);
    SendResponse(id, out);
}

void BleService::HandleUploadChunk(int id, cJSON* data) {
    const auto* item = cJSON_GetObjectItemCaseSensitive(data, "data");
    if (!cJSON_IsString(item) || item->valuestring[0] == '\0') {
        SendError(id, 1003, "缺少音频数据");
        return;
    }
    const std::string_view encoded(item->valuestring);
    if (encoded.size() > ((kMaxChunkBytes + 2) / 3) * 4) {
        SendError(id, 1003, "单块数据过大");
        return;
    }
    size_t received = 0, total = 0;
    const char* failure = nullptr;
    {
        std::lock_guard lock(session_mutex_);
        if (!IsCurrentSession(request_generation_))
            return;
        if (!upload_buffer_) {
            failure = "尚未开始上传";
        } else {
            const size_t header = 1 + upload_name_.size();
            size_t count = 0;
            const size_t remaining = std::min(kMaxChunkBytes, upload_total_ - upload_offset_);
            if (!Base64Decode(encoded, upload_buffer_ + header + upload_offset_, remaining,
                              count)) {
                // Invalid chunks can only touch the uncommitted tail; offset
                // stays unchanged and a valid retry replaces it in full.
                failure = "音频数据格式错误或超出声明长度";
            } else {
                upload_offset_ += count;
                received = upload_offset_;
                total = upload_total_;
            }
        }
    }
    if (failure) {
        SendError(id, 1003, failure);
        return;
    }
    cJSON* out = cJSON_CreateObject();
    cJSON_AddNumberToObject(out, "received", received);
    cJSON_AddNumberToObject(out, "total", total);
    SendResponse(id, out);
}

void BleService::HandleUploadEnd(int id) {
    uint8_t* buffer = nullptr;
    size_t size = 0;
    const char* failure = nullptr;
    {
        std::lock_guard lock(session_mutex_);
        if (!IsCurrentSession(request_generation_))
            return;
        if (upload_buffer_ == nullptr) {
            failure = "尚未开始上传";
        } else if (upload_offset_ != upload_total_) {
            failure = "音频数据不完整";
        } else {
            buffer = std::exchange(upload_buffer_, nullptr);
            size = upload_size_;
            ReleaseUpload();
        }
    }
    if (failure) {
        SendError(id, 1003, failure);
        return;
    }

    const uint32_t request = VoiceManagement().Upload(buffer, size);
    if (request == 0) {
        free(buffer);
        SendError(id, 1010, "声音服务正在处理，请稍后重试");
        return;
    }
    cJSON* out = cJSON_CreateObject();
    cJSON_AddBoolToObject(out, "accepted", 1);
    cJSON_AddNumberToObject(out, "request", request);
    SendResponse(id, out);
}

void BleService::HandleUploadCancel(int id) {
    {
        std::lock_guard lock(session_mutex_);
        if (!IsCurrentSession(request_generation_))
            return;
        ReleaseUpload();
    }
    cJSON* out = cJSON_CreateObject();
    cJSON_AddBoolToObject(out, "cancelled", 1);
    SendResponse(id, out);
}

void BleService::HandleWifiScan(int id) {
    if (wifi_connecting_.load()) {
        SendError(id, 1010, "正在连接网络，请稍后再扫描");
        return;
    }
    std::vector<wifi_ap_record_t> records;
    auto& wifi = WifiManager::GetInstance();
#if CONFIG_WZH_DINOSAUR_AT_DIAGNOSTIC
    const auto err = Board::GetInstance().UsesCellularNetwork()
                         ? wifi.ScanNetworksWithoutConnecting(records, 12000)
                         : wifi.ScanNetworks(records, 12000);
#else
    const auto err = wifi.ScanNetworks(records, 12000);
#endif
    if (err != ESP_OK) {
        ESP_LOGW(kTag, "Wi-Fi 扫描失败: %s", esp_err_to_name(err));
        SendError(id, 1005, "Wi-Fi 扫描失败，请稍后重试");
        return;
    }

    std::vector<wifi_ap_record_t> unique;
    unique.reserve(records.size());
    for (const auto& record : records) {
        if (record.ssid[0] == '\0')
            continue;
        std::string ssid(reinterpret_cast<const char*>(record.ssid));
        auto existing =
            std::find_if(unique.begin(), unique.end(), [&ssid](const wifi_ap_record_t& item) {
                return ssid == reinterpret_cast<const char*>(item.ssid);
            });
        if (existing == unique.end()) {
            unique.push_back(record);
        } else if (record.rssi > existing->rssi) {
            *existing = record;
        }
    }
    std::sort(unique.begin(), unique.end(),
              [](const wifi_ap_record_t& a, const wifi_ap_record_t& b) { return a.rssi > b.rssi; });

    std::string current = WifiManager::GetInstance().GetSsid();
    cJSON* networks = cJSON_CreateArray();
    for (const auto& record : unique) {
        std::string ssid(reinterpret_cast<const char*>(record.ssid));
        cJSON* item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "ssid", ssid.c_str());
        cJSON_AddNumberToObject(item, "rssi", record.rssi);
        cJSON_AddStringToObject(item, "band", BandText(record.primary).c_str());
        cJSON_AddBoolToObject(item, "secure", record.authmode != WIFI_AUTH_OPEN);
        cJSON_AddBoolToObject(item, "current", ssid == current);
        cJSON_AddNumberToObject(item, "bars", SignalBars(record.rssi));
        cJSON_AddItemToArray(networks, item);
    }
    cJSON* out = cJSON_CreateObject();
    cJSON_AddItemToObject(out, "networks", networks);
    SendResponse(id, out);
}

void BleService::HandleWifiStatus(int id) {
    auto& manager = WifiManager::GetInstance();
    int channel = manager.GetChannel();
    int rssi = manager.GetRssi();
    cJSON* out = cJSON_CreateObject();
    cJSON_AddBoolToObject(out, "connected", manager.IsConnected());
    cJSON_AddStringToObject(out, "ssid", manager.GetSsid().c_str());
    cJSON_AddStringToObject(out, "ip", manager.GetIpAddress().c_str());
    cJSON_AddNumberToObject(out, "rssi", rssi);
    cJSON_AddStringToObject(out, "band", BandText(channel).c_str());
    cJSON_AddStringToObject(out, "signal", SignalText(rssi));
    cJSON_AddNumberToObject(out, "bars", SignalBars(rssi));
    WifiResult result;
    {
        std::lock_guard lock(session_mutex_);
        result = wifi_result_;
    }
    if (result.request != 0)
        cJSON_AddItemToObject(out, "result", BuildWifiResult(result));
    SendResponse(id, out);
}

cJSON* BleService::BuildWifiResult(const WifiResult& result) {
    cJSON* out = cJSON_CreateObject();
    cJSON_AddNumberToObject(out, "request", result.request);
    cJSON_AddStringToObject(out, "state", result.connected ? "connected" : "failed");
    cJSON_AddStringToObject(out, "transport", result.cellular ? "cellular" : "wifi");
    cJSON_AddStringToObject(out, "ssid", result.ssid.c_str());
    if (!result.message.empty())
        cJSON_AddStringToObject(out, "message", result.message.c_str());
    return out;
}

void BleService::HandleWifiConnect(int id, cJSON* data) {
    std::string ssid = JsonString(data, "ssid");
    std::string password = JsonString(data, "password");
    if (ssid.empty() || ssid.size() > 32) {
        SendError(id, 1005, "Wi-Fi 名称不合法");
        return;
    }
    if (!password.empty() && (password.size() < 8 || password.size() > 63)) {
        SendError(id, 1005, "Wi-Fi 密码需为 8 到 63 位");
        return;
    }
    StartNetworkConnect(id, std::move(ssid), std::move(password), false);
}

void BleService::StartNetworkConnect(int id, std::string ssid, std::string password,
                                     bool cellular) {
    if (Board::GetInstance().IsAudioMaintenanceActive() || wifi_connecting_.exchange(true)) {
        SendError(id, 1010, "设备正在配网或维护，请稍后重试");
        return;
    }
    auto* args = new (std::nothrow)
        WifiConnectArgs{this, ssid, std::move(password), request_generation_, id, cellular};
    TaskHandle_t task = nullptr;
    if (!args || xTaskCreate(WifiConnectTask, "wzh_ble_wifi", 5120, args, 3, &task) != pdPASS) {
        delete args;
        wifi_connecting_.store(false);
        SendError(id, 1010, "设备内存不足，无法开始连接");
        return;
    }

    cJSON* out = cJSON_CreateObject();
    cJSON_AddBoolToObject(out, "accepted", 1);
    cJSON_AddNumberToObject(out, "request", id);
    cJSON_AddStringToObject(out, "transport", cellular ? "cellular" : "wifi");
    cJSON_AddStringToObject(out, "ssid", ssid.c_str());
    SendResponse(id, out);
    // A trial can finish immediately when 4G is already available. Give the
    // phone its request number before emitting the result.
    xTaskNotifyGive(task);
}

void BleService::HandleResetFactory(int id, cJSON* data) {
    if (wifi_connecting_.load()) {
        SendError(id, 1010, "正在连接网络，请稍后重试");
        return;
    }
    if (config_.console == nullptr) {
        SendError(id, 1011, "恢复出厂服务不可用");
        return;
    }
    std::string code;
    std::string message;
    uint32_t request = 0;
    if (!config_.console->StartFactoryReset(code, message, &request)) {
        int mapped = 1011;
        if (code == "NET_OFFLINE")
            mapped = 1005;
        else if (code == "VOICE_NO_KEY")
            mapped = 1014;
        else if (code == "RESET_BUSY" || code == "VOICE_BUSY")
            mapped = 1010;
        SendError(id, mapped, message.empty() ? "恢复出厂失败" : message.c_str());
        return;
    }
    const bool status_poll = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(data, "statusPoll"));
    if (!status_poll) {
        auto* args = new (std::nothrow) SessionWatchArgs{this, request_generation_, request};
        if (!args || xTaskCreate(
                         [](void* arg) {
                             ResetWatchTask(arg);
                             vTaskDelete(nullptr);
                         },
                         "wzh_ble_reset", 4096, args, 3, nullptr) != pdPASS) {
            delete args;
            ESP_LOGW(kTag, "恢复出厂状态任务创建失败");
        }
    }
    cJSON* out = cJSON_CreateObject();
    cJSON_AddBoolToObject(out, "accepted", 1);
    cJSON_AddBoolToObject(out, "statusPoll", status_poll);
    cJSON_AddNumberToObject(out, "request", request);
    SendResponse(id, out);
}

cJSON* BleService::BuildDeviceObject() {
    cJSON* device = cJSON_CreateObject();
    cJSON_AddStringToObject(device, "product", config_.product_name.c_str());
    cJSON_AddStringToObject(device, "productId", config_.product_id.c_str());
    cJSON_AddStringToObject(device, "name", adv_name_.c_str());
    cJSON_AddStringToObject(device, "model", config_.model.c_str());
    cJSON_AddStringToObject(device, "identity", Board::GetInstance().GetUuid().c_str());
    cJSON_AddNumberToObject(device, "guide_epoch", GetOnboardingEpoch());
    const esp_app_desc_t* desc = esp_app_get_description();
    cJSON_AddStringToObject(device, "firmware", desc != nullptr ? desc->version : "");
    cJSON* fixed = cJSON_CreateArray();
    for (size_t i = 0; i < voice_tts::kBuiltinVoiceCount; ++i) {
        cJSON* item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "id", voice_tts::kBuiltinVoices[i].id);
        cJSON_AddStringToObject(item, "name", voice_tts::kBuiltinVoices[i].name);
        cJSON_AddStringToObject(item, "description", voice_tts::kBuiltinVoices[i].description);
        cJSON_AddItemToArray(fixed, item);
    }
    cJSON_AddItemToObject(device, "fixedVoices", fixed);

    std::vector<voice_tts::VoiceName> names;
    voice_tts::LoadVoiceNames(names);
    cJSON* clones = cJSON_CreateArray();
    for (const auto& voice : names) {
        cJSON* item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "id", voice.id.c_str());
        cJSON_AddStringToObject(item, "name", voice.name.c_str());
        cJSON_AddItemToArray(clones, item);
    }
    cJSON_AddItemToObject(device, "clones", clones);
    cJSON_AddNumberToObject(device, "voiceCapacity", kVoiceCapacity);
    return device;
}

cJSON* BleService::BuildStatusObject() {
    cJSON* status = cJSON_CreateObject();
    if (config_.console != nullptr) {
        config_.console->BuildStatus(status, false);
    } else {
        cJSON_AddStringToObject(status, "state",
                                StateName(Application::GetInstance().GetDeviceState()));
    }
    // Periodic polling must not allocate and discard the full voice catalog.
    VoiceManagement().AddStatus(status, false);
    cJSON_AddStringToObject(status, "startup_notice", StartupProtectionMessage());
    bool guide_done = false;
    if (ReadMiniProgramGuideDone(guide_done))
        cJSON_AddBoolToObject(status, "guide_done", guide_done);
    OnboardingProgress progress;
    if (PeekOnboardingProgress(progress)) {
        cJSON* onboarding = cJSON_CreateObject();
        if (onboarding != nullptr) {
            cJSON_AddBoolToObject(onboarding, "done", progress.Done());
            cJSON_AddBoolToObject(onboarding, "active", IsOnboardingActive());
            cJSON_AddBoolToObject(onboarding, "blocked", OnboardingBlocksConversation());
            cJSON_AddNumberToObject(onboarding, "next_step", progress.step);
            cJSON_AddNumberToObject(onboarding, "step_count", OnboardingProgress::kStepCount);
            if (!cJSON_AddItemToObject(status, "onboarding", onboarding))
                cJSON_Delete(onboarding);
        }
    }

    auto& manager = WifiManager::GetInstance();
    bool connected = manager.IsConnected();
    int rssi = manager.GetRssi();
    int channel = manager.GetChannel();
    std::string ssid = manager.GetSsid();

    cJSON* wifi = cJSON_GetObjectItem(status, "wifi");
    if (wifi == nullptr || !cJSON_IsObject(wifi)) {
        wifi = cJSON_CreateObject();
        cJSON_AddItemToObject(status, "wifi", wifi);
    }
    cJSON_DeleteItemFromObject(wifi, "connected");
    cJSON_DeleteItemFromObject(wifi, "ssid");
    cJSON_DeleteItemFromObject(wifi, "rssi");
    cJSON_AddBoolToObject(wifi, "connected", connected);
    cJSON_AddBoolToObject(wifi, "configured", SsidManager::GetInstance().HasSavedNetwork());
    cJSON_AddBoolToObject(wifi, "provisioning", wifi_connecting_.load());
    cJSON_AddStringToObject(wifi, "ssid", ssid.c_str());
    cJSON_AddNumberToObject(wifi, "rssi", rssi);
    cJSON_AddStringToObject(wifi, "band", BandText(channel).c_str());
    cJSON_AddStringToObject(wifi, "signal", SignalText(rssi));
    cJSON_AddNumberToObject(wifi, "bars", SignalBars(rssi));
    cJSON_AddNumberToObject(wifi, "latency", 0);

    int battery = -1;
    bool charging = false;
    cJSON* battery_item = cJSON_GetObjectItem(status, "battery");
    if (battery_item != nullptr && cJSON_IsObject(battery_item)) {
        battery = JsonInt(battery_item, "level", -1);
        cJSON* charging_item = cJSON_GetObjectItem(battery_item, "charging");
        charging = cJSON_IsTrue(charging_item);
    }
    cJSON_DeleteItemFromObject(status, "battery");
    if (battery >= 0)
        cJSON_AddNumberToObject(status, "battery", battery);
    else
        cJSON_AddNullToObject(status, "battery");
    cJSON_AddBoolToObject(status, "charging", charging);

    cJSON* temperature_item = cJSON_GetObjectItem(status, "temperature_c");
    if (cJSON_IsNumber(temperature_item)) {
        const double temperature = temperature_item->valuedouble;
        cJSON_AddNumberToObject(status, "temp", temperature);
        cJSON_AddStringToObject(status, "tempState", temperature >= 55 ? "偏高" : "正常");
    } else {
        cJSON_AddNullToObject(status, "temp");
        cJSON_AddStringToObject(status, "tempState", "未获取");
    }

    int volume = 0;
    cJSON* audio = cJSON_GetObjectItem(status, "audio");
    if (audio != nullptr && cJSON_IsObject(audio)) {
        volume = JsonInt(audio, "volume", 0);
    }
    cJSON_AddNumberToObject(status, "volume", volume);

    int uptime = JsonInt(status, "uptime_s", 0);
    int runtime_minutes = uptime / 60;
    cJSON_AddNumberToObject(status, "runtimeMinutes", runtime_minutes);
    cJSON_AddStringToObject(status, "runtime", RuntimeText(runtime_minutes).c_str());

#if CONFIG_WZH_DINOSAUR_AT_DIAGNOSTIC
    auto& board = Board::GetInstance();
    const bool cellular = board.UsesCellularNetwork();
    const bool online = board.IsNetworkAvailable();
    cJSON_AddStringToObject(status, "transport", cellular ? "cellular" : "wifi");
    cJSON_AddBoolToObject(status, "cellular_available", board.HasCellularModem());
    cJSON_AddBoolToObject(status, "network_configured",
                          (cellular && board.HasSavedCellularNetwork()) ||
                              SsidManager::GetInstance().HasSavedNetwork());
#else
    const bool online = connected;
#endif
    cJSON_AddBoolToObject(status, "online", online);
    cJSON_AddStringToObject(status, "ssid", ssid.c_str());
    cJSON_AddStringToObject(status, "band", BandText(channel).c_str());
    cJSON_AddStringToObject(status, "signal", SignalText(rssi));
    cJSON_AddNumberToObject(status, "rssi", rssi);
    cJSON_AddNumberToObject(status, "latency", 0);

    std::string voice_id = CurrentVoiceId();
    cJSON_AddStringToObject(status, "currentVoiceId", voice_id.c_str());
    std::vector<voice_tts::VoiceName> names;
    voice_tts::LoadVoiceNames(names);
    cJSON_AddStringToObject(status, "currentVoice", CurrentVoiceName(voice_id, names).c_str());
    cJSON_AddNumberToObject(status, "voiceCount",
                            static_cast<int>(voice_tts::kBuiltinVoiceCount + names.size()));
    cJSON_AddNumberToObject(status, "voiceCapacity", kVoiceCapacity);
    return status;
}

cJSON* BleService::BuildVoiceList() {
    cJSON* root = cJSON_CreateObject();
    cJSON* voices = cJSON_CreateArray();
    for (size_t i = 0; i < voice_tts::kBuiltinVoiceCount; ++i) {
        cJSON* item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "id", voice_tts::kBuiltinVoices[i].id);
        cJSON_AddStringToObject(item, "name", voice_tts::kBuiltinVoices[i].name);
        cJSON_AddStringToObject(item, "description", voice_tts::kBuiltinVoices[i].description);
        cJSON_AddBoolToObject(item, "builtin", 1);
        cJSON_AddItemToArray(voices, item);
    }
    std::vector<voice_tts::VoiceName> names;
    voice_tts::LoadVoiceNames(names);
    for (const auto& voice : names) {
        cJSON* item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "id", voice.id.c_str());
        cJSON_AddStringToObject(item, "name", voice.name.c_str());
        cJSON_AddStringToObject(item, "description", "");
        cJSON_AddBoolToObject(item, "builtin", 0);
        cJSON_AddItemToArray(voices, item);
    }
    cJSON_AddItemToObject(root, "voices", voices);
    std::string current = CurrentVoiceId();
    cJSON_AddStringToObject(root, "previousVoiceId", voice_tts::LoadPreviousAliVoice().c_str());
    cJSON_AddStringToObject(root, "currentVoiceId", current.c_str());
    cJSON_AddStringToObject(root, "currentVoice", CurrentVoiceName(current, names).c_str());
    return root;
}

std::string BleService::CurrentVoiceId() {
    std::string id = voice_tts::LoadAliVoice();
    return id.empty() ? voice_tts::kNativeVoiceId : id;
}

std::string BleService::CurrentVoiceName(const std::string& id,
                                         const std::vector<voice_tts::VoiceName>& names) {
    for (size_t i = 0; i < voice_tts::kBuiltinVoiceCount; ++i) {
        if (id == voice_tts::kBuiltinVoices[i].id) {
            return voice_tts::kBuiltinVoices[i].name;
        }
    }

    for (const auto& voice : names) {
        if (voice.id == id)
            return voice.name;
    }
    return id;
}

bool BleService::ResolveVoice(cJSON* data, std::string& id, std::string& name) {
    if (data == nullptr)
        return false;
    id = JsonString(data, "id");
    name = JsonString(data, "name");

    if (!id.empty()) {
        for (size_t i = 0; i < voice_tts::kBuiltinVoiceCount; ++i) {
            if (id == voice_tts::kBuiltinVoices[i].id) {
                name = voice_tts::kBuiltinVoices[i].name;
                return true;
            }
        }
        std::vector<voice_tts::VoiceName> names;
        voice_tts::LoadVoiceNames(names);
        for (const auto& voice : names) {
            if (voice.id == id) {
                name = voice.name;
                return true;
            }
        }
        return false;
    }

    if (name.empty())
        return false;
    for (size_t i = 0; i < voice_tts::kBuiltinVoiceCount; ++i) {
        if (name == voice_tts::kBuiltinVoices[i].name) {
            id = voice_tts::kBuiltinVoices[i].id;
            return true;
        }
    }
    std::vector<voice_tts::VoiceName> names;
    voice_tts::LoadVoiceNames(names);
    for (const auto& voice : names) {
        if (voice.name == name) {
            id = voice.id;
            return true;
        }
    }
    return false;
}

void BleService::WifiConnectTask(void* arg) {
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    {
        std::unique_ptr<WifiConnectArgs> job(static_cast<WifiConnectArgs*>(arg));
        auto* self = job->service;
        NotifyOnboarding(OnboardingEvent::kWifiRequest);
        auto& board = Board::GetInstance();
        const char* error = nullptr;
        WifiTrialFailure failure = WifiTrialFailure::Unavailable;
        bool saved = false;
        if (job->cellular) {
            error = board.ConnectCellularNetwork();
            saved = error == nullptr;
        } else if (board.BeginWifiNetworkTrial()) {
            saved = WifiManager::GetInstance().TestAndSaveStationNetwork(job->ssid, job->password,
                                                                         20000, &failure);
            if (!board.FinishWifiNetworkTrial(saved)) {
                saved = false;
                failure = WifiTrialFailure::Save;
            }
        }
        std::fill(job->password.begin(), job->password.end(), '\0');
        if (!saved && !error) {
            switch (failure) {
                case WifiTrialFailure::Authentication:
                    error = "Wi-Fi 认证失败或握手超时，请确认密码并靠近路由器";
                    break;
                case WifiTrialFailure::Dhcp:
                    error = "已连接到路由器，获取 IP 地址超时";
                    break;
                case WifiTrialFailure::Association:
                    error = "未能连接到路由器，请确认网络可用并重试";
                    break;
                case WifiTrialFailure::Save:
                    error = "已连接 Wi-Fi，保存网络失败，请重试";
                    break;
                default:
                    error = "无法开始连接，请稍后重试";
                    break;
            }
        }
        const WifiResult result{job->request, saved, job->cellular, std::move(job->ssid),
                                error ? error : ""};
        {
            std::lock_guard lock(self->session_mutex_);
            if (self->IsCurrentSession(job->generation))
                self->wifi_result_ = result;
        }
        self->wifi_connecting_.store(false);
        if (self->IsCurrentSession(job->generation))
            self->SendEvent("wifi_state", BuildWifiResult(result), job->generation);
    }
    vTaskDelete(nullptr);
}

void BleService::VoiceWatchTask(void* arg) {
    const std::unique_ptr<VoiceWatchArgs> args(static_cast<VoiceWatchArgs*>(arg));
    const auto [self, generation, request] = args->session;
    auto& app = Application::GetInstance();
    std::string last;
    for (int i = 0; i < 240; ++i) {
        vTaskDelay(pdMS_TO_TICKS(500));
        if (!self->IsCurrentSession(generation) || request != app.DeviceVoiceEnrollmentRequest())
            return;
        std::string status = app.DeviceVoiceEnrollmentStatus();
        if (status != last) {
            last = status;
            cJSON* data = cJSON_CreateObject();
            cJSON_AddStringToObject(data, "status", status.c_str());
            cJSON_AddNumberToObject(data, "request", request);
            cJSON_AddStringToObject(data, "name", args->name.c_str());
            if (status == "failed") {
                const char* reason = app.DeviceVoiceEnrollmentFailure();
                if (reason != nullptr && reason[0] != '\0')
                    cJSON_AddStringToObject(data, "reason", reason);
            }
            if (request != app.DeviceVoiceEnrollmentRequest()) {
                cJSON_Delete(data);
                return;
            }
            self->SendEvent("voice_record", data, generation);
        }
        if (status == "success" || status == "failed" || status == "cancelled") {
            return;
        }
    }
}

void BleService::ResetWatchTask(void* arg) {
    const auto* args = static_cast<SessionWatchArgs*>(arg);
    const auto [self, generation, request] = *args;
    delete args;
    std::string last;
    int last_current = -1, last_total = -1;
    while (self->IsCurrentSession(generation) && self->config_.console != nullptr) {
        std::unique_ptr<cJSON, decltype(&cJSON_Delete)> status(cJSON_CreateObject(), cJSON_Delete);
        if (status) {
            self->config_.console->FactoryResetStatus(status.get());
            if (cJSON_GetNumberValue(cJSON_GetObjectItem(status.get(), "request")) != request)
                return;
            const std::string phase = JsonString(status.get(), "phase");
            const int current = JsonInt(status.get(), "current", 0);
            const int total = JsonInt(status.get(), "total", 0);
            if (phase != last || current != last_current || total != last_total) {
                last = phase;
                last_current = current;
                last_total = total;
                self->SendEvent("reset", status.release(), generation);
            }
            if (phase == "failed" || phase == "rebooting")
                return;
        }
        vTaskDelay(pdMS_TO_TICKS(500));
    }
}

}  // namespace wzh
