#include "audio_service.h"
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <freertos/idf_additions.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <utility>
#include "board.h"

#define RATE_CVT_CFG(_src_rate, _dest_rate, _channel, _complexity)                          \
    (esp_ae_rate_cvt_cfg_t) {                                                               \
        .src_rate = (uint32_t)(_src_rate), .dest_rate = (uint32_t)(_dest_rate),             \
        .channel = (uint8_t)(_channel), .bits_per_sample = ESP_AUDIO_BIT16,                 \
        .complexity = (uint8_t)(_complexity), .perf_type = ESP_AE_RATE_CVT_PERF_TYPE_SPEED, \
    }

#define OPUS_DEC_CFG(_sample_rate, _frame_duration_ms)                                     \
    (esp_opus_dec_cfg_t) {                                                                 \
        .sample_rate = (uint32_t)(_sample_rate), .channel = ESP_AUDIO_MONO,                \
        .frame_duration =                                                                  \
            (esp_opus_dec_frame_duration_t)AS_OPUS_GET_FRAME_DRU_ENUM(_frame_duration_ms), \
        .self_delimited = false,                                                           \
    }

#if CONFIG_IDF_TARGET_ESP32S3 || CONFIG_IDF_TARGET_ESP32P4 || CONFIG_IDF_TARGET_ESP32S31
#include "engines/afe_audio_engine.h"
#else
#include "engines/lite_audio_engine.h"
#endif

#if CONFIG_AUDIO_SPEAKER_SMOOTH_LIMITER
#include "decoded_audio_stats.h"
#endif

#define TAG "AudioService"

namespace {
constexpr int kRealtimeInputSamples = 160;  // 10 ms at 16 kHz.

bool SupportsOpusDecodeFormat(int sample_rate, int frame_duration) {
    return (sample_rate == 8000 || sample_rate == 12000 || sample_rate == 16000 ||
            sample_rate == 24000 || sample_rate == 48000) &&
           AS_OPUS_GET_FRAME_DRU_ENUM(frame_duration) != -1;
}
}  // namespace

AudioService::AudioService() { event_group_ = xEventGroupCreate(); }

AudioService::~AudioService() {
    if (event_group_ != nullptr) {
        vEventGroupDelete(event_group_);
    }
    if (opus_encoder_ != nullptr) {
        esp_opus_enc_close(opus_encoder_);
    }
    if (opus_decoder_ != nullptr) {
        esp_opus_dec_close(opus_decoder_);
    }
    if (input_resampler_ != nullptr) {
        esp_ae_rate_cvt_close(input_resampler_);
    }
    if (output_resampler_ != nullptr) {
        esp_ae_rate_cvt_close(output_resampler_);
    }
}

void AudioService::Initialize(AudioCodec* codec) {
    codec_ = codec;
#if CONFIG_USE_AUDIO_DEBUGGER
    audio_debugger_ = std::make_unique<AudioDebugger>();
#endif
#if CONFIG_USE_VOICE_BARGE_IN
    // Local interruption uses AEC without changing the server's auto-listen mode.
    device_aec_enabled_ = codec_->input_reference();
#endif
    // Optional board capability: robots need downlink headroom while motion
    // and local recognition run. Other boards retain their original budget.
    buffered_playback_ = Board::GetInstance().SupportsLocalInteraction();
    max_playback_tasks_ = buffered_playback_ ? 6 : MAX_PLAYBACK_TASKS_IN_QUEUE;
    max_decode_packets_ = buffered_playback_ ? 96 : MAX_DECODE_PACKETS_IN_QUEUE;
    playout_buffer_.Enable(buffered_playback_);
    if (buffered_playback_) {
        playout_buffer_.Configure(kLocalPlayoutTargetMs, kLocalPlayoutMaxWaitMs);
        // Robot products drive a small full-range speaker straight from the
        // codec DAC; trim unplayable sub-bass and cap peaks before the codec.
        codec->EnableSpeakerProtection(true);
    }
    if (buffered_playback_)
        ESP_LOGI(
            TAG,
            "Local-interaction playback: decode=%u packets, PCM=%u frames, prefix=%ums/%ums max",
            static_cast<unsigned>(max_decode_packets_), static_cast<unsigned>(max_playback_tasks_),
            static_cast<unsigned>(kLocalPlayoutTargetMs),
            static_cast<unsigned>(kLocalPlayoutMaxWaitMs));
    codec_->Start();

    esp_opus_dec_cfg_t opus_dec_cfg =
        OPUS_DEC_CFG(codec->output_sample_rate(), OPUS_FRAME_DURATION_MS);
    auto ret = esp_opus_dec_open(&opus_dec_cfg, sizeof(esp_opus_dec_cfg_t), &opus_decoder_);
    if (opus_decoder_ == nullptr) {
        ESP_LOGE(TAG, "Failed to create audio decoder, error code: %d", ret);
    } else {
        decoder_sample_rate_ = codec->output_sample_rate();
        decoder_duration_ms_ = OPUS_FRAME_DURATION_MS;
        decoder_frame_size_ = decoder_sample_rate_ / 1000 * OPUS_FRAME_DURATION_MS;
    }
    esp_opus_enc_config_t opus_enc_cfg = AS_OPUS_ENC_CONFIG();
#if CONFIG_AUDIO_PRODUCT_QUALITY
    opus_enc_cfg.bitrate = 32000;
    opus_enc_cfg.complexity = 3;
    opus_enc_cfg.enable_dtx = false;
    ESP_LOGI(TAG,
             "Product capture: 16 kHz, 32 kbps VBR, complexity=3, DTX off, resample quality=3");
#endif
    ret = esp_opus_enc_open(&opus_enc_cfg, sizeof(esp_opus_enc_config_t), &opus_encoder_);
    if (opus_encoder_ == nullptr) {
        ESP_LOGE(TAG, "Failed to create audio encoder, error code: %d", ret);
    } else {
        encoder_sample_rate_ = 16000;
        encoder_duration_ms_ = OPUS_FRAME_DURATION_MS;
        esp_opus_enc_get_frame_size(opus_encoder_, &encoder_frame_size_, &encoder_outbuf_size_);
        encoder_frame_size_ = encoder_frame_size_ / sizeof(int16_t);
    }

    if (codec->input_sample_rate() != 16000) {
        esp_ae_rate_cvt_cfg_t input_resampler_cfg = RATE_CVT_CFG(
            codec->input_sample_rate(), ESP_AUDIO_SAMPLE_RATE_16K, codec->input_channels(),
#if CONFIG_AUDIO_PRODUCT_QUALITY
            3);
#else
            2);
#endif
        auto resampler_ret = esp_ae_rate_cvt_open(&input_resampler_cfg, &input_resampler_);
        if (input_resampler_ == nullptr) {
            ESP_LOGE(TAG, "Failed to create input resampler, error code: %d", resampler_ret);
        }
    }

#if CONFIG_IDF_TARGET_ESP32S3 || CONFIG_IDF_TARGET_ESP32P4 || CONFIG_IDF_TARGET_ESP32S31
    audio_engine_ = std::make_unique<AfeAudioEngine>();
#else
    audio_engine_ = std::make_unique<LiteAudioEngine>();
#endif
    audio_engine_->OnOutput([this](std::vector<int16_t>&& data) {
        if (callbacks_.on_processed_audio &&
            callbacks_.on_processed_audio(data.data(), data.size(), voice_detected_.load()))
            return;
#if CONFIG_USE_AUDIO_DEBUGGER
#if CONFIG_VOICE_BARGE_IN_SHADOW
        if (IsVoiceInterruptionMonitoring()) {
            audio_debugger_->FeedProcessed(data, voice_detected_.load());
        }
#else
        audio_debugger_->FeedProcessed(data, voice_detected_.load());
#endif
#endif
        PushTaskToEncodeQueue(kAudioTaskTypeEncodeToSendQueue, std::move(data));
    });
    audio_engine_->OnVadStateChange([this](bool speaking) {
        const bool changed = voice_detected_.exchange(speaking) != speaking;
        if (changed && callbacks_.on_vad_change) {
            callbacks_.on_vad_change(speaking);
        }
    });
    audio_engine_->OnWakeWordDetected([this](const std::string& wake_word) {
        xEventGroupClearBits(event_group_, AS_EVENT_WAKE_WORD_RUNNING);
        if (callbacks_.on_wake_word_detected) {
            callbacks_.on_wake_word_detected(wake_word);
        }
    });

    esp_timer_create_args_t audio_power_timer_args = {
        .callback =
            [](void* arg) {
                AudioService* audio_service = (AudioService*)arg;
                audio_service->CheckAndUpdateAudioPowerState();
            },
        .arg = this,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "audio_power_timer",
        .skip_unhandled_events = true,
    };
    esp_timer_create(&audio_power_timer_args, &audio_power_timer_);
}

