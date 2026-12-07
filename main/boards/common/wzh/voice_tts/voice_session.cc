#include "voice_session.h"

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_random.h>
#include <esp_timer.h>
#include <algorithm>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <new>
#if CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM
#include <freertos/idf_additions.h>
#define VOICE_EXTERNAL_STACK 1
#else
#define VOICE_EXTERNAL_STACK 0
#endif

#include "ali_provider.h"
#include "application.h"
#include "audio_codec.h"
#include "board.h"
#include "cJSON.h"
#include "network_interface.h"
#include "ogg_demuxer.h"
#include "voice_config.h"
#if CONFIG_WZH_VOICE_FLASH_DISPATCH_EXPERIMENT
#include "voice_flash_dispatcher.h"
#endif
#include "voice_text_batch.h"
#include "voice_text_filter.h"
#include "wav_playback.h"
#include "web_socket.h"
#include "wzh_sound_score.h"

namespace voice_tts {
namespace {
[[maybe_unused]] constexpr char kTag[] = "VoiceTts";
constexpr size_t kMaxPendingSentences = 64;
constexpr size_t kMaxPendingBytes = 16 * 1024;
constexpr char kDuplexUrl[] = "wss://dashscope.aliyuncs.com/api-ws/v1/inference";
constexpr int64_t kDuplexIdleUs = 15000000;

enum class StreamState { kStarting, kReady, kDone, kError };
enum class StreamAction { kRun, kContinue, kFinish };

bool SendAliEvent(WebSocket& socket, StreamAction action, const char* task_id,
                  const char* value = "") {
    std::unique_ptr<cJSON, decltype(&cJSON_Delete)> root(cJSON_CreateObject(), cJSON_Delete);
    if (!root)
        return false;
    auto* header = cJSON_AddObjectToObject(root.get(), "header");
    auto* payload = cJSON_AddObjectToObject(root.get(), "payload");
    const char* event = action == StreamAction::kRun      ? "run-task"
                        : action == StreamAction::kFinish ? "finish-task"
                                                          : "continue-task";
    if (!header || !payload || !cJSON_AddStringToObject(header, "action", event) ||
        !cJSON_AddStringToObject(header, "task_id", task_id) ||
        !cJSON_AddStringToObject(header, "streaming", "duplex"))
        return false;
    auto* input = cJSON_AddObjectToObject(payload, "input");
    if (!input)
        return false;
    if (action == StreamAction::kRun) {
        auto* parameters = cJSON_AddObjectToObject(payload, "parameters");
        if (!parameters || !cJSON_AddStringToObject(payload, "task_group", "audio") ||
            !cJSON_AddStringToObject(payload, "task", "tts") ||
            !cJSON_AddStringToObject(payload, "function", "SpeechSynthesizer") ||
            !cJSON_AddStringToObject(payload, "model", kAliModel) ||
            !cJSON_AddStringToObject(parameters, "text_type", "PlainText") ||
            !cJSON_AddStringToObject(parameters, "voice", value) ||
            !cJSON_AddStringToObject(parameters, "format", "pcm") ||
            !cJSON_AddNumberToObject(parameters, "sample_rate", 24000) ||
            !cJSON_AddStringToObject(parameters, "instruction", kAliInstruction))
            return false;
    } else if (action == StreamAction::kContinue &&
               !cJSON_AddStringToObject(input, "text", value)) {
        return false;
    }
    std::unique_ptr<char, decltype(&cJSON_free)> message(cJSON_PrintUnformatted(root.get()),
                                                         cJSON_free);
    return message && socket.Send(message.get(), std::strlen(message.get()));
}

std::string NewAliTaskId() {
    uint8_t bytes[16];
    esp_fill_random(bytes, sizeof(bytes));
    bytes[6] = (bytes[6] & 0x0f) | 0x40;
    bytes[8] = (bytes[8] & 0x3f) | 0x80;
    constexpr char hex[] = "0123456789abcdef";
    std::string id;
    id.reserve(36);
    for (size_t i = 0; i < sizeof(bytes); ++i) {
        if (i == 4 || i == 6 || i == 8 || i == 10)
            id += '-';
        id += hex[bytes[i] >> 4];
        id += hex[bytes[i] & 15];
    }
    return id;
}

// A single bounded PSRAM ring decouples network reception from I2S playback.
// It also lets the producer start the next sentence while audio remains queued.
class AliPcmBuffer {
public:
    AliPcmBuffer(AudioService& audio, uint32_t generation, std::function<bool()> cancelled)
        : audio_(audio), generation_(generation), cancelled_(std::move(cancelled)) {}
    bool Start() {
        // Keep room for fast synthesis bursts, but still play on a fragmented heap.
        for (capacity_ = kCapacity; capacity_ >= kCapacity / 4; capacity_ /= 2) {
            data_ = static_cast<uint8_t*>(
                heap_caps_malloc(capacity_, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
            if (data_)
                break;
        }
        if (!data_)
            return false;
#if VOICE_EXTERNAL_STACK
        if (xTaskCreateWithCaps(Entry, "ali_pcm", 8192, this, 3, &task_,
                                MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
#else
        if (xTaskCreate(Entry, "ali_pcm", 8192, this, 3, &task_) != pdPASS) {
#endif
            free(data_);
            data_ = nullptr;
            return false;
        }
        return true;
    }
    bool Write(const uint8_t* input, size_t length, const std::atomic<bool>* stopping = nullptr) {
        std::unique_lock<std::mutex> lock(mutex_);
        const auto open = [&]() { return !cancelled_() && !failed_ && !(stopping && *stopping); };
        while (length && open()) {
            if (size_ == capacity_) {
                cv_.wait_for(lock, std::chrono::milliseconds(50));
                continue;
            }
            const size_t count = std::min({length, capacity_ - size_, capacity_ - write_});
            std::memcpy(data_ + write_, input, count);
            write_ = (write_ + count) % capacity_;
            size_ += count;
            input += count;
            length -= count;
            cv_.notify_all();
        }
        return !length && open();
    }
    bool Finish() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            finished_ = true;
            cv_.notify_all();
        }
        while (!done_.load())
            vTaskDelay(pdMS_TO_TICKS(20));
        free(data_);
        data_ = nullptr;
        return !failed_ && !cancelled_();
    }

private:
    static constexpr size_t kCapacity = 192000;     // four seconds of 24 kHz PCM16
    static constexpr size_t kPcmFrameBytes = 2880;  // 60 ms at 24 kHz, mono PCM16
    static void Entry(void* context) {
        static_cast<AliPcmBuffer*>(context)->Play();
#if VOICE_EXTERNAL_STACK
        vTaskDeleteWithCaps(nullptr);
#else
        vTaskDelete(nullptr);
#endif
    }
    void Play() {
        static_assert(std::endian::native == std::endian::little);
        bool have_output = false;
        unsigned underruns = 0;
        [[maybe_unused]] uint64_t starvation_ms = 0;
        while (!cancelled_()) {
            std::vector<int16_t> pcm;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                const auto wait_start = std::chrono::steady_clock::now();
                while (size_ < 2 && !finished_ && !cancelled_())
                    cv_.wait_for(lock, std::chrono::milliseconds(50));
                if (cancelled_() || (finished_ && size_ < 2)) {
                    if (finished_ && size_ != 0)
                        failed_ = true;
                    break;
                }
                const auto gap_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                        std::chrono::steady_clock::now() - wait_start)
                                        .count();
                // The first 60 ms frame meets the Wi-Fi playout target. In steady state,
                // coalesce fragmented network reads into at least 20 ms when available.
                size_t prefix = have_output ? kPcmFrameBytes / 3 : kPcmFrameBytes;
                int wait_ms = have_output ? 20 : 60;
                if (have_output && gap_ms >= 120) {
                    ++underruns;
                    starvation_ms += gap_ms;
                    prefix = (2 + std::min(underruns, 3u)) * kPcmFrameBytes;
                    wait_ms = 350;
                }
                if (size_ < prefix && !finished_)
                    cv_.wait_for(lock, std::chrono::milliseconds(wait_ms),
                                 [&] { return size_ >= prefix || finished_ || cancelled_(); });
                if (cancelled_())
                    break;
                const size_t count = std::min(size_ & ~size_t(1), kPcmFrameBytes);
                pcm.resize(count / sizeof(int16_t));
                auto* bytes = reinterpret_cast<uint8_t*>(pcm.data());
                const size_t first = std::min(count, capacity_ - read_);
                std::memcpy(bytes, data_ + read_, first);
                std::memcpy(bytes + first, data_, count - first);
                read_ = (read_ + count) % capacity_;
                size_ -= count;
                cv_.notify_all();
            }
            if (!audio_.PushPcmToPlaybackQueue(std::move(pcm), 24000, generation_, true)) {
                std::lock_guard<std::mutex> lock(mutex_);
                failed_ = true;
                cv_.notify_all();
                break;
            }
            have_output = true;
        }
        ESP_LOGI(kTag, "Ali PCM buffer underruns=%u starvation_ms=%llu", underruns,
                 static_cast<unsigned long long>(starvation_ms));
        done_.store(true);
    }
    AudioService& audio_;
    uint32_t generation_;
    std::function<bool()> cancelled_;
    std::mutex mutex_;
    std::condition_variable cv_;
    uint8_t* data_ = nullptr;
    size_t capacity_ = 0;
    size_t read_ = 0, write_ = 0, size_ = 0;
    bool finished_ = false, failed_ = false;
    std::atomic<bool> done_{false};
    TaskHandle_t task_ = nullptr;
};
}  // namespace

bool VoiceSession::Ready() { return ReadyForVoice(""); }

bool VoiceSession::ReadyForVoice(const std::string& voice) {
    const auto selected_voice = voice.empty() ? LoadAliVoice() : voice;
    if (voice.empty() && (selected_voice.empty() || selected_voice == "xiaozhi-native")) {
        bypass_next_.store(false);
        if (selected_voice.empty())
            ESP_LOGI(kTag, "No external voice selected; using server audio");
        return false;
    }
    if (bypass_next_.exchange(false)) {
        ESP_LOGW(kTag, "External speech unavailable: one-turn fallback after earlier failure");
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (task_ && (!stopping_ || pending_)) {
        ESP_LOGW(kTag, "External speech unavailable: previous task is still stopping");
        return false;
    }
    if (LoadAliKey().empty()) {
        ESP_LOGW(kTag, "External speech unavailable: API key missing; using server audio");
        return false;
    }
    // Leave internal memory for TLS and BLE while the speech worker is active.
    size_t required_largest = 8 * 1024;
#if CONFIG_WZH_VOICE_PSRAM_WORKER_EXPERIMENT
#if CONFIG_WZH_VOICE_FLASH_DISPATCH_EXPERIMENT
    if (FlashDispatcherReady())
#endif
        required_largest = 6 * 1024;
#endif
    if (heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) < 24 * 1024 ||
        heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) <
            required_largest) {
        ESP_LOGW(kTag, "External speech deferred: insufficient internal memory");
        return false;
    }
    const size_t free_bytes = heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    const size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (free_bytes < 3 * 1024 * 1024 || largest < 1024 * 1024) {
        ESP_LOGW(kTag, "Insufficient PSRAM for voice cloning: free=%u largest=%u",
                 static_cast<unsigned>(free_bytes), static_cast<unsigned>(largest));
        return false;
    }
    return true;
}

