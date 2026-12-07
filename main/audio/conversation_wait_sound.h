#ifndef CONVERSATION_WAIT_SOUND_H_
#define CONVERSATION_WAIT_SOUND_H_

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

struct ConversationWaitClip {
    const int8_t* samples;
    size_t count;
};

struct ConversationWaitClips {
    std::array<ConversationWaitClip, 3> clips;
};

// The audio callback publishes the speech interval. The application task
// matches it to a transcript and arms the cue once per reply.
class ConversationWaitTurn {
public:
    void ObserveSpeech(bool speaking, int64_t now_us) {
        if (speaking) {
            speech_end_us_.store(0);
            speech_start_us_.store(now_us);
        } else {
            const auto start = SpeechStartUs();
            if (start > 0) {
                int64_t pending = 0;
                speech_end_us_.compare_exchange_strong(pending,
                                                       now_us - start >= 100000 ? now_us : -1);
            }
        }
    }

    int64_t SpeechStartUs() const { return speech_start_us_.load(); }

    void ConfirmTranscript(int64_t speech_start_us) {
        if (speech_start_us > 0 && speech_start_us == SpeechStartUs())
            confirmed_start_us_ = speech_start_us;
    }

    int64_t ConfirmedSpeechEndUs(int64_t now_us) const {
        if (used_ || !confirmed_start_us_ || confirmed_start_us_ != SpeechStartUs())
            return 0;
        const auto end = speech_end_us_.load();
        return end >= confirmed_start_us_ && now_us - end <= 5000000 ? end : 0;
    }

    void MarkUsed() { used_ = true; }

    void ClearSpeech() {
        speech_start_us_.store(0);
        speech_end_us_.store(0);
    }

    void Reset() {
        ClearSpeech();
        confirmed_start_us_ = 0;
        used_ = false;
    }

private:
    std::atomic<int64_t> speech_start_us_{0};
    std::atomic<int64_t> speech_end_us_{0};
    int64_t confirmed_start_us_ = 0;
    bool used_ = false;
};

// Protected by AudioService's queue mutex. The output task interpolates from
// flash at 24 kHz without borrowing Opus buffers or changing the TTS timeline.
class ConversationWaitSound {
public:
    static constexpr int kOutputRate = 24000;
    static constexpr size_t kFrameSamples = kOutputRate / 100;
    static constexpr int64_t kFirstCallDelayUs = 300000;
    static constexpr int64_t kReplyHeadStartUs = 60000;
    static constexpr int64_t kMaxWaitUs = 15000000;

    bool Arm(const ConversationWaitClips& bank, int64_t now_us, int64_t speech_end_us,
             bool reply_active = false) {
        if (DueUs() != 0 || (reply_active && reply_audio_admitted_))
            return false;
        bank_ = &bank;
        next_call_us_ = std::max(now_us + kReplyHeadStartUs, speech_end_us + kFirstCallDelayUs);
        deadline_us_ = next_call_us_ + kMaxWaitUs;
        return true;
    }

    int64_t DueUs() const { return clip_ ? next_frame_us_ : next_call_us_; }
    bool NeedsRelease() const { return releasing_; }

    void BeginReply() { reply_audio_admitted_ = false; }

    void AdmitRegularAudio() {
        reply_audio_admitted_ = true;
        Cancel();
    }

    void Cancel() {
        next_call_us_ = 0;
        releasing_ = clip_ != nullptr;
    }

    void Clear() {
        next_call_us_ = 0;
        clip_ = nullptr;
        releasing_ = false;
    }

    // A regular reply can arrive before the next short output slice. When
    // there is buffering time, use it for the release. Otherwise blend the
    // release into the already-admitted reply without inserting extra PCM.
    size_t Render(int64_t now_us, int16_t* pcm, bool during_prefill = false) {
        const auto due = DueUs();
        if (!due || (now_us < due && !(during_prefill && releasing_)))
            return 0;
        if (releasing_) {
            for (size_t i = 0; i < kReleaseSamples; ++i)
                pcm[i] = ReleaseSample(i, kReleaseSamples);
            Clear();
            return kReleaseSamples;
        }
        if (!clip_) {
            if (now_us >= deadline_us_) {
                Clear();
                return 0;
            }
            if (now_us - due > kMaxCallLatenessUs) {
                Clear();
                return 0;
            }
            SelectClip();
            next_frame_us_ = now_us - kWriteLeadUs;
        }
        for (size_t i = 0; i < kFrameSamples; ++i)
            pcm[i] = Sample();
        next_frame_us_ = std::max(next_frame_us_, now_us - kWriteLeadUs) + kFrameUs;
        if ((position_ >> 16) >= clip_->count) {
            clip_ = nullptr;
            next_call_us_ = now_us + 360000;
            if (next_call_us_ >= deadline_us_)
                Clear();
        }
        return kFrameSamples;
    }

    void MixRelease(int64_t now_us, int16_t* pcm, size_t count) {
        if (!releasing_)
            return;
        const auto length = std::min(count, kReleaseSamples);
        if (length > 1 && now_us <= next_frame_us_ + kReleaseLatenessUs) {
            for (size_t i = 0; i < length; ++i) {
                const int mixed = static_cast<int>(pcm[i]) + ReleaseSample(i, length);
                pcm[i] = std::clamp(mixed, -32768, 32767);
            }
        }
        Clear();
    }

private:
    static constexpr int64_t kFrameUs = 10000;
    static constexpr int64_t kWriteLeadUs = 20000;
    static constexpr int64_t kReleaseLatenessUs = 50000;
    static constexpr int64_t kMaxCallLatenessUs = 150000;
    static constexpr size_t kReleaseSamples = kOutputRate / 100;
    // Q16 source samples per native-rate sample. Preserve the recorded voice.
    static constexpr uint32_t kPitchStep = 43691;
    // WZH's speaker path adds 27-30 dB of makeup. Keep this cue below speech.
    static constexpr int kSampleGain = 16;

    const ConversationWaitClips* bank_ = nullptr;
    const ConversationWaitClip* clip_ = nullptr;
    int64_t next_call_us_ = 0;
    int64_t next_frame_us_ = 0;
    int64_t deadline_us_ = 0;
    uint32_t position_ = 0;
    uint32_t step_ = 0;
    uint8_t rotation_ = 0;
    bool releasing_ = false;
    bool reply_audio_admitted_ = false;

    void SelectClip() {
        const size_t count = bank_->clips.size();
        clip_ = &bank_->clips[rotation_ % count];
        step_ = kPitchStep;
        rotation_ = (rotation_ + 1) % count;
        position_ = 0;
    }

    int16_t Sample() {
        const size_t index = position_ >> 16;
        if (index >= clip_->count)
            return 0;
        const int a = clip_->samples[index] * kSampleGain;
        const int b = index + 1 < clip_->count ? clip_->samples[index + 1] * kSampleGain : 0;
        const int fraction = (position_ >> 8) & 0xff;
        position_ += step_;
        return a + (b - a) * fraction / 256;
    }

    int16_t ReleaseSample(size_t index, size_t length) {
        return static_cast<int>(Sample()) * static_cast<int>(length - 1 - index) /
               static_cast<int>(length - 1);
    }
};

#endif  // CONVERSATION_WAIT_SOUND_H_
