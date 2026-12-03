#include "wzh_factory_ble.h"

#include <sdkconfig.h>

#if CONFIG_WZH_FACTORY_BLE

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <string_view>

#include <cJSON.h>
#include <esp_bt.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_mac.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/idf_additions.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <host/ble_hs.h>
#include <host/ble_uuid.h>
#include <host/util/util.h>
#include <mbedtls/platform_util.h>
#include <nimble/nimble_port.h>
#include <os/os_mbuf.h>
#include <psa/crypto.h>
#include <services/gap/ble_svc_gap.h>
#include <services/gatt/ble_svc_gatt.h>

#include "application.h"
#include "board.h"
#include "ssid_manager.h"
#include "voice_tts/voice_config.h"
#include "wzh_audio_store.h"
#include "wzh_idle_power.h"
#include "wzh_sound_score.h"

extern "C" void ble_store_config_init(void);

namespace wzh {
namespace {

constexpr char kTag[] = "WzhFactoryBle";
constexpr uint8_t kProtocolVersion = 2;
constexpr int64_t kConnectionIdleUs = 45LL * 1000000;
constexpr int64_t kFinishGraceUs = 2000000;
constexpr int64_t kIdleRefreshUs = 5000000;
constexpr size_t kWorkerStackSize = 8192;
constexpr size_t kMaxChunk = 480;
constexpr size_t kMaxPayload = kMaxChunk + 5;
constexpr size_t kFrameOverhead = sizeof(uint32_t);
constexpr size_t kMaxFrame = kMaxPayload + kFrameOverhead;
constexpr unsigned kInvalidConn = BLE_HS_CONN_HANDLE_NONE;
constexpr std::string_view kOk = R"({"ok":true})";
constexpr uint32_t kInternalRam = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;

constexpr ble_uuid128_t MakeUuid(uint8_t low) {
    return BLE_UUID128_INIT(0xa1, 0x77, 0x23, 0x19, 0xde, 0xa6, 0x62, 0x8f, 0x41, 0x4a,
                            0x9b, 0x7c, low, 0x00, 0x2e, 0x6c);
}
const ble_uuid128_t kService = MakeUuid(1);
const ble_uuid128_t kVersion = MakeUuid(2);
const ble_uuid128_t kRequest = MakeUuid(3);
const ble_uuid128_t kResponse = MakeUuid(4);

using Digest = std::array<uint8_t, 32>;
using Json = std::unique_ptr<cJSON, decltype(&cJSON_Delete)>;

void LogFactoryMemory(const char* phase) {
    ESP_LOGI(kTag,
             "%s memory: internal_free=%zu internal_min=%zu internal_largest=%zu "
             "psram_free=%zu main_stack_min_free=%u",
             phase, heap_caps_get_free_size(kInternalRam),
             heap_caps_get_minimum_free_size(kInternalRam),
             heap_caps_get_largest_free_block(kInternalRam),
             heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT),
             static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr)));
}

enum Op : uint8_t {
    kStatus = 1,
    kKey,
    kAudioBegin,
    kAudioChunk,
    kWifi,
    kFinish,
};

uint32_t LoadBe32(const uint8_t* p) {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
}

void StoreBe32(uint8_t* p, uint32_t n) {
    p[0] = n >> 24;
    p[1] = n >> 16;
    p[2] = n >> 8;
    p[3] = n;
}

std::string Hex(const uint8_t* data, size_t size) {
    constexpr char digits[] = "0123456789abcdef";
    std::string result(size * 2, '0');
    for (size_t i = 0; i < size; ++i) {
        result[2 * i] = digits[data[i] >> 4];
        result[2 * i + 1] = digits[data[i] & 15];
    }
    return result;
}

bool ExactHash(const Digest& digest, std::string_view hex) {
    return Hex(digest.data(), digest.size()) == hex;
}

bool ValidHash(std::string_view hash) {
    return hash.size() == 64 && std::all_of(hash.begin(), hash.end(), [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    });
}

bool ValidString(std::string_view text, size_t limit, bool nonempty = true) {
    return (!nonempty || !text.empty()) && text.size() <= limit &&
           std::all_of(text.begin(), text.end(), [](unsigned char c) {
               return c >= 0x20 && c != 0x7f;
           });
}

std::string_view String(const cJSON* json, const char* name) {
    const char* value = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(json, name));
    return value ? value : "";
}