bool VoiceSession::Begin(uint32_t playback_generation, std::function<void(bool)> completion) {
    return BeginWithVoice(playback_generation, "", std::move(completion));
}

bool VoiceSession::BeginWithVoice(uint32_t playback_generation, const std::string& voice_override,
                                  std::function<void(bool)> completion) {
    std::lock_guard<std::mutex> lock(mutex_);
    const std::string provider = "ali";
    const auto key = LoadAliKey();
    const auto voice = voice_override.empty() ? LoadAliVoice() : voice_override;
    if ((task_ && (!stopping_ || pending_)) || !completion || key.empty() || voice.empty() ||
        voice == "xiaozhi-native")
        return false;
    if (task_) {
        // The cancelled worker may still be unwinding an HTTP read. Keep a
        // single bounded next turn without blocking the application task.
        auto pending = std::unique_ptr<PendingTurn>(new (std::nothrow) PendingTurn);
        if (!pending)
            return false;
        pending->provider = provider;
        pending->api_key = key;
        pending->voice_id = voice;
        pending->completion = std::move(completion);
        pending->playback_generation = playback_generation;
        pending->generation = generation_.fetch_add(1) + 1;
        queue_.clear();
        queued_bytes_ = 0;
        finished_ = failed_ = had_text_ = overflow_ = false;
        pending_ = std::move(pending);
        ESP_LOGI(kTag, "External speech queued while previous request stops");
        xTaskNotifyGive(task_);
        return true;
    }
    provider_ = provider;
    api_key_ = key;
    voice_id_ = voice;
    queue_.clear();
    queued_bytes_ = 0;
    finished_ = failed_ = had_text_ = overflow_ = false;
    completion_ = std::move(completion);
    playback_generation_ = playback_generation;
    active_generation_.store(generation_.fetch_add(1) + 1);
    stopping_ = false;
    ESP_LOGI(kTag, "Starting voice cloning provider=%s", provider_.c_str());
#if CONFIG_WZH_VOICE_PSRAM_WORKER_EXPERIMENT
    bool created = worker_task_ != nullptr;
    if (!created) {
#if CONFIG_WZH_VOICE_FLASH_DISPATCH_EXPERIMENT
        if (!FlashDispatcherReady())
            created = xTaskCreate(TaskEntry, "voice_tts", 8192, this, 3, &worker_task_) == pdPASS;
        else
#endif
            created = xTaskCreateWithCaps(TaskEntry, "voice_tts", 8192, this, 3, &worker_task_,
                                          MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) == pdPASS;
    }
#elif VOICE_EXTERNAL_STACK
    const bool created = xTaskCreateWithCaps(TaskEntry, "voice_tts", 8192, this, 3, &task_,
                                             MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) == pdPASS;
#else
    const bool created = xTaskCreate(TaskEntry, "voice_tts", 8192, this, 3, &task_) == pdPASS;
#endif
    if (!created) {
        ESP_LOGE(kTag, "Cannot create external speech task");
        task_ = nullptr;
        completion_ = {};
        api_key_.clear();
        return false;
    }
#if CONFIG_WZH_VOICE_PSRAM_WORKER_EXPERIMENT
    task_ = worker_task_;
    xTaskNotifyGive(worker_task_);
#endif
    return true;
}

