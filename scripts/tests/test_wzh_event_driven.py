"""Run the production motion-task loops with a clock, queue and hardware substitute."""
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


def function_body(text, marker):
    start = text.index(marker)
    opening = text.index('{', start)
    depth = 1
    end = opening + 1
    while depth:
        depth += (text[end] == '{') - (text[end] == '}')
        end += 1
    return text[start:end]


HARNESS = r'''
#include <algorithm>
#include <atomic>
#include <cassert>
#include <cinttypes>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <iterator>
#include "wzh_pet_behavior.h"
#include "wzh_protection.h"
#include "wzh_startup_greeting.h"
#include "wzh_sound_choreography.h"
#include "wzh_quiet_center.h"
#include "wzh_speech_intent.h"
#include "wzh_system_prompts.h"
#include "__DINO_SPEECH_MOTION__"
uint32_t clock_ms = 30000;
unsigned esp_random(){return 0;}
int irnd(int){return 0;}
// Run production loops with a deterministic clock and real choreography/cadence.
// Cover the opening burst, the 30-second gaps through minute five, and the
// return to the legacy 2-3 minute cadence.
constexpr uint32_t kIdleTestDurationMs = 900000U;
constexpr uint32_t kLongRecordingTestDurationMs = 45000U;
int scenario = 0, auto_sounds = 0, stops = 0;
int animations = 0, sounds = 0, writes = 0, releases = 0, invites = 0, post_interaction_sounds = 0;
uint32_t previous_autoplay_end = 0;
unsigned spaced_shows = 0, dense_releases = 0;
uint32_t last_pose_write = 0;
int tutorial_audio=0,tutorial_clips=0,tutorial_sound_moves=0,last_tutorial_clip=-1,voice_outputs=0;
int startup_sounds = 0, startup_gestures = 0, startup_fallbacks = 0, failed_pwm_writes = 0;
uint32_t startup_at=0, gesture_at=0;
int startup_completion_notifications=0, idle_checks_after_startup=0;
int touch_prompts=0;
namespace wzh {
void RequestInteractionPrompt(InteractionPrompt prompt,bool){assert(prompt>=InteractionPrompt::kTouchAck);++touch_prompts;}
void MarkStartupGreetingComplete(){++startup_completion_notifications;}
bool StartupGreetingFinished(){return startup_completion_notifications>0;}
bool StartupOnboardingPending(){return scenario==16;} bool IsOnboardingActive(){return scenario==16||scenario==19||scenario==20||scenario==21;} bool IsOnboardingVoiceMotionActive(){return (scenario==19||scenario==20)&&clock_ms>=40000&&clock_ms<45000;} bool IdleMissVoiceMotionActive(){return scenario==21&&clock_ms>=40000&&clock_ms<45000;} uint32_t IdleInteractionGeneration(){return scenario==22&&clock_ms>=200000?1:0;} bool StartupGreetingAudioReady(){return (scenario!=10 || clock_ms>=61000) && (scenario!=15 || clock_ms>=50000);}
}
constexpr int kDeviceStateIdle=0,kDeviceStateListening=1;
struct AudioService {
    bool IsVoiceDetected(){return false;}
    bool IsAudioProcessorRunning(){return false;}
    bool IsPlaybackIdle(){if(wzh::StartupGreetingFinished())++idle_checks_after_startup;return true;}
};
struct Application { static Application& GetInstance(){static Application app;return app;}
 int GetDeviceState(){return kDeviceStateIdle;} bool IsVoiceEnrollmentActive() const {return scenario==13 && clock_ms>=40000 && clock_ms<43000;}
 bool IsExternalVoicePreviewActive() const {return false;} AudioService& GetAudioService(){static AudioService a;return a;} };
bool inject = false, injected = false, inject_interaction = false;
struct Finished {};
uint32_t esp_log_timestamp() { return clock_ms; }
int64_t esp_timer_get_time() { return int64_t(clock_ms) * 1000; }
void vTaskDelay(uint32_t ticks) {
    clock_ms += ticks;
    // The long-recording scenario spans one 26.5 s clip and the following gap.
    const auto duration = scenario == 5 ? kLongRecordingTestDurationMs : kIdleTestDurationMs;
    if (clock_ms >= 30000U + duration) throw Finished{};
}
using TickType_t=uint32_t;
TickType_t xTaskGetTickCount(){return clock_ms;}
void vTaskDelayUntil(TickType_t* next,uint32_t dt){*next+=dt;vTaskDelay(*next>clock_ms?*next-clock_ms:0);}
#define pdMS_TO_TICKS(ms) (ms)
constexpr int pdTRUE = 1;
constexpr int kTickMs = 20, kIdleUpdateMs = 20;
constexpr uint32_t kShortSoundMaxMs = 4200;
constexpr int BODY_COUNT = 6, C_PLAYFUL_CRAWL = 19, C_PLAYFUL_CRAWL_BOTH = 20;
constexpr int C_BABY_PADDLE = 11, C_PLAYFUL_WELCOME = 33, C_BABY_CALL=12, C_PLAYFUL_PAW_DRUM=13, C_BABY_WIGGLE=14, C_PLAYFUL_RIBBON=15;
constexpr int SERVO_HEAD_DEFAULT = 90, SERVO_LEFT_ARM_DEFAULT = 90, SERVO_RIGHT_ARM_DEFAULT = 90;
constexpr int SERVO_TAIL_LR_DEFAULT = 90, SERVO_TAIL_UD_DEFAULT = 90, SERVO_TAIL_UD_MIN = 55;
constexpr int SERVO_NECK_TILT_DEFAULT = 70, SERVO_NECK_LEAN_DEFAULT = 90, SERVO_HEAD_TURN_DEFAULT = 90;
const char* TAG = "test";
template<class... T> void fake_log(const T&...) {}
#define ESP_LOGI(...) fake_log(__VA_ARGS__)
#define ESP_LOGD(...) fake_log(__VA_ARGS__)
#define ESP_LOGW(...) fake_log(__VA_ARGS__)
namespace wzh { using MotionData = SoundPlayback; }
using PandaMotionData = wzh::MotionData;
using DinoMotionData = wzh::MotionData;
struct Pose {
    float head = 90, left_arm = 90, right_arm = 90, tail_lr = 90, tail_ud = 90;
    float neck_tilt = 70, neck_lean = 90, head_turn = 90;
};
namespace wzh_panda { using Pose = ::Pose; }
enum class Behaviour { kIdle, kCurious, kAmbient, kPlayful };
constexpr int8_t kShortSoundFamily[][3] = {
    {12, 13, 14}, {12, 13, 14}, {12, 13, 14}, {12, 13, 14},
};
enum class Action { kDiscover, kAffection, kHappy, kProud, kEat, kListen, kStartled, kSleepy, kShakeHead };
using DinoAction = Action;
using PandaAction = Action;
using DinoBodyAction = Action;
using PandaBodyAction = Action;
struct DinoSoundSelection {};
namespace wzh_dino {
enum class MotionEase {kSmooth,kFastOut,kLinear};
constexpr int kKeep=0x7fffffff;
struct Keyframe{int neck_tilt,neck_lean,head_turn,tail_ud,tail_lr;uint16_t duration_ms;MotionEase ease;};
struct MotionClip{const char* name;const Keyframe* frames;uint8_t count;bool authored_dynamics=false;};
}
#include "__REFERENCE_HEADER__"
using wzh_dino::MotionClip;
const MotionClip reference_clips[]={
    {"ref-discover",reference_motion::kDiscoverFrames,std::size(reference_motion::kDiscoverFrames)},
    {"ref-affection",reference_motion::kAffectionFrames,std::size(reference_motion::kAffectionFrames)},
    {"ref-happy",reference_motion::kHappyFrames,std::size(reference_motion::kHappyFrames)},
    {"ref-proud",reference_motion::kProudCallFrames,std::size(reference_motion::kProudCallFrames)},
    {"ref-eat",reference_motion::kEatFrames,std::size(reference_motion::kEatFrames)},
    {"ref-listen",reference_motion::kListenFrames,std::size(reference_motion::kListenFrames)},
    {"ref-startled",reference_motion::kStartledFrames,std::size(reference_motion::kStartledFrames)},
    {"ref-sleepy",reference_motion::kSleepyFrames,std::size(reference_motion::kSleepyFrames)},
};
const MotionClip kSneezeClip=reference_clips[0];
struct ClipSet{const MotionClip* clips;unsigned count;};
const ClipSet kActionClips[]={{&reference_clips[0],1},{&reference_clips[1],1},{&reference_clips[2],1},{&reference_clips[3],1},
    {&reference_clips[4],1},{&reference_clips[5],1},{&reference_clips[6],1},{&reference_clips[7],1}};
const auto& kSoundActionClips=kActionClips;
constexpr float kCompactRoarTailAngles[]={166};
struct ActionRequest {
    Action action = Action::kDiscover;
    bool with_local_sound = true, is_body = false, speech_bound = false;
    int test_gpio = -1;
    uint32_t created_ms = 0, generation = 0;
    wzh::PetPriority priority = wzh::PetPriority::kExplicit;
    wzh::PetInteraction interaction = wzh::PetInteraction::kNone; uint8_t tutorial_step = 0;
};
ActionRequest pending;
bool queued = false;
unsigned uxQueueMessagesWaiting(void*){return queued?1:0;}
void xQueueReset(void*) { queued = false; }
int xQueueReceive(void*, ActionRequest* out, int) {
    if (!queued) return 0;
    *out = pending; queued = false; return pdTRUE;
}
struct Audio {
    uint32_t start=0, end=0, sequence=0, duration=2000;
    bool Start() {
        if(Playing()) return false;
        start=clock_ms;duration=scenario==5?26514:2000;end=start+duration;++sequence;++sounds;
        return true;
    }
    bool PlayAutonomousSound(bool include_ambient=true,uint32_t ambient_percent=100,
                             bool=true,bool=false) {
        (void)include_ambient;(void)ambient_percent;
        if(!Start()) return false;
        if(scenario==0&&previous_autoplay_end){
            assert(clock_ms-previous_autoplay_end>=2000);
            if(clock_ms>=150000&&clock_ms<330000){
                assert(clock_ms-previous_autoplay_end>=30000);
                assert(clock_ms-last_pose_write>=25000); // Centered hold, with PWM released.
                ++spaced_shows;
            }
        }
        previous_autoplay_end=end;
        ++auto_sounds;if(scenario==22&&clock_ms>=202000&&clock_ms<240000)++post_interaction_sounds;return true;
    }
    int SoundCountByCategory(const char*) { return 12; }
    int FindSoundIndex(const char*) { return 32; }
    bool PlayIndex(int) {
        if (scenario==23||scenario==24) {
            // Accept the queued greeting, then discard it without publishing local PCM.
            if (Playing()) return false;
            end=clock_ms+40;
        } else if (!Start()) {
            return false;
        }
        ++startup_sounds; startup_at=clock_ms; return true;
    }
    bool Playing() { return end>clock_ms; }
    void StopPlayback() { end=0; ++stops; }
    wzh::MotionData GetMotionData() {
        wzh::MotionData data;
        const bool startup_queue_only=(scenario==23||scenario==24)&&startup_at&&clock_ms<=startup_at+40;
        data.playing=Playing()&&!startup_queue_only;data.audible=data.playing;
        data.sequence=sequence;data.duration_ms=duration;data.elapsed_ms=clock_ms-start;
        data.score=wzh::FindSoundScore("Cute_baby_panda_voca");return data;
    }
    wzh::MotionData GetTtsMotionData() { wzh::MotionData data; data.playing=(scenario==19||scenario==20||scenario==21)&&clock_ms>=40000&&clock_ms<45000; data.audible=data.playing; data.level=.4f; return data; }
    bool PlayForAction(Action, DinoSoundSelection* = nullptr) { return Start(); }
    bool PlayInteractionSound(wzh::PetInteraction) {
        if(scenario==27)return false;
        if((scenario==17||scenario==18)&&injected){++tutorial_audio;} return Start(); }
} audio;
struct Output {
    bool powered() const { return rail; }
    bool rail=false;
    uint32_t faults() { return scenario==25&&clock_ms>=35000&&clock_ms<46000 ? unsigned(wzh::kLowBattery) : 0U; }
    bool blocked() { return faults()||(scenario==7&&clock_ms<60000)||(scenario>=8&&scenario!=14&&scenario!=19&&scenario!=21&&clock_ms<47000)||(scenario==14&&clock_ms<36000); }
    void Release() { ++releases;if(rail&&clock_ms<150000)++dense_releases;rail=false; }
    void SetFault(int, bool) {}
};
class Controller {
public:
    wzh::PetBehavior pet_;
    wzh::QuietCenter<__AXES__> quiet_center_;
    std::atomic<bool> speech_tail_{false}, center_requested_{false};
    std::atomic<int64_t> speech_started_us_{0};
    std::atomic<wzh::SpeechIntent> speech_intent_{wzh::SpeechIntent::kNeutral};
    wzh::SpeechIntent GetSpeechIntent()const{return speech_intent_.load();}
    void ClearSpeechHints(){speech_intent_.store(wzh::SpeechIntent::kNeutral);}
    void SettleToCenter(uint32_t);
    wzh::InteractionMotionSelector interaction_motion_;
    Audio* audio_ = &audio;
    Output servo_output_;
    std::atomic<bool> shutdown_requested_{false}, stop_audio_requested_{false};
    std::atomic<bool> conversation_active_{false}, speaking_{false}, request_active_{false};
    std::atomic<bool> flash_performance_active_{false}, sky_roar_active_{false};
    std::atomic<bool> tutorial_feedback_pending_{false};std::atomic<uint32_t> tutorial_feedback_requested_ms_{0};
    int last_sky_roar_clip_index_=0;
    std::atomic<uint32_t> intent_generation_{0};
    std::atomic<int64_t> last_request_us_{0};
    std::atomic<wzh::PetPriority> running_priority_{wzh::PetPriority::kSensor};
    std::atomic<float> output_audio_level_{0}, output_audio_attack_{0};
    std::atomic<int64_t> output_audio_updated_us_{0};
    float audio_motion_level_ = 0, audio_motion_emphasis_ = 0, request_gain_ = 1;
    bool audio_motion_active_ = false;
    void* action_queue_ = this;
    bool clip_active_ = false, running_speech_bound_ = false;
    uint32_t running_generation_ = 0, last_motion_ms_ = 0;
    Pose pose_, last_output_pose_, current_pose_;
    std::atomic<int> pending_expression_{-1};
    void ParkForShutdown() { servo_output_.Release(); }
    void Task();
    bool UpdateConversationMotion();
    wzh_dino::SpeechMotion speech_motion_;
    wzh::SoundChoreography sound_motion_;
    wzh::AutoplayCadence autoplay_;
    wzh::IdleCadence idle_life_;
    bool autonomous_playback_=false,tutorial_motion_active_=false,tutorial_audio_active_=false;
    bool UpdateSoundMotion(__SOUND_MOTION_ARGS__);
    void CancelSoundMotion();
    void SetConversationActive(bool);
    void TriggerAction(Action, bool, wzh::PetPriority) { ++invites; }
    void PollInteraction(uint32_t now) {
        if ((scenario==17||scenario==18) && now>=52000 && !injected) {
            injected=queued=true;pending.created_ms=now;pending.interaction=wzh::PetInteraction::kTouch1;
            pending.is_body=true;pending.tutorial_step=scenario==18?3:0;pending.generation=intent_generation_.load();
            tutorial_feedback_pending_.store(true);tutorial_feedback_requested_ms_.store(now);
        }
        if (scenario==12 && now>=40000 && !injected) {
            injected=true;SetConversationActive(true);
        }
        if (scenario==12 && now>=43000 && conversation_active_.load())
            SetConversationActive(false);
        if (scenario==9 && now>=46000) last_request_us_.store(int64_t(now)*1000);
        if (((scenario==11&&now>=48000) || (scenario==24&&startup_at&&now>=startup_at+20)) && !injected) {
            injected=queued=true;last_request_us_.store(int64_t(now)*1000);
            pending.created_ms=now;pending.interaction=wzh::PetInteraction::kTouch1;
            pending.is_body=true;pending.generation=intent_generation_.load();
        }
        if (((scenario==3&&now>=39500) || scenario==5 || (scenario==27&&now>=52000)) && !injected) {
            injected=queued=true;pending.created_ms=now;
            pending.interaction=wzh::PetInteraction::kTouch1;pending.is_body=true;
            pending.generation=intent_generation_.load();
        }
        if (scenario==4&&now>=42000) {
            pet_.Control(wzh::PetControl::kStop,now);
            stop_audio_requested_.store(true);
        }
    }
    bool MotionInterrupted() { return false; }
    void SetServoAngles(int, int, int) { ++writes; }
    bool SetPose(const std::array<float,5>&,const std::array<float,5>* = nullptr) {
        if(scenario==26&&startup_at&&startup_fallbacks==0){
            ++failed_pwm_writes;servo_output_.rail=false;return false;
        }
        ++writes;last_pose_write=clock_ms;servo_output_.rail=true;
        if(wzh::IsOnboardingVoiceMotionActive()||wzh::IdleMissVoiceMotionActive())++voice_outputs;
        return true;
    }
    void OutputPose(const Pose&) { ++writes; last_pose_write=clock_ms; servo_output_.rail=true;
        if(scenario==17&&injected&&audio_&&audio_->Playing())++tutorial_sound_moves;
    }
    int clip_ticks_ = 0;
    void StartClip(int id, uint32_t) { ++animations;if((scenario==17||scenario==18)&&injected){++tutorial_clips;if(last_tutorial_clip<0)last_tutorial_clip=id;} clip_active_ = true; clip_ticks_ = 0; }
    void UpdatePlayer(uint32_t) {
        if (!clip_active_) return;
        ++writes;
        OutputPose(pose_);
        if (++clip_ticks_ >= 250) clip_active_ = false;
    }
    int BodyClipId(Action) { return 0; }
    int ActionToBehaviour(Action) { return 0; }
    int ChooseClip(int) { return 0; }
    int ChooseClip(Behaviour) { return 0; }
    Behaviour ClassifySound(int) { return Behaviour::kIdle; }
    int ChooseOfflineSoundClip(int,wzh::SoundKind,uint32_t);
    int C_COUNT = 28;
    Pose ApplyAudioMotion(const Pose& p, const wzh::MotionData& m, uint32_t) { if(m.playing && (wzh::IsOnboardingVoiceMotionActive()||wzh::IdleMissVoiceMotionActive()))++voice_outputs; return p; }
    void AddMicroMotion(Pose&, uint32_t, float) {}
    void RunServoTest(int) { ++animations; }
    void RunBodyAction(Action) { ++animations;if(scenario==18&&injected){++tutorial_clips;last_tutorial_clip=C_COUNT;} }
    void RunInteraction(wzh::PetInteraction) { ++animations;if(scenario==17&&injected)++tutorial_clips; }
    void RunTutorialTouch() { ++animations; }
    void RunSoundAction(Action, const DinoSoundSelection&) { ++animations; }
    void RunAction(Action action, int = 0, bool = false, const int* = nullptr) {
        ++animations;
        if (action==Action::kHappy && startup_gestures) ++startup_fallbacks;
    }
    const int* PickSoundClip(Action) { return nullptr; }
    const MotionClip* PickClip(Action action) { return kActionClips[static_cast<unsigned>(action)].clips; }
    const MotionClip* PickPulse() { return &reference_clips[0]; }
    void RunPulse(const MotionClip&) { ++animations; }
    const MotionClip* PickSkyRoarClip(uint32_t,const wzh::SoundPlayback* = nullptr){return &reference_clips[3];}
};
__SOUND_METHODS__
__TASK__
__CONVERSATION__
int main(int argc, char** argv) {
    scenario=argc>1?std::atoi(argv[1]):0;
    Controller controller;
    if(scenario==1)controller.pet_.Control(wzh::PetControl::kQuiet,clock_ms);
    if(scenario==2)controller.SetConversationActive(true);
    if(scenario==6)controller.pet_.SetMaintenance(true);
    try { controller.Task(); } catch (const Finished&) {}
    if(scenario==0){
        assert(auto_sounds>=20&&auto_sounds<=60&&writes>100);
        assert(dense_releases>=15&&spaced_shows>=4&&spaced_shows<=5);
    }
    if(scenario==1||scenario==2||scenario==6){assert(auto_sounds==0&&sounds==0);}
    if(scenario==3){assert(auto_sounds>=1&&sounds>auto_sounds);}
    if(scenario==4){assert(sounds==auto_sounds&&stops>=1);}
    if(scenario==5){assert(sounds>=1&&auto_sounds<=1&&writes>100);}
    if(scenario==7){assert(auto_sounds>=1);}
    if(scenario==8){assert(startup_sounds==1&&startup_gestures==1&&startup_at==gesture_at&&startup_fallbacks==0);}
    if(scenario==8){assert(startup_completion_notifications==1&&idle_checks_after_startup==0);}
    if(scenario==12||scenario==13){assert(startup_sounds==0 && startup_gestures==0);}
    if(scenario==9){assert(startup_gestures==1);}
    if(scenario==10){assert(startup_sounds==0 && startup_gestures==0); }
    if(scenario==11){assert(startup_gestures==1&&(startup_sounds==0||stops>=1));}
    if(scenario==14){assert(startup_gestures==1&&gesture_at-30000<10000&&startup_sounds==1);}
    if(scenario==15){assert(startup_gestures==1&&gesture_at>=50000&&startup_sounds==1&&startup_at>=50000);}
    if(scenario==17){assert(tutorial_audio>=1&&!controller.tutorial_feedback_pending_.load());
        if(__AXES__==3)assert(tutorial_sound_moves>0);}
    if(scenario==18){assert(tutorial_audio>=1&&tutorial_clips>=1&&last_tutorial_clip==28&&!controller.tutorial_feedback_pending_.load());}
    if(scenario==19||scenario==21)assert(voice_outputs>0);
    if(scenario==20)assert(voice_outputs==0);
    if(scenario==22)assert(post_interaction_sounds>=2);
    if(scenario==16){assert(startup_gestures==1&&startup_sounds==0&&auto_sounds==0);}
    if (scenario==23) assert(startup_gestures==1&&startup_sounds==1&&startup_fallbacks==1);
    if (scenario==24) assert(startup_gestures==1&&startup_sounds==1&&startup_fallbacks==0&&injected);
    if (scenario==25) assert(startup_gestures==0&&startup_sounds==0);
    if (scenario==26) assert(startup_gestures==1&&startup_sounds==1&&failed_pwm_writes>0&&startup_fallbacks==1);
    if (scenario==27) assert(touch_prompts==1&&animations>0);
}
'''