bool Number(const cJSON* json, const char* name, uint32_t min, uint32_t max, uint32_t& out) {
    const cJSON* item = cJSON_GetObjectItemCaseSensitive(json, name);
    if (!cJSON_IsNumber(item) || item->valuedouble < min || item->valuedouble > max ||
        item->valuedouble != item->valueint)
        return false;
    out = static_cast<uint32_t>(item->valueint);
    return true;
}

class Hash {
public:
    Hash() : valid_(psa_hash_setup(&operation_, PSA_ALG_SHA_256) == PSA_SUCCESS) {}
    ~Hash() { psa_hash_abort(&operation_); }
    bool Add(const uint8_t* data, size_t size) {
        valid_ = valid_ && psa_hash_update(&operation_, data, size) == PSA_SUCCESS;
        return valid_;
    }
    bool Finish(Digest& digest) {
        size_t size = 0;
        return valid_ && psa_hash_finish(&operation_, digest.data(), digest.size(), &size) ==
                             PSA_SUCCESS && size == digest.size();
    }

private:
    psa_hash_operation_t operation_ = PSA_HASH_OPERATION_INIT;
    bool valid_;
};

struct Request {
    ~Request() { mbedtls_platform_zeroize(data.data(), data.size()); }

    uint32_t generation = 0;
    uint32_t seq = 0;
    size_t size = 0;
    std::array<uint8_t, kMaxPayload> data{};
};

class Session {
public:
    Session(AudioStore& store, const std::function<bool()>& interaction_busy, std::string mac,
            std::string name)
        : store_(store),
          interaction_busy_(interaction_busy),
          mac_(std::move(mac)),
          name_(std::move(name)) {}

    bool Start();
    static int Access(uint16_t conn, uint16_t, ble_gatt_access_ctxt* ctxt, void* arg);
    static int Gap(ble_gap_event* event, void* arg);
    static void Sync();
    static void Reset(int reason);
    static void Host(void* param);
    static void Worker(void* param);
    static void RetryAdvertise(ble_npl_event* event);

private:
    int Access(uint16_t conn, ble_gatt_access_ctxt* ctxt, uint8_t endpoint);
    int Gap(ble_gap_event* event);
    void Advertise();
    void ClearConnection();

    bool ReadRequest(Request& request, uint32_t generation = 0);
    void Disconnect();
    void Reply(const Request& request, std::string_view payload);
    void Error(const Request& request, const char* error);
    void Dispatch(const Request& request);
    bool IsCurrent(const Request& request);
    void SendStatus(const Request& request);
    void WriteKey(const Request& request, const cJSON* args);
    void WriteWifi(const Request& request, const cJSON* args);
    void WriteAudio(const Request& request, const cJSON* args);
    bool SameAudio(const AudioFileInfo& info, std::string_view hash);
    void AudioAck(const Request& request, uint32_t offset, bool done);
    bool Busy(bool audio) const;
    const char* WriteError(bool audio) const;

    AudioStore& store_;
    std::function<bool()> interaction_busy_;
    std::string mac_;
    std::string name_;
    std::atomic<int64_t> finish_deadline_{0};

    // GATT callbacks only enqueue data and read cached replies through one bounded frame slot.
    std::mutex mutex_;
    SemaphoreHandle_t signal_ = nullptr;
    uint16_t conn_ = kInvalidConn;
    uint32_t generation_ = 0;
    std::array<uint8_t, kMaxFrame> incoming_{};
    size_t incoming_size_ = 0;
    bool request_ready_ = false;
    bool processing_ = false;
    std::array<uint8_t, 1 + kMaxFrame> response_{};
    size_t response_size_ = 0;
    int64_t connected_at_ = 0;

    uint32_t request_generation_ = 0;
    uint32_t next_seq_ = 1;
    int64_t last_request_ = 0;
    int64_t next_idle_refresh_ = 0;
    uint8_t own_addr_type_ = 0;
    ble_npl_callout advertise_retry_{};

    static Session* active_;
};

Session* Session::active_ = nullptr;

int Session::Access(uint16_t conn, uint16_t, ble_gatt_access_ctxt* ctxt, void* arg) {
    return active_->Access(conn, ctxt, static_cast<uint8_t>(reinterpret_cast<uintptr_t>(arg)));
}