bool VoiceSession::ShouldUseServerAudio(const std::string& text) const {
    return IsMusicStart(text);
}

bool VoiceSession::ShouldResumeExternalAudio(const std::string& text) const {
    return IsPostMusicAnnouncement(text);
}

bool VoiceSession::Enqueue(const std::string& text) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!task_ || finished_ || failed_ || overflow_ || text.empty()) {
        return false;
    }
    if (IsToolStatus(text)) {
        had_text_ = true;  // A status-only turn completes without triggering fallback.
        ESP_LOGI(kTag, "Skipping tool status");
        return true;
    }
    if (text.size() > 512) {
        overflow_ = true;
        ESP_LOGW(kTag, "Speech sentence exceeds the 512-byte limit; retaining queued sentences");
        return false;
    }
    if (queue_.size() >= kMaxPendingSentences || text.size() > kMaxPendingBytes - queued_bytes_) {
        overflow_ = true;
        ESP_LOGW(kTag, "Speech text queue full; retaining %u sentences (%u bytes)",
                 static_cast<unsigned>(queue_.size()), static_cast<unsigned>(queued_bytes_));
        return false;
    }
    queue_.push_back({text, esp_timer_get_time()});
    queued_bytes_ += text.size();
    had_text_ = true;
    xTaskNotifyGive(task_);
    return true;
}

