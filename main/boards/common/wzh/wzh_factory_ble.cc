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

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_mac.h>
#include <esp_timer.h>
#include <cJSON.h>
#include <freertos/FreeRTOS.h>
#include <freertos/idf_additions.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <host/ble_hs.h>
#include <host/ble_uuid.h>
#include <mbedtls/platform_util.h>
#include <os/os_mbuf.h>
#include <psa/crypto.h>

#include "application.h"
#include "board.h"
#include "ssid_manager.h"
#include "voice_tts/voice_config.h"
#include "wzh_audio_store.h"
#include "wzh_idle_power.h"
#include "wzh_sound_score.h"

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

constexpr ble_uuid128_t MakeUuid(uint8_t low) {
    return BLE_UUID128_INIT(0xa1, 0x77, 0x23, 0x19, 0xde, 0xa6, 0x62, 0x8f, 0x41, 0x4a, 0x9b, 0x7c,
                            low, 0x00, 0x2e, 0x6c);
}
const ble_uuid128_t kService = MakeUuid(1);
const ble_uuid128_t kVersion = MakeUuid(2);
const ble_uuid128_t kRequest = MakeUuid(3);
const ble_uuid128_t kResponse = MakeUuid(4);

using Digest = std::array<uint8_t, 32>;
using Json = std::unique_ptr<cJSON, decltype(&cJSON_Delete)>;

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
           std::all_of(text.begin(), text.end(),
                       [](unsigned char c) { return c >= 0x20 && c != 0x7f; });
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
        return valid_ &&
               psa_hash_finish(&operation_, digest.data(), digest.size(), &size) == PSA_SUCCESS &&
               size == digest.size();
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

    bool Register();
    void Stop();
    void ClearConnection();
    std::string_view name() const { return name_; }

private:
    static int Access(uint16_t conn, uint16_t, ble_gatt_access_ctxt* ctxt, void* arg);
    static void Worker(void* param);
    int Access(uint16_t conn, ble_gatt_access_ctxt* ctxt, uint8_t endpoint);

    bool ReadRequest(Request& request, uint32_t generation = 0);
    void Disconnect(uint32_t generation);
    void Reply(const Request& request, std::string_view payload);
    void Error(const Request& request, const char* error);
    void Dispatch(const Request& request);
    bool IsCurrent(const Request& request);
    void SendStatus(const Request& request);
    void WriteKey(const Request& request, const cJSON* args);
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
    TaskHandle_t worker_ = nullptr;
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

    static Session* active_;
};

Session* Session::active_ = nullptr;

int Session::Access(uint16_t conn, uint16_t, ble_gatt_access_ctxt* ctxt, void* arg) {
    return active_->Access(conn, ctxt, static_cast<uint8_t>(reinterpret_cast<uintptr_t>(arg)));
}

