"""Exercise BLE onboarding wait/restart behavior using the real worker."""
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
COMMON = ROOT / 'main/boards/common/wzh'


class OnboardingPlayerTest(unittest.TestCase):
    def test_ble_waits_release_worker_and_online_chapter_gates_first_chat(self):
        if not shutil.which('g++'):
            self.skipTest('g++ required')
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / 'freertos').mkdir(); (root / 'assets').mkdir()
            (root / 'freertos/FreeRTOS.h').write_text('''#pragma once
#include <cstdint>
using TickType_t=uint32_t;
#define pdMS_TO_TICKS(v) (v)
#define pdPASS 1
''')
            (root / 'freertos/task.h').write_text('''#pragma once
#include "FreeRTOS.h"
int xTaskCreate(void(*)(void*),const char*,int,void*,int,void*);
TickType_t xTaskGetTickCount();void vTaskDelay(TickType_t);void vTaskDelete(void*);
''')
            (root / 'esp_log.h').write_text('''#pragma once
template<class... T>void log_stub(T...){ }
#define ESP_LOGE(...) log_stub(__VA_ARGS__)
#define ESP_LOGI(...) log_stub(__VA_ARGS__)
#define ESP_LOGW(...) log_stub(__VA_ARGS__)
''')
            (root / 'wifi_manager.h').write_text('''#pragma once
extern bool wifi_online;
struct WifiManager{static WifiManager& GetInstance(){static WifiManager w;return w;}
 bool IsConnected(){return wifi_online;}};
''')
            (root / 'board.h').write_text('''#pragma once
#include <cstdint>
struct Board{static Board& GetInstance(){static Board b;return b;}
 bool cellular=false,online=true;
 bool UsesCellularNetwork()const{return cellular;}
 bool HasCellularModem()const{return cellular;}
 bool IsNetworkAvailable()const{return online;}
 bool IsNetworkProbing()const{return false;}
 bool TriggerOnboardingFeedback(uint8_t){return true;}
 bool IsOnboardingFeedbackPending()const{return false;}
 bool IsAudioMaintenanceActive(){return false;}bool IsLocalPlaybackPending(){return false;}};
''')
            names = ('INTRO TOUCH MOTION CMD1 NET_INVITE WAKE AP PAGE CONNECTED ABILITY '
                     'INTERRUPT CLONE FAREWELL').split()
            (root / 'assets/lang_config.h').write_text(
                '#pragma once\n#include <string_view>\nnamespace Lang { namespace Sounds {\n' +
                '\n'.join('constexpr std::string_view OGG_' + name + '="' + name + '";'
                          for name in names) + '\n}}\n')
            (root / 'application.h').write_text('''#pragma once
#include <cstdint>
#include <string_view>
#include <functional>
#include <vector>
extern uint32_t clock_ms;
constexpr int kDeviceStateIdle=0,kDeviceStateConnecting=1;
struct Audio{uint32_t until=0,generation=1;std::vector<std::string_view> played;
 bool IsPlaybackIdle(){return clock_ms>=until;}bool IsAudioProcessorRunning(){return false;}
 uint32_t GetPlaybackGeneration(){return generation;}
 void ResetDecoder(uint32_t current){if(current==generation){++generation;until=0;}}
 void PlaySound(std::string_view sound,uint32_t){played.push_back(sound);until=clock_ms+100;}};
struct Application{Audio audio;int state=kDeviceStateIdle;std::function<void()> scheduled;static Application& GetInstance(){static Application a;return a;}
 int GetDeviceState(){return state;}Audio& GetAudioService(){return audio;}
 void Schedule(std::function<void()> fn){scheduled=fn;}};
''')
            (root / 'test.cc').write_text(r'''
#include <cassert>
#include <cstdint>
#include "wzh_onboarding_store.h"
uint32_t clock_ms=0;bool wifi_online=false,fail_create=false,fail_load=false,fail_save=false;
void(*worker)(void*)=nullptr;
int xTaskCreate(void(*fn)(void*),const char*,int,void*,int,void*){
 if(fail_create)return 0;
 worker=fn;return 1;}
uint32_t xTaskGetTickCount(){return clock_ms;}
void (*on_delay)()=nullptr;
void vTaskDelay(uint32_t ms){clock_ms+=ms;assert(clock_ms<500000);if(on_delay)on_delay();}
void vTaskDelete(void*){}
namespace wzh {
OnboardingProgress saved;
bool LoadOnboardingProgress(OnboardingProgress& p){if(fail_load)return false;p=saved;p.Resume();return true;}
bool SaveOnboardingProgress(const OnboardingProgress& p){if(fail_save)return false;saved=p;return true;}
}
#include "wzh_onboarding.cc"
void run(){assert(worker);auto fn=worker;worker=nullptr;fn(nullptr);}
int main(){
 using namespace wzh;
 StartOnboarding();assert(worker && OnboardingBlocksConversation());run();
 assert(saved.step==7 && !worker && !IsOnboardingActive() && OnboardingBlocksConversation());
 const auto& intro=Application::GetInstance().audio.played;
 assert(intro.size()==7&&intro[3]=="CMD1"&&intro[5]=="WAKE"&&intro[6]=="AP");
 NotifyOnboarding(OnboardingEvent::kBleConnected);assert(worker);run();
 assert(saved.step==7 && !worker && !IsOnboardingActive() && OnboardingBlocksConversation());
 assert(intro.size()==8&&intro.back()=="PAGE");
 NotifyOnboarding(OnboardingEvent::kWifiRequest);assert(worker);run();
 assert(saved.step==8 && !worker && !OnboardingBlocksConversation() && IsOnboardingIntroPending());
 NotifyOnboarding(OnboardingEvent::kNetworkConnected);
 NotifyOnboarding(OnboardingEvent::kServiceReady);assert(!worker);
 NotifyOnboarding(OnboardingEvent::kServiceLost);
 NotifyOnboarding(OnboardingEvent::kNetworkLost);
 assert(!worker);
 NotifyOnboarding(OnboardingEvent::kNetworkConnected);assert(!worker);
 NotifyOnboarding(OnboardingEvent::kServiceConfigured);assert(!worker);
 auto& app=Application::GetInstance();app.state=kDeviceStateConnecting;
 int handoff=0;
 auto resume=[&](bool played){handoff=played?1:-1;};
 assert(DeferOnboardingConversation(resume));
 on_delay=[](){NotifyOnboarding(OnboardingEvent::kNetworkLost);on_delay=nullptr;};
 run();assert(!worker&&saved.step==8&&handoff==0&&app.scheduled);
 app.scheduled();app.scheduled={};assert(handoff==-1);
 NotifyOnboarding(OnboardingEvent::kNetworkConnected);
 NotifyOnboarding(OnboardingEvent::kServiceConfigured);
 assert(DeferOnboardingConversation(resume));run();
 assert(handoff==-1&&app.scheduled);app.scheduled();assert(handoff==1);
 app.state=kDeviceStateIdle;
 assert(saved.Done() && !worker && !IsOnboardingActive() && !OnboardingBlocksConversation());
 assert(intro.size()==14);
 // A failed task allocation keeps the guide pending and can be retried.
 saved=OnboardingProgress{};started.store(false);stopping.store(false);wifi_online=false;
 ble_connected.store(false);wifi_requested.store(false);wifi_narrated.store(false);
 service_verified.store(false);
 fail_create=true;worker=nullptr;StartOnboarding();assert(!worker && OnboardingBlocksConversation());
 fail_create=false;TryResumeOnboarding();assert(worker);run();assert(saved.step==7);
 // Failed persistence loading must not permanently block the product.
 StopOnboarding();started.store(false);stopping.store(false);fail_load=true;worker=nullptr;
 StartOnboarding();assert(worker);run();assert(!OnboardingBlocksConversation());
 // A failed NVS write must also release the conversation gate.
 fail_load=false;fail_save=true;saved=OnboardingProgress{};StartOnboarding();assert(worker);run();
 assert(!worker && !IsOnboardingActive() && !OnboardingBlocksConversation());
 // A detected and selected 4G modem follows the same physical tutorial,
 // then waits for the first conversation without speaking Wi-Fi instructions.
 fail_save=false;saved=OnboardingProgress{};Board::GetInstance().cellular=true;
 const auto first=app.audio.played.size();
 StartOnboarding();assert(worker);run();
 assert(saved.step==8&&!worker&&IsOnboardingIntroPending());
 assert(app.audio.played.size()==first+5&&app.audio.played.back()=="WAKE");
 // An interruption cannot skip past a physical demonstration.
 OnboardingProgress interrupted;
 for(int i=0;i<3;++i)assert(SaveInterrupted(interrupted));
 assert(interrupted.step==0&&interrupted.skipped==0&&interrupted.attempts==0);
}
''')
            exe = root / 'test'
            result = subprocess.run(['g++', '-std=c++17', '-pthread', '-Wall', '-Wextra', '-Werror',
                                     '-DCONFIG_WZH_SYSTEM_PROMPTS=1', '-I', str(root),
                                     '-I', str(COMMON), str(root / 'test.cc'), '-o', str(exe)],
                                    capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            subprocess.run([str(exe)], check=True, timeout=10)


if __name__ == '__main__':
    unittest.main()
