"""Offline prompt-pack validation, CMake symbol selection and production worker tests."""
import importlib.util
import json
import math
import os
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile
import unittest
from contextlib import nullcontext
from unittest import mock

ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location('system_prompts', ROOT/'scripts/audio/prepare_wzh_system_prompts.py')
prompts = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(prompts)


class PromptPackTest(unittest.TestCase):
    def fixture(self, directory, profile='dinosaur'):
        directory.mkdir()
        manifest = prompts.load_manifest()
        files = {}
        for key, text in manifest['prompts'].items():
            path = directory/(key+'.ogg')
            # Container fixture only, NOT a recording of the requested voice.
            shutil.copyfile(ROOT/'main/assets/common/success.ogg', path)
            files[key] = {'text': text, 'sha256': prompts.sha256(path)}
        pack = {'schema': 1, 'profile': profile, 'provider': 'fixture', 'voice_id': 'test-tone',
                'requested_voice': manifest['profiles'][profile]['requested_voice'],
                'identity_confirmed': False, 'files': files}
        (directory/'pack.json').write_text(json.dumps(pack))
        return pack

    def test_identity_mismatch_is_explicit_and_changes_are_rejected(self):
        with tempfile.TemporaryDirectory() as tmp:
            directory = Path(tmp)/'pack'
            pack = self.fixture(directory)
            with self.assertRaisesRegex(ValueError, 'confirmed'):
                prompts.validate_pack(directory, 'dinosaur')
            with mock.patch.object(prompts, 'inspect_audio', return_value=0.5):
                prompts.validate_pack(directory, 'dinosaur', True)
                with self.assertRaisesRegex(ValueError, 'profile'):
                    prompts.validate_pack(directory, 'panda', True)
                (directory/'0.ogg').write_bytes(b'changed')
                with self.assertRaisesRegex(ValueError, 'checksum'):
                    prompts.validate_pack(directory, 'dinosaur', True)
            pack['provider'] = 'edge'
            pack['identity_confirmed'] = True
            (directory/'pack.json').write_text(json.dumps(pack))
            with self.assertRaisesRegex(ValueError, 'Edge'):
                prompts.validate_pack(directory, 'dinosaur')

    def test_incomplete_pack_and_stale_transcripts_are_rejected(self):
        with tempfile.TemporaryDirectory() as tmp:
            directory = Path(tmp)/'pack'
            pack = self.fixture(directory)
            pack['files']['activation']['text'] = 'stale text'
            (directory/'pack.json').write_text(json.dumps(pack))
            with mock.patch.object(prompts, 'inspect_audio', return_value=0.5):
                with self.assertRaisesRegex(ValueError, 'transcript'):
                    prompts.validate_pack(directory, 'dinosaur', True)
            (directory/'activation.ogg').unlink()
            with self.assertRaisesRegex(ValueError, 'Missing'):
                prompts.validate_pack(directory, 'dinosaur', True)

    def test_failed_generation_never_publishes_or_overwrites(self):
        with tempfile.TemporaryDirectory() as tmp:
            output = Path(tmp)/'out'
            with self.assertRaisesRegex(ValueError, 'exactly one'):
                prompts.prepare_pack(output, 'panda', 'import', source_dir=tmp, voice_id='authorized')
            self.assertFalse(output.exists())
            output.mkdir()
            (output/'keep').write_text('existing')
            with self.assertRaisesRegex(ValueError, 'already exists'):
                prompts.prepare_pack(output, 'panda', 'edge')
            self.assertEqual((output/'keep').read_text(), 'existing')
            with self.assertRaisesRegex(ValueError, 'alternatives'):
                prompts.prepare_pack(Path(tmp)/'other', 'panda', 'edge', confirm_identity=True)

    def test_network_failure_does_not_leave_a_pack_or_claim_target_identity(self):
        with tempfile.TemporaryDirectory() as tmp:
            output = Path(tmp)/'edge-output'
            with mock.patch.object(prompts, 'edge_source', side_effect=RuntimeError('service unavailable')):
                with self.assertRaises(RuntimeError):
                    prompts.prepare_pack(output, 'panda', 'edge')
            self.assertFalse(output.exists())
            self.assertEqual(list(Path(tmp).iterdir()), [])

    @unittest.skipUnless(shutil.which('ffmpeg') and shutil.which('ffprobe'), 'FFmpeg required')
    def test_volcengine_session_routes_the_named_voice_and_stages_a_valid_pack(self):
        manifest = prompts.load_manifest()
        manifest['prompts'] = {'success': '我准备好啦！'}
        voice = manifest['profiles']['panda']['volcengine_voice_id']
        protocol = prompts.volcengine_tts
        wav_pcm = b''.join(struct.pack('<h', int(5000 * math.sin(2 * math.pi * 440 * i / 24000)))
                           for i in range(7200))

        class Session:
            session_id = None

            def __init__(self):
                self.events = []
                self.responses = []

            def reply(self, event, payload=b'{}', kind=0x94):
                identifier = self.session_id
                header = b'\x11' + bytes([kind]) + b'\x00\x00'
                self.responses.append(header + struct.pack('>II', event, len(identifier)) +
                                      identifier + struct.pack('>I', len(payload)) + payload)

            def send(self, packet):
                assert packet[:4] == b'\x11\x14\x10\x00'
                event, length = struct.unpack_from('>II', packet, 4)
                self.events.append(event)
                identifier = packet[12:12 + length]
                (size,) = struct.unpack_from('>I', packet, 12 + length)
                data = json.loads(packet[16 + length:])
                assert size == len(packet) - 16 - length
                if event == protocol.START_SESSION:
                    self.session_id = identifier
                    assert data['req_params']['speaker'] == voice
                    assert data['req_params']['audio_params'] == {'format': 'pcm', 'sample_rate': 24000}
                    self.reply(protocol.SESSION_STARTED)
                elif event == protocol.TASK_REQUEST:
                    assert identifier == self.session_id
                    assert data['req_params']['text'] == manifest['prompts']['success']
                    self.reply(protocol.TTS_AUDIO, wav_pcm, kind=0xb4)
                elif event == protocol.FINISH_SESSION:
                    self.reply(protocol.SESSION_FINISHED, b'{"status_code":20000000}')

            def recv(self, *, timeout):
                assert timeout > 0
                return self.responses.pop(0)

        session = Session()
        with tempfile.TemporaryDirectory() as tmp, mock.patch.object(
                protocol, 'connect', return_value=nullcontext(session)):
            output = Path(tmp)/'volcengine'
            pack = prompts.prepare_pack(output, 'panda', 'volcengine', manifest=manifest,
                                        api_key='fixture-credential')
            self.assertEqual(session.events, [100, 200, 102])
            self.assertEqual(pack['files']['success']['source_metadata']['voice_id'], voice)
            self.assertEqual(prompts.validate_pack(output, 'panda', manifest=manifest), pack)
            self.assertNotIn('fixture-credential', (output/'pack.json').read_text())
            pack['files']['success']['source_metadata']['resource_id'] = 'different-resource'
            (output/'pack.json').write_text(json.dumps(pack))
            with self.assertRaisesRegex(ValueError, 'wrong Volcengine'):
                prompts.validate_pack(output, 'panda', manifest=manifest)
        with self.assertRaisesRegex(ValueError, 'invalid protocol frame'):
            protocol.response_frame(b'\x11\x94')

    def test_generated_pack_levels_must_match_the_unified_target(self):
        with tempfile.TemporaryDirectory() as tmp:
            directory = Path(tmp)/'pack'
            pack = self.fixture(directory)
            pack['files']['power_off']['rms_dbfs'] = -19.5
            pack['files']['power_off']['tempo'] = 0.92
            (directory/'pack.json').write_text(json.dumps(pack))
            with mock.patch.object(prompts, 'inspect_audio', return_value=0.5), \
                    mock.patch.object(prompts, 'analyze_level', return_value=(-24.0, -6.0)):
                with self.assertRaisesRegex(ValueError, 'unified target'):
                    prompts.validate_pack(directory, 'dinosaur', True)
            with mock.patch.object(prompts, 'inspect_audio', return_value=0.5), \
                    mock.patch.object(prompts, 'analyze_level', return_value=(-19.6, -1.6)):
                prompts.validate_pack(directory, 'dinosaur', True)
            pack['files']['power_off']['tempo'] = 1.0
            (directory/'pack.json').write_text(json.dumps(pack))
            with self.assertRaisesRegex(ValueError, 'tempo'):
                prompts.validate_pack(directory, 'dinosaur', True)

    @unittest.skipUnless(shutil.which('ffmpeg') and shutil.which('ffprobe'), 'FFmpeg required')
    def test_real_conversion_and_import_without_any_network(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            source = root/'sources'
            source.mkdir()
            subprocess.run(['ffmpeg', '-v', 'error', '-f', 'lavfi', '-i',
                            'sine=frequency=440:duration=0.3', str(source/'power_off.wav')],
                           check=True, capture_output=True)
            manifest = prompts.load_manifest()
            manifest['prompts'] = {'power_off': manifest['prompts']['power_off']}
            output = root/'pack'
            prompts.prepare_pack(output, 'panda', 'import', source, 'fixture-tone', manifest=manifest)
            with self.assertRaisesRegex(ValueError, 'confirmed'):
                prompts.validate_pack(output, 'panda', manifest=manifest)
            pack = prompts.validate_pack(output, 'panda', True, manifest)
            self.assertGreater(pack['files']['power_off']['duration_seconds'], 0.2)
            self.assertEqual(pack['voice_id'], 'fixture-tone')
            manifest['max_duration_seconds']['power_off'] = 0.1
            with self.assertRaisesRegex(ValueError, 'duration'):
                prompts.validate_pack(output, 'panda', True, manifest)

    @unittest.skipUnless(shutil.which('cmake') and shutil.which('ffmpeg') and shutil.which('ffprobe'),
                         'CMake and FFmpeg required')
    def test_cmake_embeds_only_selected_profile_without_duplicate_symbols(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            interactions = prompts.load_manifest(ROOT/'main/assets/wzh_interaction_prompts.json')
            for profile in ['dinosaur', 'panda']:
                self.fixture(root/profile, profile)
            for board, profile in [('DINOSAUR', 'dinosaur'), ('CRAWLPANDA', 'panda'), ('TAILREDPANDA', 'panda')]:
                project = root/board
                project.mkdir()
                assets = project/'main/assets'
                assets.mkdir(parents=True)
                for name in ('common', 'locales'):
                    (assets/name).symlink_to(ROOT/'main/assets'/name, target_is_directory=True)
                (project/'CMakeLists.txt').write_text(f'''
cmake_minimum_required(VERSION 3.20)
project(prompt_selection NONE)
set(PROJECT_DIR "{ROOT}")
set(CONFIG_BOARD_TYPE_WZH_{board} TRUE)
set(CONFIG_WZH_SYSTEM_PROMPT_ROOT "{root}")
set(CONFIG_WZH_SYSTEM_PROMPT_ALLOW_ALTERNATIVE TRUE)
file(GLOB LANG_SOUNDS "{ROOT}/main/assets/locales/zh-CN/*.ogg")
file(GLOB COMMON_SOUNDS "{ROOT}/main/assets/common/*.ogg")
include("{ROOT}/scripts/cmake/wzh_system_prompts.cmake")
execute_process(COMMAND python3 "{ROOT}/scripts/gen_lang.py" --language zh-CN
    --output "{assets}/lang_config.h" ${{WZH_EXTRA_COMMON_ARGS}}
    COMMAND_ERROR_IS_FATAL ANY)
set(NAMES "")
file(WRITE "${{CMAKE_BINARY_DIR}}/selected.txt" "")
foreach(SOUND IN LISTS LANG_SOUNDS COMMON_SOUNDS)
    get_filename_component(NAME "${{SOUND}}" NAME)
    if(NAME IN_LIST NAMES)
        message(FATAL_ERROR "duplicate embedded symbol: ${{NAME}}")
    endif()
    list(APPEND NAMES "${{NAME}}")
    file(APPEND "${{CMAKE_BINARY_DIR}}/selected.txt" "${{SOUND}}\\n")
endforeach()
''')
                output = project/'host-config'
                result = subprocess.run(['cmake', '-S', str(project), '-B', str(output)],
                                        capture_output=True, text=True, timeout=90)
                self.assertEqual(result.returncode, 0, result.stdout+result.stderr)
                selected = (project/'host-config/selected.txt').read_text().splitlines()
                staged = output/'wzh_voice_assets'
                for key in prompts.load_manifest()['prompts']:
                    path = staged/(key+'.ogg')
                    self.assertIn(str(path), selected)
                    self.assertEqual(path.read_bytes(), (root/profile/path.name).read_bytes())
                header = (assets/'lang_config.h').read_text()
                for key in prompts.profile_prompts(interactions, profile):
                    path = staged/(key+'.ogg')
                    self.assertIn(str(path), selected)
                    self.assertEqual(path.read_bytes(),
                                     (ROOT/'main/assets/wzh_interaction_voices'/profile/path.name).read_bytes())
                    self.assertEqual(header.count(f'OGG_{key.upper()} {{'), 1)
                self.assertIn(str(ROOT/'main/assets/common/popup.ogg'), selected)
                self.assertFalse(any('/'+('panda' if profile=='dinosaur' else 'dinosaur')+'/' in p
                                     for p in selected))
                if board == 'CRAWLPANDA':
                    source = root/profile/'power_off.ogg'
                    restored = (ROOT/'main/assets/wzh_system_voices'/profile/source.name).read_bytes()
                    self.assertNotEqual((staged/source.name).read_bytes(), restored)
                    source.write_bytes(restored)
                    os.utime(source, (1, 1))
                    pack_path = source.with_name('pack.json')
                    pack = json.loads(pack_path.read_text())
                    pack['files']['power_off']['sha256'] = prompts.sha256(source)
                    pack_path.write_text(json.dumps(pack))
                    result = subprocess.run(['cmake', '-S', str(project), '-B', str(output)],
                                            capture_output=True, text=True, timeout=90)
                    self.assertEqual(result.returncode, 0, result.stdout+result.stderr)
                    self.assertEqual((staged/source.name).read_bytes(), restored)
                    self.assertGreater((staged/source.name).stat().st_mtime, source.stat().st_mtime)


class PromptWorkerTest(unittest.TestCase):
    def compile_run(self, program, stubs=None):
        if not shutil.which('g++'):
            self.skipTest('g++ required')
        with tempfile.TemporaryDirectory() as tmp:
            directory = Path(tmp)
            for name, text in (stubs or {}).items():
                path = directory/name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text(text)
            source = directory/'test.cc'
            source.write_text(program)
            executable = directory/'test'
            result = subprocess.run(['g++', '-std=c++17', '-pthread', '-Wall', '-Wextra', '-Werror',
                                     '-I', str(directory), '-I', str(ROOT/'main/boards/common/wzh'),
                                     str(source), '-o', str(executable)], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            result = subprocess.run([str(executable)], capture_output=True, text=True, timeout=15)
            self.assertEqual(result.returncode, 0, result.stderr)

    def test_touch_prompts_match_each_panda_sensor_layout(self):
        self.compile_run(r'''
#include "wzh_system_prompts.h"
using wzh::TouchPromptFor;
using P = wzh::PetInteraction;
using Cue = wzh::InteractionPrompt;
static_assert(TouchPromptFor(P::kTouch1) == Cue::kTouchHead);
static_assert(TouchPromptFor(P::kTouch1, true) == Cue::kTouchHead);
static_assert(TouchPromptFor(P::kTouch2) == Cue::kTouchPlay);
static_assert(TouchPromptFor(P::kTouch2, true) == Cue::kTouchBack);
static_assert(TouchPromptFor(P::kTouch3) == Cue::kTouchBack);
static_assert(TouchPromptFor(P::kTouch3, true) == Cue::kTouchPlay);
static_assert(TouchPromptFor(P::kTouch4) == Cue::kTouchBack);
static_assert(TouchPromptFor(P::kTouch4, true) == Cue::kTouchPlay);
static_assert(TouchPromptFor(P::kHeld, true) == Cue::kTouchBack);
int main(){}
''')

    def test_low_battery_repeats_after_ten_minutes_and_handles_recovery(self):
        self.compile_run(r'''
#include <cassert>
#include <cstdint>
#include "wzh_system_prompts.h"
int main(){
 wzh::LowBatteryPromptGate gate;
 gate.Observe(false,true);assert(!gate.Take(0));
 gate.Observe(true,true);assert(gate.Take(100)&&!gate.Take(100));
 assert(!gate.Take(600099));assert(gate.Take(600100));
 gate.Observe(false,false);assert(!gate.Take(1200100));
 gate.Observe(true,true);assert(gate.Take(1200100));
 gate.RetryAfterInterruption();assert(gate.Take(1200200));
 gate.Observe(true,false);assert(!gate.Take(1200300));
 gate.Observe(true,true);assert(gate.Take(1200400));
 wzh::LowBatteryPromptGate wrap;wrap.Observe(true,true);
 const uint32_t start=UINT32_MAX-100;
 assert(wrap.Take(start));assert(!wrap.Take(start+599999U));
 assert(wrap.Take(start+600000U));
}
''')

    def test_production_worker_shutdown_drain_timeout_and_battery_checks(self):
        self.compile_run(r'''
#include <atomic>
#include <cassert>
#include <cstdint>
#include <functional>
#include <optional>
#include <string_view>
#include <thread>
#define CONFIG_WZH_SYSTEM_PROMPTS 1
#define CONFIG_BOARD_TYPE_WZH_DINOSAUR 1
#define CONFIG_WZH_DINOSAUR_AT_DIAGNOSTIC 1
asm(".pushsection .rodata\n"
    ".global _binary_cellular_to_wifi_ogg_start, _binary_cellular_to_wifi_ogg_end\n"
    "_binary_cellular_to_wifi_ogg_start:\n"
    ".ascii \"cellular\"\n"
    "_binary_cellular_to_wifi_ogg_end:\n"
    ".popsection\n");
#define ESP_LOGE(...) ((void)0)
#define ESP_LOGW(...) ((void)0)
#define ESP_LOGI(...) ((void)0)
#define pdMS_TO_TICKS(ms) (ms)
constexpr int pdPASS=1;
uint32_t clock_ms=0;bool inside_worker=false,drive_worker=true,cancel_at_worker_delay=false;
bool cancel_shutdown_after_play=false;
unsigned worker_turns=1;
struct StopWorker{};
void (*entry)(void*)=nullptr;
uint32_t esp_log_timestamp(){return clock_ms;}
int xTaskCreate(void(*callback)(void*),const char*,int,void*,int,void*){entry=callback;return pdPASS;}
void vTaskDelay(unsigned);
constexpr int kDeviceStateIdle=0,kDeviceStateWifiConfiguring=2;
struct Audio {
 enum class PlaybackSource { kRegular,kShutdown };
 uint32_t generation=0,until=0,drained=0;int low=0,off=0,wifi=0,warning=0,resets=0,help=0,offline=0,connecting=0,touch=0,cellular=0;bool stalled=false;
 std::string_view last_sound;
 void settle(){if(!stalled&&until&&clock_ms>=until){++drained;until=0;}}
 void EnableWakeWordDetection(bool){}
 void EnableVoiceProcessing(bool){}
 uint32_t GetPlaybackGeneration(){return generation;}
 uint32_t GetPlaybackDrainedCount(){settle();return drained;}
 bool IsPlaybackIdle(){settle();return until==0;}
 bool IsAudioProcessorRunning(){return false;}
 void ResetDecoder(std::optional<uint32_t> expected={},PlaybackSource =PlaybackSource::kRegular){
  if(expected&&*expected!=generation)return;
  settle();++generation;++resets;until=0;
 }
 void PlaySound(std::string_view sound,std::optional<uint32_t> expected={},PlaybackSource =PlaybackSource::kRegular){
  if(expected&&*expected!=generation)return;
  last_sound=sound;
  if(sound=="wifi"){++wifi;until=clock_ms+500;}
  else if(sound=="off"){
   ++off;until=clock_ms+1200;
   // Simulate an application-side reset landing right after enqueue.
   if(cancel_shutdown_after_play){cancel_shutdown_after_play=false;++generation;++resets;until=0;}
  }else if(sound=="warning"){++warning;until=clock_ms+500;}
  else if(sound=="help"){++help;until=clock_ms+500;}
  else if(sound=="offline"){++offline;until=clock_ms+500;}
  else if(sound=="cellular"){++cellular;until=clock_ms+500;}
  else if(sound=="connecting"){++connecting;until=clock_ms+500;}
  else if(sound=="touch"||sound=="close"||sound=="nuzzle"||sound=="more"||sound=="back"||sound=="tickle"){++touch;until=clock_ms+500;}
  else{++low;until=clock_ms+500;}
 }
};
using AudioService=Audio;
struct Application {
 int state=0;Audio audio;bool configured=true;
 static Application& GetInstance(){static Application app;return app;}
 Audio& GetAudioService(){return audio;}int GetDeviceState(){return state;}
 bool HasConversationServiceConfiguration(){return configured;}
 bool IsVoiceEnrollmentActive(){return false;}
 bool IsExternalVoicePreviewActive(){return false;}
 bool IsConversationRecovering(){return false;}
 void Schedule(std::function<void()> callback){callback();}
};
struct Board {
 bool maintenance=false,network=false,cellular=false,local_pending=false;
 static Board& GetInstance(){static Board board;return board;}
 bool IsAudioMaintenanceActive(){return maintenance;}
 bool IsNetworkAvailable(){return network;}
 bool IsLocalPlaybackPending(){return local_pending;}
 bool UsesCellularNetwork(){return cellular;}
};
namespace Lang{namespace Sounds{constexpr std::string_view
 OGG_BOOT_HELLO="on",OGG_BOOT_PLAY="on",OGG_WELCOME="on",OGG_POWER_ON="on",OGG_POWER_OFF="off",OGG_LOW_BATTERY="low",OGG_WIFICONFIG="wifi",
 OGG_OVERHEAT="warning",OGG_MOTION_BLOCKED="warning",OGG_OFFLINE_HELP="help",
 OGG_OFFLINE_CHAT="offline",OGG_SERVICE_CONNECTING="connecting",OGG_TOUCH_NUZZLE="nuzzle",OGG_TOUCH_CLOSE="close",OGG_TOUCH_BACK="back",
 OGG_TOUCH_MORE="more",OGG_TOUCH_TICKLE="tickle",OGG_TOUCH_ACK="touch";}}
inline unsigned esp_random(){return 1;}
#include "wzh_onboarding_store.h"
namespace wzh {bool PeekOnboardingProgress(OnboardingProgress&){return true;} int onboarding_starts=0;bool IsOnboardingActive(){return false;}
bool OnboardingBlocksConversation(){return false;}
 void StartOnboarding(){++onboarding_starts;}void StopOnboarding(){}
 void StartIdlePower(std::function<void()>){}void StopIdlePower(){}}
#include "''' + str(ROOT/'main/boards/common/wzh/wzh_system_prompts.cc') + r'''"
void run_worker(unsigned turns=1){
 worker_turns=turns;inside_worker=true;try{entry(nullptr);}catch(StopWorker&){}inside_worker=false;
}
void vTaskDelay(unsigned ms){
 if(inside_worker){
  if(--worker_turns==0)throw StopWorker{};
  clock_ms+=ms;
  if(cancel_at_worker_delay){cancel_at_worker_delay=false;Application::GetInstance().audio.ResetDecoder();}
  return;
 }
 clock_ms+=ms;if(drive_worker)run_worker();
}
int main(){
 auto& app=Application::GetInstance();auto& audio=app.audio;
 wzh::StartSystemPrompts();assert(entry&&wzh::onboarding_starts==0);
 // A normal startup voltage check is visible but does not occupy the speaker.
 wzh::ObserveStartupProtection(wzh::StartupProtectionNotice::kCheckingBattery);
 run_worker();
 assert(wzh::StartupProtectionMessage()[0] && audio.low==0 && audio.warning==0);
 // A confirmed fault waits for its audio turn and only plays once.
 wzh::ObserveStartupProtection(wzh::StartupProtectionNotice::kLowBattery);
 app.state=1;run_worker();assert(audio.low==0);app.state=0;
 run_worker();assert(audio.low==1);clock_ms+=1000;run_worker();assert(audio.low==1);
 wzh::ObserveStartupProtection(wzh::StartupProtectionNotice::kNone);
 wzh::ObserveSystemPromptBattery(true,false);
 wzh::ObserveStartupProtection(wzh::StartupProtectionNotice::kOverheat);
 run_worker();assert(audio.warning==1);clock_ms+=1000;run_worker();assert(audio.warning==1);
 wzh::ObserveStartupProtection(wzh::StartupProtectionNotice::kMotionBlocked);
 wzh::ObserveStartupProtection(wzh::StartupProtectionNotice::kNone);run_worker();
 assert(audio.warning==1);audio.low=0;audio.until=0;clock_ms=0;
 // Startup audio and asynchronous queue resets must finish before the prompt.
 audio.until=1000;wzh::RequestWifiSetupPrompt();clock_ms=700;run_worker();assert(audio.wifi==0);
 audio.ResetDecoder();clock_ms=1100;run_worker();assert(audio.wifi==0);
 wzh::MarkPowerOnPromptQueued();
 wzh::MarkStartupGreetingComplete();wzh::MarkStartupGreetingComplete();
 assert(wzh::onboarding_starts==1);run_worker();assert(audio.wifi==1);
 clock_ms=1700;run_worker();assert(audio.wifi==1);
 // A provisioning request that arrives while activation or a conversation
 // owns the device must survive until the worker can obtain an idle window.
 wzh::RequestWifiSetupPrompt();app.state=1;run_worker(3);assert(audio.wifi==1);
 app.state=0;clock_ms=2500;run_worker();assert(audio.wifi==2);
 clock_ms=3100;run_worker();assert(audio.wifi==2);
 // The same request is still bounded: a stale startup prompt must not fire
 // minutes later after the user has already started using the device.
 audio.until=0;wzh::RequestWifiSetupPrompt();app.state=1;clock_ms+=46000;run_worker();
 app.state=0;clock_ms+=600;run_worker();assert(audio.wifi==2);
 // Selected 4G becoming ready cancels a queued prompt even while busy.
 auto& board=Board::GetInstance();board.cellular=true;
 wzh::RequestWifiSetupPrompt();app.state=1;board.network=true;run_worker();
 board.network=false;app.state=0;clock_ms+=600;run_worker();assert(audio.wifi==2);
 // A request received while already online also stays silent on both transports.
 for(bool cellular:{false,true}){
  board.cellular=cellular;board.network=true;wzh::RequestWifiSetupPrompt();
  clock_ms+=600;run_worker();assert(audio.wifi==2);
 }
 // Offline Wi-Fi still gets the setup instruction.
 board.cellular=false;board.network=false;wzh::RequestWifiSetupPrompt();
 board.local_pending=true;clock_ms+=600;run_worker();assert(audio.wifi==2);
 board.local_pending=false;run_worker();assert(audio.wifi==3);
 using Prompt=wzh::InteractionPrompt;
 clock_ms+=600;
 wzh::RequestInteractionPrompt(Prompt::kOfflineHelp);
 wzh::RequestInteractionPrompt(Prompt::kTouchAck);
 app.state=1;run_worker();assert(audio.help==0);
 app.state=0;run_worker();assert(audio.help==1&&audio.touch==0);
 // A channel-opening transition cancels the active hint's playback generation.
 const auto help_generation=audio.generation;
 wzh::CancelInteractionPrompt();assert(audio.IsPlaybackIdle()&&audio.generation==help_generation+1);
 wzh::RequestInteractionPrompt(Prompt::kOfflineHelp);
 run_worker();assert(audio.help==1);
 // An explicit offline chat attempt gets feedback even when DHCP wins the race.
 wzh::RequestInteractionPrompt(Prompt::kOfflineChat);
 board.local_pending=true;board.network=true;clock_ms+=2500;
 run_worker();assert(audio.offline==0);
 board.local_pending=false;run_worker();assert(audio.offline==1);
 clock_ms+=6000;board.network=false;
 wzh::RequestInteractionPrompt(Prompt::kOfflineChat);
 wzh::CancelInteractionPrompt();run_worker();assert(audio.offline==1);
 wzh::RequestInteractionPrompt(Prompt::kCellularToWifi);
 board.local_pending=true;clock_ms+=2500;run_worker();assert(audio.cellular==0);
 board.local_pending=false;run_worker();assert(audio.cellular==1);
 clock_ms+=600;run_worker();
 wzh::RequestInteractionPrompt(Prompt::kTouchAck);
 app.state=1;clock_ms+=2001;run_worker();
 app.state=0;run_worker();assert(audio.touch==0);
 wzh::RequestInteractionPrompt(Prompt::kTouchAck);
 run_worker();assert(audio.touch==1);
 clock_ms+=1000;
 wzh::RequestInteractionPrompt(Prompt::kTouchHead);run_worker();assert(audio.touch==1);
 clock_ms+=5000;
 wzh::RequestInteractionPrompt(Prompt::kTouchHead);run_worker();assert(audio.touch==2);
 const auto first_head=audio.last_sound;
 assert(first_head=="close"||first_head=="nuzzle");
 clock_ms+=6000;wzh::RequestInteractionPrompt(Prompt::kTouchHead);run_worker();
 assert(audio.touch==3&&audio.last_sound!=first_head);
 clock_ms+=6000;wzh::RequestInteractionPrompt(Prompt::kTouchBack);run_worker();
 assert(audio.touch==4&&(audio.last_sound=="back"||audio.last_sound=="more"));
 clock_ms+=600;run_worker();
 clock_ms=0;audio.until=0;
 wzh::ObserveSystemPromptBattery(true,true);
 app.state=1;run_worker();assert(audio.low==0);
 app.state=0;Board::GetInstance().maintenance=true;run_worker();assert(audio.low==0);
 Board::GetInstance().maintenance=false;
 board.local_pending=true;run_worker();assert(audio.low==0);board.local_pending=false;
 std::atomic<bool> held{false},release{false};
 std::thread other([&]{std::lock_guard<std::mutex> lock(wzh::PromptAudioGate());
  held=true;while(!release.load())std::this_thread::yield();});
 while(!held.load())std::this_thread::yield();
 run_worker();assert(audio.low==0);release=true;other.join();
 run_worker();assert(audio.low==1);
 clock_ms=1000;run_worker();assert(audio.low==1);
 // Real worker loop: cancellation after the producer returned must re-arm the
 // reminder, not silently consume the episode. The second loop retries it.
 wzh::ObserveSystemPromptBattery(true,false);wzh::ObserveSystemPromptBattery(true,true);
 cancel_at_worker_delay=true;run_worker(2);assert(audio.low==3);
 // A reminder that already finished must not be re-armed by a reset that lands
 // before the worker's next poll (e.g. entering conversation right after).
 wzh::ObserveSystemPromptBattery(true,false);wzh::ObserveSystemPromptBattery(true,true);
 clock_ms+=1000;drive_worker=false;run_worker();assert(audio.low==4);
 clock_ms+=1000;audio.ResetDecoder();run_worker();assert(audio.low==4);
 run_worker();assert(audio.low==4);
 // Continued low voltage repeats only once the interval has elapsed and
 // the device is idle, even if the deadline passed during conversation.
 clock_ms+=600000;app.state=1;run_worker();assert(audio.low==4);
 app.state=0;run_worker();assert(audio.low==5);run_worker();assert(audio.low==5);
 clock_ms+=1000;run_worker();
 drive_worker=true;
 wzh::BeginSystemPromptShutdown();wzh::ObserveSystemPromptBattery(true,false);
 wzh::ObserveSystemPromptBattery(true,true);run_worker();assert(audio.low==5);
 int battery_checks=0;const auto started=clock_ms;
 assert(wzh::PlayShutdownPromptAndWait([&](){++battery_checks;}));
 assert(audio.off==1&&clock_ms-started>=1200&&battery_checks>=1);
 // A reset that discards the first attempt must not power off silently: the
 // prompt is re-queued and the second sentence completes before release.
 cancel_shutdown_after_play=true;const int off_before_retry=audio.off;
 assert(wzh::PlayShutdownPromptAndWait([&](){++battery_checks;}));
 assert(audio.off==off_before_retry+2);
 audio.stalled=true;const auto timeout_start=clock_ms;
 assert(!wzh::PlayShutdownPromptAndWait([&](){++battery_checks;}));
 assert(clock_ms-timeout_start==8000&&audio.resets>=3);
 audio.stalled=false;drive_worker=false;const auto unscheduled_start=clock_ms;
 assert(!wzh::PlayShutdownPromptAndWait([&](){++battery_checks;}));
 assert(clock_ms-unscheduled_start==8000);
 const int off_before=audio.off;run_worker();assert(audio.off==off_before);
}
''', {name: '' for name in ['application.h', 'board.h', 'assets/lang_config.h',
                            'esp_random.h', 'esp_log.h', 'freertos/FreeRTOS.h', 'freertos/task.h']})

    def test_all_product_power_paths_keep_critical_cutoff_silent(self):
        for board, stem in [('wzh_crawlPanda', 'panda'), ('wzh_tailRedPanda', 'panda'),
                            ('wzh_dinosaur', 'dinosaur')]:
            source = (ROOT/'main/boards'/board/(stem+'_power.cc')).read_text()
            self.assertIn('ObserveSystemPromptBattery(now >= 15000 && battery_protection_.ready()', source)
            self.assertIn('PlayShutdownPromptAndWait([this]() { ReadBattery(', source)
            emergency = source.split('::EmergencyShutdown() {', 1)[1].split('battery_sampling()', 1)[0]
            self.assertNotIn('PlaySound', emergency)
            self.assertNotIn('PlayShutdownPrompt', emergency)

    def test_every_product_build_enables_the_prompt_pack_and_shutdown_path(self):
        for board, stem in [('wzh_crawlPanda', 'panda'), ('wzh_tailRedPanda', 'panda'),
                            ('wzh_dinosaur', 'dinosaur')]:
            config = json.loads((ROOT/'main/boards'/board/'config.json').read_text())
            builds = config['builds']
            self.assertTrue(builds, board)
            for build in builds:
                self.assertIn('CONFIG_WZH_SYSTEM_PROMPTS=y', build['sdkconfig_append'],
                              f'{board}/{build["name"]} would ship the old prompts')
            source = (ROOT/'main/boards'/board/(stem+'_power.cc')).read_text()
            shutdown = source[source.index('::Shutdown()'):source.index('::EmergencyShutdown()')]
            # Legacy and product voice packs share the same bounded worker;
            # disabling the replacement pack must not restore a 700 ms cutoff.
            self.assertIn('wzh::BeginSystemPromptShutdown();', shutdown)
            self.assertIn('wzh::PlayShutdownPromptAndWait(', shutdown)
            self.assertNotIn('700', shutdown)
            self.assertNotIn('PlaySound(', shutdown)



if __name__ == '__main__':
    unittest.main()