int Session::Access(uint16_t conn, ble_gatt_access_ctxt* ctxt, uint8_t endpoint) {
    std::lock_guard lock(mutex_);
    if (conn != conn_ || conn_ == kInvalidConn)
        return BLE_ATT_ERR_UNLIKELY;

    if (endpoint != 3) {
        const uint8_t pending = 0;
        const int rc = endpoint == 2
            ? os_mbuf_append(ctxt->om, &kProtocolVersion, sizeof(kProtocolVersion))
            : response_size_ ? os_mbuf_append(ctxt->om, response_.data(), response_size_)
                             : os_mbuf_append(ctxt->om, &pending, 1);
        return rc == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
    }

    const size_t size = OS_MBUF_PKTLEN(ctxt->om);
    uint8_t flag = 0;
    if (size < 2 || processing_ || request_ready_ ||
        size - 1 > incoming_.size() - incoming_size_ ||
        os_mbuf_copydata(ctxt->om, 0, 1, &flag) != 0 || (flag != 1 && flag != 2)) {
        if (!request_ready_) {
            mbedtls_platform_zeroize(incoming_.data(), incoming_size_);
            incoming_size_ = 0;
        }
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
    if (os_mbuf_copydata(ctxt->om, 1, size - 1, incoming_.data() + incoming_size_) != 0)
        return BLE_ATT_ERR_INSUFFICIENT_RES;
    incoming_size_ += size - 1;
    response_size_ = 0;
    if (flag == 2) {
        request_ready_ = true;
        xSemaphoreGive(signal_);
    }
    return 0;
}

int Session::Gap(ble_gap_event* event, void* arg) {
    return static_cast<Session*>(arg)->Gap(event);
}

int Session::Gap(ble_gap_event* event) {
    if (event->type == BLE_GAP_EVENT_CONNECT && event->connect.status == 0) {
        std::lock_guard lock(mutex_);
        conn_ = event->connect.conn_handle;
        ++generation_;
        connected_at_ = esp_timer_get_time();
        incoming_size_ = response_size_ = 0;
        request_ready_ = processing_ = false;
        if (signal_)
            xSemaphoreGive(signal_);
    } else if (event->type == BLE_GAP_EVENT_REPEAT_PAIRING) {
        // BlueZ can pair again after its local bond has been removed.
        ble_gap_conn_desc desc{};
        if (ble_gap_conn_find(event->repeat_pairing.conn_handle, &desc) == 0 &&
            ble_store_util_delete_peer(&desc.peer_id_addr) == 0) {
            return BLE_GAP_REPEAT_PAIRING_RETRY;
        }
        return BLE_GAP_REPEAT_PAIRING_IGNORE;
    } else if (event->type == BLE_GAP_EVENT_DISCONNECT) {
        ClearConnection();
        Advertise();
    } else if (event->type == BLE_GAP_EVENT_CONNECT || event->type == BLE_GAP_EVENT_ADV_COMPLETE) {
        Advertise();
    }
    return 0;
}

void Session::ClearConnection() {
    {
        std::lock_guard lock(mutex_);
        conn_ = kInvalidConn;
        ++generation_;
        mbedtls_platform_zeroize(incoming_.data(), incoming_size_);
        incoming_size_ = response_size_ = 0;
        request_ready_ = processing_ = false;
    }
    if (signal_)
        xSemaphoreGive(signal_);
}

void Session::Advertise() {
    if (ble_gap_adv_active())
        return;
    {
        std::lock_guard lock(mutex_);
        if (conn_ != kInvalidConn)
            return;
    }
    ble_hs_adv_fields fields{};
    fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    // Keep the full identity in the first packet so a scanner can find the
    // device even if it misses the active scan response.
    fields.name = reinterpret_cast<const uint8_t*>(name_.data());
    fields.name_len = name_.size();
    fields.name_is_complete = 1;
    ble_hs_adv_fields response{};
    response.uuids128 = &kService;
    response.num_uuids128 = 1;
    response.uuids128_is_complete = 1;
    ble_gap_adv_params params{};
    params.conn_mode = BLE_GAP_CONN_MODE_UND;
    params.disc_mode = BLE_GAP_DISC_MODE_GEN;
    params.itvl_min = 320;
    params.itvl_max = 480;
    const auto identity_result = ble_gap_adv_set_fields(&fields);
    const auto service_result = identity_result == 0 ? ble_gap_adv_rsp_set_fields(&response) : 0;
    const auto start_result =
        identity_result == 0 && service_result == 0
            ? ble_gap_adv_start(own_addr_type_, nullptr, BLE_HS_FOREVER, &params, Gap, this)
            : 0;
    if (identity_result || service_result || start_result) {
        ESP_LOGW(kTag, "Bluetooth advertising retry: identity=%d service=%d start=%d",
                 identity_result, service_result, start_result);
        ble_npl_callout_reset(&advertise_retry_, ble_npl_time_ms_to_ticks32(2000));
    } else {
        ESP_LOGI(kTag, "Bluetooth advertising active: %s, connectable=yes", name_.c_str());
    }
}

void Session::Sync() {
    if (ble_hs_util_ensure_addr(0) == 0 &&
        ble_hs_id_infer_auto(0, &active_->own_addr_type_) == 0) {
        active_->Advertise();
    } else {
        ESP_LOGW(kTag, "Bluetooth advertising address unavailable");
        ble_npl_callout_reset(&active_->advertise_retry_, ble_npl_time_ms_to_ticks32(2000));
    }
}

void Session::RetryAdvertise(ble_npl_event*) {
    if (ble_hs_synced())
        Sync();
}

void Session::Reset(int reason) {
    active_->ClearConnection();
    ESP_LOGW(kTag, "Bluetooth host reset: %d", reason);
}

void Session::Host(void*) {
    nimble_port_run();
    vTaskDelete(nullptr);
}

void Session::Disconnect() {
    uint16_t conn;
    {
        std::lock_guard lock(mutex_);
        conn = conn_;
        // Reject further requests immediately, even as the link closes.
        connected_at_ = 0;
        mbedtls_platform_zeroize(incoming_.data(), incoming_size_);
        response_size_ = incoming_size_ = 0;
        processing_ = true;
        request_ready_ = false;
    }
    if (conn != kInvalidConn)
        ble_gap_terminate(conn, BLE_ERR_REM_USER_CONN_TERM);
}

bool Session::ReadRequest(Request& request, uint32_t generation) {
    while (finish_deadline_.load() == 0) {
        if (generation != 0 && WriteError(true))
            return false;
        bool idle = false;
        TickType_t wait = portMAX_DELAY;
        {
            std::lock_guard lock(mutex_);
            if (generation != 0 && (generation_ != generation || conn_ == kInvalidConn))
                return false;
            if (request_ready_) {
                request.generation = generation_;
                if (incoming_size_ > kFrameOverhead) {
                    request.seq = LoadBe32(incoming_.data());
                    request.size = incoming_size_ - kFrameOverhead;
                    std::copy_n(incoming_.begin() + kFrameOverhead, request.size,
                                request.data.begin());
                }
                mbedtls_platform_zeroize(incoming_.data(), incoming_size_);
                incoming_size_ = 0;
                request_ready_ = false;
                processing_ = true;
                break;
            }
            idle = conn_ != kInvalidConn && connected_at_ != 0 &&
                   esp_timer_get_time() - (generation_ == request_generation_ ? last_request_
                                                                             : connected_at_) >=
                       kConnectionIdleUs;
            if (conn_ != kInvalidConn)
                wait = pdMS_TO_TICKS(100);
        }
        if (idle) {
            Disconnect();
            return false;
        }
        xSemaphoreTake(signal_, wait);
    }
    if (!request.generation)
        return false;
    if (request_generation_ != request.generation) {
        request_generation_ = request.generation;
        next_seq_ = 1;
    }
    if (request.seq != next_seq_ || request.seq == UINT32_MAX ||
        request.size == 0 || (request.seq == 1 && request.data[0] != kStatus)) {
        Disconnect();
        return false;
    }
    ++next_seq_;
    last_request_ = esp_timer_get_time();
    if (last_request_ >= next_idle_refresh_) {
        NotifyIdleInteraction();
        next_idle_refresh_ = last_request_ + kIdleRefreshUs;
    }
    return true;
}

bool Session::IsCurrent(const Request& request) {
    std::lock_guard lock(mutex_);
    return request.generation == generation_ && processing_;
}

bool Session::Busy(bool audio) const {
    const auto& app = Application::GetInstance();
    const auto state = app.GetDeviceState();
    return (state != kDeviceStateIdle && state != kDeviceStateWifiConfiguring) ||
           app.IsVoiceEnrollmentActive() || (audio && interaction_busy_ && interaction_busy_());
}

const char* Session::WriteError(bool audio) const {
    if (!Board::GetInstance().GetFactoryWritePowerStatus().ready())
        return "low_power";
    if (Busy(audio))
        return "device_busy";
    return nullptr;
}

void Session::Reply(const Request& request, std::string_view payload) {
    std::lock_guard lock(mutex_);
    if (request.generation != generation_ || !processing_)
        return;
    response_size_ = 0;
    if (payload.size() <= kMaxPayload) {
        response_[0] = 1;
        StoreBe32(response_.data() + 1, request.seq);
        std::memcpy(response_.data() + 5, payload.data(), payload.size());
        response_size_ = payload.size() + 5;
    }
    processing_ = false;
}

void Session::Error(const Request& request, const char* error) {
    char text[100];
    std::snprintf(text, sizeof(text), R"({"ok":false,"error":"%s"})", error);
    Reply(request, text);
}

void Session::SendStatus(const Request& request) {
    auto key = voice_tts::LoadAliKey();
    Hash hash;
    Digest key_digest{};
    std::string fingerprint;
    if (!key.empty() && hash.Add(reinterpret_cast<const uint8_t*>(key.data()), key.size()) &&
        hash.Finish(key_digest))
        fingerprint = Hex(key_digest.data(), key_digest.size());
    const auto power = Board::GetInstance().GetFactoryWritePowerStatus();
    const bool audio_ready = store_.capacity() != 0;
    const auto directory = store_.GetDirectoryStatus();
    // Initializing SsidManager can replay a pending NVS recovery transaction.
    const auto* wifi = SsidManager::InitializedInstance();
    char text[360];
    std::snprintf(
        text, sizeof(text),
        R"({"ok":true,"mac":"%s","product":"%s","has_key":%s,"key_sha256":"%s",)"
        R"("audio_ready":%s,"audio_files":%d,"wifi_saved":%d,"power_ready":%s,)"
        R"("power_mv":%d,"power_min_mv":%d,"power_shutting_down":%s})",
        mac_.c_str(), Product().hub_product_id, key.empty() ? "false" : "true", fingerprint.c_str(),
        audio_ready ? "true" : "false", directory.file_count,
        wifi ? static_cast<int>(wifi->SavedNetworkCount()) : -1, power.ready() ? "true" : "false",
        power.voltage_mv, power.minimum_mv, power.shutting_down ? "true" : "false");
    mbedtls_platform_zeroize(key.data(), key.size());
    Reply(request, text);
}

void Session::WriteKey(const Request& request, const cJSON* args) {
    const auto key = String(args, "key");
    const auto* replace = cJSON_GetObjectItemCaseSensitive(args, "replace");
    if (!ValidString(key, 256) || key.find(' ') != key.npos || !cJSON_IsBool(replace)) {
        Error(request, "bad_request");
        return;
    }
    auto existing = voice_tts::LoadAliKey();
    const bool has_key = !existing.empty();
    const bool same = existing == key;
    mbedtls_platform_zeroize(existing.data(), existing.size());
    if (has_key && !same && !cJSON_IsTrue(replace)) {
        Reply(request, R"({"ok":true,"has_key":true,"key_result":"preserved"})");
        return;
    }
    if (!same) {
        auto value = std::string(key);
        const bool saved = voice_tts::SaveAliKey(value);
        mbedtls_platform_zeroize(value.data(), value.size());
        if (!saved) {
            Error(request, "key_write");
            return;
        }
    }
    Reply(request, R"({"ok":true,"has_key":true,"key_result":"written"})");
}

void Session::WriteWifi(const Request& request, const cJSON* args) {
    const auto ssid = String(args, "ssid");
    const auto pass = String(args, "password");
    if (!ValidString(ssid, 32) || !ValidString(pass, 64, false) ||
        !cJSON_IsString(cJSON_GetObjectItemCaseSensitive(args, "password")) ||
        (!pass.empty() && pass.size() < 8) ||
        (pass.size() == 64 && !std::all_of(pass.begin(), pass.end(), [](unsigned char c) {
             return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
         }))) {
        Error(request, "bad_request");
        return;
    }
    const auto* reason = WriteError(false);
    auto* wifi = SsidManager::InitializedInstance();
    if (!wifi && !reason)
        wifi = &SsidManager::GetInstance();
    if (wifi && wifi->HasCredentials(ssid, pass)) {
        Reply(request, R"({"ok":true,"wifi_result":"preserved"})");
        return;
    }
    if (reason) {
        Error(request, reason);
        return;
    }
    if (wifi->AddSsidChecked(std::string(ssid), std::string(pass)))
        Reply(request, R"({"ok":true,"wifi_result":"written"})");
    else
        Error(request, "wifi_write");
}

bool Session::SameAudio(const AudioFileInfo& info, std::string_view expected_hash) {
    Hash hash;
    Digest actual_hash{};
    std::array<uint8_t, 1024> buffer{};
    for (uint32_t offset = 0; offset < info.size;) {
        const size_t amount = std::min<size_t>(buffer.size(), info.size - offset);
        if (Busy(true) || Board::GetInstance().GetFactoryWritePowerStatus().shutting_down ||
            wzh_flash_read(store_.data_start() + info.offset + offset, buffer.data(), amount) !=
                ESP_OK ||
            !hash.Add(buffer.data(), amount))
            return false;
        offset += amount;
        if (offset % (32 * buffer.size()) == 0)
            vTaskDelay(1);
    }
    return hash.Finish(actual_hash) && ExactHash(actual_hash, expected_hash);
}

void Session::AudioAck(const Request& request, uint32_t offset, bool done) {
    char text[72];
    std::snprintf(text, sizeof(text), R"({"ok":true,"offset":%lu,"done":%s})",
                  static_cast<unsigned long>(offset), done ? "true" : "false");
    Reply(request, text);
}

void Session::WriteAudio(const Request& request, const cJSON* args) {
    if (Busy(true)) {
        Error(request, "device_busy");
        return;
    }
    if (store_.capacity() == 0) {
        Error(request, "audio_unavailable");
        return;
    }
    if (store_.GetDirectoryStatus().layout == AudioStore::Layout::kUnreadable) {
        Error(request, "audio_directory_unreadable");
        return;
    }
    const auto name = String(args, "name");
    const auto category = String(args, "category");
    const auto expected_hash = String(args, "sha256");
    uint32_t size = 0;
    uint32_t duration_ms = 0;
    if (!ValidString(name, 63) || name.find_first_of("/\\") != name.npos ||
        name == "." || name == ".." ||
        (category != "animal" && category != "ambient") || !ValidHash(expected_hash) ||
        !Number(args, "size", 36, 32 * 1024 * 1024, size) ||
        !Number(args, "duration_ms", 0, 24 * 60 * 60 * 1000, duration_ms)) {
        Error(request, "bad_request");
        return;
    }
    const std::string filename(name);
    if (duration_ms == 0) {
        if (const auto* score = FindSoundScore(filename.c_str()))
            duration_ms = score->duration_ms;
    }
    AudioFileInfo existing{};
    const int index = store_.FindByName(filename);
    if (index >= 0 && store_.GetFile(index, &existing) && filename == existing.name &&
        existing.size == size &&
        existing.sample_rate == 48000 && existing.duration_ms == duration_ms &&
        category == existing.category && SameAudio(existing, expected_hash)) {
        Reply(request, R"({"ok":true,"skip":true})");
        return;
    }
    if (const auto* reason = WriteError(true)) {
        Error(request, reason);
        return;
    }

    uint32_t received = 0;
    Request chunk;
    size_t chunk_pos = 0;
    bool first = true;
    bool begun = false;
    bool chunk_pending = false;
    const char* error = "audio_write";
    Hash hash;
    Digest actual_hash{};
    auto reader = [&](uint8_t* dst, size_t max) -> size_t {
        if (const auto* reason = WriteError(true)) {
            error = reason;
            return SIZE_MAX;
        }
        // A new or invalid write can fail before the first call to reader.
        if (!begun) {
            Reply(request, R"({"ok":true,"skip":false})");
            begun = true;
        }
        const size_t min = first ? std::min<size_t>(64, max) : 1;
        first = false;
        size_t count = 0;
        while (count < min) {
            if (chunk_pos == chunk.size) {
                if (!ReadRequest(chunk, request.generation))
                    return SIZE_MAX;
                chunk_pending = true;
                if (chunk.size <= 5 || chunk.data[0] != kAudioChunk ||
                    LoadBe32(chunk.data.data() + 1) != received || chunk.size - 5 > size - received ||
                    !hash.Add(chunk.data.data() + 5, chunk.size - 5)) {
                    error = "audio_chunk";
                    return SIZE_MAX;
                }
                chunk_pos = 5;
                received += chunk.size - 5;
                if (received == size &&
                    (!hash.Finish(actual_hash) || !ExactHash(actual_hash, expected_hash))) {
                    error = "audio_checksum";
                    return SIZE_MAX;
                }
            }
            const auto take = std::min(max - count, chunk.size - chunk_pos);
            std::memcpy(dst + count, chunk.data.data() + chunk_pos, take);
            chunk_pos += take;
            count += take;
            if (chunk_pos == chunk.size && received != size) {
                AudioAck(chunk, received, false);
                chunk_pending = false;
            }
        }
        return count;
    };
    const bool written = store_.WriteFile(filename, size, 48000, duration_ms,
                                          std::string(category), reader);
    if (!begun) {
        Error(request, error);
    } else if (chunk_pending) {
        if (written)
            AudioAck(chunk, received, true);
        else
            Error(chunk, error);
    } else if (!written) {
        // The most recent chunk has already been acknowledged. Close this
        // stream so the station retries the file from its last durable state.
        Disconnect();
    }
}

void Session::Dispatch(const Request& request) {
    const uint8_t opcode = request.data[0];
    if (opcode == kStatus && request.size == 1) {
        SendStatus(request);
        return;
    }
    // Audio and Wi-Fi can confirm an existing match without writing flash.
    if (opcode != kAudioBegin && opcode != kWifi) {
        if (const auto* reason = WriteError(opcode == kFinish)) {
            Error(request, reason);
            return;
        }
    }
    if (opcode == kFinish && request.size == 1) {
        finish_deadline_.store(esp_timer_get_time() + kFinishGraceUs);
        Reply(request, kOk);
        xSemaphoreGive(signal_);
        return;
    }

    // Parse one complete object. Embedded NUL would truncate a persisted value.
    std::string_view body(reinterpret_cast<const char*>(request.data.data() + 1),
                          request.size - 1);
    const char* end = nullptr;
    Json args(cJSON_ParseWithLengthOpts(body.data(), body.size(), &end, false), cJSON_Delete);
    if (!cJSON_IsObject(args.get()) || end != body.data() + body.size() ||
        body.find('\0') != body.npos || body.find("\\u0000") != body.npos) {
        Error(request, "bad_request");
        return;
    }
    switch (opcode) {
        case kKey:
            WriteKey(request, args.get());
            break;
        case kAudioBegin:
            WriteAudio(request, args.get());
            break;
        case kWifi:
            WriteWifi(request, args.get());
            break;
        default:
            Error(request, "bad_request");
    }
}

void Session::Worker(void* param) {
    auto& session = *static_cast<Session*>(param);
    auto& app = Application::GetInstance();
    int64_t next_directory_retry = 0;
    for (;;) {
        if (const auto deadline = session.finish_deadline_.load()) {
            if (esp_timer_get_time() >= deadline) {
                app.Schedule([&app]() { app.Reboot(); });
                vTaskSuspend(nullptr);
            }
            vTaskDelay(pdMS_TO_TICKS(25));
            continue;
        }

        Request request;
        if (!session.ReadRequest(request))
            continue;
        if (request.data[0] == kAudioBegin) {
            session.Dispatch(request);
        } else {
            if (request.size == 1 && request.data[0] == kStatus && session.IsCurrent(request)) {
                const auto now = esp_timer_get_time();
                if (now >= next_directory_retry) {
                    session.store_.RetryUnreadableDirectory();
                    next_directory_retry = now + 5000000;
                }
            }
            // Key and Wi-Fi configuration read and write internal flash. Run
            // these short operations on the application's internal-RAM stack.
            app.Schedule([&session, request]() {
                if (session.IsCurrent(request))
                    session.Dispatch(request);
            });
        }
    }
}

bool Session::Start() {
    if (psa_crypto_init() != PSA_SUCCESS)
        return false;
    signal_ = xSemaphoreCreateBinary();
    if (!signal_)
        return false;
    const auto init_result = nimble_port_init();
    if (init_result != ESP_OK) {
        ESP_LOGW(kTag, "NimBLE initialization failed: %s", esp_err_to_name(init_result));
        vSemaphoreDelete(signal_);
        return false;
    }

    ble_svc_gap_init();
    ble_svc_gatt_init();
    ble_hs_cfg.sync_cb = Sync;
    ble_hs_cfg.reset_cb = Reset;
    ble_hs_cfg.sm_io_cap = BLE_HS_IO_NO_INPUT_OUTPUT;
    ble_hs_cfg.sm_bonding = 1;
    ble_hs_cfg.sm_mitm = 0;
    ble_hs_cfg.sm_sc = 1;
    ble_hs_cfg.sm_our_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_hs_cfg.sm_their_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_hs_cfg.store_status_cb = ble_store_util_status_rr;
    ble_store_config_init();
    static const ble_gatt_chr_def chars[] = {
        {.uuid = &kVersion.u,
         .access_cb = Access,
         .arg = reinterpret_cast<void*>(2),
         .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_READ_ENC,
         .min_key_size = 16},
        {.uuid = &kRequest.u,
         .access_cb = Access,
         .arg = reinterpret_cast<void*>(3),
         .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_ENC,
         .min_key_size = 16},
        {.uuid = &kResponse.u,
         .access_cb = Access,
         .arg = reinterpret_cast<void*>(4),
         .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_READ_ENC,
         .min_key_size = 16},
        {},
    };
    static const ble_gatt_svc_def services[] = {
        {.type = BLE_GATT_SVC_TYPE_PRIMARY, .uuid = &kService.u, .characteristics = chars},
        {},
    };
    active_ = this;
    ble_npl_callout_init(&advertise_retry_, nimble_port_get_dflt_eventq(), RetryAdvertise, this);
    TaskHandle_t worker = nullptr;
    const bool started =
        ble_svc_gap_device_name_set(name_.c_str()) == 0 &&
        ble_att_set_preferred_mtu(247) == 0 && ble_gatts_count_cfg(services) == 0 &&
        ble_gatts_add_svcs(services) == 0 &&
        xTaskCreateWithCaps(Worker, "wzh_ble_config", kWorkerStackSize, this, 1, &worker,
                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) == pdPASS &&
        xTaskCreatePinnedToCore(Host, "wzh_ble_host", CONFIG_BT_NIMBLE_HOST_TASK_STACK_SIZE, this,
                                5, nullptr, CONFIG_BT_NIMBLE_PINNED_TO_CORE) == pdPASS;
    if (started) {
        ESP_LOGI(kTag, "Bluetooth Audio Hub enabled, pairing=LE Secure Connections audio_storage=%s",
                 store_.capacity() != 0 ? "yes" : "no");
        LogFactoryMemory("BLE startup");
        return true;
    }

    if (worker)
        vTaskDeleteWithCaps(worker);
    ble_npl_callout_deinit(&advertise_retry_);
    nimble_port_deinit();
    active_ = nullptr;
    vSemaphoreDelete(signal_);
    return false;
}

}  // namespace

