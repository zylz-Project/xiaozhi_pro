#ifndef AUDIO_SERVICE_H
#define AUDIO_SERVICE_H

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>

#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>
#include <freertos/task.h>
#include <model_path.h>
#include "esp_ae_rate_cvt.h"
#include "esp_audio_enc.h"
#include "esp_audio_types.h"
#include "esp_opus_dec.h"
#include "esp_opus_enc.h"

#include "audio_codec.h"
#include "audio_debugger.h"
#include "audio_engine.h"
#include "audio_playout_buffer.h"
#include "fixed_queue.h"
#include "ogg_demuxer.h"
#include "protocol.h"
#if CONFIG_WZH_CONVERSATION_WAIT_SOUND
#include "conversation_wait_sound.h"
#endif
#if CONFIG_USE_VOICE_BARGE_IN
#include "voice_barge_in.h"
#endif

/*
 * There are two types of audio data flow:
 * 1. (MIC) -> [Audio Engine] -> {Encode Queue} -> [Opus Encoder] -> {Send Queue} -> (Server)
 * 2. (Server) -> {Decode Queue} -> [Opus Decoder] -> {Playback Queue} -> (Speaker)
 *
 * We use dedicated tasks for input, output, and Opus encoding/decoding.
 *
 * Decode Queue and Send Queue are the main queues, because Opus packets are quite smaller than PCM
 * packets.
 *
 */

#define OPUS_FRAME_DURATION_MS 60
#define MAX_ENCODE_TASKS_IN_QUEUE 2
#define MAX_PLAYBACK_TASKS_IN_QUEUE 2
#define MAX_DECODE_PACKETS_IN_QUEUE (2400 / OPUS_FRAME_DURATION_MS)
#define MAX_SEND_PACKETS_IN_QUEUE (2400 / OPUS_FRAME_DURATION_MS)
#define AUDIO_TESTING_MAX_DURATION_MS 10000
#define MAX_TIMESTAMPS_IN_QUEUE 3

#define AUDIO_POWER_TIMEOUT_MS 15000
#define AUDIO_POWER_CHECK_INTERVAL_MS 1000

#define AS_EVENT_AUDIO_TESTING_RUNNING (1 << 0)
#define AS_EVENT_WAKE_WORD_RUNNING (1 << 1)
#define AS_EVENT_AUDIO_PROCESSOR_RUNNING (1 << 2)
#define AS_EVENT_AUDIO_INPUT_STOP_REQUEST (1 << 4)

#define AS_OPUS_GET_FRAME_DRU_ENUM(duration_ms)                  \
    ((duration_ms) == 5     ? ESP_OPUS_ENC_FRAME_DURATION_5_MS   \
     : (duration_ms) == 10  ? ESP_OPUS_ENC_FRAME_DURATION_10_MS  \
     : (duration_ms) == 20  ? ESP_OPUS_ENC_FRAME_DURATION_20_MS  \
     : (duration_ms) == 40  ? ESP_OPUS_ENC_FRAME_DURATION_40_MS  \
     : (duration_ms) == 60  ? ESP_OPUS_ENC_FRAME_DURATION_60_MS  \
     : (duration_ms) == 80  ? ESP_OPUS_ENC_FRAME_DURATION_80_MS  \
     : (duration_ms) == 100 ? ESP_OPUS_ENC_FRAME_DURATION_100_MS \
     : (duration_ms) == 120 ? ESP_OPUS_ENC_FRAME_DURATION_120_MS \
                            : -1)

#define AS_OPUS_ENC_CONFIG()                                                                   \
    {                                                                                          \
        .sample_rate = ESP_AUDIO_SAMPLE_RATE_16K,                                              \
        .channel = ESP_AUDIO_MONO,                                                             \
        .bits_per_sample = ESP_AUDIO_BIT16,                                                    \
        .bitrate = ESP_OPUS_BITRATE_AUTO,                                                      \
        .frame_duration =                                                                      \
            (esp_opus_enc_frame_duration_t)AS_OPUS_GET_FRAME_DRU_ENUM(OPUS_FRAME_DURATION_MS), \
        .application_mode = ESP_OPUS_ENC_APPLICATION_AUDIO,                                    \
        .complexity = 0,                                                                       \
        .enable_fec = false,                                                                   \
        .enable_dtx = true,                                                                    \
        .enable_vbr = true,                                                                    \
    }

struct AudioServiceCallbacks {
    // Return true when the board consumes a processed frame locally.
    std::function<bool(const int16_t*, size_t, bool)> on_processed_audio;
    std::function<void(void)> on_send_queue_available;
    std::function<void(const std::string&)> on_wake_word_detected;
    std::function<void(bool)> on_vad_change;
    std::function<void(void)> on_audio_testing_queue_full;
    // Fired when the decode/playback queues and their in-flight work are drained.
    std::function<void(void)> on_playback_drained;
#if CONFIG_USE_VOICE_BARGE_IN
    std::function<void(uint32_t)> on_voice_interruption;
#endif
};