void AudioService::Start() {
    service_stopped_.store(false);
    xEventGroupClearBits(event_group_, AS_EVENT_AUDIO_TESTING_RUNNING | AS_EVENT_WAKE_WORD_RUNNING |
                                           AS_EVENT_AUDIO_PROCESSOR_RUNNING |
                                           AS_EVENT_AUDIO_INPUT_STOP_REQUEST);

    esp_timer_start_periodic(audio_power_timer_, 1000000);

#if CONFIG_USE_AUDIO_PROCESSOR
    /* Start the audio input task */
    xTaskCreatePinnedToCore(
        [](void* arg) {
            AudioService* audio_service = (AudioService*)arg;
            audio_service->AudioInputTask();
            vTaskDelete(NULL);
        },
        "audio_input", 2048 * 3, this, 8, &audio_input_task_handle_, 0);

    /* Start the audio output task */
    xTaskCreate(
        [](void* arg) {
            AudioService* audio_service = (AudioService*)arg;
            audio_service->AudioOutputTask();
            vTaskDelete(NULL);
        },
        "audio_output", 2048 * 2, this, buffered_playback_ ? 6 : 4, &audio_output_task_handle_);
#else
    /* Start the audio input task */
    xTaskCreate(
        [](void* arg) {
            AudioService* audio_service = (AudioService*)arg;
            audio_service->AudioInputTask();
            vTaskDelete(NULL);
        },
        "audio_input", 2048 * 2, this, 8, &audio_input_task_handle_);

    /* Start the audio output task */
    xTaskCreate(
        [](void* arg) {
            AudioService* audio_service = (AudioService*)arg;
            audio_service->AudioOutputTask();
            vTaskDelete(NULL);
        },
        "audio_output", 2048, this, buffered_playback_ ? 6 : 4, &audio_output_task_handle_);
#endif

    StartOpusTasks();
}

void AudioService::StartOpusTasks() {
    constexpr uint32_t kOpusStackBytes = 24 * 1024;
    const auto opus_priority = buffered_playback_ ? 5 : 2;
    dedicated_opus_encoder_ = false;
    last_opus_encode_us_.store(0, std::memory_order_relaxed);
#if CONFIG_WZH_DEDICATED_OPUS_ENCODER
    if (buffered_playback_) {
        // Opus/SILK needs more than 8 KiB on the 60 ms uplink path.
        constexpr uint32_t kEncoderStackBytes = 32 * 1024;
        dedicated_opus_encoder_ = xTaskCreateWithCaps(
                                      [](void* arg) {
                                          static_cast<AudioService*>(arg)->OpusEncodeTask();
                                          vTaskDeleteWithCaps(nullptr);
                                      },
                                      "opus_encode", kEncoderStackBytes, this, 6, nullptr,
                                      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) == pdPASS;
        if (dedicated_opus_encoder_)
            ESP_LOGI(TAG, "Dedicated Opus encoder stack in PSRAM (%lu bytes)",
                     static_cast<unsigned long>(kEncoderStackBytes));
        else
            ESP_LOGW(TAG, "Dedicated Opus encoder unavailable; using shared codec task");
    }
#endif
#if CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM && CONFIG_SPIRAM && CONFIG_WZH_PRODUCT
    // Opus and its resampler use CPU buffers. Internal flash writes, I2S and
    // network receive tasks keep their internal stacks.
    if (buffered_playback_ &&
        xTaskCreateWithCaps(
            [](void* arg) {
                static_cast<AudioService*>(arg)->OpusCodecTask();
                vTaskDeleteWithCaps(nullptr);
            },
            "opus_codec", kOpusStackBytes, this, opus_priority, &opus_codec_task_handle_,
            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) == pdPASS) {
        ESP_LOGI(TAG, "Opus task stack in PSRAM (%u bytes)",
                 static_cast<unsigned>(kOpusStackBytes));
        return;
    }
#endif
    if (xTaskCreate(
            [](void* arg) {
                AudioService* audio_service = (AudioService*)arg;
                audio_service->OpusCodecTask();
                vTaskDelete(NULL);
            },
            "opus_codec", kOpusStackBytes, this, opus_priority,
            &opus_codec_task_handle_) != pdPASS) {
        ESP_LOGE(TAG, "Unable to create Opus task");
    }
}

void AudioService::Stop() {
    esp_timer_stop(audio_power_timer_);
    service_stopped_.store(true);
    xEventGroupSetBits(event_group_, AS_EVENT_AUDIO_TESTING_RUNNING | AS_EVENT_WAKE_WORD_RUNNING |
                                         AS_EVENT_AUDIO_PROCESSOR_RUNNING);

    bool notify_drained = false;
    {
        std::lock_guard<std::mutex> lock(audio_queue_mutex_);
        ++playback_generation_;
        ++capture_generation_;
        playback_input_finished_ = false;
#if CONFIG_WZH_CONVERSATION_WAIT_SOUND
        conversation_wait_sound_.Clear();
#endif
#if CONFIG_AUDIO_PRODUCT_QUALITY
        finish_requested_ = cancel_fade_requested_ = false;
#endif
#if CONFIG_USE_VOICE_BARGE_IN
        capture_enabled_ = false;
        interruption_prefix_remaining_.reset();
        voice_barge_in_.Cancel();
        barge_preroll_.clear();
#endif
        audio_send_queue_.clear();
        audio_encode_queue_.clear();
        audio_decode_queue_.clear();
        audio_playback_queue_.clear();
        audio_testing_queue_.clear();
        notify_drained = MarkPlaybackDrainedLocked();
        audio_queue_cv_.notify_all();
    }
    if (notify_drained && callbacks_.on_playback_drained) {
        callbacks_.on_playback_drained();
    }
}

bool AudioService::ReadAudioData(std::vector<int16_t>& data, int sample_rate, int samples) {
    if (!codec_->input_enabled()) {
        esp_timer_stop(audio_power_timer_);
        esp_timer_start_periodic(audio_power_timer_, AUDIO_POWER_CHECK_INTERVAL_MS * 1000);
        codec_->EnableInput(true);
    }

    data.resize(samples * codec_->input_sample_rate() / sample_rate * codec_->input_channels());
    if (!codec_->InputData(data)) {
        return false;
    }

#if CONFIG_USE_VOICE_BARGE_IN
    if (codec_->input_reference() && codec_->input_channels() == 2 && data.size() >= 2) {
        uint64_t mic_square = 0, ref_square = 0;
        size_t clipped = 0;
        const size_t frames = data.size() / 2;
        for (size_t i = 0; i < frames; ++i) {
            const int64_t mic = data[i * 2], ref = data[i * 2 + 1];
            mic_square += mic * mic;
            ref_square += ref * ref;
            clipped += std::abs(mic) >= 32700;
        }
        const float ref_rms = std::sqrt(static_cast<float>(ref_square) / frames);
        const float mic_rms = std::sqrt(static_cast<float>(mic_square) / frames);
        const bool mic_clipped = clipped * 100 > frames;
        reference_peak_rms_ = std::max(reference_peak_rms_, ref_rms);
        microphone_peak_rms_ = std::max(microphone_peak_rms_, mic_rms);
        reference_active_frames_ += ref_rms > 32.0f;
        reference_clipped_frames_ += mic_clipped;
        const auto now = esp_timer_get_time();
        bool ready, monitoring;
        int residual, threshold, correlation, settling;
        {
            std::lock_guard<std::mutex> lock(audio_queue_mutex_);
            const bool muted = codec_->output_volume() == 0;
            // Allow qualified speech during TTS startup and real speaker gaps.
            // A missing electrical reference while PCM is playing still vetoes it.
            const bool speaker_quiet =
                !output_in_flight_ && std::chrono::steady_clock::now() - last_output_time_ >=
                                          std::chrono::milliseconds(180);
            voice_barge_in_.UpdateReference(ref_rms, mic_clipped, now, muted, speaker_quiet);
            ready = voice_barge_in_.ReferenceReady(now, muted);
            monitoring = voice_barge_in_.monitoring();
            residual = static_cast<int>(voice_barge_in_.residual_rms());
            threshold = static_cast<int>(voice_barge_in_.threshold());
            correlation = static_cast<int>(voice_barge_in_.correlation() * 100);
            settling = voice_barge_in_.settling_ms();
        }
        if (++reference_log_frames_ % 200 == 0) {
            ESP_LOGD(TAG,
                     "MR capture: mic=%d peak=%d, ref=%d peak=%d active=%lu/200, "
                     "clipped=%lu/200, monitor=%d ref_ready=%d settle=%dms vad=%d, "
                     "AEC residual=%d gate=%d echo_corr=%d%%",
                     static_cast<int>(mic_rms), static_cast<int>(microphone_peak_rms_),
                     static_cast<int>(ref_rms), static_cast<int>(reference_peak_rms_),
                     static_cast<unsigned long>(reference_active_frames_),
                     static_cast<unsigned long>(reference_clipped_frames_), monitoring, ready,
                     settling, voice_detected_.load(), residual, threshold, correlation);
            reference_peak_rms_ = microphone_peak_rms_ = 0.0f;
            reference_active_frames_ = reference_clipped_frames_ = 0;
        }
    }
#endif
    if (codec_->input_sample_rate() != sample_rate) {
        if (input_resampler_ != nullptr) {
            std::lock_guard<std::mutex> lock(input_resampler_mutex_);
            uint32_t in_sample_num = data.size() / codec_->input_channels();
            uint32_t output_samples = 0;
            if (esp_ae_rate_cvt_get_max_out_sample_num(input_resampler_, in_sample_num,
                                                       &output_samples) != ESP_AE_ERR_OK ||
                output_samples == 0)
                return false;
            // Reuse storage on the 10 ms capture path. Keep larger recording
            // test frames temporary so they cannot grow the realtime buffers.
            std::vector<int16_t> temporary;
            auto& resampled =
                samples <= kRealtimeInputSamples ? input_resample_scratch_ : temporary;
            resampled.resize(output_samples * codec_->input_channels());
            uint32_t actual_output = output_samples;
            if (esp_ae_rate_cvt_process(input_resampler_, (esp_ae_sample_t)data.data(),
                                        in_sample_num, (esp_ae_sample_t)resampled.data(),
                                        &actual_output) != ESP_AE_ERR_OK ||
                actual_output > output_samples)
                return false;
            resampled.resize(actual_output * codec_->input_channels());
            data.swap(resampled);
        } else {
            return false;
        }
    }
    {
        std::lock_guard<std::mutex> lock(audio_queue_mutex_);
#if CONFIG_USE_VOICE_BARGE_IN
        if (codec_->input_reference() && codec_->input_channels() == 2 && sample_rate == 16000)
            voice_barge_in_.FeedReference(data.data(), data.size() / 2);
#endif
        last_input_time_ = std::chrono::steady_clock::now();
    }
    debug_statistics_.input_count++;

#if CONFIG_USE_AUDIO_DEBUGGER
    // 音频调试：发送原始音频数据
#if CONFIG_VOICE_BARGE_IN_SHADOW
    if (IsVoiceInterruptionMonitoring()) {
        audio_debugger_->Feed(data, sample_rate, codec_->input_channels());
    }
#else
    audio_debugger_->Feed(data, sample_rate, codec_->input_channels());
#endif
#endif

    return true;
}

