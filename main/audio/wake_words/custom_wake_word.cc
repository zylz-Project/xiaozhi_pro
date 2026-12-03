#include "custom_wake_word.h"
#include "assets.h"
#include "audio_service.h"
#include "system_info.h"

#include <algorithm>
#include <cstring>

#include <esp_log.h>
#include <esp_mn_iface.h>
#include <esp_mn_models.h>
#include <esp_mn_speech_commands.h>
#include <cJSON.h>

#define TAG "CustomWakeWord"

CustomWakeWord::CustomWakeWord() : wake_word_opus_() {}

CustomWakeWord::~CustomWakeWord() {
    if (multinet_model_data_ != nullptr && multinet_ != nullptr) {
        multinet_->destroy(multinet_model_data_);
        multinet_model_data_ = nullptr;
    }

    if (wake_word_encode_task_stack_ != nullptr) {
        heap_caps_free(wake_word_encode_task_stack_);
    }

    if (wake_word_encode_task_buffer_ != nullptr) {
        heap_caps_free(wake_word_encode_task_buffer_);
    }

    if (owns_models_ && models_ != nullptr) {
        esp_srmodel_deinit(models_);
    }
}

void CustomWakeWord::ParseWakenetModelConfig() {
    // Read index.json
    auto& assets = Assets::GetInstance();
    void* ptr = nullptr;
    size_t size = 0;
    if (!assets.GetAssetData("index.json", ptr, size)) {
        ESP_LOGE(TAG, "Failed to read index.json");
        return;
    }
    cJSON* root = cJSON_ParseWithLength(static_cast<char*>(ptr), size);
    if (root == nullptr) {
        ESP_LOGE(TAG, "Failed to parse index.json");
        return;
    }
    cJSON* multinet_model = cJSON_GetObjectItem(root, "multinet_model");
    if (cJSON_IsObject(multinet_model)) {
        cJSON* language = cJSON_GetObjectItem(multinet_model, "language");
        cJSON* duration = cJSON_GetObjectItem(multinet_model, "duration");
        cJSON* threshold = cJSON_GetObjectItem(multinet_model, "threshold");
        cJSON* commands = cJSON_GetObjectItem(multinet_model, "commands");
        if (cJSON_IsString(language)) {
            language_ = language->valuestring;
        }
        if (cJSON_IsNumber(duration)) {
            duration_ = duration->valueint;
        }
        if (cJSON_IsNumber(threshold)) {
            threshold_ = threshold->valuedouble;
        }
        if (cJSON_IsArray(commands)) {
            for (int i = 0; i < cJSON_GetArraySize(commands); i++) {
                cJSON* command = cJSON_GetArrayItem(commands, i);
                if (cJSON_IsObject(command)) {
                    cJSON* command_name = cJSON_GetObjectItem(command, "command");
                    cJSON* text = cJSON_GetObjectItem(command, "text");
                    cJSON* action = cJSON_GetObjectItem(command, "action");
                    if (cJSON_IsString(command_name) && cJSON_IsString(text) &&
                        cJSON_IsString(action)) {
                        commands_.push_back({command_name->valuestring, text->valuestring,
                                             std::strcmp(action->valuestring, "wake") == 0});
                        ESP_LOGI(TAG, "Command: %s, Text: %s, Action: %s",
                                 command_name->valuestring, text->valuestring, action->valuestring);
                    }
                }
            }
        }
    }
    cJSON_Delete(root);
}