enum AudioTaskType {
    kAudioTaskTypeEncodeToSendQueue,
    kAudioTaskTypeEncodeToTestingQueue,
    kAudioTaskTypeDecodeToPlaybackQueue,
};

struct AudioTask {
    AudioTaskType type;
    std::vector<int16_t> pcm;
    uint32_t timestamp = 0;
    uint32_t playback_generation = 0;
    OpusStreamMetadata stream;
#if CONFIG_USE_VOICE_BARGE_IN
    uint32_t capture_generation = 0;
#endif
};

struct DebugStatistics {
    uint32_t input_count = 0;
    uint32_t decode_count = 0;
    uint32_t encode_count = 0;
    uint32_t playback_count = 0;
    uint32_t encode_drop_count = 0;
    uint32_t conceal_count = 0;
};

struct PlaybackBufferStatus {
    uint32_t decode_packets = 0, pcm_frames = 0, buffered_ms = 0;
    uint32_t rebuffer_count = 0, queue_full_count = 0;
};

class AudioService {
public:
    // Downlink jitter admission. A local link needs only a short prefix; a
    // cellular link delivers in bursts and needs a deeper one.
    static constexpr uint32_t kWifiPlayoutTargetMs = 60;
    static constexpr uint32_t kLocalPlayoutTargetMs = 120;
    static constexpr uint32_t kLocalPlayoutMaxWaitMs = 80;
    static constexpr uint32_t kCellularPlayoutTargetMs = 360;
    static constexpr uint32_t kCellularPlayoutMaxWaitMs = 480;
    static constexpr uint32_t kCellularPlayoutRecoveryMs = 480;

    AudioService();
    ~AudioService();

    void Initialize(AudioCodec* codec);
    void Start();
    void Stop();
    void EncodeWakeWord();
    std::unique_ptr<AudioStreamPacket> PopWakeWordPacket();
    const std::string& GetLastWakeWord() const;
    bool IsVoiceDetected() const { return voice_detected_.load(); }
#if CONFIG_USE_VOICE_BARGE_IN
    bool BeginVoiceInterruption();
    bool IsVoiceInterruptionMonitoring();
    bool IsVoiceInterruptionPending(uint32_t token);
#if CONFIG_BOARD_TYPE_WZH_DINOSAUR
    struct BargeInDiagnostics {
        bool pending = false;
        bool vad = false;
        int residual = 0;
        int threshold = 0;
        int correlation_percent = -100;
        int required_speech_ms = 180;
    };
    BargeInDiagnostics GetBargeInDiagnostics(uint32_t token);
#endif
    bool CommitVoiceInterruption(uint32_t token, bool retain_first_packets = false);
    void ReleaseVoiceInterruptionBuffer();
#endif
    bool IsIdle();
    bool IsPlaybackIdle();
    PlaybackBufferStatus GetPlaybackBufferStatus();
    bool IsWakeWordRunning() const {
        return xEventGroupGetBits(event_group_) & AS_EVENT_WAKE_WORD_RUNNING;
    }
    bool IsAudioProcessorRunning() const {
        return xEventGroupGetBits(event_group_) & AS_EVENT_AUDIO_PROCESSOR_RUNNING;
    }
    bool IsAfeWakeWord();

    void EnableWakeWordDetection(bool enable);
    void EnableVoiceProcessing(bool enable);
    void EnableAudioTesting(bool enable);
    void EnableDeviceAec(bool enable);

    void SetCallbacks(AudioServiceCallbacks& callbacks);

    // Optional hook for boards that drive servo/robot motion from the actual
    // loudness of the audio currently being played (TTS, prompts, offline
    // sounds). Fired from the output task with a smoothed 0..1 level and a
    // short attack energy. Only meaningful when playback is running.
    using OutputAudioLevelListener = std::function<void(float level, float attack)>;
    void SetOutputAudioLevelListener(OutputAudioLevelListener listener,
                                     bool at_write_start = false);