void AudioService::AudioInputTask() {
    constexpr EventBits_t kAudioInputActiveBits = AS_EVENT_AUDIO_TESTING_RUNNING |
                                                  AS_EVENT_WAKE_WORD_RUNNING |
                                                  AS_EVENT_AUDIO_PROCESSOR_RUNNING;

    std::vector<int16_t> engine_input;
    while (true) {
        EventBits_t bits = xEventGroupWaitBits(
            event_group_, kAudioInputActiveBits | AS_EVENT_AUDIO_INPUT_STOP_REQUEST, pdFALSE,
            pdFALSE, portMAX_DELAY);

        if (service_stopped_.load()) {
            // ADC continuous mode keeps its hardware mutex from start until stop,
            // so the input task that started it must also stop it before exiting.
            if (codec_->input_enabled()) {
                codec_->EnableInput(false);
            }
            break;
        }

        if (bits & AS_EVENT_AUDIO_INPUT_STOP_REQUEST) {
            xEventGroupClearBits(event_group_, AS_EVENT_AUDIO_INPUT_STOP_REQUEST);

            // Recheck the active state in this task. Audio capture may have been
            // enabled after the timer posted the stop request.
            bits = xEventGroupGetBits(event_group_);
            if ((bits & kAudioInputActiveBits) == 0) {
                if (codec_->input_enabled()) {
                    codec_->EnableInput(false);
                }
                // Do not process the stale active bits returned by waitBits().
                continue;
            }
        }

        // Wake-word and AEC capture often keep the input running between turns.
        if (audio_input_need_warmup_.exchange(false) && !codec_->input_enabled()) {
            vTaskDelay(pdMS_TO_TICKS(120));
            continue;
        }

        /* Used for audio testing in NetworkConfiguring mode by clicking the BOOT button */
        if (bits & AS_EVENT_AUDIO_TESTING_RUNNING) {
            bool testing_full = false;
            {
                std::lock_guard<std::mutex> lock(audio_queue_mutex_);
                testing_full = audio_testing_queue_.size() >= kTestingPacketCapacity;
            }
            if (testing_full) {
                ESP_LOGW(TAG, "Audio testing queue is full, stopping audio testing");
                EnableAudioTesting(false);
                continue;
            }
            std::vector<int16_t> data;
            int samples = OPUS_FRAME_DURATION_MS * 16000 / 1000;
            if (ReadAudioData(data, 16000, samples)) {
                // If input channels is 2, we need to fetch the left channel data
                if (codec_->input_channels() == 2) {
                    auto mono_data = std::vector<int16_t>(data.size() / 2);
                    for (size_t i = 0, j = 0; i < mono_data.size(); ++i, j += 2) {
                        mono_data[i] = data[j];
                    }
                    data = std::move(mono_data);
                }
                PushTaskToEncodeQueue(kAudioTaskTypeEncodeToTestingQueue, std::move(data));
                continue;
            }
        }

        /* Feed the selected audio engine */
        if (bits & (AS_EVENT_WAKE_WORD_RUNNING | AS_EVENT_AUDIO_PROCESSOR_RUNNING)) {
            auto& data = engine_input;
            if (ReadAudioData(data, 16000, kRealtimeInputSamples)) {
                audio_engine_->Feed(std::move(data));
                continue;
            }
        }

        // Read timeout/error should not terminate the input task.
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    ESP_LOGW(TAG, "Audio input task stopped");
}

void AudioService::AudioOutputTask() {
    uint32_t envelope_generation = 0;
#if CONFIG_WZH_CONVERSATION_WAIT_SOUND
    std::vector<int16_t> waiting_pcm(ConversationWaitSound::kFrameSamples);
#endif
    const auto regular_output_ready = [this]() {
#if CONFIG_AUDIO_PRODUCT_QUALITY
        if (cancel_fade_requested_ || (finish_requested_ && audio_playback_queue_.empty() &&
                                       audio_decode_queue_.empty() && !decode_in_flight_))
            return true;
#endif
        return !audio_playback_queue_.empty() || service_stopped_.load();
    };
    const auto end_buffered = [this]() {
        const auto queued = audio_playback_queue_.size();
        if (playback_input_finished_ &&
            (audio_decode_queue_.empty() || queued >= max_playback_tasks_))
            return true;
#if CONFIG_AUDIO_PRODUCT_QUALITY
        if (queued && audio_playback_queue_[queued - 1].stream.end)
            return true;
        if (audio_decode_queue_.empty())
            return false;
        // With every PCM slot occupied, the decoder cannot deliver the known
        // final packet until the speaker frees a slot.
        return queued >= max_playback_tasks_ &&
               audio_decode_queue_[audio_decode_queue_.size() - 1]->stream.end;
#else
        return false;
#endif
    };
    while (true) {
        std::unique_lock<std::mutex> lock(audio_queue_mutex_);
        audio_queue_cv_.wait(lock, [&]() {
#if CONFIG_WZH_CONVERSATION_WAIT_SOUND
            if (conversation_wait_sound_.DueUs())
                return true;
#endif
            return regular_output_ready();
        });
        if (service_stopped_.load()) {
            break;
        }

#if CONFIG_WZH_CONVERSATION_WAIT_SOUND
        if (!regular_output_ready()) {
            const auto now = esp_timer_get_time();
            const auto due = conversation_wait_sound_.DueUs();
            if (due > now) {
                audio_queue_cv_.wait_for(lock, std::chrono::microseconds(due - now), [&]() {
                    return regular_output_ready() || conversation_wait_sound_.DueUs() != due;
                });
            } else {
                WriteConversationWaitFrame(lock, waiting_pcm, now);
            }
            continue;
        }
#endif

        // Release the queue lock while waiting for the jitter prefix. Reset and
        // stop wake this wait immediately.
        while (!audio_playback_queue_.empty() && !service_stopped_.load()) {
#if CONFIG_AUDIO_PRODUCT_QUALITY
            if (cancel_fade_requested_)
                break;
#endif
            const auto now = std::chrono::steady_clock::now().time_since_epoch();
            const auto wait = playout_buffer_.WaitMs(
                playback_generation_,
                std::chrono::duration_cast<std::chrono::milliseconds>(now).count(),
                [this](uint32_t target_ms) { return BufferedPrefixMsLocked(target_ms); },
                end_buffered());
            if (!wait)
                break;
#if CONFIG_WZH_CONVERSATION_WAIT_SOUND
            if (conversation_wait_sound_.NeedsRelease()) {
                WriteConversationWaitFrame(lock, waiting_pcm, esp_timer_get_time(), true);
                continue;
            }
#endif
            const auto generation = playback_generation_;
            const auto queued = audio_playback_queue_.size();
            const auto encoded = audio_decode_queue_.size();
            audio_queue_cv_.wait_for(
                lock, std::chrono::milliseconds(wait), [&, generation, queued, encoded]() {
                    return service_stopped_.load() || generation != playback_generation_ ||
                           end_buffered() || audio_playback_queue_.size() != queued ||
                           (queued >= max_playback_tasks_ && audio_decode_queue_.size() != encoded);
                });
        }
        if (service_stopped_.load())
            break;
        bool finish_only = false;
#if CONFIG_AUDIO_PRODUCT_QUALITY
        finish_only =
            cancel_fade_requested_ || (finish_requested_ && audio_playback_queue_.empty() &&
                                       audio_decode_queue_.empty() && !decode_in_flight_);
#endif
        if (audio_playback_queue_.empty() && !finish_only)
            continue;
        AudioTask task{};
#if CONFIG_AUDIO_PRODUCT_QUALITY
        if (finish_only) {
            task.playback_generation = playback_generation_;
            task.stream.end = true;
            finish_requested_ = cancel_fade_requested_ = false;
        } else
#endif
        {
            task = std::move(audio_playback_queue_.front());
            audio_playback_queue_.pop_front();
#if CONFIG_WZH_CONVERSATION_WAIT_SOUND
            if (!task.pcm.empty())
                conversation_wait_sound_.MixRelease(esp_timer_get_time(), task.pcm.data(),
                                                    task.pcm.size());
#endif
        }
        output_in_flight_ = true;
        audio_queue_cv_.notify_all();
        lock.unlock();

        // A reset can invalidate a packet after this task dequeues it. Check
        // again after enabling the speaker; only this task writes speaker PCM.
        bool played = false;
#if CONFIG_AUDIO_PRODUCT_QUALITY
        size_t tail_samples = 0;
#endif
        bool reported_level = false;
        const auto report_level = [&]() {
            if (!output_audio_level_listener_ || task.pcm.empty())
                return;
            uint64_t abs_sum = 0;
            for (int16_t sample : task.pcm) {
                abs_sum += static_cast<uint64_t>(sample < 0 ? -sample : sample);
            }
            float raw = static_cast<float>(abs_sum) / static_cast<float>(task.pcm.size()) / 9000.0f;
            raw = std::clamp(raw, 0.0f, 1.0f);
            output_fast_env_ += (raw - output_fast_env_) * (raw > output_fast_env_ ? 0.48f : 0.12f);
            output_slow_env_ += (raw - output_slow_env_) * 0.035f;
            float onset = (output_fast_env_ - output_slow_env_ * 1.08f) * 3.2f;
            onset = std::clamp(onset, 0.0f, 1.0f);
            // Robot motion already has its own damped follower. Feeding the
            // 1.7-second baseline here hid most of a short spoken reply.
            output_audio_level_listener_(buffered_playback_ ? output_fast_env_ : output_slow_env_,
                                         onset);
            reported_level = true;
        };
        int64_t output_started_ms = 0;
        if (task.playback_generation == GetPlaybackGeneration()) {
            if (envelope_generation != task.playback_generation) {
                codec_->ResetOutputProcessing();
                output_fast_env_ = output_slow_env_ = 0.f;
                envelope_generation = task.playback_generation;
            }
            if (!codec_->output_enabled() && !finish_only) {
                esp_timer_stop(audio_power_timer_);
                esp_timer_start_periodic(audio_power_timer_, AUDIO_POWER_CHECK_INTERVAL_MS * 1000);
                codec_->EnableOutput(true);
            }
            if (task.playback_generation == GetPlaybackGeneration()) {
                if (report_level_at_write_start_)
                    report_level();
                output_started_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                        std::chrono::steady_clock::now().time_since_epoch())
                                        .count();
#if CONFIG_AUDIO_PRODUCT_QUALITY
                if (task.stream.start)
                    codec_->ResetOutputProcessing();
                if (!finish_only) {
                    codec_->SetOutputStreamGain(task.stream.gain_q8);
                    if (!task.pcm.empty())
                        codec_->OutputData(task.pcm);
                }
                if (task.stream.end)
                    tail_samples = codec_->FinishOutput();
#else
                codec_->OutputData(task.pcm);
#endif
                played = task.playback_generation == GetPlaybackGeneration();
            }
        }
        if (played && !report_level_at_write_start_)
            report_level();
        if (!played && reported_level)
            output_audio_level_listener_(0.f, 0.f);

        bool notify_drained = false;
        lock.lock();
        if (played) {
            last_output_time_ = std::chrono::steady_clock::now();
            debug_statistics_.playback_count++;
        }
        if (played && task.playback_generation == playback_generation_) {
            const auto duration = (uint64_t(task.pcm.size())
#if CONFIG_AUDIO_PRODUCT_QUALITY
                                   + tail_samples
#endif
                                   ) *
                                  1000 / std::max(1, codec_->output_sample_rate());
            playout_buffer_.Written(duration, output_started_ms);
        }
#if CONFIG_USE_SERVER_AEC
        /* Record the timestamp for server AEC */
        if (played && task.playback_generation == playback_generation_ && task.timestamp > 0) {
            if (timestamp_queue_.full()) {
                timestamp_queue_.pop_front();
            }
            timestamp_queue_.push_back(task.timestamp);
        }
#endif
        output_in_flight_ = false;
        notify_drained = MarkPlaybackDrainedLocked();
        audio_queue_cv_.notify_all();
        lock.unlock();

        if (notify_drained && callbacks_.on_playback_drained) {
            callbacks_.on_playback_drained();
        }
    }

    ESP_LOGW(TAG, "Audio output task stopped");
}