int Session::Access(uint16_t conn, ble_gatt_access_ctxt* ctxt, uint8_t endpoint) {
    std::lock_guard lock(mutex_);
    // Only encrypted access to the factory GATT service starts its idle timer.
    // The mini program may stay connected without using any factory endpoint.
    if (conn_ == kInvalidConn) {
        conn_ = conn;
        ++generation_;
        connected_at_ = esp_timer_get_time();
        xSemaphoreGive(signal_);
    }
    if (conn != conn_ || connected_at_ == 0)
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
    if (size < 2 || processing_ || request_ready_ || size - 1 > incoming_.size() - incoming_size_ ||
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

void Session::Disconnect(uint32_t generation) {
    uint16_t conn;
    {
        std::lock_guard lock(mutex_);
        if (generation != generation_ || conn_ == kInvalidConn)
            return;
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
        uint32_t idle_generation = 0;
        TickType_t wait = portMAX_DELAY;
        {
            std::lock_guard lock(mutex_);
            if (generation != 0 && (generation_ != generation || conn_ == kInvalidConn))
                return false;
            if (request_ready_) {
                request.generation = generation_;
                request.seq = 0;
                request.size = 0;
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
            if (conn_ != kInvalidConn && connected_at_ != 0 &&
                esp_timer_get_time() -
                        (generation_ == request_generation_ ? last_request_ : connected_at_) >=
                    kConnectionIdleUs) {
                idle_generation = generation_;
            }
            if (conn_ != kInvalidConn)
                wait = pdMS_TO_TICKS(100);
        }
        if (idle_generation) {
            Disconnect(idle_generation);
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
    if (request.seq != next_seq_ || request.seq == UINT32_MAX || request.size == 0 ||
        (request.seq == 1 && request.data[0] != kStatus)) {
        Disconnect(request.generation);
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
    const auto wifi_count = SsidManager::GetInstance().SavedNetworkCount();
    char text[360];
    std::snprintf(text, sizeof(text),
                  R"({"ok":true,"mac":"%s","product":"%s","has_key":%s,"key_sha256":"%s",)"
                  R"("audio_ready":%s,"audio_files":%d,"wifi_saved":%d,"power_ready":%s,)"
                  R"("power_mv":%d,"power_min_mv":%d,"power_shutting_down":%s})",
                  mac_.c_str(), Product().hub_product_id, key.empty() ? "false" : "true",
                  fingerprint.c_str(), audio_ready ? "true" : "false", directory.file_count,
                  static_cast<int>(wifi_count), power.ready() ? "true" : "false", power.voltage_mv,
                  power.minimum_mv, power.shutting_down ? "true" : "false");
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
    if (Board::GetInstance().IsAudioMaintenanceActive()) {
        Error(request, "device_busy");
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
    if (!ValidString(name, 63) || name.find_first_of("/\\") != name.npos || name == "." ||
        name == ".." || (category != "animal" && category != "ambient") ||
        !ValidHash(expected_hash) || !Number(args, "size", 36, 32 * 1024 * 1024, size) ||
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
        existing.size == size && existing.sample_rate == 48000 &&
        existing.duration_ms == duration_ms && category == existing.category &&
        SameAudio(existing, expected_hash)) {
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
                    LoadBe32(chunk.data.data() + 1) != received ||
                    chunk.size - 5 > size - received ||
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
    const bool written =
        store_.WriteFile(filename, size, 48000, duration_ms, std::string(category), reader);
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
        Disconnect(request.generation);
    }
}

void Session::Dispatch(const Request& request) {
    if (!IsCurrent(request))
        return;
    const uint8_t opcode = request.data[0];
    if (opcode == kStatus && request.size == 1) {
        SendStatus(request);
        return;
    }
    if (opcode == kWifi) {
        Error(request, "use_miniprogram");
        return;
    }
    // Audio can confirm an existing match without writing flash.
    if (opcode != kAudioBegin) {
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
    std::string_view body(reinterpret_cast<const char*>(request.data.data() + 1), request.size - 1);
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
            // Key configuration accesses NVS on the application's internal-RAM stack.
            app.Schedule([&session, request]() { session.Dispatch(request); });
        }
    }
}

bool Session::Register() {
    if (psa_crypto_init() != PSA_SUCCESS)
        return false;
    signal_ = xSemaphoreCreateBinary();
    if (!signal_)
        return false;
    if (xTaskCreateWithCaps(Worker, "wzh_ble_config", kWorkerStackSize, this, 1, &worker_,
                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        Stop();
        return false;
    }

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
    if (ble_gatts_count_cfg(services) != 0 || ble_gatts_add_svcs(services) != 0) {
        Stop();
        return false;
    }
    active_ = this;
    return true;
}

void Session::Stop() {
    // Called before the shared host starts. No GATT requests can be in flight.
    if (worker_) {
        vTaskDeleteWithCaps(worker_);
        worker_ = nullptr;
    }
    if (signal_) {
        vSemaphoreDelete(signal_);
        signal_ = nullptr;
    }
    active_ = nullptr;
}

std::unique_ptr<Session> session;

}  // namespace

void ConfigureFactoryBle(AudioStore& store, const std::function<bool()>& interaction_busy) {
    if (session)
        return;

    std::array<uint8_t, 6> address{};
    if (esp_read_mac(address.data(), ESP_MAC_WIFI_STA) != ESP_OK)
        return;
    const auto mac = Hex(address.data(), address.size());
    const std::string_view product(Product().hub_product_id);
    const char id = product == "dinosaur" ? 'd' : product == "crawling-panda" ? 'c' : 'r';
    session.reset(new (std::nothrow)
                      Session(store, interaction_busy, mac, std::string("WZH2-") + id + "-" + mac));
}

std::string_view RegisterFactoryBle() {
    if (!session)
        return {};
    if (!session->Register()) {
        session.reset();
        ESP_LOGW(kTag, "Bluetooth Audio Hub registration failed");
        return {};
    }
    ESP_LOGI(kTag, "Bluetooth Audio Hub ready on shared host");
    return session->name();
}

void StopFactoryBleBeforeHost() {
    if (session)
        session->Stop();
}

void ResetFactoryBleConnection() {
    if (session)
        session->ClearConnection();
}

const ble_uuid128_t& FactoryBleUuid() { return kService; }

}  // namespace wzh

#endif
