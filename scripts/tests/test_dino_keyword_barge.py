"""Exercise keyword interruption for all three WZH products."""
from pathlib import Path
import sys
import unittest

import test_voice_barge_in as barge
from test_wzh_application_interaction import function

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT))
import scripts.build_default_assets as assets


class DinoKeywordBargeTest(unittest.TestCase):
    run_cpp = barge.VoiceBargeInTest.run_cpp

    def test_short_vad_gaps_keep_verified_speech_but_long_gaps_do_not(self):
        self.run_cpp('#define CONFIG_WZH_DINO_KEYWORD_BARGE_IN 1\n' + barge.HEADER + r'''
#include <cassert>
int main(){
 VoiceBargeIn detector;detector.Begin();int64_t now=0;
 auto speech=BargeWave(1500),silence=BargeWave(0),echo=BargeWave(8000,true);
 auto frame=[&](const std::vector<int16_t>& pcm,bool vad){
  now+=60000;FeedBargeReference(detector,now);
  return detector.Observe(pcm.data(),pcm.size(),vad,now,false,1920);
 };
 for(int i=0;i<8;++i)assert(!frame(echo,true));
 assert(!frame(speech,true));assert(!frame(silence,false));
 assert(!frame(silence,false));assert(frame(speech,true));
 assert(detector.required_speech_ms()==120); // A higher minimum still spans packets.
 detector.Cancel();detector.Begin();
 for(int i=0;i<8;++i)assert(!frame(echo,true));
 assert(!frame(speech,true));
 for(int i=0;i<3;++i)assert(!frame(silence,false));
 assert(!frame(speech,true));assert(frame(speech,true));
 detector.Cancel();detector.Begin();
 for(int i=0;i<20;++i)assert(!frame(echo,true));
 assert(!detector.pending(detector.token(),now));
}
''')

    def test_one_60_ms_near_end_packet_with_motion_guard_override(self):
        self.run_cpp('#define CONFIG_WZH_DINO_KEYWORD_BARGE_IN 1\n' + barge.HEADER + r'''
#include <cassert>
int main(){
 VoiceBargeIn detector;int64_t now=0;
 auto speech=BargeWave(1500),echo=BargeWave(8000,true),quiet=BargeWave(50);
 auto frame=[&](const std::vector<int16_t>& pcm,bool vad,size_t minimum=0){
  now+=60000;FeedBargeReference(detector,now);
  return detector.Observe(pcm.data(),pcm.size(),vad,now,false,minimum);
 };
 const auto token=detector.Begin();
 assert(detector.required_speech_ms()==60);
 for(int i=0;i<5;++i)assert(!frame(speech,true)); // Reference settling.
 assert(!frame(echo,true));
 assert(!frame(quiet,true));
 assert(!frame(speech,false));
 assert(frame(speech,true));
 assert(detector.pending(token,now)); // A keyword is still needed by Application.

 detector.Begin();
 for(int i=0;i<5;++i)assert(!frame(speech,true,4800));
 for(int i=0;i<4;++i)assert(!frame(speech,true,4800));
 assert(detector.required_speech_ms()==300);
 assert(frame(speech,true,4800));
}
''')

    def test_recent_candidate_expires_and_rearms(self):
        self.run_cpp('#define CONFIG_WZH_DINO_KEYWORD_BARGE_IN 1\n' + barge.HEADER + r'''
#include <cassert>
int main(){
 VoiceBargeIn detector;auto token=detector.Begin();auto speech=BargeWave(1500);int64_t now=0;
 bool found=false;
 for(int i=0;i<12&&!found;++i){now+=60000;FeedBargeReference(detector,now);
  found=detector.Observe(speech.data(),speech.size(),true,now);}
 assert(found&&detector.pending(token,now));
 for(int i=0;i<51;++i){now+=60000;FeedBargeReference(detector,now);}
 assert(!detector.pending(token,now));
 auto silence=BargeWave(0);
 detector.Observe(silence.data(),silence.size(),false,now);
 assert(detector.token()!=token&&!detector.pending(token,now));
 token=detector.token();found=false;
 for(int i=0;i<12&&!found;++i){now+=60000;FeedBargeReference(detector,now);
  found=detector.Observe(speech.data(),speech.size(),true,now);}
 assert(found&&detector.pending(token,now));
 assert(detector.Commit(token,now));
}
''')

    def test_waiting_for_pcm_can_confirm_speech_but_missing_reference_in_playback_cannot(self):
        self.run_cpp('#define CONFIG_WZH_DINO_KEYWORD_BARGE_IN 1\n' + barge.HEADER + r'''
#include <cassert>
int main() {
    VoiceBargeIn detector;
    auto token = detector.Begin();
    auto speech = BargeWave(1500);
    int64_t now = 0;
    const auto frame = [&](float reference, bool quiet, bool clipped = false) {
        now += 60000;
        detector.UpdateReference(reference, clipped, now, false, quiet);
        return detector.Observe(speech.data(), speech.size(), true, now);
    };
    for (int i = 0; i < 10; ++i)
        assert(!frame(0, false));  // PCM is active, so a missing reference fails closed.
    for (int i = 0; i < 5; ++i)
        assert(!frame(0, true));   // The speaker has drained, with an electrically quiet reference.
    assert(frame(0, true));
    assert(detector.pending(token, now));
    assert(!frame(0, true, true));
    assert(!detector.pending(token, now));
    for (int i = 0; i < 4; ++i)
        assert(!frame(0, true));
    assert(frame(0, true));
    token = detector.token();
    now += 120001;
    assert(!detector.pending(token, now));  // Capture itself must remain fresh.
}
''')

    def test_only_keyword_with_recent_candidate_cancels(self):
        source = (ROOT / 'main/application.cc').read_text()
        wake = function(source, 'void Application::HandleWakeWordDetectedEvent()')
        wake = wake[:wake.index('    if (!protocol_)')] + '}\n'
        callback = function(source, 'callbacks.on_voice_interruption =') + ';'
        self.run_cpp(r'''
#define CONFIG_USE_VOICE_BARGE_IN 1
#define CONFIG_WZH_DINO_KEYWORD_BARGE_IN 1
#define ESP_LOGI(...) ((void)0)
#include <atomic>
#include <cassert>
#include <cstdint>
#include <functional>
#include <string>
enum {kDeviceStateIdle,kDeviceStateSpeaking,kDeviceStateListening,kDeviceStateStarting,
      kDeviceStateWifiConfiguring,kDeviceStateActivating};
enum {MAIN_EVENT_VOICE_INTERRUPTION=1};
unsigned bits=0;void xEventGroupSetBits(void*,unsigned b){bits|=b;}
int64_t now_us=10000000;int64_t esp_timer_get_time(){return now_us;}
struct Audio {std::string word;bool monitoring=true,pending=true,wake=false;
 std::string GetLastWakeWord(){return word;} bool IsVoiceInterruptionMonitoring(){return monitoring;}
 bool IsVoiceInterruptionPending(uint32_t token){return pending&&token==42;}
 bool IsAfeWakeWord(){return true;} void EnableWakeWordDetection(bool v){wake=v;}};
struct Board {static Board& GetInstance(){static Board b;return b;}
 bool IsAudioMaintenanceActive(){return false;} bool HandleLocalVoiceCommand(const std::string&){return true;}
 bool SupportsLocalInteraction(){return true;}};
struct Callbacks {std::function<void(uint32_t)> on_voice_interruption;};
struct Application {Audio audio_service_;std::atomic<bool>voice_enrollment_active_{false};
 bool wake_word_rearm_pending_=false;
 std::atomic<uint32_t>pending_voice_interruption_{0};int state=kDeviceStateSpeaking,aborts=0;
 std::atomic<int64_t>keyword_interruption_until_us_{0};
 void* event_group_=nullptr;Callbacks callbacks;
 int GetDeviceState(){return state;} void HandleVoiceInterruptionEvent(){++aborts;}
 void ConfigureWakeWordForListening(){} void HandleWakeWordDetectedEvent();
 void Install(){
''' + callback + r'''
 }
};
''' + wake + r'''
int main(){Application a;a.Install();a.callbacks.on_voice_interruption(42);
 assert(bits==0&&a.pending_voice_interruption_==42&&a.aborts==0);
 a.audio_service_.word="local:happy";a.HandleWakeWordDetectedEvent();assert(a.aborts==0);
 a.audio_service_.word="local:interrupt";a.audio_service_.pending=false;
 a.HandleWakeWordDetectedEvent();assert(a.aborts==0&&a.audio_service_.wake);
 a.callbacks.on_voice_interruption(42);assert(bits==MAIN_EVENT_VOICE_INTERRUPTION);bits=0;
 // A candidate outside the short keyword window cannot interrupt.
 a.HandleWakeWordDetectedEvent();now_us+=1000001;a.callbacks.on_voice_interruption(42);
 assert(bits==0);
 a.audio_service_.pending=true;a.HandleWakeWordDetectedEvent();assert(a.aborts==1);
 a.audio_service_.word="local:stop";a.HandleWakeWordDetectedEvent();assert(a.aborts==2);
 a.audio_service_.word="local:chat_wake";a.HandleWakeWordDetectedEvent();assert(a.aborts==3);
 for(const auto* formal:{"你好小安","你好星宝","小龙小龙"}){
   a.audio_service_.word=formal;a.HandleWakeWordDetectedEvent();assert(a.aborts==3);
 }
 a.audio_service_.monitoring=false;a.audio_service_.word="local:chat_wake";
 a.HandleWakeWordDetectedEvent();assert(a.aborts==3);
}
''')

    def test_keyword_vocabulary_is_opt_in_for_all_three_products(self):
        wanted = {'deng', 'shuo', 'wei', 'ni hao', 'deng yi xia', 'wo yao shuo hua'}
        def keywords(product, enabled):
            return {entry['command'] for entry in assets.wzh_offline_commands(product, enabled)
                    if entry['text'] == 'local:interrupt'}
        for product in ('dinosaur', 'crawl', 'tail'):
            self.assertEqual(keywords(product, True), wanted)
            self.assertFalse(keywords(product, False))

    def test_each_product_has_its_own_offline_wake_phrase(self):
        names = {'crawl': 'xiao hua', 'tail': 'xiao wu', 'dinosaur': 'xiao wei'}
        for product, phrase in names.items():
            words = {entry['command']: entry['text']
                     for entry in assets.wzh_offline_commands(product, True)}
            self.assertEqual(words['ting'], 'local:stop')
            self.assertEqual(
                [command for command, action in words.items() if action == 'local:chat_wake'],
                [phrase, f'{phrase} {phrase}'],
            )

    def test_all_products_offer_natural_offline_interaction(self):
        for product in ('crawl', 'tail', 'dinosaur'):
            words = {entry['command']: entry['text']
                     for entry in assets.wzh_offline_commands(product, True)}
            self.assertEqual(words['pei wo wan'], 'local:happy')
            self.assertEqual(words['bao bao wo'], 'local:affection')
            self.assertEqual(words['chi fan la'], 'local:eat')
            self.assertEqual(words['kan kan wo'], 'local:head_center')
            self.assertEqual(words['kai xin'], 'local:happy')
            self.assertEqual(words['zen me wan'], 'local:offline_help')
            self.assertNotIn('sa jiao', words)

    def test_interruption_vocabulary_uses_tone_free_pinyin(self):
        for product in ('dinosaur', 'crawl', 'tail'):
            for entry in assets.wzh_offline_commands(product, True):
                if entry['text'] in ('local:interrupt', 'local:stop', 'local:chat_wake'):
                    self.assertRegex(entry['command'], r'^[a-z]+(?: [a-z]+)*$')