#if CONFIG_WZH_CONVERSATION_WAIT_SOUND
void AudioService::WriteConversationWaitFrame(std::unique_lock<std::mutex>& lock,
                                              std::vector<int16_t>& pcm, int64_t now_us,
                                              bool during_prefill) {
    pcm.resize(ConversationWaitSound::kFrameSamples);
    const auto samples = conversation_wait_sound_.Render(now_us, pcm.data(), during_prefill);
    if (!samples)
        return;
    pcm.resize(samples);
    const auto generation = playback_generation_;
    output_in_flight_ = true;
    lock.unlock();

    bool written = false;
    if (!service_stopped_.load() && generation == GetPlaybackGeneration()) {
        if (!codec_->output_enabled()) {
            esp_timer_stop(audio_power_timer_);
            esp_timer_start_periodic(audio_power_timer_, AUDIO_POWER_CHECK_INTERVAL_MS * 1000);
            codec_->EnableOutput(true);
        }
        if (generation == GetPlaybackGeneration()) {
            codec_->SetOutputStreamGain(0);
            codec_->OutputData(pcm);
            written = true;
        }
    }

    lock.lock();
    if (written)
        last_output_time_ = std::chrono::steady_clock::now();
    output_in_flight_ = false;
    const bool notify_drained = MarkPlaybackDrainedLocked();
    audio_queue_cv_.notify_all();
    if (notify_drained && callbacks_.on_playback_drained) {
        lock.unlock();
        callbacks_.on_playback_drained();
        lock.lock();
    }
}

bool AudioService::ArmConversationWaitSound(const ConversationWaitClips& clips,
                                            int64_t speech_end_us, bool reply_active) {
    if (!codec_->input_reference() ||
        codec_->output_sample_rate() != ConversationWaitSound::kOutputRate) {
        return false;
    }
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    if (shutdown_playback_ || service_stopped_.load() || voice_detected_.load() ||
        !IsPlaybackDrainedLocked())
        return false;
    if (!conversation_wait_sound_.Arm(clips, esp_timer_get_time(), speech_end_us, reply_active))
        return false;
    audio_queue_cv_.notify_all();
    return true;
}

void AudioService::CancelConversationWaitSound() {
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    if (!conversation_wait_sound_.DueUs())
        return;
    conversation_wait_sound_.Cancel();
    audio_queue_cv_.notify_all();
}
#endif