class WzhEventDrivenTest(unittest.TestCase):
    def test_production_tasks_coverage_preemption_modes_and_long_recordings(self):
        compiler = shutil.which('g++')
        if not compiler:
            self.skipTest('g++ required')
        reference_header = ROOT / 'main/boards/wzh_dinosaur/dinosaur_reference_motion.h'
        speech_header = reference_header.with_name('dinosaur_speech_motion.h')
        for board, stem, cls in [('wzh_crawlPanda','panda','PandaController'),
                                 ('wzh_tailRedPanda','panda','PandaController'),
                                 ('wzh_dinosaur','dinosaur','DinosaurController')]:
            source=(ROOT/'main/boards'/board/(stem+'_controller.cc')).read_text()
            methods='\n'.join(function_body(source, marker).replace(cls+'::','Controller::')
                for marker in ['void '+cls+'::CancelSoundMotion()', 'bool '+cls+'::UpdateSoundMotion(', 'void '+cls+'::SettleToCenter('])
            if board=='wzh_crawlPanda':
                methods += '\n'+function_body(source,'int PandaController::ChooseOfflineSoundClip(').replace(cls+'::','Controller::')
            if stem == 'dinosaur':
                methods += '\n'+function_body(source,'bool DinosaurController::UpdateConversationMotion(').replace(cls+'::','Controller::')
            task=function_body(source,'void '+cls+'::Task()').replace(cls+'::','Controller::')
            task=task.replace('wzh::StartupGreetingGate startup(now_ms);', 'wzh::StartupGreetingGate startup(now_ms); if (scenario < 8) startup.Accepted();').replace('wzh::StartupGreetingGate startup(startup_origin_ms);', 'wzh::StartupGreetingGate startup(startup_origin_ms); if (scenario < 8) startup.Accepted();')
            task=task.replace('ESP_LOGI(TAG, "Startup gesture started");', '++startup_gestures; gesture_at=now_ms;')
            conversation=function_body(source,'void '+cls+'::SetConversationActive(').replace(cls+'::','Controller::')
            harness = (HARNESS.replace('__REFERENCE_HEADER__', str(reference_header))
                       .replace('__DINO_SPEECH_MOTION__', str(speech_header))
                       .replace('__AXES__', '5' if stem == 'dinosaur' else '3')
                       .replace('__SOUND_MOTION_ARGS__', 'uint32_t, bool&' if stem == 'dinosaur' else 'uint32_t')
                       .replace('__TASK__', task)
                       .replace('__CONVERSATION__', conversation)
                       .replace('__SOUND_METHODS__', methods))
            with self.subTest(board=board), tempfile.TemporaryDirectory() as directory:
                cpp = Path(directory) / 'task.cc'
                cpp.write_text(harness)
                exe = cpp.with_suffix('')
                result = subprocess.run(
                    [compiler, '-std=c++17', '-pthread', '-Wall', '-Wextra', '-Werror',
                     '-I', str(ROOT / 'main/boards/common/wzh'), str(cpp), '-o', str(exe)],
                    capture_output=True, text=True,
                )
                self.assertEqual(result.returncode, 0, result.stderr)
                # A fresh process per scenario resets the harness's fake hardware and clock.
                scenarios = [*range(23), 25, 27]
                if stem == 'dinosaur':
                    scenarios.extend((23, 24, 26))
                for scenario in scenarios:
                    with self.subTest(scenario=scenario):
                        result = subprocess.run([str(exe), str(scenario)],
                                                capture_output=True, text=True, timeout=15)
                        self.assertEqual(result.returncode, 0, result.stderr)