bool CustomWakeWord::Initialize(AudioCodec* codec, srmodel_list_t* models_list,
                                bool local_commands_only) {
    codec_ = codec;
    local_commands_only_ = local_commands_only;
    commands_.clear();

    if (models_list == nullptr) {
        language_ = "cn";
        models_ = esp_srmodel_init("model");
        owns_models_ = models_ != nullptr;
#ifdef CONFIG_CUSTOM_WAKE_WORD
        threshold_ = CONFIG_CUSTOM_WAKE_WORD_THRESHOLD / 100.0f;
        commands_.push_back({CONFIG_CUSTOM_WAKE_WORD, CONFIG_CUSTOM_WAKE_WORD_DISPLAY, true});
#endif
    } else {
        models_ = models_list;
        ParseWakenetModelConfig();
    }

    if (local_commands_only_) {
        // Assets may be older than the app: never let a MultiNet wake phrase
        // bypass the product's dedicated WakeNet model.
        commands_.erase(std::remove_if(commands_.begin(), commands_.end(),
                                       [](const Command& command) {
                                           return !command.wake ||
                                                  command.text.rfind("local:", 0) != 0;
                                       }),
                        commands_.end());
    }
    if (commands_.empty()) {
        ESP_LOGE(TAG, "No valid MultiNet commands in assets");
        return false;
    }

    if (models_ == nullptr || models_->num == -1) {
        ESP_LOGE(TAG, "Failed to initialize wakenet model");
        return false;
    }

    // 初始化 multinet (命令词识别)
    mn_name_ = esp_srmodel_filter(models_, ESP_MN_PREFIX, language_.c_str());
    if (mn_name_ == nullptr) {
        ESP_LOGW(TAG, "Language '%s' multinet not found, falling back to any multinet model",
                 language_.c_str());
        mn_name_ = esp_srmodel_filter(models_, ESP_MN_PREFIX, NULL);
    }
    if (mn_name_ == nullptr) {
        ESP_LOGE(TAG, "Failed to initialize multinet, mn_name is nullptr");
        ESP_LOGI(TAG,
                 "Please refer to https://pcn7cs20v8cr.feishu.cn/wiki/CpQjwQsCJiQSWSkYEvrcxcbVnwh "
                 "to add custom wake word");
        return false;
    }

    multinet_ = esp_mn_handle_from_name(mn_name_);
    multinet_model_data_ = multinet_->create(mn_name_, duration_);
    if (multinet_model_data_ == nullptr) {
        ESP_LOGE(TAG, "Failed to allocate MultiNet model");
        return false;
    }
    // Let the standby router consider borderline multi-syllable motion commands.
    // Short words, power controls and conversation interruptions keep the configured threshold.
    const float model_threshold =
        local_commands_only_ ? std::max(0.01f, threshold_ - 0.05f) : threshold_;
    multinet_->set_det_threshold(multinet_model_data_, model_threshold);
    input_buffer_.reserve(multinet_->get_samp_chunksize(multinet_model_data_));
    esp_mn_commands_clear();
    for (int i = 0; i < commands_.size(); i++) {
        if (esp_mn_commands_add(i + 1, commands_[i].command.c_str()) != ESP_OK) {
            ESP_LOGE(TAG, "Failed to register local phrase %d: %s", i + 1,
                     commands_[i].command.c_str());
            return false;
        }
    }
    const auto* errors = esp_mn_commands_update();
    if (errors && errors->num) {
        ESP_LOGE(TAG, "MultiNet rejected %d phrases; local vocabulary is incomplete", errors->num);
        return false;
    }

    multinet_->print_active_speech_commands(multinet_model_data_);
#if CONFIG_SEND_WAKE_WORD_DATA
    if (!local_commands_only_ && !wake_word_audio_cache_.Initialize(16000 * 2)) {
        ESP_LOGW(TAG, "Wake-word audio upload disabled: PSRAM cache allocation failed");
    }
#endif
    return true;
}

void CustomWakeWord::OnWakeWordDetected(
    std::function<void(const std::string& wake_word)> callback) {
    wake_word_detected_callback_ = callback;
}

void CustomWakeWord::Start() { running_ = true; }

void CustomWakeWord::Stop() {
    running_ = false;

    std::lock_guard<std::mutex> lock(input_buffer_mutex_);
    input_buffer_.clear();
    short_command_ = {};
    reset_pending_ = true;
}

void CustomWakeWord::Feed(const std::vector<int16_t>& data) {
    FeedSamples(data.data(), data.size(), false, CommandMode::kAll, false);
}