void AudioService::OpusCodecTask() {
    // Reuse the codec work buffers. Queued audio retains its own storage.
    std::vector<int16_t> decode_scratch;
    std::vector<uint8_t> encode_scratch;
    const bool encode_in_codec_task = !dedicated_opus_encoder_;
#if CONFIG_AUDIO_SPEAKER_SMOOTH_LIMITER
    DecodedAudioStats decoded_stats;
#endif
    while (true) {
        std::unique_lock<std::mutex> lock(audio_queue_mutex_);
        audio_queue_cv_.wait(lock, [this, encode_in_codec_task]() {
            return service_stopped_.load() ||
                   (encode_in_codec_task && !audio_encode_queue_.empty()) ||
                   (!audio_decode_queue_.empty() &&
                    audio_playback_queue_.size() < max_playback_tasks_);
        });
        if (service_stopped_.load()) {
            break;
        }

        /* Decode the audio from decode queue */
        if (!audio_decode_queue_.empty() && audio_playback_queue_.size() < max_playback_tasks_) {
            auto packet = std::move(audio_decode_queue_.front());
            audio_decode_queue_.pop_front();
            decode_in_flight_ = true;
            const uint32_t generation = playback_generation_;
            audio_queue_cv_.notify_all();
            lock.unlock();

            AudioTask task;
            task.type = kAudioTaskTypeDecodeToPlaybackQueue;
            task.timestamp = packet->timestamp;
            task.playback_generation = generation;
#if CONFIG_AUDIO_PRODUCT_QUALITY
            task.stream = packet->stream;
#endif

            const bool configured =
                SetDecodeSampleRate(packet->sample_rate, packet->frame_duration);
            bool decoded = false;
            [[maybe_unused]] bool decode_succeeded = false;
            if (configured && opus_decoder_ != nullptr) {
                const bool resample = decoder_sample_rate_ != codec_->output_sample_rate();
                auto& pcm = resample ? decode_scratch : task.pcm;
                pcm.resize(decoder_frame_size_);
                esp_audio_dec_in_raw_t raw = {
                    .buffer = (uint8_t*)(packet->payload.data()),
                    .len = (uint32_t)(packet->payload.size()),
                    .consumed = 0,
                    .frame_recover = ESP_AUDIO_DEC_RECOVERY_NONE,
                };
                esp_audio_dec_out_frame_t out_frame = {
                    .buffer = (uint8_t*)(pcm.data()),
                    .len = (uint32_t)(pcm.size() * sizeof(int16_t)),
                    .decoded_size = 0,
                };
                esp_audio_dec_info_t dec_info = {};
                std::unique_lock<std::mutex> decoder_lock(decoder_mutex_);
#if CONFIG_AUDIO_PRODUCT_QUALITY
                if (packet->stream.start) {
                    esp_opus_dec_reset(opus_decoder_);
                    if (output_resampler_ != nullptr)
                        esp_ae_rate_cvt_reset(output_resampler_);
                }
#endif
                auto ret = esp_opus_dec_decode(opus_decoder_, &raw, &out_frame, &dec_info);
                if (ret == ESP_AUDIO_ERR_OK) {
                    decode_succeeded = true;
                    pcm.resize(out_frame.decoded_size / sizeof(int16_t));
#if CONFIG_AUDIO_SPEAKER_SMOOTH_LIMITER
                    auto quality = decoded_stats.Observe(generation, packet->payload.data(),
                                                         packet->payload.size(), pcm.data(),
                                                         pcm.size(), decoder_sample_rate_);
                    if (quality) {
                        ESP_LOGD(TAG,
                                 "Opus quality: decode=%dHz output=%dHz payload=%lubps "
                                 "band=%lu..%lukHz stereo=%lu/%lu SILK/HYB/CELT=%lu/%lu/%lu "
                                 "PCM peak=%lu rails=%lu/%llu failures=%lu",
                                 quality->sample_rate, codec_->output_sample_rate(),
                                 static_cast<unsigned long>(quality->PayloadBitsPerSecond()),
                                 static_cast<unsigned long>(quality->minimum_band_khz),
                                 static_cast<unsigned long>(quality->maximum_band_khz),
                                 static_cast<unsigned long>(quality->stereo_packets),
                                 static_cast<unsigned long>(quality->packets),
                                 static_cast<unsigned long>(quality->silk_packets),
                                 static_cast<unsigned long>(quality->hybrid_packets),
                                 static_cast<unsigned long>(quality->celt_packets),
                                 static_cast<unsigned long>(quality->peak),
                                 static_cast<unsigned long>(quality->rail_samples),
                                 static_cast<unsigned long long>(quality->samples),
                                 static_cast<unsigned long>(quality->decode_failures));
                    }
#endif
#if CONFIG_AUDIO_PRODUCT_QUALITY
                    TrimOpusPcm(pcm, decoder_sample_rate_, packet->stream);
                    // Drain the converter's short FIR history at a real stream
                    // ending; this is not a pause inserted between packets.
                    if (packet->stream.end && resample && !pcm.empty())
                        pcm.resize(pcm.size() + decoder_sample_rate_ / 200, 0);
#endif
                    if (resample && !pcm.empty() && output_resampler_ != nullptr) {
                        uint32_t target_size = 0;
                        if (esp_ae_rate_cvt_get_max_out_sample_num(output_resampler_, pcm.size(),
                                                                   &target_size) == ESP_AE_ERR_OK) {
                            task.pcm.resize(target_size);
                            uint32_t actual_output = target_size;
                            if (esp_ae_rate_cvt_process(output_resampler_,
                                                        (esp_ae_sample_t)pcm.data(), pcm.size(),
                                                        (esp_ae_sample_t)task.pcm.data(),
                                                        &actual_output) == ESP_AE_ERR_OK &&
                                actual_output <= target_size)
                                task.pcm.resize(actual_output);
                            else {
                                task.pcm.clear();
                                decode_succeeded = false;
                            }
                        } else {
                            task.pcm.clear();
                            decode_succeeded = false;
                        }
                    } else if (resample && !pcm.empty()) {
                        ESP_LOGE(TAG, "Output resampler unavailable; dropping mismatched PCM");
                        task.pcm.clear();
                        decode_succeeded = false;
                    }
                    decoded = !task.pcm.empty();
#if CONFIG_AUDIO_PRODUCT_QUALITY
                    // A valid packet may lie entirely inside Opus preskip.
                    // It still advances decoder history; an EOS must reach the writer.
                    decoded = decoded || packet->stream.end;
#endif
                } else {
                    ESP_LOGE(TAG, "Failed to decode audio after resize, error code: %d", ret);
                }
            } else {
                ESP_LOGE(TAG, "Audio decoder is not configured");
            }

#if CONFIG_AUDIO_PRODUCT_QUALITY
            if (!decoded && packet->stream.end) {
                task.pcm.clear();
                decoded = true;  // Still deliver a writer-owned end after a failed final packet.
            }
#endif
#if CONFIG_AUDIO_SPEAKER_SMOOTH_LIMITER
            if (!decode_succeeded) {
                decoded_stats.Failed(generation);
            }
#endif
            // Follow upstream: decode each received Opus packet once. Replaying
            // the preceding PCM frame makes frequent cellular loss sound like
            // a stutter and can consume the slot reserved for real audio.
            lock.lock();
            if (decoded && generation == playback_generation_ && !service_stopped_.load()) {
                audio_playback_queue_.push_back(std::move(task));
            }
            decode_in_flight_ = false;
            debug_statistics_.decode_count++;
            const bool notify_drained = MarkPlaybackDrainedLocked();
            audio_queue_cv_.notify_all();
            lock.unlock();
            if (notify_drained && callbacks_.on_playback_drained) {
                callbacks_.on_playback_drained();
            }
            if (encode_in_codec_task)
                lock.lock();
        }
        if (encode_in_codec_task && !service_stopped_.load() && !audio_encode_queue_.empty()) {
            EncodeQueuedFrame(lock, encode_scratch);
        }
    }

    ESP_LOGW(TAG, "Opus codec task stopped");
}

void AudioService::OpusEncodeTask() {
    std::vector<uint8_t> scratch;
    while (true) {
        std::unique_lock<std::mutex> lock(audio_queue_mutex_);
        audio_queue_cv_.wait(
            lock, [this]() { return service_stopped_.load() || !audio_encode_queue_.empty(); });
        if (service_stopped_.load())
            break;
        EncodeQueuedFrame(lock, scratch);
    }
}

void AudioService::EncodeQueuedFrame(std::unique_lock<std::mutex>& lock,
                                     std::vector<uint8_t>& scratch) {
    auto task = std::move(audio_encode_queue_.front());
    audio_encode_queue_.pop_front();
    audio_queue_cv_.notify_all();
    lock.unlock();

    if (opus_encoder_ == nullptr || encoder_frame_size_ <= 0 || encoder_outbuf_size_ <= 0 ||
        task.pcm.size() != static_cast<size_t>(encoder_frame_size_)) {
        ESP_LOGE(TAG,
                 "Failed to encode audio: invalid encoder or frame "
                 "(got %zu samples, expected %d, output capacity %d)",
                 task.pcm.size(), encoder_frame_size_, encoder_outbuf_size_);
        return;
    }

    scratch.resize(encoder_outbuf_size_);
    esp_audio_enc_in_frame_t in = {
        .buffer = reinterpret_cast<uint8_t*>(task.pcm.data()),
        .len = static_cast<uint32_t>(encoder_frame_size_ * sizeof(int16_t)),
    };
    esp_audio_enc_out_frame_t out = {
        .buffer = scratch.data(),
        .len = static_cast<uint32_t>(scratch.size()),
        .encoded_bytes = 0,
    };
    const auto start_us = esp_timer_get_time();
    const auto ret = esp_opus_enc_process(opus_encoder_, &in, &out);
    last_opus_encode_us_.store(static_cast<uint32_t>(esp_timer_get_time() - start_us),
                               std::memory_order_relaxed);
    if (ret != ESP_AUDIO_ERR_OK) {
        ESP_LOGE(TAG, "Failed to encode audio, error code: %d", ret);
        return;
    }
    if (out.encoded_bytes > scratch.size()) {
        ESP_LOGE(TAG, "Invalid encoded audio size: %lu bytes (capacity %zu)",
                 static_cast<unsigned long>(out.encoded_bytes), scratch.size());
        return;
    }

    auto packet = std::make_unique<AudioStreamPacket>();
    packet->frame_duration = OPUS_FRAME_DURATION_MS;
    packet->sample_rate = 16000;
    packet->timestamp = task.timestamp;
    packet->payload.assign(scratch.begin(), scratch.begin() + out.encoded_bytes);

    if (task.type == kAudioTaskTypeEncodeToSendQueue) {
#if CONFIG_USE_VOICE_BARGE_IN
        QueueVoicePacket(std::move(packet), task.capture_generation);
#else
        {
            std::lock_guard<std::mutex> queue_lock(audio_queue_mutex_);
            if (service_stopped_.load())
                return;
            if (audio_send_queue_.full()) {
                audio_send_queue_.pop_front();
            }
            audio_send_queue_.push_back(std::move(packet));
        }
        if (callbacks_.on_send_queue_available) {
            callbacks_.on_send_queue_available();
        }
#endif
    } else if (task.type == kAudioTaskTypeEncodeToTestingQueue) {
        std::lock_guard<std::mutex> queue_lock(audio_queue_mutex_);
        if (!service_stopped_.load() && audio_testing_queue_.size() < kTestingPacketCapacity) {
            audio_testing_queue_.push_back(std::move(packet));
        }
    }
    debug_statistics_.encode_count++;
}