void VoiceSession::Finish() {
    std::lock_guard<std::mutex> lock(mutex_);
    finished_ = true;
    if (task_)
        xTaskNotifyGive(task_);
}

void VoiceSession::Cancel() {
    std::lock_guard<std::mutex> lock(mutex_);
    generation_.fetch_add(1);
    pending_.reset();
    stopping_ = task_ != nullptr;
    queue_.clear();
    queued_bytes_ = 0;
    completion_ = {};
    finished_ = true;
    if (task_)
        xTaskNotifyGive(task_);
}

void VoiceSession::TaskEntry(void* context) {
    auto* self = static_cast<VoiceSession*>(context);
#if CONFIG_WZH_VOICE_PSRAM_WORKER_EXPERIMENT
    // This worker never writes flash and is kept alive, avoiding the SDK's
    // self-delete cleanup task, which itself needs scarce internal memory.
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        for (;;) {
            uint32_t generation;
            {
                std::lock_guard<std::mutex> lock(self->mutex_);
                if (!self->task_)
                    break;
                generation = self->active_generation_.load();
            }
            self->Run(generation);
        }
    }
#else
    self->Run(self->active_generation_.load());
#if VOICE_EXTERNAL_STACK
    vTaskDeleteWithCaps(nullptr);
#else
    vTaskDelete(nullptr);