void CustomWakeWord::FeedMono(const int16_t* data, size_t samples, CommandMode mode,
                              bool vad_silence) {
    FeedSamples(data, samples, true, mode, vad_silence);
}

void CustomWakeWord::FeedSamples(const int16_t* data, size_t samples, bool mono,
                                 CommandMode mode, bool vad_silence) {
    if (multinet_model_data_ == nullptr || data == nullptr || samples == 0) {
        return;
    }

    std::unique_lock<std::mutex> lock(input_buffer_mutex_);
    // Check running state inside lock to avoid TOCTOU race with Stop()
    if (!running_) {
        return;
    }
    if (reset_pending_.exchange(false)) {
        multinet_->clean(multinet_model_data_);
    }

    constexpr size_t kQuietTailSamples = 16 * 192;
    constexpr size_t kMaxTailSamples = 16 * 448;
    const bool standby = mode == CommandMode::kStandby;
    if (short_command_.token && !standby) {
        short_command_ = {};
        input_buffer_.clear();
        multinet_->clean(multinet_model_data_);
    }
    if (short_command_.token) {
        if (!short_command_.cancelled) {
            short_command_.elapsed_samples += samples;
            // Fresh speech after a gap or a long voiced tail may complete a
            // longer command. Suppress repeated prefix matches until quiet.
            short_command_.cancelled =
                short_command_.elapsed_samples > kMaxTailSamples ||
                (!vad_silence && (short_command_.quiet_samples != 0 ||
                                  short_command_.elapsed_samples >= kQuietTailSamples));
        }
        short_command_.quiet_samples =
            vad_silence ? std::min(kQuietTailSamples, short_command_.quiet_samples + samples) : 0;
    }

    auto dispatch = [&](const std::string& text) {
        last_detected_wake_word_ = text;
        running_ = false;
        input_buffer_.clear();
        short_command_ = {};
        multinet_->clean(multinet_model_data_);
        // The application can stop or re-arm the detector in its callback.
        lock.unlock();
        if (wake_word_detected_callback_) {
            wake_word_detected_callback_(last_detected_wake_word_);
        }
    };

    // If input channels is 2, we need to fetch the left channel data
    if (!mono && codec_->input_channels() > 1) {
        for (size_t i = 0; i < samples; i += codec_->input_channels()) {
            input_buffer_.push_back(data[i]);
        }
    } else {
        input_buffer_.insert(input_buffer_.end(), data, data + samples);
    }

    const size_t chunksize = multinet_->get_samp_chunksize(multinet_model_data_);
    while (input_buffer_.size() >= chunksize) {
#if CONFIG_SEND_WAKE_WORD_DATA
        if (!local_commands_only_) {
            wake_word_audio_cache_.Store(input_buffer_.data(), chunksize);
        }
#endif

        esp_mn_state_t mn_state = multinet_->detect(multinet_model_data_, input_buffer_.data());

        if (mn_state == ESP_MN_STATE_DETECTED) {
            esp_mn_results_t* mn_result = multinet_->get_results(multinet_model_data_);
            for (int i = 0; i < mn_result->num && running_; i++) {
                const int command_id = mn_result->command_id[i];
                if (command_id <= 0 || static_cast<size_t>(command_id) > commands_.size()) {
                    ESP_LOGW(TAG, "Ignoring unknown command ID %d", command_id);
                    continue;
                }
                const auto& command = commands_[command_id - 1];
                if (command.wake) {
                    const bool interruption = command.text == "local:interrupt" ||
                                              command.text == "local:stop" ||
                                              command.text == "local:chat_wake";
                    // Keep the best match authoritative even when its action is
                    // unavailable in the current capture mode.
                    if ((standby && command.text == "local:interrupt") ||
                        (mode == CommandMode::kInterruption && !interruption)) {
                        break;
                    }
                    if (local_commands_only_ && !(mn_result->prob[i] >= threshold_)) {
                        const bool motion =
                            command.text == "local:crawl" || command.text == "local:wave_both" ||
                            command.text == "local:look_left" || command.text == "local:look_right" ||
                            command.text == "local:wag_tail" || command.text == "local:tail_up";
                        if (!standby || i != 0 || !motion ||
                            !(mn_result->prob[i] >= threshold_ - 0.05f) ||
                            std::count(command.command.begin(), command.command.end(), ' ') < 2)
                            break;
                        bool ambiguous = false;
                        for (int alt = 1; alt < mn_result->num; ++alt) {
                            const int id = mn_result->command_id[alt];
                            if (id > 0 && static_cast<size_t>(id) <= commands_.size() &&
                                commands_[id - 1].text != command.text &&
                                mn_result->prob[alt] + 0.10f >= mn_result->prob[i]) {
                                ambiguous = true;
                                break;
                            }
                        }
                        if (ambiguous)
                            break;
                    }
                    const bool goodbye =
                        command.command == "bai bai" && command.text == "local:shutdown";
                    const bool approach =
                        command.command == "guo lai" && command.text == "local:crawl";
                    if (standby && (goodbye || approach)) {
                        if (!(mn_result->prob[i] >= threshold_))
                            break;
                        for (int alt = i + 1; alt < mn_result->num; ++alt) {
                            const int id = mn_result->command_id[alt];
                            if (id <= 0 || static_cast<size_t>(id) > commands_.size() ||
                                !(mn_result->prob[alt] >= threshold_)) {
                                continue;
                            }
                            const auto& alternative = commands_[id - 1];
                            const bool wag = goodbye && alternative.command == "bai bai wei ba" &&
                                             alternative.text == "local:wag_tail";
                            const bool hug = approach && alternative.command == "guo lai bao bao" &&
                                             alternative.text == "local:affection";
                            const bool stop = approach && alternative.text == "local:stop" &&
                                              (alternative.command == "bie guo lai" ||
                                               alternative.command == "bu yao guo lai");
                            if (wag || hug || stop) {
                                dispatch(alternative.text);
                                return;
                            }
                        }
                        // Continue feeding MultiNet while the short match waits
                        // for silence so a later full phrase can take priority.
                        const char* token = goodbye ? "local:shutdown" : "local:crawl";
                        if (!short_command_.token)
                            short_command_.token = token;
                        else if (command.text != short_command_.token)
                            short_command_.cancelled = true;
                        break;
                    }
                    ESP_LOGI(TAG, "Custom wake word detected: command_id=%d, string=%s, prob=%f",
                             command_id, mn_result->string, mn_result->prob[i]);
                    dispatch(command.text);
                    return;
                }
            }
            if (!short_command_.token) {
                multinet_->clean(multinet_model_data_);
            }
        } else if (mn_state == ESP_MN_STATE_TIMEOUT) {
            ESP_LOGD(TAG, "Command word detection timeout, cleaning state");
            if (short_command_.token) {
                short_command_.cancelled = true;
            }
            multinet_->clean(multinet_model_data_);
        }

        if (!running_) {
            break;
        }
        input_buffer_.erase(input_buffer_.begin(), input_buffer_.begin() + chunksize);
    }
    if (running_ && short_command_.token && short_command_.quiet_samples >= kQuietTailSamples) {
        if (!short_command_.cancelled) {
            ESP_LOGI(TAG, "Short offline command confirmed: %s", short_command_.token);
            dispatch(short_command_.token);
        } else {
            short_command_ = {};
            multinet_->clean(multinet_model_data_);
        }
    }
}