bool AudioService::SetDecodeSampleRate(int sample_rate, int frame_duration) {
    if (!SupportsOpusDecodeFormat(sample_rate, frame_duration)) {
        ESP_LOGW(TAG, "Ignoring unsupported Opus format: %d Hz, %d ms", sample_rate,
                 frame_duration);
        return false;
    }
    if (opus_decoder_ != nullptr && decoder_sample_rate_ == sample_rate &&
        decoder_duration_ms_ == frame_duration &&
        (sample_rate == codec_->output_sample_rate() || output_resampler_ != nullptr)) {
        return true;
    }
    std::unique_lock<std::mutex> decoder_lock(decoder_mutex_);
    if (opus_decoder_ != nullptr) {
        esp_opus_dec_close(opus_decoder_);
        opus_decoder_ = nullptr;
    }
    esp_opus_dec_cfg_t opus_dec_cfg = OPUS_DEC_CFG(sample_rate, frame_duration);
    auto ret = esp_opus_dec_open(&opus_dec_cfg, sizeof(esp_opus_dec_cfg_t), &opus_decoder_);
    if (opus_decoder_ == nullptr) {
        ESP_LOGE(TAG, "Failed to create audio decoder, error code: %d", ret);
        return false;
    }
    decoder_sample_rate_ = sample_rate;
    decoder_duration_ms_ = frame_duration;
    decoder_frame_size_ = decoder_sample_rate_ / 1000 * frame_duration;

    auto codec = codec_;
    if (output_resampler_ != nullptr) {
        esp_ae_rate_cvt_close(output_resampler_);
        output_resampler_ = nullptr;
    }
    if (decoder_sample_rate_ != codec->output_sample_rate()) {
        ESP_LOGI(TAG, "Resampling audio from %d to %d", decoder_sample_rate_,
                 codec->output_sample_rate());
        // Keep the existing high-quality conversion without changing the
        // board's physical clock or the negotiated network audio format.
        esp_ae_rate_cvt_cfg_t output_resampler_cfg =
            RATE_CVT_CFG(decoder_sample_rate_, codec->output_sample_rate(), ESP_AUDIO_MONO, 3);
        auto resampler_ret = esp_ae_rate_cvt_open(&output_resampler_cfg, &output_resampler_);
        if (output_resampler_ == nullptr) {
            ESP_LOGE(TAG, "Failed to create output resampler, error code: %d", resampler_ret);
            return false;
        }
    }
    return true;
}

void AudioService::PushTaskToEncodeQueue(AudioTaskType type, std::vector<int16_t>&& pcm) {
    AudioTask task;
    task.type = type;
    task.pcm = std::move(pcm);

    uint32_t dropped_total = 0;
#if CONFIG_USE_VOICE_BARGE_IN
    const size_t min_barge_speech_samples =
        type == kAudioTaskTypeEncodeToSendQueue
            ? Board::GetInstance().GetBargeInMinimumSpeechSamples()
            : 0;
#endif
#if CONFIG_USE_VOICE_BARGE_IN
    uint32_t interruption_token = 0;
    bool interruption = false;
#endif
    {
        /* Push the task to the encode queue */
        std::unique_lock<std::mutex> lock(audio_queue_mutex_);
#if CONFIG_USE_VOICE_BARGE_IN
        if (type == kAudioTaskTypeEncodeToSendQueue) {
            if (!capture_enabled_) {
                return;
            }
            task.capture_generation = capture_generation_;
            interruption = voice_barge_in_.Observe(
                task.pcm.data(), task.pcm.size(), voice_detected_.load(), esp_timer_get_time(),
                codec_->output_volume() == 0, min_barge_speech_samples);
            interruption_token = voice_barge_in_.token();
        }
#endif

        /* If the task is to send queue, we need to set the timestamp */
        if (type == kAudioTaskTypeEncodeToSendQueue && !timestamp_queue_.empty()) {
            if (timestamp_queue_.size() <= MAX_TIMESTAMPS_IN_QUEUE) {
                task.timestamp = timestamp_queue_.front();
            } else {
                ESP_LOGW(TAG, "Timestamp queue (%u) is full, dropping timestamp",
                         timestamp_queue_.size());
            }
            timestamp_queue_.pop_front();
        }

        /* Microphone audio is realtime, so drop the oldest frame instead of blocking.
         * Blocking here would stall the audio engine task (AFE fetch) and deadlock the
         * whole input pipeline when the send queue stops being drained (e.g. network
         * congestion or a failed UDP send). */
        if (audio_encode_queue_.size() >= MAX_ENCODE_TASKS_IN_QUEUE) {
            audio_encode_queue_.pop_front();
            dropped_total = ++debug_statistics_.encode_drop_count;
        }
        audio_encode_queue_.push_back(std::move(task));
        audio_queue_cv_.notify_all();
    }
#if CONFIG_USE_VOICE_BARGE_IN
    if (interruption && callbacks_.on_voice_interruption) {
#if CONFIG_VOICE_BARGE_IN_SHADOW
        ESP_LOGI(TAG, "Shadow interruption candidate %lu: playback retained for diagnostic capture",
                 static_cast<unsigned long>(interruption_token));
#else
        callbacks_.on_voice_interruption(interruption_token);
#endif
    }
#endif

    /* Log outside the lock (UART writes are slow and would starve the codec task),
     * at most once per second. */
    if (dropped_total > 0) {
        int64_t now = esp_timer_get_time();
        if (now - last_encode_drop_log_time_ >= 1000000) {
            last_encode_drop_log_time_ = now;
            ESP_LOGW(TAG, "Encode queue is full, dropped oldest frame (total=%lu, last encode=%lu us)",
                     static_cast<unsigned long>(dropped_total),
                     static_cast<unsigned long>(
                         last_opus_encode_us_.load(std::memory_order_relaxed)));
        }
    }
}

uint32_t AudioService::GetPlaybackGeneration() {
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    return playback_generation_;
}

bool AudioService::PushPcmToPlaybackQueue(std::vector<int16_t> pcm, int sample_rate,
                                          uint32_t expected_generation, bool wait) {
    // Keep each frame bounded and ensure the output task receives native-rate
    // PCM. Never make a second codec or I2S writer for external speech.
    if (!codec_ || sample_rate != codec_->output_sample_rate() || pcm.empty() ||
        pcm.size() > static_cast<size_t>(sample_rate * 60 / 1000)) {
        return false;
    }
    std::unique_lock<std::mutex> lock(audio_queue_mutex_);
    auto can_enqueue = [this, expected_generation]() {
        return service_stopped_.load() || shutdown_playback_ ||
               expected_generation != playback_generation_ ||
               audio_playback_queue_.size() + (decode_in_flight_ ? 1 : 0) < max_playback_tasks_;
    };
    if (!can_enqueue()) {
        if (!wait)
            return false;
        audio_queue_cv_.wait(lock, can_enqueue);
    }
    if (service_stopped_.load() || shutdown_playback_ ||
        expected_generation != playback_generation_)
        return false;
    AudioTask task;
    task.type = kAudioTaskTypeDecodeToPlaybackQueue;
    task.playback_generation = expected_generation;
    task.pcm = std::move(pcm);
    if (!audio_playback_queue_.push_back(std::move(task)))
        return false;
    playback_input_finished_ = false;
#if CONFIG_WZH_CONVERSATION_WAIT_SOUND
    conversation_wait_sound_.AdmitRegularAudio();
#endif
    playback_drained_notified_ = false;
    audio_queue_cv_.notify_all();
    return true;
}

bool AudioService::PushPacketToDecodeQueue(std::unique_ptr<AudioStreamPacket> packet, bool wait,
                                           std::optional<uint32_t> expected_generation,
                                           PlaybackSource source) {
    std::unique_lock<std::mutex> lock(audio_queue_mutex_);
    const uint32_t generation = expected_generation.value_or(playback_generation_);
    const auto cancelled = [this, generation, source]() {
        return service_stopped_.load() || generation != playback_generation_ ||
               shutdown_playback_ != (source == PlaybackSource::kShutdown);
    };
    if (cancelled())
        return false;
    if (audio_decode_queue_.size() >= max_decode_packets_) {
        ++decode_queue_full_count_;
        if (wait) {
            audio_queue_cv_.wait(lock, [this, &cancelled]() {
                return cancelled() || audio_decode_queue_.size() < max_decode_packets_;
            });
        } else {
            return false;
        }
    }
    if (cancelled()) {
        return false;
    }
    playback_drained_notified_ = false;
    playback_input_finished_ = false;
    audio_decode_queue_.push_back(std::move(packet));
#if CONFIG_WZH_CONVERSATION_WAIT_SOUND
    conversation_wait_sound_.AdmitRegularAudio();
#endif
    audio_queue_cv_.notify_all();
    return true;
}

void AudioService::DiscardQueuedSendPackets() {
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    ++capture_generation_;
#if CONFIG_USE_VOICE_BARGE_IN
    interruption_prefix_remaining_.reset();
#endif
    audio_send_queue_.clear();
    audio_queue_cv_.notify_all();
}

std::unique_ptr<AudioStreamPacket> AudioService::PopPacketFromSendQueue() {
    std::unique_ptr<AudioStreamPacket> packet;
    PopPacketsFromSendQueue(&packet, 1);
    return packet;
}

size_t AudioService::PopPacketsFromSendQueue(std::unique_ptr<AudioStreamPacket>* packets,
                                             size_t capacity, uint32_t* capture_generation) {
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    const size_t count = std::min(capacity, audio_send_queue_.size());
    if (!count)
        return 0;
    if (capture_generation)
        *capture_generation = capture_generation_.load();
#if CONFIG_USE_VOICE_BARGE_IN
    if (interruption_prefix_remaining_) {
        const size_t remaining = *interruption_prefix_remaining_ == 0
                                     ? audio_send_queue_.size()
                                     : *interruption_prefix_remaining_;
        if (count >= remaining)
            interruption_prefix_remaining_.reset();
        else
            *interruption_prefix_remaining_ = remaining - count;
    }
#endif
    for (size_t i = 0; i < count; ++i) {
        packets[i] = std::move(audio_send_queue_.front());
        audio_send_queue_.pop_front();
    }
    audio_queue_cv_.notify_all();
    return count;
}

void AudioService::EncodeWakeWord() {
#if CONFIG_SEND_WAKE_WORD_DATA
    if (audio_engine_) {
        audio_engine_->EncodeWakeWordData();
    }
#endif
}

const std::string& AudioService::GetLastWakeWord() const {
    static const std::string empty;
    return audio_engine_ ? audio_engine_->GetLastDetectedWakeWord() : empty;
}