    // Optional generation binds a streaming producer to the decoder session it
    // started in. ResetDecoder invalidates queued AND waiting old producers.
    enum class PlaybackSource { kRegular, kShutdown, kReply };
    uint32_t GetPlaybackGeneration();
    bool PushPacketToDecodeQueue(std::unique_ptr<AudioStreamPacket> packet, bool wait = false,
                                 std::optional<uint32_t> expected_generation = std::nullopt,
                                 PlaybackSource source = PlaybackSource::kRegular);
    // Enqueue a short frame already converted to the codec's output rate. The
    // caller must be a worker task; waiting producers are released on reset.
    bool PushPcmToPlaybackQueue(std::vector<int16_t> pcm, int sample_rate,
                                uint32_t expected_generation, bool wait = false);
    std::unique_ptr<AudioStreamPacket> PopPacketFromSendQueue();
    // Move up to capacity queued frames and capture their session under one lock.
    size_t PopPacketsFromSendQueue(std::unique_ptr<AudioStreamPacket>* packets, size_t capacity,
                                   uint32_t* capture_generation = nullptr);
    uint32_t GetCaptureGeneration() const { return capture_generation_.load(); }
    void DiscardQueuedSendPackets();
    // A deferred prompt may bind to the session observed before its idle/state check.
    void PlaySound(const std::string_view& sound,
                   std::optional<uint32_t> expected_generation = std::nullopt,
                   PlaybackSource source = PlaybackSource::kRegular);
#if CONFIG_WZH_CONVERSATION_WAIT_SOUND
    bool ArmConversationWaitSound(const ConversationWaitClips& clips, int64_t speech_end_us,
                                  bool reply_active);
    void CancelConversationWaitSound();
#endif
    // Monotonic natural-drain count. A deferred producer compares it with the
    // value sampled at enqueue so a later ResetDecoder can distinguish "already
    // finished" from "cancelled before completion".
    uint32_t GetPlaybackDrainedCount() const {
        return playback_drained_count_.load(std::memory_order_relaxed);
    }
    bool ReadAudioData(std::vector<int16_t>& data, int sample_rate, int samples);
    // A shutdown reset reserves the decoder through power-off. A reply
    // transition can keep the optional waiting sound until its audio arrives.
    void ResetDecoder(std::optional<uint32_t> expected_generation = std::nullopt,
                      PlaybackSource source = PlaybackSource::kRegular);
    // Deepen the downlink prefix for a lossy transport (cellular). Must be
    // called before/during a stream; it only takes effect when the board opted
    // into buffered playback.
    void SetDownlinkJitter(uint32_t target_ms, uint32_t max_wait_ms,
                           uint32_t recovery_target_ms = 0);
    void FinishPlayback(std::optional<uint32_t> expected_generation = std::nullopt);
    void SetModelsList(srmodel_list_t* models_list);

private:
    AudioCodec* codec_ = nullptr;
    AudioServiceCallbacks callbacks_;
    OutputAudioLevelListener output_audio_level_listener_;
    bool report_level_at_write_start_ = false;
    // 输出包络状态（双时间常数平滑），用于驱动舵机等随音频动作。
    float output_fast_env_ = 0.0f;
    float output_slow_env_ = 0.0f;
    std::unique_ptr<AudioEngine> audio_engine_;
    std::unique_ptr<AudioDebugger> audio_debugger_;
    void* opus_encoder_ = nullptr;
    void* opus_decoder_ = nullptr;
    std::mutex decoder_mutex_;
    std::mutex input_resampler_mutex_;
    std::vector<int16_t> input_resample_scratch_;
    esp_ae_rate_cvt_handle_t input_resampler_ = nullptr;
    esp_ae_rate_cvt_handle_t output_resampler_ = nullptr;

    // Encoder/Decoder state
    int encoder_sample_rate_ = 16000;
    int encoder_duration_ms_ = OPUS_FRAME_DURATION_MS;
    int encoder_frame_size_ = 0;
    int encoder_outbuf_size_ = 0;
    int decoder_sample_rate_ = 0;
    int decoder_duration_ms_ = OPUS_FRAME_DURATION_MS;
    int decoder_frame_size_ = 0;
    DebugStatistics debug_statistics_;
    int64_t last_encode_drop_log_time_ = 0;
    std::atomic<uint32_t> last_opus_encode_us_{0};
    srmodel_list_t* models_list_ = nullptr;

    EventGroupHandle_t event_group_;