#endif
#endif
}

VoiceSession::DuplexResult VoiceSession::RunDuplex(
    const std::function<bool()>& cancelled,
    const std::function<bool(const uint8_t*, size_t, const std::atomic<bool>*)>& sink) {
    // Status-only turns and previews use the same queue. Wait for actual text
    // before spending a TLS session and keep all sent text until PCM arrives.
    const auto queued_deadline = esp_timer_get_time() + kDuplexIdleUs;
    while (!cancelled()) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!queue_.empty())
                break;
            if (finished_)
                return DuplexResult::kDone;
        }
        if (esp_timer_get_time() >= queued_deadline)
            return DuplexResult::kFallback;
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(100));
    }
    auto* network = Board::GetInstance().GetNetwork();
    if (cancelled() || !network || api_key_.size() > 256 || voice_id_.size() > 128 ||
        api_key_.find_first_of("\r\n") != std::string::npos)
        return DuplexResult::kFallback;

    const auto task_id = NewAliTaskId();
    const auto worker = xTaskGetCurrentTaskHandle();
    const auto started = esp_timer_get_time();
    std::atomic<StreamState> state{StreamState::kStarting};
    std::atomic<bool> closing{false};
    std::atomic<bool> writing_pcm{false};
    std::atomic<size_t> received_bytes{0};
    std::atomic<int64_t> progress_us{started};
    // Declared after the callback state so teardown joins receive before that state is freed.
    auto socket = network->CreateWebSocket(-1);
    if (!socket)
        return DuplexResult::kFallback;
    socket->SetHeader("Authorization", ("Bearer " + api_key_).c_str());
    socket->OnData([&](const char* data, size_t length, bool binary) {
        if (closing.load() || cancelled())
            return;
        if (binary) {
            constexpr size_t kMaxAudioBytes = 16 * 1024 * 1024;
            if (state.load() != StreamState::kReady || !length ||
                length > kMaxAudioBytes - received_bytes.load()) {
                state.store(StreamState::kError);
            } else {
                writing_pcm.store(true);
                if (!received_bytes.fetch_add(length)) {
                    ESP_LOGI(kTag, "Ali duplex first PCM: elapsed_ms=%u",
                             static_cast<unsigned>((esp_timer_get_time() - started) / 1000));
                }
                if (!sink(reinterpret_cast<const uint8_t*>(data), length, &closing))
                    state.store(StreamState::kError);
                progress_us.store(esp_timer_get_time());
                writing_pcm.store(false);
            }
        } else if (length <= 4096) {
            std::unique_ptr<cJSON, decltype(&cJSON_Delete)> event(
                cJSON_ParseWithLength(data, length), cJSON_Delete);
            const auto* header = cJSON_GetObjectItemCaseSensitive(event.get(), "header");
            const auto* id =
                cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(header, "task_id"));
            const auto* name =
                cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(header, "event"));
            if (!id || !name || task_id != id)
                return;
            if (std::strcmp(name, "task-started") == 0 && state == StreamState::kStarting)
                state.store(StreamState::kReady);
            else if (std::strcmp(name, "task-finished") == 0 && state == StreamState::kReady)
                state.store(StreamState::kDone);
            else if (std::strcmp(name, "task-failed") == 0)
                state.store(StreamState::kError);
        }
        xTaskNotifyGive(worker);
    });
    socket->OnDisconnected([&]() { xTaskNotifyGive(worker); });

    bool finish_sent = false;
    size_t sent_pending = 0;
    if (socket->Connect(kDuplexUrl) && !cancelled() &&
        SendAliEvent(*socket, StreamAction::kRun, task_id.c_str(), voice_id_.c_str())) {
        progress_us.store(esp_timer_get_time());
        while (!cancelled() && socket->IsConnected()) {
            const auto current = state.load();
            if (current == StreamState::kDone || current == StreamState::kError)
                break;
            const auto now = esp_timer_get_time();
            if (!writing_pcm.load() &&
                now - progress_us.load() >
                    (current == StreamState::kStarting ? 3500000 : kDuplexIdleUs))
                break;

            if (current == StreamState::kReady && !finish_sent) {
                std::string sentence;
                bool end = false;
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    if (cancelled())
                        break;
                    if (received_bytes.load()) {
                        while (sent_pending) {
                            queued_bytes_ -= queue_.front().text.size();
                            queue_.pop_front();
                            --sent_pending;
                        }
                    }
                    if (sent_pending < queue_.size())
                        sentence = queue_[sent_pending++].text;
                    else
                        end = finished_;
                }
                if (!sentence.empty()) {
                    if (!SendAliEvent(*socket, StreamAction::kContinue, task_id.c_str(),
                                      sentence.c_str()))
                        break;
                    continue;
                }
                if (end) {
                    finish_sent = SendAliEvent(*socket, StreamAction::kFinish, task_id.c_str());
                    if (!finish_sent)
                        break;
                }
            }
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(100));
        }
    }
    closing.store(true);
    socket.reset();
    const auto bytes = received_bytes.load();
    if (finish_sent && state == StreamState::kDone && bytes && !(bytes & 1)) {
        ESP_LOGI(kTag, "Ali duplex stream complete: audio_ms=%u elapsed_ms=%u",
                 static_cast<unsigned>(bytes / 48),
                 static_cast<unsigned>((esp_timer_get_time() - started) / 1000));
        return DuplexResult::kDone;
    }
    return bytes ? DuplexResult::kFailed : DuplexResult::kFallback;
}