void StartFactoryBle(AudioStore& store, const std::function<bool()>& interaction_busy) {
    static std::unique_ptr<Session> session;
    if (session)
        return;

    std::array<uint8_t, 6> address{};
    if (esp_read_mac(address.data(), ESP_MAC_WIFI_STA) != ESP_OK)
        return;
    const auto mac = Hex(address.data(), address.size());
    const std::string_view product(Product().hub_product_id);
    const char id = product == "dinosaur" ? 'd' : product == "crawling-panda" ? 'c' : 'r';
    auto candidate = std::unique_ptr<Session>(new (std::nothrow) Session(
        store, interaction_busy, mac, std::string("WZH2-") + id + "-" + mac));
    if (candidate && candidate->Start()) {
        session = std::move(candidate);
        return;
    }
    ESP_LOGW(kTag, "Bluetooth Audio Hub initialization failed");
#if !CONFIG_USE_ESP_BLUFI_WIFI_PROVISIONING
    if (esp_bt_controller_get_status() == ESP_BT_CONTROLLER_STATUS_IDLE)
        esp_bt_mem_release(ESP_BT_MODE_BLE);
#endif
}

}  // namespace wzh

#else

namespace wzh {
void StartFactoryBle(AudioStore&, const std::function<bool()>&) {}
}  // namespace wzh

#endif
