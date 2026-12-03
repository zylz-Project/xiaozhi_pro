"""Regression tests for low-priority waiting audio and the fixed clip bank."""

from pathlib import Path
import unittest

import test_wzh_fluent_motion as motion_tests
from test_wzh_action_queue import queue_function

ROOT = Path(__file__).resolve().parents[2]
HEADER = ROOT / "main/audio/conversation_wait_sound.h"
ASSETS = ROOT / "main/assets/wzh_sounds"


class ConversationWaitSoundTest(unittest.TestCase):
    def test_wait_cue_requires_a_transcript_and_the_end_of_the_same_speech(self):
        application = (ROOT / "main/application.cc").read_text()
        update = application.split("callbacks.on_vad_change = [this](bool speaking) {", 1)[1]
        update = update.split("callbacks.on_playback_drained", 1)[0].strip().removesuffix(";")
        vad_event = queue_function(application, "if (bits & MAIN_EVENT_VAD_CHANGE)")
        motion_tests.WzhFluentMotionTest.run_cpp(self, f'#include "{HEADER}"\n' + r'''
#include <atomic>
#include <cassert>
#include <cstdint>
#define CONFIG_WZH_CONVERSATION_WAIT_SOUND 1
constexpr int kDeviceStateListening = 1, kDeviceStateSpeaking = 2, MAIN_EVENT_VAD_CHANGE = 1;
int64_t now_us = 0;
int esp_events = 0;
int64_t esp_timer_get_time() { return now_us; }
void xEventGroupSetBits(int&, int bits) { esp_events |= bits; }
struct Board {
    static Board& GetInstance() { static Board board; return board; }
    Board* GetLed() { return this; }
    void OnStateChanged() {}
};
struct Audio {
    bool voice = false;
    int cancellations = 0;
    bool IsVoiceDetected() const { return voice; }
    void CancelConversationWaitSound() { ++cancellations; }
};
struct Application {
    Audio audio_service_;
    int event_group_ = 0, state = kDeviceStateListening;
    std::atomic<int64_t> last_listening_voice_edge_us_{0};
    ConversationWaitTurn conversation_wait_turn_;
    int64_t armed_end = 0;
    int GetDeviceState() const { return state; }
    void ArmConversationWaitSound() {
        if (const auto end = conversation_wait_turn_.ConfirmedSpeechEndUs(now_us)) {
            armed_end = end;
            conversation_wait_turn_.MarkUsed();
        }
    }
    void Transcript(int64_t start) {
        conversation_wait_turn_.ConfirmTranscript(start);
        ArmConversationWaitSound();
    }
    void OnVad(bool speaking) ''' + "{" + update + r'''
    void Dispatch() {
        const int bits = esp_events;
        esp_events = 0;
        ''' + vad_event + r'''
    }
    void Edge(bool speaking, int64_t time_us) {
        now_us = time_us;
        audio_service_.voice = speaking;
        OnVad(speaking);
        Dispatch();
    }
};
int main() {
    Application app;
    app.Transcript(0);
    app.Edge(false, 50000);
    app.Edge(true, 100000);
    app.Edge(false, 260000);  // VAD alone must not play during idle listening.
    assert(!app.armed_end && app.audio_service_.cancellations == 1);
    app.Edge(true, 300000);
    app.Transcript(100000);  // A buffered transcript from the preceding interval.
    app.Transcript(300000);  // Confirmation may arrive before the local falling edge.
    assert(!app.armed_end);
    app.Edge(false, 455000);
    assert(app.armed_end == 455000);
    app.Edge(true, 480000);  // A new VAD edge cancels playback.
    assert(app.audio_service_.cancellations == 3);
    app.Edge(false, 605000);
    app.Transcript(480000);  // Echo or duplicate recognition cannot replay the call.
    assert(app.armed_end == 455000);
    app.conversation_wait_turn_.Reset();
    app.Edge(true, 650000);
    app.Edge(false, 810000);
    app.Transcript(650000);  // Recognition may instead follow the local end.
    assert(app.armed_end == 810000);
    app.conversation_wait_turn_.Reset();
    app.Edge(true, 930000);
    app.Transcript(930000);
    app.state = kDeviceStateSpeaking;
    app.Edge(false, 1100000);  // TTS start can precede the local falling edge.
    assert(app.armed_end == 1100000);
    app.Edge(true, 1320000);
    app.Edge(false, 1390000);
    assert(app.armed_end == 1100000);  // Playing audio must not start another waiting turn.
}
''')

    def test_bounded_repeating_cue_and_reply_release(self):
        motion_tests.WzhFluentMotionTest.run_cpp(self, f'#include "{HEADER}"\n' + r''' 
#include <cassert>
int main() {
    std::array<int8_t, 8000> source{};
    source.fill(32);
    const ConversationWaitClips bank{{{
        {source.data(), source.size()}, {source.data(), source.size()}, {source.data(), source.size()}
    }}};
    ConversationWaitSound sound;
    std::array<int16_t, ConversationWaitSound::kFrameSamples> frame{};
    assert(sound.Arm(bank, 1000000, 1000000));
    assert(sound.DueUs() == 1300000);
    assert(!sound.Render(1299999, frame.data()));
    sound.AdmitRegularAudio();
    assert(!sound.DueUs());
    assert(!sound.Arm(bank, 1300000, 1000000, true));
    sound.BeginReply();
    assert(sound.Arm(bank, 1000000, 1000000));
    size_t slices = 0;
    for (int64_t now = 1300000; sound.DueUs(); now += 10000) {
        slices += sound.Render(now, frame.data()) != 0;
        assert(now < 17000000);
    }
    assert(slices > 500);
    assert(!sound.Render(5000000, frame.data()));
    assert(sound.Arm(bank, 1000000, 1000000));
    assert(!sound.Render(1500000, frame.data())); // Missed cue is skipped.
    assert(!sound.DueUs());
}
''')

    def test_output_writer_gives_ready_reply_the_next_write(self):
        output = queue_function((ROOT / "main/audio/audio_service.cc").read_text(),
                                "void AudioService::AudioOutputTask(")
        motion_tests.WzhFluentMotionTest.run_cpp(self,
            f'#include "{HEADER}"\n#include "{HEADER.with_name("audio_playout_buffer.h")}"\n'
            + r'''
#include <atomic>
#include <cassert>
#include <chrono>
#include <deque>
#include <functional>
#include <mutex>
#include <vector>

#define CONFIG_WZH_CONVERSATION_WAIT_SOUND 1
#define ESP_LOGW(...) ((void)0)
constexpr unsigned AUDIO_POWER_CHECK_INTERVAL_MS = 1000;
void esp_timer_stop(void*) {}
void esp_timer_start_periodic(void*, unsigned) {}
 int64_t esp_timer_get_time() { return 1310000; }

struct AudioTask {
    uint32_t playback_generation = 1;
    std::vector<int16_t> pcm;
};
struct QueueEvent {
    void notify_all() {}
    template <typename Predicate>
    void wait(std::unique_lock<std::mutex>&, Predicate ready) { assert(ready()); }
    template <typename Duration, typename Predicate>
    void wait_for(std::unique_lock<std::mutex>&, Duration, Predicate) {
        assert(false && "An already playable reply must not wait for a cue");
    }
};
struct Codec {
    std::function<void(std::vector<int16_t>&)> wrote;
    int output_sample_rate() { return 24000; }
    bool output_enabled() { return true; }
    void EnableOutput(bool) {}
    void ResetOutputProcessing() {}
    void OutputData(std::vector<int16_t>& pcm) { wrote(pcm); }
};
struct AudioService {
    Codec codec;
    Codec* codec_ = &codec;
    void* audio_power_timer_ = nullptr;
    std::mutex audio_queue_mutex_;
    QueueEvent audio_queue_cv_;
    std::deque<AudioTask> audio_playback_queue_, audio_decode_queue_;
    const size_t max_playback_tasks_ = 6;
    std::atomic<bool> service_stopped_{false};
    uint32_t playback_generation_ = 1;
    bool playback_input_finished_=false;
    AudioPlayoutBuffer playout_buffer_;
    ConversationWaitSound conversation_wait_sound_;
    bool buffered_playback_ = true, output_in_flight_ = false;
    float output_fast_env_ = 0, output_slow_env_ = 0;
    std::function<void(float, float)> output_audio_level_listener_;
    bool report_level_at_write_start_=false;
    std::chrono::steady_clock::time_point last_output_time_;
    struct { int playback_count = 0; } debug_statistics_;
    struct { std::function<void()> on_playback_drained; } callbacks_;
    uint32_t GetPlaybackGeneration() { return playback_generation_; }
    bool MarkPlaybackDrainedLocked() { return false; }
    uint32_t BufferedPrefixMsLocked(uint32_t) { return 60; }
    void WriteConversationWaitFrame(std::unique_lock<std::mutex>&, std::vector<int16_t>&,
                                    int64_t, bool = false) {
        assert(false && "An already playable reply precedes standalone cue frames");
    }
    void AudioOutputTask();
};
''' + output + r'''
int main() {
    AudioService service;
    std::array<int8_t, 3200> source{};
    source.fill(32);
    const ConversationWaitClips bank{{{
        {source.data(), source.size()}, {source.data(), source.size()}, {source.data(), source.size()}
    }}};
    auto& cue = service.conversation_wait_sound_;
    assert(cue.Arm(bank, 1000000, 1000000));
    std::array<int16_t, ConversationWaitSound::kFrameSamples> frame{};
    assert(cue.Render(1300000, frame.data()) == frame.size());
    cue.Cancel();  // The first real audio has been admitted.
    service.audio_playback_queue_.push_back({1, std::vector<int16_t>(1440, 5000)});
    service.codec.wrote = [&](const std::vector<int16_t>& pcm) {
        assert(pcm.size() == 1440 && pcm.front() == 5512 && pcm[239] == 5000 && pcm[240] == 5000);
        assert(!cue.NeedsRelease());
        service.service_stopped_ = true;
    };
    service.AudioOutputTask();
    assert(service.debug_statistics_.playback_count == 1);
}
''')

    def test_all_clips_fit_the_native_resampler_and_flash_budget(self):
        for group in ("wait_dinosaur", "wait_panda"):
            clips = sorted((ASSETS / group).glob("conversation_wait_*.pcm"))
            self.assertEqual(len(clips), 3)
            self.assertLessEqual(sum(path.stat().st_size for path in clips), 28_000)
            for path in clips:
                with self.subTest(path=path.name):
                    pcm = path.read_bytes()
                    self.assertGreaterEqual(len(pcm), 16_000 * .25)
                    self.assertLessEqual(len(pcm), 16_000 * .65)
                    self.assertEqual(pcm[0], 0)
                    self.assertEqual(pcm[-1], 0)