void VoiceSession::Run(uint32_t generation) {
    auto cancelled = [this, generation]() { return generation != generation_.load(); };
    auto& audio = Application::GetInstance().GetAudioService();
    const int output_rate = Board::GetInstance().GetAudioCodec()->output_sample_rate();
    AliProvider provider;
    const bool cellular = Board::GetInstance().UsesCellularNetwork();
    std::unique_ptr<OggDemuxer> opus(cellular ? new (std::nothrow) OggDemuxer(true) : nullptr);
    AliPcmBuffer ali_buffer(audio, playback_generation_, cancelled);
    const bool ali_started =
        !cancelled() && output_rate == 24000 && (cellular ? opus != nullptr : ali_buffer.Start());
    if (!ali_started && !cancelled()) {
        ESP_LOGW(kTag, "Ali %s playback buffer unavailable", cellular ? "Opus" : "PCM");
        std::lock_guard<std::mutex> lock(mutex_);
        if (!cancelled())
            failed_ = true;
    }
    auto duplex = DuplexResult::kFallback;
    if (ali_started && !cellular && esp_timer_get_time() >= retry_duplex_at_us_ &&
        heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) >= 6144) {
        duplex = RunDuplex(cancelled, [&ali_buffer](const uint8_t* data, size_t length,
                                                    const std::atomic<bool>* closing) {
            return ali_buffer.Write(data, length, closing);
        });
        if (duplex != DuplexResult::kDone && !cancelled()) {
            retry_duplex_at_us_ = esp_timer_get_time() + 300000000;
            ESP_LOGW(kTag, "Ali duplex stream unavailable: %s",
                     duplex == DuplexResult::kFallback ? "retrying over HTTP" : "partial reply");
            if (duplex == DuplexResult::kFailed) {
                std::lock_guard<std::mutex> lock(mutex_);
                if (!cancelled())
                    failed_ = true;
            }
        }
    }
    int64_t last_activity = esp_timer_get_time();
    while (!cancelled() && ali_started && duplex == DuplexResult::kFallback) {
        std::string sentence;
        bool done = false;
        int64_t batch_delay_ms = 0;
        int64_t text_queue_ms = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (cancelled())
                break;
            if (failed_) {
                queue_.clear();
                queued_bytes_ = 0;
                done = finished_;
            } else if (!queue_.empty()) {
                const auto now = esp_timer_get_time();
                text_queue_ms = queue_.front().AgeMs(now);
                if (cellular)
                    batch_delay_ms = ShortCellularBatchWaitMs(queue_, finished_, now);
                if (!batch_delay_ms) {
                    sentence = PopTextBatch(queue_, queued_bytes_, true);
                }
            } else {
                done = finished_;
            }
        }
        if (done)
            break;
        if (batch_delay_ms) {
            ulTaskNotifyTake(pdTRUE, std::max<TickType_t>(1, pdMS_TO_TICKS(batch_delay_ms)));
            continue;
        }
        if (sentence.empty()) {
            if (esp_timer_get_time() - last_activity > 60000000) {
                std::lock_guard<std::mutex> lock(mutex_);
                if (!cancelled())
                    failed_ = true;
                break;
            }
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));
            continue;
        }
        last_activity = esp_timer_get_time();
        const int64_t request_started = esp_timer_get_time();
        Request request;
        request.api_key = api_key_;
        request.text = std::move(sentence);
        request.voice_id = voice_id_;
        request.cancelled = cancelled;
        bool has_pending_byte = false;
        bool logged_first_pcm = false;
        bool opus_ok = true;
        bool got_opus = false;
        if (cellular) {
            opus->Reset();
            opus->OnOpusPacket([&](const uint8_t* data, size_t size,
                                   const OpusStreamMetadata& info) {
                if (!opus_ok || cancelled())
                    return;
                if (!got_opus)
                    ESP_LOGI(
                        kTag, "Ali first Opus packet: elapsed_ms=%u",
                        static_cast<unsigned>((esp_timer_get_time() - request_started) / 1000));
                const int duration = wzh::OpusPacketDurationMs(data, size);
                if (!duration) {
                    opus_ok = false;
                    return;
                }
                auto packet = std::make_unique<AudioStreamPacket>();
                packet->sample_rate = 48000;
                packet->frame_duration = duration;
                packet->stream = info;
                packet->stream.end = false;
                packet->payload.assign(data, data + size);
                got_opus = true;
                opus_ok =
                    audio.PushPacketToDecodeQueue(std::move(packet), true, playback_generation_);
            });
            request.opus_sink = [&](const uint8_t* bytes, size_t size) {
                return opus_ok && !cancelled() && opus->Process(bytes, size) == size;
            };
        } else {
            request.pcm_sink = [&](const uint8_t* bytes, size_t size) {
                if (output_rate != 24000)
                    return false;
                if (size && !logged_first_pcm) {
                    ESP_LOGI(
                        kTag, "Ali first PCM received: elapsed_ms=%u",
                        static_cast<unsigned>((esp_timer_get_time() - request_started) / 1000));
                    logged_first_pcm = true;
                }
                has_pending_byte = has_pending_byte != ((size & 1) != 0);
                return ali_buffer.Write(bytes, size);
            };
        }
        Response response;
        ESP_LOGI(kTag, "Requesting speech provider=%s text_queue_ms=%u", provider_.c_str(),
                 static_cast<unsigned>(text_queue_ms));
        auto result = provider.Synthesize(request, response);
        last_activity = esp_timer_get_time();
        if (result == Result::kOk && !cancelled()) {
            if (response.streamed) {
                ESP_LOGI(kTag, "Ali %s stream complete: HTTP=%d elapsed_ms=%u",
                         cellular ? "Opus" : "PCM", response.http_status,
                         static_cast<unsigned>((last_activity - request_started) / 1000));
            } else {
                ESP_LOGI(kTag, "Speech response: HTTP=%d audio_bytes=%u elapsed_ms=%u",
                         response.http_status, static_cast<unsigned>(response.wav.size()),
                         static_cast<unsigned>((last_activity - request_started) / 1000));
            }
        }
        const bool played =
            result == Result::kOk &&
            (response.streamed
                 ? (cellular ? opus_ok && got_opus && opus->AtVerifiedPageBoundary()
                             : !has_pending_byte)
                 : PlayWav(audio, response.wav, output_rate, playback_generation_, cancelled));
        if (played && !cancelled())
            ESP_LOGI(kTag, "Speech audio queued for playback");
        if (!played && !cancelled()) {
            ESP_LOGW(kTag, "Voice synthesis failed: result=%d HTTP=%d", static_cast<int>(result),
                     response.http_status);
            std::lock_guard<std::mutex> lock(mutex_);
            if (!cancelled()) {
                failed_ = true;
                queue_.clear();
                queued_bytes_ = 0;
            }
        }
    }
    if (ali_started && !cellular && !ali_buffer.Finish() && !cancelled()) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!cancelled())
            failed_ = true;
    }
    if (!cancelled())
        audio.FinishPlayback(playback_generation_);
    while (!cancelled() && !audio.IsPlaybackIdle())
        vTaskDelay(pdMS_TO_TICKS(20));
    if (cancelled())
        ESP_LOGI(kTag, "Voice request cancelled");
    CompleteWorker(generation);
}