std::unique_ptr<AudioStreamPacket> AudioService::PopWakeWordPacket() {
    auto packet = std::make_unique<AudioStreamPacket>();
    if (audio_engine_ && audio_engine_->GetWakeWordOpus(packet->payload)) {
        return packet;
    }
    return nullptr;
}

void AudioService::EnableWakeWordDetection(bool enable) {
#if CONFIG_WAKE_WORD_DISABLED && !CONFIG_WZH_OFFLINE_COMMANDS
    (void)enable;
#else
    ESP_LOGD(TAG, "%s wake word detection", enable ? "Enabling" : "Disabling");
    if (enable) {
        if (!InitializeAudioEngine() || !audio_engine_->HasWakeWord()) {
            xEventGroupClearBits(event_group_, AS_EVENT_WAKE_WORD_RUNNING);
            return;
        }
        {
            std::lock_guard<std::mutex> lock(input_resampler_mutex_);
            if (input_resampler_ != nullptr) {
                esp_ae_rate_cvt_reset(input_resampler_);
            }
        }
        audio_engine_->EnableWakeWordDetection(true);
        xEventGroupSetBits(event_group_, AS_EVENT_WAKE_WORD_RUNNING);
    } else {
        if (audio_engine_initialized_) {
            audio_engine_->EnableWakeWordDetection(false);
        }
        xEventGroupClearBits(event_group_, AS_EVENT_WAKE_WORD_RUNNING);
    }
#endif
}

void AudioService::EnableVoiceProcessing(bool enable) {
    ESP_LOGD(TAG, "%s voice processing", enable ? "Enabling" : "Disabling");
#if CONFIG_USE_VOICE_BARGE_IN
    {
        std::lock_guard<std::mutex> lock(audio_queue_mutex_);
        capture_enabled_ = false;
        interruption_prefix_remaining_.reset();
        ++capture_generation_;
        voice_barge_in_.Cancel();
        barge_preroll_.clear();
        audio_encode_queue_.clear();
        audio_send_queue_.clear();
    }
#else
    ++capture_generation_;
#endif

    if (enable) {
        if (!InitializeAudioEngine()) {
            return;
        }
        ResetDecoder();
        audio_input_need_warmup_ = true;
        {
            std::lock_guard<std::mutex> lock(input_resampler_mutex_);
            if (input_resampler_ != nullptr) {
                esp_ae_rate_cvt_reset(input_resampler_);
            }
        }
        audio_engine_->EnableVoiceProcessing(true);
#if CONFIG_USE_VOICE_BARGE_IN
        {
            std::lock_guard<std::mutex> lock(audio_queue_mutex_);
            capture_enabled_ = true;
        }
#endif
        xEventGroupSetBits(event_group_, AS_EVENT_AUDIO_PROCESSOR_RUNNING);
    } else {
        if (audio_engine_initialized_) {
            audio_engine_->EnableVoiceProcessing(false);
        }
        xEventGroupClearBits(event_group_, AS_EVENT_AUDIO_PROCESSOR_RUNNING);
    }
}

void AudioService::EnableAudioTesting(bool enable) {
    ESP_LOGI(TAG, "%s audio testing", enable ? "Enabling" : "Disabling");
    if (enable) {
        xEventGroupSetBits(event_group_, AS_EVENT_AUDIO_TESTING_RUNNING);
    } else {
        xEventGroupClearBits(event_group_, AS_EVENT_AUDIO_TESTING_RUNNING);
        /* Copy audio_testing_queue_ to audio_decode_queue_ */
        std::lock_guard<std::mutex> lock(audio_queue_mutex_);
        if (shutdown_playback_)
            return;
        audio_decode_queue_.clear();
        audio_decode_queue_.swap(audio_testing_queue_);
        playback_input_finished_ = true;
        if (!audio_decode_queue_.empty()) {
#if CONFIG_AUDIO_PRODUCT_QUALITY
            audio_decode_queue_.front()->stream.start = true;
            audio_decode_queue_[audio_decode_queue_.size() - 1]->stream.end = true;
#endif
            playback_drained_notified_ = false;
        }
        audio_queue_cv_.notify_all();
    }
}

void AudioService::EnableDeviceAec(bool enable) {
    ESP_LOGI(TAG, "%s device AEC", enable ? "Enabling" : "Disabling");
    device_aec_enabled_ = enable;

    if (audio_engine_initialized_) {
        audio_engine_->EnableDeviceAec(enable);
    } else {
        ESP_LOGI(TAG, "Deferring AEC change until the audio engine is initialized");
    }
}

void AudioService::SetCallbacks(AudioServiceCallbacks& callbacks) { callbacks_ = callbacks; }

void AudioService::SetOutputAudioLevelListener(OutputAudioLevelListener listener,
                                               bool at_write_start) {
    report_level_at_write_start_ = at_write_start;
    output_audio_level_listener_ = std::move(listener);
}

void AudioService::PlaySound(const std::string_view& ogg,
                             std::optional<uint32_t> expected_generation, PlaybackSource source) {
    // Enqueue only. Speaker enabling belongs to AudioOutputTask when PCM is
    // actually ready, keeping local sound, prompts and TTS on one output path.
    const uint32_t generation = expected_generation.value_or(GetPlaybackGeneration());
    if (generation != GetPlaybackGeneration())
        return;
    bool cancelled = false;
    const auto* buf = reinterpret_cast<const uint8_t*>(ogg.data());
    const size_t size = ogg.size();
    auto demuxer = std::make_unique<OggDemuxer>();
#if CONFIG_AUDIO_PRODUCT_QUALITY
    const int16_t content_gain = Board::GetInstance().GetAudioSourceGainQ8(buf, size);
    demuxer->OnOpusPacket([this, generation, source, &cancelled, content_gain](
                              const uint8_t* data, size_t size, const OpusStreamMetadata& stream) {
        if (cancelled)
            return;
        const auto samples = OpusPacketSamples48k(data, size);
        if (samples == 0) {
            cancelled = true;
            return;
        }
        auto packet = std::make_unique<AudioStreamPacket>();
        packet->sample_rate = 48000;
        packet->frame_duration = std::max<uint32_t>(5, (samples + 47) / 48);
        packet->stream = stream;
        packet->stream.gain_q8 =
            std::clamp<int>(int(stream.gain_q8) + content_gain, -60 * 256, 12 * 256);
        packet->payload.assign(data, data + size);
        cancelled = !PushPacketToDecodeQueue(std::move(packet), true, generation, source);
    });
#else
    demuxer->OnDemuxerFinished(
        [this, generation, source, &cancelled](const uint8_t* data, int sample_rate, size_t size) {
            if (cancelled)
                return;
            auto packet = std::make_unique<AudioStreamPacket>();
            packet->sample_rate = sample_rate;
            packet->frame_duration = 60;
            packet->payload.assign(data, data + size);
            cancelled = !PushPacketToDecodeQueue(std::move(packet), true, generation, source);
        });
#endif
    demuxer->Reset();
    demuxer->Process(buf, size);
}

bool AudioService::IsIdle() {
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    return audio_encode_queue_.empty() && IsPlaybackDrainedLocked() && audio_testing_queue_.empty();
}

bool AudioService::IsPlaybackIdle() {
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    return IsPlaybackDrainedLocked();
}

uint32_t AudioService::BufferedPlaybackMsLocked() const {
    if (codec_ == nullptr)
        return 0;
    uint64_t samples = 0;
    for (size_t i = 0; i < audio_playback_queue_.size(); ++i) {
        samples += audio_playback_queue_[i].pcm.size();
    }
    return samples * 1000 / std::max(1, codec_->output_sample_rate());
}

uint32_t AudioService::BufferedPrefixMsLocked(uint32_t target_ms) const {
    const auto pcm_ms = BufferedPlaybackMsLocked();
    if (!buffered_playback_ || audio_playback_queue_.size() < max_playback_tasks_ ||
        pcm_ms >= target_ms)
        return pcm_ms;

    // The PCM queue cannot grow until output starts. Count a playable prefix of
    // the compressed queue toward admission. Only actual PCM writes extend the
    // horizon.
    uint32_t queued_samples = 0;
    for (size_t i = 0; i < audio_decode_queue_.size(); ++i) {
        const auto& packet = audio_decode_queue_[i];
        if (!SupportsOpusDecodeFormat(packet->sample_rate, packet->frame_duration))
            break;
        const auto samples = OpusPacketSamples48k(packet->payload.data(), packet->payload.size());
        if (samples != static_cast<uint32_t>(packet->frame_duration) * 48)
            break;
#if CONFIG_AUDIO_PRODUCT_QUALITY
        const auto end = std::min(samples, packet->stream.keep_end_48k);
        if (end > packet->stream.skip_48k)
            queued_samples += end - packet->stream.skip_48k;
#else
        queued_samples += samples;
#endif
        if (pcm_ms + queued_samples / 48 >= target_ms)
            break;
    }
    return pcm_ms + queued_samples / 48;
}

PlaybackBufferStatus AudioService::GetPlaybackBufferStatus() {
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    return {static_cast<uint32_t>(audio_decode_queue_.size()),
            static_cast<uint32_t>(audio_playback_queue_.size()), BufferedPlaybackMsLocked(),
            playout_buffer_.rebuffer_count(), decode_queue_full_count_};
}

