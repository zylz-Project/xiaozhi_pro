"""Run the production double-click lifecycle and speaker handoff with task substitutes."""
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

from test_wzh_action_queue import queue_function

ROOT = Path(__file__).resolve().parents[2]
JSON = ROOT/'managed_components/espressif__cjson/cJSON'

APP_HARNESS = r'''
#include <atomic>
#include <cassert>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>
#include <cstring>
#include "cJSON.h"
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGD(...) ((void)0)
#define ESP_LOGE(...) ((void)0)
#define ESP_LOGW(...) ((void)0)
#define CONFIG_WZH_SYSTEM_PROMPTS 1
namespace wzh {
bool tutorial_pending=false;
int offline_prompts=0;
enum class InteractionPrompt { kOfflineChat, kOfflineHelp };
bool OnboardingBlocksConversation(){return tutorial_pending;}
void NotifyIdleInteraction(){}
void RequestInteractionPrompt(InteractionPrompt prompt){
    if(prompt==InteractionPrompt::kOfflineChat)++offline_prompts;
}
void CancelInteractionPrompt(){}
std::function<void(bool)> tutorial_resume;
bool DeferOnboardingConversation(std::function<void(bool)> fn) {
    if (!tutorial_pending) return false;
    tutorial_resume=std::move(fn);
    return true;
}
}
enum DeviceState{kDeviceStateIdle,kDeviceStateConnecting,kDeviceStateListening,kDeviceStateSpeaking,
    kDeviceStateStarting,kDeviceStateWifiConfiguring,kDeviceStateActivating,kDeviceStateUpgrading,kDeviceStateAudioTesting};
using ListeningMode=int;
constexpr int kListeningModeManualStop=1,kListeningModeAutoStop=2,kListeningModeRealtime=3,kAbortReasonNone=0;
enum class PowerSaveLevel{PERFORMANCE,LOW_POWER};
namespace Lang{namespace Sounds{constexpr std::string_view OGG_POPUP="entry",OGG_EXCLAMATION="error";}namespace Strings{constexpr int SPEAKING=2,LISTENING=3;constexpr const char* ERROR="error";}}
struct AudioStreamPacket{};
struct TextGlyph{};
struct TextGlyphPayload{static bool Parse(const cJSON*,std::vector<TextGlyph>&,uint8_t&){return false;}};
std::vector<std::string> events;
struct Audio{
    uint32_t generation=0;int packets=0,prompts=0,resets=0;
    std::vector<std::string_view> prompt_sounds;
    bool voice=false,wake=false,playback_idle=true,processor_running=false;
    uint32_t GetPlaybackGeneration(){return generation;}
    void ResetDecoder(){++generation;++resets;packets=0;events.push_back("reset");}
    void EnableVoiceProcessing(bool enabled){voice=enabled;if(enabled)ResetDecoder();}
    void EnableWakeWordDetection(bool enabled){wake=enabled;}
    bool IsAfeWakeWord(){return true;}
    bool IsPlaybackIdle(){return playback_idle;}
    bool IsAudioProcessorRunning(){return processor_running;}
    void MarkDrained(){playback_idle=true;}
    bool PushPacketToDecodeQueue(std::unique_ptr<AudioStreamPacket>,bool,std::optional<uint32_t> expected=std::nullopt){
        if(expected&&*expected!=generation){return false;}
        ++packets;return true;
    }
    int send_packets=0;
    int finishes=0;
    void FinishPlayback(){++finishes;}
    void DiscardQueuedSendPackets(){send_packets=0;}
    std::unique_ptr<AudioStreamPacket> PopPacketFromSendQueue(){
        if(send_packets>0){--send_packets;return std::make_unique<AudioStreamPacket>();}
        return nullptr;
    }
    void PlaySound(std::string_view sound){++prompts;prompt_sounds.push_back(sound);playback_idle=false;events.push_back("prompt");}
};
struct Display{
    int messages=0,emotions=0;
    void SetEmotion(const char*){++emotions;}
    void SetChatMessage(const char*,const char*){++messages;}
    void AddTextGlyphs(const std::vector<TextGlyph>&,uint8_t){}
    void SetStatus(int){}
    void ShowNotification(const char*){}
};
struct NetworkTransportSwitchStatus {
    enum class State { kIdle, kPending };
    State state=State::kIdle;
};
struct Board{
    ExternalTts* GetExternalTts(){return nullptr;}
    VoiceEnrollment* enrollment=nullptr;
    VoiceEnrollment* GetVoiceEnrollment(){return enrollment;}
    void SetVoiceEnrollmentRecording(bool){}
    bool maintenance=false;bool IsAudioMaintenanceActive(){return maintenance;}
    bool IsLocalPlaybackPending(){return false;}
    bool online=true,probing=false;
    bool IsNetworkAvailable(){return online;}
    bool IsNetworkProbing(){return probing;}
    bool IsOnboardingBlockingConversation(){return false;}
    NetworkTransportSwitchStatus GetNetworkTransportSwitchStatus(){return {};}
    std::string_view exit_sound="exit";
    std::string_view GetConversationExitSound() const{return exit_sound;}
    Display display;
    static Board& GetInstance(){static Board b;return b;}
    void SetPowerSaveLevel(PowerSaveLevel){}
    Display* GetDisplay(){return &display;}
};
struct Protocol{
    bool opened=false,open_succeeds=true,deferred_close=false,reconnecting=false;int opens=0,closes=0,listens=0;
    std::vector<std::function<void()>>delayed_closes;
    std::function<void()> during_open,closed,resume;
    std::function<void(std::unique_ptr<AudioStreamPacket>)>audio;
    bool IsAudioChannelOpened(){return opened;}
    bool OpenAudioChannel(){++opens;if(during_open)during_open();opened=open_succeeds;return opened;}
    bool DeferUntilReconnectFinishes(std::function<void()> fn){if(!reconnecting)return false;resume=std::move(fn);return true;}
    void CloseAudioChannel(){opened=false;++closes;if(closed){if(deferred_close)delayed_closes.push_back(closed);else closed();}}
    void DeliverCloses(){auto work=std::move(delayed_closes);delayed_closes.clear();for(auto&f:work)f();}
    void SendStartListening(int){++listens;}
    void SendStopListening(){}
    void SetIncomingAudioFilter(std::function<bool()>) {}
    void OnIncomingAudio(decltype(audio) callback){audio=callback;}
    void OnAudioChannelClosed(decltype(closed) callback){closed=callback;}
};
constexpr unsigned MAIN_EVENT_TOGGLE_CONVERSATION=1;
class Application;
unsigned pending_bits=0;
void xEventGroupSetBits(void*,unsigned bits){pending_bits|=bits;}
class Application{
public:
    DeviceState state=kDeviceStateIdle;
    bool IsShuttingDown()const{return false;}
    Audio audio_service_;
    Protocol protocol;
    int activation_retries=0;
    void HandleNetworkConnectedEvent(){++activation_retries;}
    Protocol*protocol_=&protocol;
    std::atomic<bool>external_tts_selected_{false},voice_enrollment_active_{false};
    std::atomic<bool>voice_selection_reply_guard_{false},external_voice_preview_active_{false};
    std::atomic<bool>voice_enrollment_reconnecting_{false},barge_in_reconnecting_{false};
    std::atomic<int>external_voice_preview_status_{0};
    std::atomic<int64_t>voice_enrollment_resume_guard_until_us_{0};
    std::atomic<uint32_t>external_tts_turn_{0},external_tts_callback_token_{0};
    bool server_music_active_=false;
    int voice_resumes=0,alerts=0;
    void ResumeAfterVoiceEnrollment(uint32_t){++voice_resumes;voice_enrollment_active_=false;}
    void Alert(const char*,const char*,const char*,std::string_view){++alerts;}
    std::atomic<bool>interaction_stopped_{false};
    std::atomic<uint32_t>interaction_generation_{0},protocol_generation_{0};
    bool play_popup_on_listening_=false,pending_listening_start_=false,aborted_=false;
    bool entry_prompt_before_listening_=false;
    static constexpr size_t kMaxEarlyAudioPackets=8;
    std::mutex early_audio_mutex_;
    std::deque<std::unique_ptr<AudioStreamPacket>> early_audio_;
    std::atomic<bool> tts_start_pending_{false};
    int listening_mode_=kListeningModeAutoStop,aborts=0,local_stops=0;
    void*event_group_=this;
    std::vector<std::function<void()>>scheduled;
    DeviceState GetDeviceState(){return state;}
    bool SetDeviceState(DeviceState next){
        if(next==state)return true;
        if(next==kDeviceStateConnecting){++local_stops;audio_service_.ResetDecoder();events.push_back("local_stopped");}
        state=next;events.push_back(next==kDeviceStateIdle?"idle":"state");return true;
    }
    ListeningMode GetDefaultListeningMode(){return kListeningModeAutoStop;}
    void Schedule(std::function<void()>callback){scheduled.push_back(callback);}
    void Drain(){while(!scheduled.empty()){auto work=std::move(scheduled);scheduled.clear();for(auto&f:work)f();}}
    void ConfigureWakeWordForListening(){audio_service_.wake=true;}
    void AbortSpeaking(int){++aborts;}
    bool IsConversationRecovering() const{return false;}
    bool IsExternalVoicePreviewActive()const{return external_voice_preview_active_.load();}
    bool HandleConversationUnavailable();
    void ServiceWakeWordRearm(){audio_service_.wake=true;}
    void ToggleConversation();void StartConversation();void HandleToggleConversationEvent(bool toggle=true);
    void ContinueOpenAudioChannel(ListeningMode);void StartListeningAudio();void SetListeningMode(ListeningMode);
    bool FlushEarlyAudio(uint32_t);void ClearEarlyAudio();
    void StopInteraction(bool play_exit_sound=false);
    void Button(){ToggleConversation();if(pending_bits){pending_bits=0;HandleToggleConversationEvent();}}
    void Install(){auto&board=Board::GetInstance();const auto protocol_generation=protocol_generation_.load();__AUDIO_CALLBACK__;__CLOSE_CALLBACK__;}
    void Tts(const char* body){
        auto holder=std::unique_ptr<cJSON,decltype(&cJSON_Delete)>(cJSON_Parse(body),cJSON_Delete);
        auto*root=holder.get();assert(root);auto*type=cJSON_GetObjectItem(root,"type");
        auto*display=Board::GetInstance().GetDisplay();
        const auto callback_generation=interaction_generation_.load();
        __TTS_BRANCH__
    }
    void SpeakingStateEvent(){auto*display=Board::GetInstance().GetDisplay();
        switch(state){__SPEAKING_CASE__ default:break;}
    }
    void ListeningStateEvent(){auto*display=Board::GetInstance().GetDisplay();
        switch(state){__LISTENING_CASE__ default:break;}
    }
};
__METHODS__
'''