void VoiceSession::CompleteWorker(uint32_t generation) {
    std::function<void(bool)> completion;
    bool ok = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (generation == generation_.load()) {
            completion = std::move(completion_);
            ok = !failed_ && !overflow_ && had_text_;
            if (!ok)
                bypass_next_.store(true);
        }
        task_ = nullptr;
        api_key_.clear();
        voice_id_.clear();
        if (pending_ && pending_->generation == generation_.load()) {
            provider_ = std::move(pending_->provider);
            api_key_ = std::move(pending_->api_key);
            voice_id_ = std::move(pending_->voice_id);
            completion_ = std::move(pending_->completion);
            playback_generation_ = pending_->playback_generation;
            active_generation_.store(pending_->generation);
            pending_.reset();
            stopping_ = false;
            ESP_LOGI(kTag, "Starting queued voice cloning provider=%s", provider_.c_str());
#if CONFIG_WZH_VOICE_PSRAM_WORKER_EXPERIMENT
            task_ = worker_task_;
#else
#if VOICE_EXTERNAL_STACK
            const auto created = xTaskCreateWithCaps(TaskEntry, "voice_tts", 8192, this, 3, &task_,
                                                     MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#else
            const auto created = xTaskCreate(TaskEntry, "voice_tts", 8192, this, 3, &task_);
#endif
            if (created != pdPASS) {
                ESP_LOGE(kTag, "Cannot create queued external speech task");
                completion = std::move(completion_);
                ok = false;
                bypass_next_.store(true);
                api_key_.clear();
                voice_id_.clear();
                queue_.clear();
                queued_bytes_ = 0;
            }
#endif
        } else {
            pending_.reset();
            stopping_ = false;
            queue_.clear();
            queued_bytes_ = 0;
        }
    }
    if (completion)
        completion(ok);
}
}  // namespace voice_tts