size_t CustomWakeWord::GetFeedSize() {
    if (multinet_model_data_ == nullptr) {
        return 0;
    }
    return multinet_->get_samp_chunksize(multinet_model_data_);
}

void CustomWakeWord::EncodeWakeWordData() {
    const size_t stack_size = 4096 * 7;
    wake_word_opus_.clear();
    if (wake_word_encode_task_stack_ == nullptr) {
        wake_word_encode_task_stack_ =
            (StackType_t*)heap_caps_malloc(stack_size, MALLOC_CAP_SPIRAM);
        assert(wake_word_encode_task_stack_ != nullptr);
    }
    if (wake_word_encode_task_buffer_ == nullptr) {
        wake_word_encode_task_buffer_ =
            (StaticTask_t*)heap_caps_malloc(sizeof(StaticTask_t), MALLOC_CAP_INTERNAL);
        assert(wake_word_encode_task_buffer_ != nullptr);
    }

    wake_word_encode_task_ = xTaskCreateStatic(
        [](void* arg) {
            auto this_ = (CustomWakeWord*)arg;
            {
                auto start_time = esp_timer_get_time();
                // Create encoder
                esp_opus_enc_config_t opus_enc_cfg = AS_OPUS_ENC_CONFIG();
                void* encoder_handle = nullptr;
                auto ret = esp_opus_enc_open(&opus_enc_cfg, sizeof(esp_opus_enc_config_t),
                                             &encoder_handle);
                if (encoder_handle == nullptr) {
                    ESP_LOGE(TAG, "Failed to create audio encoder, error code: %d", ret);
                    this_->wake_word_audio_cache_.Clear();
                    std::lock_guard<std::mutex> lock(this_->wake_word_mutex_);
                    this_->wake_word_opus_.push_back(std::vector<uint8_t>());
                    this_->wake_word_cv_.notify_all();
                    vTaskDelete(nullptr);
                    return;
                }
                // Get frame size
                int frame_size = 0;
                int outbuf_size = 0;
                esp_opus_enc_get_frame_size(encoder_handle, &frame_size, &outbuf_size);
                frame_size = frame_size / sizeof(int16_t);
                // Encode all PCM data
                int packets = 0;
                std::vector<int16_t> in_buffer(frame_size);
                esp_audio_enc_in_frame_t in = {};
                esp_audio_enc_out_frame_t out = {};
                const size_t cached_samples = this_->wake_word_audio_cache_.Size();
                for (size_t offset = 0; offset + static_cast<size_t>(frame_size) <= cached_samples;
                     offset += frame_size) {
                    if (this_->wake_word_audio_cache_.Read(offset, in_buffer.data(), frame_size) !=
                        static_cast<size_t>(frame_size)) {
                        break;
                    }
                    std::vector<uint8_t> opus_buf(outbuf_size);
                    in.buffer = reinterpret_cast<uint8_t*>(in_buffer.data());
                    in.len = frame_size * sizeof(int16_t);
                    out.buffer = opus_buf.data();
                    out.len = outbuf_size;
                    out.encoded_bytes = 0;
                    ret = esp_opus_enc_process(encoder_handle, &in, &out);
                    if (ret == ESP_AUDIO_ERR_OK) {
                        std::lock_guard<std::mutex> lock(this_->wake_word_mutex_);
                        this_->wake_word_opus_.emplace_back(opus_buf.data(),
                                                            opus_buf.data() + out.encoded_bytes);
                        this_->wake_word_cv_.notify_all();
                        packets++;
                    } else {
                        ESP_LOGE(TAG, "Failed to encode audio, error code: %d", ret);
                    }
                }
                this_->wake_word_audio_cache_.Clear();
                // Close encoder
                esp_opus_enc_close(encoder_handle);
                auto end_time = esp_timer_get_time();
                ESP_LOGI(TAG, "Encode wake word opus %d packets in %ld ms", packets,
                         (long)((end_time - start_time) / 1000));

                std::lock_guard<std::mutex> lock(this_->wake_word_mutex_);
                this_->wake_word_opus_.push_back(std::vector<uint8_t>());
                this_->wake_word_cv_.notify_all();
            }
            vTaskDelete(NULL);
        },
        "encode_wake_word", stack_size, this, 2, wake_word_encode_task_stack_,
        wake_word_encode_task_buffer_);
}

bool CustomWakeWord::GetWakeWordOpus(std::vector<uint8_t>& opus) {
    std::unique_lock<std::mutex> lock(wake_word_mutex_);
    wake_word_cv_.wait(lock, [this]() { return !wake_word_opus_.empty(); });
    opus.swap(wake_word_opus_.front());
    wake_word_opus_.pop_front();
    return !opus.empty();
}