APP_HARNESS = ('#include "' + str(ROOT/'main/audio/external_tts.h') + '"\n' +
               '#include "' + str(ROOT/'main/audio/voice_enrollment.h') + '"\n' +
               '#include <cstdint>\nint64_t esp_timer_get_time(){return 10000000;}\n' + APP_HARNESS)

PREVIEW_HARNESS = r'''
struct Preview : ExternalTts {
    std::function<void(bool)> completion;
    std::string voice;
    int begins=0,cancels=0;
    bool Ready() override{return false;}
    bool ReadyForVoice(const std::string&) override{return true;}
    bool Begin(uint32_t,std::function<void(bool)>) override{return false;}
    bool BeginWithVoice(uint32_t,const std::string& selected,std::function<void(bool)> done) override{
        ++begins;voice=selected;completion=std::move(done);return true;
    }
    bool Enqueue(const std::string& text) override{return !text.empty();}
    void Finish() override{}
    void Cancel() override{++cancels;}
};
std::string Status(const Application& app){return app.ExternalVoicePreviewStatus();}
void InstallPreview(Application& app,Preview& external){
    Board::GetInstance().external=&external;
    app.Install();app.protocol.opened=true;app.state=kDeviceStateListening;
    app.interaction_stopped_=false;app.listening_mode_=kListeningModeRealtime;
    app.audio_service_.voice=true;app.audio_service_.wake=true;
}
'''


class WzhConversationToggleTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if not shutil.which('g++') or not shutil.which('gcc'):
            raise unittest.SkipTest('host C/C++ compilers required')
        cls.temp=tempfile.TemporaryDirectory()
        cls.json=Path(cls.temp.name)/'json.o'
        subprocess.run(['gcc','-c',str(JSON/'cJSON.c'),'-o',str(cls.json)],check=True,capture_output=True)

    @classmethod
    def tearDownClass(cls):
        cls.temp.cleanup()

    def run_cpp(self, program):
        with tempfile.TemporaryDirectory() as directory:
            cpp=Path(directory)/'test.cc';cpp.write_text(program)
            exe=cpp.with_suffix('')
            result=subprocess.run(['g++','-std=c++17','-pthread','-Wall','-Wextra','-Werror',
                '-I',str(JSON),str(cpp),str(self.json),'-o',str(exe)],capture_output=True,text=True)
            self.assertEqual(result.returncode,0,result.stderr)
            result=subprocess.run([str(exe)],capture_output=True,text=True,timeout=15)
            self.assertEqual(result.returncode,0,result.stderr)

    def test_recognized_cloning_intercepts_and_blocks_old_reply_even_without_key(self):
        self.run_cpp(self.application()+r'''
struct Enrollment:VoiceEnrollment {
 bool configured=true;int starts=0;
 bool IsConfigured() const override{return configured;}
 bool Start(std::function<void(bool)>,std::function<void(bool)>) override{++starts;return true;}
 bool Capture(const int16_t*,size_t,bool) override{return false;}
 void Cancel() override{}
};
int main(){
 auto& board=Board::GetInstance();Enrollment enrollment;board.enrollment=&enrollment;
 Application app;app.state=kDeviceStateListening;app.protocol.opened=true;
 app.Tts(R"({"type":"stt","text":"复刻音色。"})");
 assert(app.voice_enrollment_active_&&app.voice_selection_reply_guard_);
 app.Drain();assert(enrollment.starts==1&&app.aborts==1&&app.protocol.closes==1&&app.alerts==0);
 app.voice_enrollment_active_=false;app.voice_selection_reply_guard_=false;
 app.state=kDeviceStateListening;app.protocol.opened=true;enrollment.configured=false;
 app.Tts(R"({"type":"stt","text":"帮我复刻音色"})");
 assert(app.voice_enrollment_active_&&app.voice_selection_reply_guard_);
 app.Drain();assert(enrollment.starts==1&&app.alerts==1&&app.voice_resumes==1);
 board.enrollment=nullptr;
}
''')
    def test_native_voice_selection_uses_local_flow_without_ali_configuration(self):
        self.run_cpp(self.application()+r'''
struct Enrollment:VoiceEnrollment {
 bool pending=false;std::string selected;
 bool IsConfigured() const override{return false;}
 bool SelectionPending() const override{return pending;}
 bool Start(std::function<void(bool)>,std::function<void(bool)>) override{return false;}
 bool StartSelection(const std::string& text,std::function<void(bool)>) override{
  selected=text;return true;
 }
 bool Capture(const int16_t*,size_t,bool) override{return false;}
 void Cancel() override{}
};
int main(){
 auto& board=Board::GetInstance();Enrollment enrollment;board.enrollment=&enrollment;
 Application app;app.state=kDeviceStateListening;app.protocol.opened=true;
 app.Tts(R"({"type":"stt","text":"原声"})");app.Drain();
 assert(!app.voice_enrollment_active_&&enrollment.selected.empty());
 app.Tts(R"({"type":"stt","text":"请切回原声。"})");app.Drain();
 assert(enrollment.selected=="请切回原声。"&&app.protocol.closes==1&&app.alerts==0);
 app.voice_enrollment_active_=false;app.state=kDeviceStateListening;app.protocol.opened=true;
 enrollment.pending=true;
 app.Tts(R"({"type":"stt","text":"原声"})");app.Drain();
 assert(enrollment.selected=="原声"&&app.protocol.closes==2&&app.alerts==0);
 board.enrollment=nullptr;
}
''')

    def test_requested_offline_chat_does_not_open_a_cached_channel(self):
        self.run_cpp(self.application()+r'''
int main(){
 auto& board=Board::GetInstance();
 Application app;
 board.online=false;app.Button();app.Drain();
 assert(app.state==kDeviceStateIdle&&app.protocol.opens==0&&wzh::offline_prompts==1);
 board.probing=true;app.Button();app.Drain();
 assert(app.protocol.opens==0&&wzh::offline_prompts==1);
 board.probing=false;app.state=kDeviceStateWifiConfiguring;app.Button();app.Drain();
 assert(app.state==kDeviceStateWifiConfiguring&&wzh::offline_prompts==2);
 board.online=true;app.state=kDeviceStateIdle;app.protocol_=nullptr;app.Button();app.Drain();
 assert(app.activation_retries==1&&wzh::offline_prompts==2);
 app.protocol_=&app.protocol;
 board.online=true;app.state=kDeviceStateIdle;app.Button();app.Drain();
 assert(app.state==kDeviceStateListening&&app.protocol.opens==1&&wzh::offline_prompts==2);
}
''')

    def application(self, preview=False):
        source=(ROOT/'main/application.cc').read_text()
        methods='\n'.join(queue_function(source,'void Application::'+name+'(') for name in [
            'ToggleConversation','StartConversation','HandleToggleConversationEvent','ContinueOpenAudioChannel',
            'StopInteraction','StartListeningAudio','SetListeningMode','ClearEarlyAudio'])
        methods += '\n' + '\n'.join(queue_function(source,'bool Application::'+name+'(') for name in [
            'HandleConversationUnavailable','FlushEarlyAudio'])
        audio=queue_function(source,'protocol_->OnIncomingAudio(')
        closed=queue_function(source,'protocol_->OnAudioChannelClosed(')
        guard=source.index('        if (voice_selection_reply_guard_.load()')
        begin=source.index('        if (strcmp(type->valuestring, "tts") == 0)', guard)
        end=source.index(' else if (strcmp(type->valuestring, "mcp")',begin)
        tts=source[begin:end]
        handle=source.index('void Application::HandleStateChangedEvent')
        begin=source.index('        case kDeviceStateListening:',handle)
        end=source.index('        case kDeviceStateSpeaking:',begin)
        listening=source[begin:end]
        begin=source.index('        case kDeviceStateSpeaking:',handle)
        end=source.index('        case kDeviceStateStarting:',begin)
        harness = APP_HARNESS
        if preview:
            methods += '\n' + '\n'.join(queue_function(source, signature) for signature in (
                'const char* Application::ExternalVoicePreviewStatus(',
                'bool Application::RequestExternalVoicePreview(',
                'void Application::ServiceExternalVoicePreview(',
            ))
            harness = (harness.replace('return 10000000;', 'return clock_us;').replace(
                'int64_t esp_timer_get_time()', 'int64_t clock_us=10000000;int64_t esp_timer_get_time()').replace(
                'ExternalTts* GetExternalTts(){return nullptr;}',
                'ExternalTts* external=nullptr;ExternalTts* GetExternalTts(){return external;}\n'
                '    bool UsesCellularNetwork(){return false;}').replace(
                'bool IsAudioProcessorRunning(){return processor_running;}',
                'bool IsAudioProcessorRunning(){return voice;}bool IsVoiceDetected(){return false;}').replace(
                '    void SendStartListening',
                '    int sent=0;bool SendAudio(std::unique_ptr<AudioStreamPacket>){++sent;return true;}\n'
                '    void SendStartListening').replace(
                '    void Install()', r'''
    struct VoicePreviewRequest{std::string voice;uint32_t request,generation;int64_t deadline_us;};
    std::atomic<uint32_t> external_voice_preview_request_{0};
    std::optional<VoicePreviewRequest> pending_voice_preview_;
    const char* ExternalVoicePreviewStatus() const;
    bool RequestExternalVoicePreview(const std::string&);
    void ServiceExternalVoicePreview();
    static constexpr unsigned MAIN_EVENT_SEND_AUDIO=2;
    void SendAudioDuringPreview(){
        const unsigned bits=MAIN_EVENT_SEND_AUDIO;
        __UPLINK__
    }
    void Install()''').replace('__UPLINK__', queue_function(source, 'if ((bits & MAIN_EVENT_SEND_AUDIO)')))
        return (harness.replace('__METHODS__',methods).replace('__AUDIO_CALLBACK__',audio+')')
            .replace('__CLOSE_CALLBACK__',closed+')').replace('__TTS_BRANCH__',tts)
            .replace('__LISTENING_CASE__',listening)
            .replace('__SPEAKING_CASE__',source[begin:end]))

    def test_listening_preview_mutes_input_and_resumes_same_channel_on_success_or_failure(self):
        self.run_cpp(self.application(preview=True)+PREVIEW_HARNESS+r'''
int main(){
    Application app;Preview external;InstallPreview(app,external);
    app.audio_service_.send_packets=2;
    assert(app.RequestExternalVoicePreview("voice-a")&&Status(app)=="queued");
    assert(!app.RequestExternalVoicePreview("voice-b"));
    app.Drain();
    assert(Status(app)=="playing"&&app.state==kDeviceStateSpeaking&&external.voice=="voice-a");
    assert(!app.audio_service_.voice&&!app.audio_service_.wake&&app.audio_service_.send_packets==0);
    app.SpeakingStateEvent();app.audio_service_.send_packets=1;app.SendAudioDuringPreview();
    assert(app.protocol.sent==0&&app.audio_service_.send_packets==0&&!app.audio_service_.wake);
    auto complete=external.completion;complete(true);app.Drain();app.ListeningStateEvent();
    assert(Status(app)=="complete"&&app.state==kDeviceStateListening&&app.audio_service_.voice);
    assert(app.protocol.opened&&app.protocol.opens==0&&app.protocol.closes==0);
    assert(app.listening_mode_==kListeningModeRealtime);
    assert(app.RequestExternalVoicePreview("voice-b"));app.Drain();
    external.completion(false);app.Drain();app.ListeningStateEvent();
    assert(Status(app)=="failed"&&app.state==kDeviceStateListening&&app.audio_service_.voice);
}
''')

    def test_preview_waits_for_reply_and_never_replaces_a_fresh_cloud_answer(self):
        self.run_cpp(self.application(preview=True)+PREVIEW_HARNESS+r'''
int main(){
    Application app;Preview external;InstallPreview(app,external);
    app.Tts(R"({"type":"tts","state":"start"})");app.Drain();app.SpeakingStateEvent();
    assert(app.RequestExternalVoicePreview("voice-a"));app.Drain();
    assert(Status(app)=="queued"&&external.begins==0);
    app.audio_service_.playback_idle=false;
    app.Tts(R"({"type":"tts","state":"stop"})");app.Drain();app.ServiceExternalVoicePreview();
    assert(Status(app)=="queued"&&external.begins==0);
    app.audio_service_.MarkDrained();app.ServiceExternalVoicePreview();
    assert(Status(app)=="playing"&&external.begins==1);
    auto old_completion=external.completion;
    app.Tts(R"({"type":"tts","state":"start"})");
    assert(Status(app)=="cancelled"&&external.cancels==1);
    app.protocol.audio(std::make_unique<AudioStreamPacket>());
    old_completion(true);app.Drain();
    assert(app.state==kDeviceStateSpeaking&&Status(app)=="cancelled"&&app.audio_service_.packets==1);
}
''')

    def test_preview_close_stop_and_queue_timeout_do_not_resume_capture(self):
        self.run_cpp(self.application(preview=True)+PREVIEW_HARNESS+r'''
int main(){
    Application app;Preview external;InstallPreview(app,external);
    assert(app.RequestExternalVoicePreview("voice-a"));app.Drain();
    auto completion=external.completion;
    app.protocol.CloseAudioChannel();app.Drain();completion(true);app.Drain();
    assert(Status(app)=="cancelled"&&app.state==kDeviceStateIdle&&!app.audio_service_.voice);
    InstallPreview(app,external);
    assert(app.RequestExternalVoicePreview("voice-b"));app.Drain();
    completion=external.completion;
    app.Button();app.Drain();completion(true);app.Drain();
    assert(Status(app)=="cancelled"&&app.state==kDeviceStateIdle&&!app.audio_service_.voice);
    InstallPreview(app,external);
    app.state=kDeviceStateSpeaking;assert(app.RequestExternalVoicePreview("voice-c"));app.Drain();
    assert(Status(app)=="queued");
    clock_us+=20000000;app.ServiceExternalVoicePreview();
    assert(Status(app)=="failed"&&app.state==kDeviceStateSpeaking&&external.begins==2);
}
''')

    def test_retired_protocol_audio_and_close_cannot_change_replacement(self):
        self.run_cpp(self.application()+r'''
int main(){
 Application app;app.Install();app.protocol.opened=true;app.state=kDeviceStateSpeaking;
 auto old_audio=app.protocol.audio;auto old_close=app.protocol.closed;
 old_close(); // A close already scheduled before protocol replacement.
 ++app.protocol_generation_;++app.interaction_generation_;app.Install();
 app.protocol.opened=false;app.Drain();assert(app.state==kDeviceStateSpeaking);
 old_audio(std::make_unique<AudioStreamPacket>());old_close();app.Drain();
 assert(app.audio_service_.packets==0&&app.state==kDeviceStateSpeaking);
 app.protocol.opened=true;app.protocol.audio(std::make_unique<AudioStreamPacket>());
 assert(app.audio_service_.packets==1);
}
''')

    def test_enter_and_exit_from_listening_speaking_or_connecting_and_reenter(self):
        self.run_cpp(self.application()+r'''
int main(){
    for(bool deferred:{false,true})for(auto active:{kDeviceStateListening,kDeviceStateSpeaking,kDeviceStateConnecting}){
        Application app;app.Install();events.clear();app.protocol.deferred_close=deferred;
        app.Button();assert(app.state==kDeviceStateConnecting&&app.audio_service_.prompts==0);
        app.Drain();assert(app.state==kDeviceStateListening&&app.local_stops==1);
        assert(app.audio_service_.prompts==0); // Wait for actual listening setup.
        app.StartListeningAudio();assert(app.audio_service_.prompts==1&&app.audio_service_.voice);
        assert(events[events.size()-2]=="reset"&&events.back()=="prompt");
        app.state=active;app.protocol.opened=true;app.pending_listening_start_=true;
        app.play_popup_on_listening_=true;
        app.Button();assert(app.interaction_stopped_); // Immediate downlink gate before main task runs.
        app.Drain();assert(app.state==kDeviceStateIdle&&!app.audio_service_.voice);
        assert(app.protocol.closes==1&&app.aborts==1&&app.audio_service_.prompts==2);
        assert(!app.pending_listening_start_&&!app.play_popup_on_listening_);
        assert(events[events.size()-2]=="prompt"&&events.back()=="idle");
        app.Button();app.protocol.DeliverCloses();app.Drain();app.StartListeningAudio();
        assert(app.state==kDeviceStateListening&&!app.interaction_stopped_&&app.audio_service_.prompts==3);
    }
    for(auto state:{kDeviceStateStarting,kDeviceStateWifiConfiguring,kDeviceStateActivating,kDeviceStateUpgrading,kDeviceStateAudioTesting}){
        Application app;app.state=state;app.Button();app.Drain();assert(app.state==state&&app.protocol.opens==0&&app.audio_service_.prompts==0);
    }
    Application open;open.Install();open.protocol.opened=true;open.Button();open.Drain();
    assert(open.local_stops==1&&open.protocol.opens==0&&open.state==kDeviceStateListening);
}
''')

    def test_toggle_during_wifi_reconnect_resumes_unless_cancelled(self):
        self.run_cpp(self.application()+r'''
int main(){
    for(bool cancel:{false,true}){
        Application app;app.Install();app.protocol.reconnecting=true;
        app.Button();app.Drain();
        assert(app.state==kDeviceStateConnecting&&app.protocol.opens==0&&app.protocol.resume);
        if(cancel){app.Button();app.Drain();}
        app.protocol.reconnecting=false;app.protocol.resume();app.Drain();
        assert(app.state==(cancel?kDeviceStateIdle:kDeviceStateListening));
        assert(app.protocol.opens==(cancel?0:1));
    }
}
''')

    def test_first_double_click_starts_listening_only_after_intro_finishes(self):
        self.run_cpp(self.application()+r'''
int main(){
    for(int outcome=0;outcome<3;++outcome){
        Application app;app.Install();wzh::tutorial_pending=true;
        app.Button();app.Drain();
        assert(app.state==kDeviceStateConnecting&&app.protocol.opens==0&&!app.audio_service_.voice);
        if(outcome==2)app.Button();
        wzh::tutorial_pending=false;wzh::tutorial_resume(outcome!=1);app.Drain();
        assert(app.state==(outcome==0?kDeviceStateListening:kDeviceStateIdle));
        assert(app.protocol.opens==(outcome==0?1:0));
    }
}
''')

    def test_distinct_exit_cue_silent_stop_and_legacy_fallback(self):
        self.run_cpp(self.application()+r'''
int main(){
    auto&board=Board::GetInstance();
    for(auto state:{kDeviceStateListening,kDeviceStateSpeaking,kDeviceStateConnecting}){
        Application app;app.Install();app.Button();app.Drain();app.ListeningStateEvent();
        assert(app.audio_service_.prompt_sounds==std::vector<std::string_view>{"entry"});
        app.state=state;app.Button();app.Drain();
        assert(app.audio_service_.prompt_sounds==std::vector<std::string_view>({"entry","exit"}));
        app.StopInteraction(true);app.Drain(); // Already idle: do not repeat the exit cue.
        assert(app.audio_service_.prompts==2);
        app.Button();app.Drain();app.ListeningStateEvent();
        assert(app.audio_service_.prompt_sounds.back()=="entry");
    }
    Application silent;silent.state=kDeviceStateSpeaking;silent.StopInteraction();silent.Drain();
    assert(silent.audio_service_.prompts==0);
    board.exit_sound={}; // Boards without a custom cue retain their original behavior.
    Application legacy;legacy.state=kDeviceStateListening;legacy.StopInteraction(true);legacy.Drain();
    assert(legacy.audio_service_.prompt_sounds==std::vector<std::string_view>{"entry"});
}
''')

    def test_superseded_exit_does_not_queue_a_cue_into_the_new_session(self):
        self.run_cpp(self.application()+r'''
int main(){
    Application app;app.Install();app.state=kDeviceStateSpeaking;
    app.StopInteraction(true); // Cleanup and exit sound are still queued on the main task.
    app.state=kDeviceStateIdle;app.Button();app.Drain();app.ListeningStateEvent();
    assert(app.state==kDeviceStateListening&&!app.interaction_stopped_);
    assert(app.audio_service_.prompt_sounds==std::vector<std::string_view>{"entry"});
}
''')

    def test_ready_prompt_plays_before_non_realtime_microphone_and_upload(self):
        self.run_cpp(self.application()+r'''
int main(){
    // Auto-stop: the ready prompt is queued first, but the microphone and
    // START_LISTENING wait for the prompt's actual playback to drain.
    Application prompt;prompt.Install();prompt.Button();prompt.Drain();
    assert(prompt.state==kDeviceStateListening&&prompt.play_popup_on_listening_);
    prompt.ListeningStateEvent();
    assert(prompt.audio_service_.prompts==1&&!prompt.audio_service_.voice);
    assert(prompt.pending_listening_start_&&!prompt.play_popup_on_listening_);
    assert(prompt.protocol.listens==0);
    prompt.audio_service_.MarkDrained();
    assert(prompt.pending_listening_start_);
    prompt.pending_listening_start_=false; // The Run loop clears it before starting.
    prompt.StartListeningAudio();
    assert(prompt.audio_service_.voice&&prompt.protocol.listens==1);
    assert(prompt.audio_service_.prompts==1&&!prompt.pending_listening_start_);

    // Wake-word entry keeps the original XiaoZhi simultaneous listen/play path.
    Application wake;wake.Install();wake.Button();wake.Drain();
    wake.entry_prompt_before_listening_=false; // Popup came from a wake word.
    wake.ListeningStateEvent();
    assert(wake.audio_service_.voice&&wake.audio_service_.prompts==1);
    assert(wake.protocol.listens==1&&!wake.pending_listening_start_);

    // Realtime AEC keeps XiaoZhi's simultaneous listen/play behavior.
    Application realtime;realtime.Install();realtime.Button();realtime.Drain();
    realtime.listening_mode_=kListeningModeRealtime; // AEC-on default mode
    realtime.ListeningStateEvent();
    assert(realtime.audio_service_.voice&&realtime.audio_service_.prompts==1);
    assert(realtime.protocol.listens==1&&!realtime.pending_listening_start_);

    // Auto-stop TTS tail without a prompt: still wait for the tail to drain.
    Application tail;tail.Install();tail.Button();tail.Drain();
    tail.entry_prompt_before_listening_=false; // TTS stop, not double-click entry.
    tail.play_popup_on_listening_=false;tail.audio_service_.playback_idle=false;
    tail.ListeningStateEvent();
    assert(tail.pending_listening_start_&&!tail.audio_service_.voice);
    assert(tail.audio_service_.prompts==0&&tail.protocol.listens==0);
    tail.audio_service_.MarkDrained();tail.StartListeningAudio();
    assert(tail.audio_service_.voice&&tail.protocol.listens==1);
}
''')

    def test_first_tts_packet_survives_pending_start_and_stop_drops_uplink(self):
        self.run_cpp(self.application()+r'''
int main(){
    Application app;app.Install();app.Button();app.Drain();
    app.Tts(R"({"type":"tts","state":"start"})");
    app.protocol.audio(std::make_unique<AudioStreamPacket>());
    assert(app.audio_service_.packets==0); // Buffered until the start transition runs.
    app.Drain();
    assert(app.state==kDeviceStateSpeaking&&app.audio_service_.packets==1);
    app.protocol.audio(std::make_unique<AudioStreamPacket>());
    assert(app.audio_service_.packets==2);
    app.audio_service_.send_packets=3;
    app.StopInteraction();
    assert(app.audio_service_.send_packets==0); // Pending uplink is dropped at once.
    app.Drain();
    assert(app.state==kDeviceStateIdle&&app.audio_service_.packets==0);
    app.Tts(R"({"type":"tts","state":"start"})");app.Drain();
    assert(app.state==kDeviceStateIdle); // A late start must not resurrect Idle.
}
''')

    def test_short_reply_start_audio_and_stop_in_one_batch_preserves_the_prefix(self):
        self.run_cpp(self.application()+r'''
int main(){
    Application app;app.Install();app.Button();app.Drain();
    app.Tts(R"({"type":"tts","state":"start"})");
    app.protocol.audio(std::make_unique<AudioStreamPacket>());
    app.Tts(R"({"type":"tts","state":"stop"})");
    assert(app.early_audio_.size()==1);
    app.Drain();
    assert(app.state==kDeviceStateListening&&app.audio_service_.packets==1);
    assert(app.audio_service_.finishes==1);
    Application cancelled;cancelled.Install();cancelled.Button();cancelled.Drain();
    cancelled.Tts(R"({"type":"tts","state":"start"})");
    cancelled.protocol.audio(std::make_unique<AudioStreamPacket>());
    cancelled.Tts(R"({"type":"tts","state":"stop"})");
    cancelled.ToggleConversation();cancelled.Drain();
    assert(cancelled.state==kDeviceStateIdle&&cancelled.audio_service_.packets==0);
}
''')

    def test_external_start_failure_plays_original_prefix_in_the_same_reply(self):
        harness = self.application().replace(
            "ExternalTts* GetExternalTts(){return nullptr;}",
            "ExternalTts* external=nullptr;ExternalTts* GetExternalTts(){return external;}",
        )
        self.run_cpp(harness + r'''
struct External : ExternalTts {
    bool created=false;
    std::function<void()> while_checking;
    bool Ready() override { while_checking(); return true; }
    bool Begin(uint32_t, std::function<void(bool)>) override { return created; }
    bool Enqueue(const std::string&) override { return true; }
    void Finish() override {}
    void Cancel() override {}
};
int main(){
    External external;Board::GetInstance().external=&external;
    for (bool created : {false, true}) {
        external.created=created;
        Application app;app.Install();app.Button();app.Drain();
        external.while_checking=[&]{
            assert(app.early_audio_mutex_.try_lock());
            app.early_audio_mutex_.unlock();
            app.protocol.audio(std::make_unique<AudioStreamPacket>());
        };
        app.Tts(R"({"type":"tts","state":"start"})");
        app.protocol.audio(std::make_unique<AudioStreamPacket>());
        assert(app.early_audio_.size()==1&&app.audio_service_.packets==0);
        app.Drain();
        assert(app.state==kDeviceStateSpeaking&&app.early_audio_.empty());
        app.protocol.audio(std::make_unique<AudioStreamPacket>());
        assert(app.audio_service_.packets==(created?0:3));
    }
}
''')

    def test_flash_maintenance_blocks_new_conversation_and_recovers_after_release(self):
        self.run_cpp(self.application()+r'''
int main(){
    Application app;app.Install();auto&board=Board::GetInstance();
    board.maintenance=true;app.Button();app.Drain();
    assert(app.state==kDeviceStateIdle&&app.protocol.opens==0&&app.audio_service_.prompts==0);
    board.maintenance=false;app.Button();app.Drain();
    assert(app.state==kDeviceStateListening&&app.protocol.opens==1);
    board.maintenance=true;app.ToggleConversation();app.Drain();
    assert(app.state==kDeviceStateIdle&&!app.protocol.opened);
}
''')

    def test_explicit_start_cannot_toggle_an_existing_conversation_or_undo_a_stop(self):
        self.run_cpp(self.application()+r'''
int main(){
    Application app;app.Install();
    app.StartConversation();
    app.Button(); // Physical start wins before the scheduled phone request runs.
    app.Drain();
    assert(app.state==kDeviceStateListening&&app.protocol.opens==1&&app.protocol.closes==0);
    app.StartConversation();app.Drain();
    assert(app.state==kDeviceStateListening&&app.protocol.closes==0);
    app.Button();app.Drain();assert(app.state==kDeviceStateIdle&&app.protocol.closes==1);
    app.StartConversation();app.StopInteraction();app.Drain();
    assert(app.state==kDeviceStateIdle&&app.protocol.opens==1);
    app.StartConversation();app.StartConversation();app.Drain();
    assert(app.state==kDeviceStateListening&&app.protocol.opens==2);
}
''')

    def test_cancel_landing_after_open_check_is_not_cleared_by_listening_setup(self):
        self.run_cpp(self.application()+r'''
int main(){
    Application app;app.Install();app.Button();app.Drain();
    assert(app.state==kDeviceStateListening&&app.protocol.opened);
    // Reproduce the window between ContinueOpenAudioChannel's stop check and
    // SetListeningMode: the cancel is already pending when setup runs.
    app.state=kDeviceStateConnecting;app.StopInteraction();
    app.SetListeningMode(kListeningModeAutoStop);
    app.Drain();
    assert(app.state==kDeviceStateIdle&&!app.audio_service_.voice);
    assert(app.protocol.closes==1&&!app.protocol.opened);
}
''')

    def test_cancel_during_handshake_and_failed_open_do_not_start_microphone_or_entry_prompt(self):
        self.run_cpp(self.application()+r'''
int main(){
    Application early;early.Install();early.Button();early.ToggleConversation();early.Drain();
    assert(early.state==kDeviceStateIdle&&early.protocol.opens==0&&!early.audio_service_.voice);
    Application cancelled;cancelled.Install();
    cancelled.protocol.during_open=[&]{cancelled.ToggleConversation();assert(cancelled.interaction_stopped_);};
    cancelled.Button();cancelled.Drain();
    assert(cancelled.state==kDeviceStateIdle&&!cancelled.audio_service_.voice&&cancelled.protocol.closes==1);
    assert(cancelled.audio_service_.prompts==0&&!cancelled.play_popup_on_listening_);
    Application failure;failure.Install();failure.protocol.open_succeeds=false;
    failure.Button();failure.Drain();assert(failure.state==kDeviceStateIdle&&failure.audio_service_.prompts==0);
    failure.protocol.open_succeeds=true;failure.Button();failure.Drain();failure.StartListeningAudio();
    assert(failure.state==kDeviceStateListening&&failure.audio_service_.prompts==1);
}
''')

    def test_old_tts_close_and_stop_work_cannot_break_a_new_session_or_drop_first_syllable(self):
        self.run_cpp(self.application()+r'''
int main(){
    Application app;app.Install();app.Button();app.Drain();app.StartListeningAudio();
    app.Tts(R"({"type":"tts","state":"start"})");
    app.Tts(R"({"type":"tts","state":"sentence_start","text":"old"})");
    app.Tts(R"({"type":"stt","text":"old user speech"})");
    app.Tts(R"({"type":"llm","emotion":"happy"})");
    int emotions=Board::GetInstance().display.emotions;
    app.state=kDeviceStateSpeaking;app.Button(); // Queue old TTS first, then cancel it.
    int before=Board::GetInstance().display.messages;
    app.Drain();assert(app.state==kDeviceStateIdle);
    assert(Board::GetInstance().display.emotions==emotions);
    assert(Board::GetInstance().display.messages==before+1); // Close clears system text; old sentence is discarded.
    app.Button();app.Drain();app.StartListeningAudio();
    app.Tts(R"({"type":"tts","state":"start"})");app.Drain();
    assert(app.state==kDeviceStateSpeaking);
    app.protocol.audio(std::make_unique<AudioStreamPacket>());assert(app.audio_service_.packets==1);
    app.SpeakingStateEvent();assert(app.audio_service_.packets==1); // No reset after Speaking already admitted audio.
    int resets=app.audio_service_.resets;
    app.Tts(R"({"type":"tts","state":"start"})");app.Drain();assert(app.audio_service_.resets==resets);
    app.Tts(R"({"type":"tts","state":"stop"})");app.protocol.closed();
    app.state=kDeviceStateIdle;app.Button(); // New generation before queued old stop/close callbacks.
    app.Drain();assert(app.state==kDeviceStateListening);
    app.state=kDeviceStateSpeaking;app.StopInteraction();
    app.state=kDeviceStateIdle;app.Button(); // A superseded queued stop must not close the new channel.
    app.Drain();assert(app.state==kDeviceStateListening&&!app.interaction_stopped_);
    app.state=kDeviceStateSpeaking;app.StopInteraction();
    app.protocol.audio(std::make_unique<AudioStreamPacket>());app.Drain();
    assert(app.audio_service_.packets==0&&app.state==kDeviceStateIdle);
}
''')

    def test_three_boot_buttons_only_double_click_toggle_and_connection_wakes_pet_silently(self):
        for board in ['wzh_crawlPanda','wzh_tailRedPanda','wzh_dinosaur']:
            source=(ROOT/'main/boards'/board/(board+'.cc')).read_text()
            button=queue_function(source,'void InitializeButton(')
            mode=queue_function(source,'void InitializeConversationMode(')
            with self.subTest(board=board):
                self.run_cpp(r'''
#include <cassert>
#include <functional>
#define ESP_LOGI(...) ((void)0)
enum DeviceState{kDeviceStateIdle,kDeviceStateStarting,kDeviceStateWifiConfiguring,kDeviceStateConnecting,
 kDeviceStateListening,kDeviceStateSpeaking,kDeviceStateUpgrading,kDeviceStateFatalError,kDeviceStateAudioTesting};
namespace wzh{enum class PetControl{kWake};bool onboarding_block=false;
 bool OnboardingBlocksConversation(){return onboarding_block;}
 void NotifyIdleInteraction(){}}
struct Controller{
 int wakes=0;bool active=false,speaking=false;
 void HandlePetControl(wzh::PetControl,bool respond){assert(!respond);++wakes;}
 void SetMaintenance(bool){}void SetConversationActive(bool x){active=x;}void SetSpeaking(bool x){speaking=x;}
};
struct Application{
 DeviceState state=kDeviceStateIdle;int toggles=0;
 std::function<void(DeviceState,DeviceState)>listener;
 static Application&GetInstance(){static Application a;return a;}
 DeviceState GetDeviceState(){return state;}void ToggleConversation(){++toggles;}
 void AddDeviceStateChangeListener(decltype(listener) f){listener=f;}
};
struct Button{std::function<void()>click,double_click;
 void OnClick(std::function<void()>f){click=f;}void OnDoubleClick(std::function<void()>f){double_click=f;}};
struct Board{
    bool maintenance=false;bool IsAudioMaintenanceActive(){return maintenance;}
    struct Console {bool maintenance_active(){return false;}} web_console_;
    Button boot_button_;Controller controller_;int configs=0;void EnterWifiConfigMode(){++configs;}
__BUTTON__
__MODE__
};
int main(){
 Board b;b.InitializeButton();b.InitializeConversationMode();auto&app=Application::GetInstance();
 assert(!b.boot_button_.click&&app.toggles==0&&b.configs==0);
 b.boot_button_.double_click();b.boot_button_.double_click();assert(app.toggles==2);
 wzh::onboarding_block=true;b.boot_button_.double_click();assert(app.toggles==2);
 wzh::onboarding_block=false;
 app.state=kDeviceStateWifiConfiguring;assert(!b.boot_button_.click&&b.configs==0&&app.toggles==2);
 app.listener(kDeviceStateIdle,kDeviceStateConnecting);assert(b.controller_.wakes==1&&b.controller_.active);
 app.listener(kDeviceStateConnecting,kDeviceStateListening);app.listener(kDeviceStateListening,kDeviceStateSpeaking);
 assert(b.controller_.wakes==1&&b.controller_.speaking);
 app.listener(kDeviceStateSpeaking,kDeviceStateIdle);assert(!b.controller_.active&&!b.controller_.speaking);
}
'''.replace('__BUTTON__',button).replace('__MODE__',mode))

    def test_prompt_producer_stops_after_reset_instead_of_enqueuing_old_remainder(self):
        method=queue_function((ROOT/'main/audio/audio_service.cc').read_text(),'void AudioService::PlaySound(')
        self.run_cpp(r'''
#include <cassert>
#include <cstring>
#include <cstdint>
#include <functional>
#include <memory>
#include <string_view>
#include <optional>
#include <vector>
struct AudioStreamPacket{int sample_rate=0,frame_duration=0;std::vector<uint8_t>payload;};
struct OggDemuxer{
 std::function<void(const uint8_t*,int,size_t)>callback;
 void OnDemuxerFinished(decltype(callback)f){callback=f;}void Reset(){}
 void Process(const uint8_t*p,size_t n){for(int i=0;i<5;++i)callback(p,16000,n);}
};
struct AudioService{
 enum class PlaybackSource { kRegular,kShutdown };
 uint32_t generation=7;int accepted=0,rejected=0;bool cancel=false;
 uint32_t GetPlaybackGeneration(){return generation;}
 bool PushPacketToDecodeQueue(std::unique_ptr<AudioStreamPacket>p,bool wait,uint32_t expected,PlaybackSource){
  assert(wait&&p->sample_rate==16000&&p->frame_duration==60&&!p->payload.empty());
  if(expected!=generation){++rejected;return false;}
  ++accepted;if(cancel)++generation;return true;
 }
 void PlaySound(const std::string_view&,std::optional<uint32_t> expected=std::nullopt,
                PlaybackSource source=PlaybackSource::kRegular);
};
'''+method+r'''
int main(){
 AudioService ordinary;ordinary.PlaySound("opus");assert(ordinary.accepted==5&&ordinary.rejected==0);
 AudioService stale;stale.PlaySound("opus",6);assert(stale.accepted==0&&stale.rejected==0);
 AudioService cancelled;cancelled.cancel=true;cancelled.PlaySound("opus");
 assert(cancelled.accepted==1&&cancelled.rejected==1);
}
''')

    def test_output_worker_drops_cancelled_pcm_and_old_motion_envelope(self):
        method=queue_function((ROOT/'main/audio/audio_service.cc').read_text(),'void AudioService::AudioOutputTask(')
        self.run_cpp(r'''
#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <vector>
#include "/home/wzh/program/ESP32/zylz_project/test_xiaozhi_Final/main/audio/audio_playout_buffer.h"
#define ESP_LOGW(...) ((void)0)
constexpr unsigned AUDIO_POWER_CHECK_INTERVAL_MS=1000;
void esp_timer_stop(void*){}void esp_timer_start_periodic(void*,unsigned){}
struct AudioTask{uint32_t playback_generation=7,timestamp=0;std::vector<int16_t>pcm={500,1000};};
struct Codec{
 void ResetOutputProcessing(){}
 bool enabled=false;int writes=0;
 std::function<void()>enable,write;
 int output_sample_rate(){return 16000;}
 bool output_enabled(){return enabled;}void EnableOutput(bool x){enabled=x;if(enable)enable();}
 void OutputData(std::vector<int16_t>&){++writes;if(write)write();}
};
struct AudioService{
 Codec codec;Codec*codec_=&codec;void*audio_power_timer_=nullptr;
 std::mutex audio_queue_mutex_;std::condition_variable audio_queue_cv_;
 std::deque<AudioTask>audio_playback_queue_;
 std::deque<int>audio_decode_queue_;
 std::atomic<bool>service_stopped_{false};uint32_t playback_generation_=7;
 bool playback_input_finished_=false;
 AudioPlayoutBuffer playout_buffer_;
 uint32_t BufferedPrefixMsLocked(uint32_t)const{return 0;}
 size_t max_playback_tasks_=6;
 bool buffered_playback_=true;
 bool output_in_flight_=false;
 float output_fast_env_=0,output_slow_env_=0;
 std::function<void(float,float)>output_audio_level_listener_; bool report_level_at_write_start_=false;
 std::chrono::steady_clock::time_point last_output_time_;
 struct{int playback_count=0;}debug_statistics_;
 struct{std::function<void()>on_playback_drained;}callbacks_;
 uint32_t GetPlaybackGeneration(){return playback_generation_;}
 bool MarkPlaybackDrainedLocked(){return audio_playback_queue_.empty()&&!output_in_flight_;}
 void AudioOutputTask();
};
'''+method+r'''
int main(){
 for(bool early:{false,true})for(int cancellation=0;cancellation<3;++cancellation){
  AudioService service;int levels=0,clears=0,drained=0;
  service.report_level_at_write_start_=early;
  service.audio_playback_queue_.push_back(AudioTask{});
  service.output_audio_level_listener_=[&](float level,float){
   if(level==0){++clears;return;}
   assert(level>.03f);++levels;
  };
  service.callbacks_.on_playback_drained=[&]{++drained;};
  service.codec.enable=[&]{if(cancellation==1){++service.playback_generation_;service.service_stopped_=true;}};
  service.codec.write=[&]{
   assert(levels==(early?1:0)); // The driver may block until this frame plays.
   if(cancellation==2)++service.playback_generation_;
   service.service_stopped_=true;
  };
  service.AudioOutputTask();
  assert(service.codec.writes==(cancellation==1?0:1));
  assert(levels==(cancellation==0||(early&&cancellation==2)?1:0));
  assert(clears==(early&&cancellation==2?1:0));
  assert(service.debug_statistics_.playback_count==(cancellation==0?1:0));
  assert(drained==1&&!service.output_in_flight_);
 }
}
''')