void AudioService::SetDownlinkJitter(uint32_t target_ms, uint32_t max_wait_ms,
                                     uint32_t recovery_target_ms) {
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    if (!buffered_playback_)
        return;
    playout_buffer_.Configure(target_ms, max_wait_ms, recovery_target_ms);
    ESP_LOGI(TAG, "Downlink jitter target=%ums max_wait=%ums recovery_target=%ums",
             static_cast<unsigned>(target_ms), static_cast<unsigned>(max_wait_ms),
             static_cast<unsigned>(recovery_target_ms ? recovery_target_ms : target_ms));
}

void AudioService::ResetDecoder(std::optional<uint32_t> expected_generation,
                                PlaybackSource source) {
    bool notify_drained = false;
    {
        std::lock_guard<std::mutex> lock(audio_queue_mutex_);
        if ((expected_generation && *expected_generation != playback_generation_) ||
            (shutdown_playback_ && source != PlaybackSource::kShutdown))
            return;
        shutdown_playback_ = source == PlaybackSource::kShutdown;
        ++playback_generation_;
        playback_input_finished_ = false;
#if CONFIG_WZH_CONVERSATION_WAIT_SOUND
        if (source == PlaybackSource::kReply)
            conversation_wait_sound_.BeginReply();
        else
            conversation_wait_sound_.Clear();
#endif
#if CONFIG_AUDIO_PRODUCT_QUALITY
        cancel_fade_requested_ = true;
#if CONFIG_WZH_CONVERSATION_WAIT_SOUND
        // When the only active audio is a waiting call, retain its output
        // through TTS start until real PCM or Opus is accepted.
        if (source == PlaybackSource::kReply && conversation_wait_sound_.DueUs())
            cancel_fade_requested_ = false;
#endif
        finish_requested_ = false;
        playback_drained_notified_ = false;
#endif
        std::unique_lock<std::mutex> decoder_lock(decoder_mutex_);
        if (opus_decoder_ != nullptr) {
            esp_opus_dec_reset(opus_decoder_);
        }
        if (output_resampler_ != nullptr) {
            esp_ae_rate_cvt_reset(output_resampler_);
        }
        decoder_lock.unlock();
        timestamp_queue_.clear();
        audio_decode_queue_.clear();
        audio_playback_queue_.clear();
        audio_testing_queue_.clear();
        notify_drained = MarkPlaybackDrainedLocked();
        audio_queue_cv_.notify_all();
    }
    if (notify_drained && callbacks_.on_playback_drained) {
        callbacks_.on_playback_drained();
    }
}

bool AudioService::IsPlaybackDrainedLocked() const {
    return
#if CONFIG_AUDIO_PRODUCT_QUALITY
        !finish_requested_ && !cancel_fade_requested_ &&
#endif
        audio_decode_queue_.empty() && audio_playback_queue_.empty() && !decode_in_flight_ &&
        !output_in_flight_;
}

bool AudioService::MarkPlaybackDrainedLocked() {
    if (!IsPlaybackDrainedLocked() || playback_drained_notified_) {
        return false;
    }
    playback_drained_notified_ = true;
    playback_drained_count_.fetch_add(1, std::memory_order_relaxed);
    return true;
}

void AudioService::CheckAndUpdateAudioPowerState() {
    auto now = std::chrono::steady_clock::now();
    int64_t input_elapsed, output_elapsed;
    {
        std::lock_guard<std::mutex> lock(audio_queue_mutex_);
        input_elapsed =
            std::chrono::duration_cast<std::chrono::milliseconds>(now - last_input_time_).count();
        output_elapsed =
            std::chrono::duration_cast<std::chrono::milliseconds>(now - last_output_time_).count();
    }
    if (input_elapsed > AUDIO_POWER_TIMEOUT_MS && codec_->input_enabled()) {
        // ADC continuous start/stop must run in the same task. Wake the audio
        // input task instead of closing the codec from the esp_timer task.
        xEventGroupSetBits(event_group_, AS_EVENT_AUDIO_INPUT_STOP_REQUEST);
    }
    if (output_elapsed > AUDIO_POWER_TIMEOUT_MS && codec_->output_enabled() &&
        !Board::GetInstance().KeepAudioOutputEnabled()) {
        // Keep TX clock when duplex RX is active; otherwise RX may stall on some boards.
        if (!(codec_->duplex() && codec_->input_enabled())) {
            codec_->EnableOutput(false);
        }
    }
    if (!codec_->input_enabled() && !codec_->output_enabled()) {
        esp_timer_stop(audio_power_timer_);
    }
}

void AudioService::SetModelsList(srmodel_list_t* models_list) {
    if (audio_engine_initialized_ && models_list_ != models_list) {
        ESP_LOGW(TAG, "Ignoring speech model replacement after audio engine initialization");
        return;
    }
    models_list_ = models_list;
}

bool AudioService::IsAfeWakeWord() {
    return audio_engine_initialized_ && audio_engine_->IsAfeWakeWord();
}

bool AudioService::InitializeAudioEngine() {
    if (!audio_engine_) {
        return false;
    }
    if (audio_engine_initialized_) {
        return true;
    }
    if (!audio_engine_->Initialize(codec_, OPUS_FRAME_DURATION_MS, models_list_)) {
        ESP_LOGE(TAG, "Failed to initialize audio engine");
        return false;
    }
    audio_engine_initialized_ = true;
    audio_engine_->EnableDeviceAec(device_aec_enabled_);
    return true;
}

#if CONFIG_USE_VOICE_BARGE_IN
bool AudioService::BeginVoiceInterruption() {
    if (!codec_->input_reference() || !device_aec_enabled_ || !IsAudioProcessorRunning() ||
        !audio_engine_->CanMonitorVoiceInterruption()) {
        return false;
    }
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    if (!capture_enabled_) {
        return false;
    }
    if (!voice_barge_in_.monitoring()) {
        ++capture_generation_;
        interruption_prefix_remaining_.reset();
        audio_encode_queue_.clear();
        audio_send_queue_.clear();
        barge_preroll_.clear();
        voice_barge_in_.Begin();
    }
    return true;
}

bool AudioService::IsVoiceInterruptionMonitoring() {
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    return voice_barge_in_.monitoring();
}

bool AudioService::IsVoiceInterruptionPending(uint32_t token) {
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    return capture_enabled_ &&
           voice_barge_in_.pending(token, esp_timer_get_time(), codec_->output_volume() == 0);
}

#if CONFIG_BOARD_TYPE_WZH_DINOSAUR
AudioService::BargeInDiagnostics AudioService::GetBargeInDiagnostics(uint32_t token) {
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    return {capture_enabled_ &&
                voice_barge_in_.pending(token, esp_timer_get_time(), codec_->output_volume() == 0),
            voice_detected_.load(),
            static_cast<int>(voice_barge_in_.residual_rms()),
            static_cast<int>(voice_barge_in_.threshold()),
            static_cast<int>(voice_barge_in_.correlation() * 100),
            voice_barge_in_.required_speech_ms()};
}
#endif

bool AudioService::CommitVoiceInterruption(uint32_t token, bool retain_first_packets) {
    {
        std::lock_guard<std::mutex> lock(audio_queue_mutex_);
        if (!capture_enabled_ ||
            !voice_barge_in_.Commit(token, esp_timer_get_time(), codec_->output_volume() == 0)) {
            return false;
        }
        // The input/AFE pipeline stays running: already encoded prefix packets
        // precede the current in-flight packet without a reset or warmup gap.
        audio_send_queue_.clear();
        if (retain_first_packets)
            interruption_prefix_remaining_ = 0;
        else
            interruption_prefix_remaining_.reset();
        while (!barge_preroll_.empty()) {
            audio_send_queue_.push_back(std::move(barge_preroll_.front()));
            barge_preroll_.pop_front();
        }
    }
    if (callbacks_.on_send_queue_available) {
        callbacks_.on_send_queue_available();
    }
    return true;
}

void AudioService::ReleaseVoiceInterruptionBuffer() {
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    interruption_prefix_remaining_.reset();
}
#endif

#if CONFIG_USE_VOICE_BARGE_IN
void AudioService::QueueVoicePacket(std::unique_ptr<AudioStreamPacket> packet,
                                    uint32_t generation) {
    bool notify = false;
    {
        std::lock_guard<std::mutex> lock(audio_queue_mutex_);
        if (!capture_enabled_ || generation != capture_generation_) {
            return;
        }
        if (voice_barge_in_.monitoring()) {
            if (barge_preroll_.full()) {
                barge_preroll_.pop_front();
            }
            barge_preroll_.push_back(std::move(packet));
        } else {
            if (audio_send_queue_.full()) {
                // During reconnection keep the start of the interrupted utterance.
                if (interruption_prefix_remaining_)
                    return;
                audio_send_queue_.pop_front();
            }
            audio_send_queue_.push_back(std::move(packet));
            notify = true;
        }
    }
    if (notify && callbacks_.on_send_queue_available) {
        callbacks_.on_send_queue_available();
    }
}
#endif

void AudioService::FinishPlayback(std::optional<uint32_t> expected_generation) {
    std::lock_guard<std::mutex> lock(audio_queue_mutex_);
    if (shutdown_playback_ || (expected_generation && *expected_generation != playback_generation_))
        return;
    playback_input_finished_ = true;
#if CONFIG_AUDIO_PRODUCT_QUALITY
    playback_drained_notified_ = false;
    if (!audio_decode_queue_.empty())
        audio_decode_queue_[audio_decode_queue_.size() - 1]->stream.end = true;
    else if (!decode_in_flight_ && !audio_playback_queue_.empty())
        audio_playback_queue_[audio_playback_queue_.size() - 1].stream.end = true;
    else
        finish_requested_ = true;
#endif
    audio_queue_cv_.notify_all();
}