    // Audio encode / decode
    TaskHandle_t audio_input_task_handle_ = nullptr;
    TaskHandle_t audio_output_task_handle_ = nullptr;
    TaskHandle_t opus_codec_task_handle_ = nullptr;
    bool dedicated_opus_encoder_ = false;
    std::mutex audio_queue_mutex_;
    bool playback_input_finished_ = false;  // Cleared when a producer queues new audio.
#if CONFIG_AUDIO_PRODUCT_QUALITY
    bool finish_requested_ = false, cancel_fade_requested_ = false;
#endif
    std::condition_variable audio_queue_cv_;
    // Recording playback must hold the entire bounded test queue. Runtime
    // conversation admission still uses max_decode_packets_ (96 on robots).
    static constexpr size_t kTestingPacketCapacity =
        AUDIO_TESTING_MAX_DURATION_MS / OPUS_FRAME_DURATION_MS;
    static constexpr size_t kDecodePacketCapacity =
        kTestingPacketCapacity > 96 ? kTestingPacketCapacity : 96;
    static constexpr size_t kPlaybackTaskCapacity = 6;
    FixedQueue<std::unique_ptr<AudioStreamPacket>, kDecodePacketCapacity> audio_decode_queue_;
    FixedQueue<std::unique_ptr<AudioStreamPacket>, MAX_SEND_PACKETS_IN_QUEUE> audio_send_queue_;
    std::atomic<uint32_t> capture_generation_{0};
    FixedQueue<std::unique_ptr<AudioStreamPacket>, kDecodePacketCapacity> audio_testing_queue_;
    FixedQueue<AudioTask, MAX_ENCODE_TASKS_IN_QUEUE> audio_encode_queue_;
    FixedQueue<AudioTask, kPlaybackTaskCapacity> audio_playback_queue_;
    bool decode_in_flight_ = false;
    bool output_in_flight_ = false;
    bool playback_drained_notified_ = true;
    std::atomic<uint32_t> playback_drained_count_{0};
    uint32_t playback_generation_ = 0;
    bool shutdown_playback_ = false;
#if CONFIG_WZH_CONVERSATION_WAIT_SOUND
    ConversationWaitSound conversation_wait_sound_;
    void WriteConversationWaitFrame(std::unique_lock<std::mutex>& lock, std::vector<int16_t>& pcm,
                                    int64_t now_us, bool during_prefill = false);
#endif
    AudioPlayoutBuffer playout_buffer_;
    bool buffered_playback_ = false;
    size_t max_playback_tasks_ = MAX_PLAYBACK_TASKS_IN_QUEUE;
    size_t max_decode_packets_ = MAX_DECODE_PACKETS_IN_QUEUE;
    uint32_t decode_queue_full_count_ = 0;
    // For server AEC
    FixedQueue<uint32_t, MAX_TIMESTAMPS_IN_QUEUE> timestamp_queue_;

    bool audio_engine_initialized_ = false;
    std::atomic<bool> voice_detected_{false};
#if CONFIG_USE_VOICE_BARGE_IN
    VoiceBargeIn voice_barge_in_;
#if CONFIG_WZH_DINO_KEYWORD_BARGE_IN
    // MultiNet reports after hearing the phrase; retain its beginning while
    // still fitting the bounded send queue (40 packets).
    static constexpr size_t kBargePrerollPackets = 32;  // 1.92 s compressed post-AEC audio.
#else
    static constexpr size_t kBargePrerollPackets = 12;  // 720 ms, compressed post-AEC audio.
#endif
    FixedQueue<std::unique_ptr<AudioStreamPacket>, kBargePrerollPackets> barge_preroll_;
    bool capture_enabled_ = false;
    // Zero protects incoming speech until the first dequeue after reconnect.
    // Then count down the queued prefix under audio_queue_mutex_.
    std::optional<size_t> interruption_prefix_remaining_;
    void QueueVoicePacket(std::unique_ptr<AudioStreamPacket> packet, uint32_t generation);
    uint32_t reference_log_frames_ = 0;
    uint32_t reference_active_frames_ = 0, reference_clipped_frames_ = 0;
    float reference_peak_rms_ = 0.0f, microphone_peak_rms_ = 0.0f;
#endif
#if CONFIG_USE_DEVICE_AEC
    bool device_aec_enabled_ = true;
#else
    bool device_aec_enabled_ = false;
#endif
    std::atomic<bool> service_stopped_{true};
    std::atomic<bool> audio_input_need_warmup_{false};

    esp_timer_handle_t audio_power_timer_ = nullptr;
    std::chrono::steady_clock::time_point last_input_time_;
    std::chrono::steady_clock::time_point last_output_time_;

    void AudioInputTask();
    void AudioOutputTask();
    void StartOpusTasks();
    void OpusCodecTask();
    void OpusEncodeTask();
    // Called with a queued frame and the queue lock held. Releases the lock before encoding.
    void EncodeQueuedFrame(std::unique_lock<std::mutex>& lock, std::vector<uint8_t>& scratch);
    void PushTaskToEncodeQueue(AudioTaskType type, std::vector<int16_t>&& pcm);
    bool InitializeAudioEngine();
    bool SetDecodeSampleRate(int sample_rate, int frame_duration);
    void CheckAndUpdateAudioPowerState();
    bool IsPlaybackDrainedLocked() const;
    bool MarkPlaybackDrainedLocked();
    uint32_t BufferedPlaybackMsLocked() const;
    uint32_t BufferedPrefixMsLocked(uint32_t target_ms) const;
};

#endif
