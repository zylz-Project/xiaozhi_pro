import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path
from test_wzh_action_queue import queue_function

ROOT = Path(__file__).resolve().parents[2]


class ActivationTaskRecoveryTest(unittest.TestCase):
    def test_failed_allocation_returns_idle_and_retries(self):
        if not shutil.which('g++'):
            self.skipTest('g++ required')
        source = (ROOT / 'main/application.cc').read_text()
        method = queue_function(source, 'void Application::HandleNetworkConnectedEvent()')
        program = r'''
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <utility>
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGW(...) ((void)0)
#define ESP_LOGE(...) ((void)0)
enum DeviceState {kDeviceStateStarting,kDeviceStateWifiConfiguring,kDeviceStateIdle,kDeviceStateActivating};
struct Display { void UpdateStatusBar(bool) {} };
struct Board { Display d; static Board& GetInstance(){ static Board b;return b; }
 Display* GetDisplay(){return &d;} bool IsNetworkAvailable(){return true;} };
struct Protocol {void OnNetworkReady() {}};
bool create_ok=false;
int create_count=0,task_notifications=0;
int64_t esp_timer_get_time(){return 1;}
void xTaskNotifyGive(void*){++task_notifications;}
struct Application {
 bool activation_running_=false,activation_network_ready_pending_=false;
 int64_t activation_task_retry_us_=0;
 void* reserved_activation_task_=nullptr;
 Protocol* protocol_=nullptr;
 DeviceState state=kDeviceStateStarting;
 DeviceState GetDeviceState(){return state;} void SetDeviceState(DeviceState s){state=s;}
 void* CreateActivationTask(){++create_count;return create_ok?this:nullptr;}
 bool IsShuttingDown()const{return false;}
 bool IsConversationRecovering()const{return false;}
 void Schedule(std::function<void()> work){work();}
 void ServiceConversationNetworkRecovery(){}
 void HandleNetworkConnectedEvent();
};
''' + method + r'''
int main() {
 Application a;
 a.HandleNetworkConnectedEvent();
 assert(!a.activation_running_ && a.activation_task_retry_us_>0 && a.state==kDeviceStateIdle);
 assert(task_notifications==0 && create_count==1);
 create_ok=true;a.HandleNetworkConnectedEvent();
 assert(a.activation_running_ && a.activation_task_retry_us_==0 && a.state==kDeviceStateActivating);
 assert(task_notifications==1 && create_count==2);
}
'''
        with tempfile.TemporaryDirectory() as directory:
            cpp = Path(directory) / 'activation.cc'
            binary = Path(directory) / 'activation'
            cpp.write_text(program)
            subprocess.run(['g++', '-std=c++17', str(cpp), '-o', str(binary)], check=True,
                           capture_output=True, text=True)
            subprocess.run([str(binary)], check=True, timeout=5)


if __name__ == '__main__':
    unittest.main()
