"""Check reset ordering and that failures never reach Wi-Fi erasure."""
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path
from test_wzh_action_queue import queue_function

ROOT = Path(__file__).resolve().parents[2]

class FactoryResetPolicyTest(unittest.TestCase):
    def test_network_clear_rolls_back_and_worker_creation_failure_has_terminal_status(self):
        if not shutil.which('g++'):
            self.skipTest('g++ required')
        source = (ROOT/'main/boards/common/wzh/wzh_factory_reset.cc').read_text()
        methods = '\n'.join(queue_function(source, signature) for signature in (
            'bool ClearSavedNetworks(', 'bool FactoryReset::StartFactoryReset('))
        code = r'''
#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>
#define ESP_LOGE(...) ((void)0)
struct Entry { std::string password; };
struct SsidManager {
    std::vector<Entry> networks{{"old"}};
    bool fail_clear = false;
    static SsidManager& GetInstance() { static SsidManager store; return store; }
    std::vector<Entry> GetSsidList() const { return networks; }
    bool ClearChecked() { if (fail_clear) return false; networks.clear(); return true; }
    bool RestoreListChecked(const std::vector<Entry>& snapshot) { networks = snapshot; return true; }
};
struct Board {
    bool clear_preference = true, saved_cellular = true;
    int attempts = 0;
    static Board& GetInstance() { static Board board; return board; }
    bool ClearNetworkPreference() {
        ++attempts;
        if (clear_preference) saved_cellular = false;
        return clear_preference;
    }
};
namespace voice_tts {
bool active = false;
bool BeginVoiceReset() { assert(!active); active = true; return true; }
void EndVoiceReset() { active = false; }
}
bool no_memory = true;
constexpr int pdPASS = 1;
int xTaskCreate(void(*)(void*), const char*, int, void*, int, void*) { return no_memory ? 0 : pdPASS; }
struct FactoryReset {
    uint32_t reset_request_ = 0;
    std::string reset_phase_ = "idle", reset_error_;
    size_t reset_current_ = 0, reset_total_ = 0;
    std::mutex mutex_;
    std::atomic<bool> reset_running_{false};
    int cleanup_count = 0;
    struct Options { std::function<bool()> begin_factory_reset; std::function<void()> end_factory_reset; };
    Options options_ {[] { return true; }, [this] { ++cleanup_count; }};
    static void ResetTask(void*) {}
    bool StartFactoryReset(std::string&, std::string&, uint32_t*);
};
''' + methods + r'''
int main() {
    auto& wifi = SsidManager::GetInstance();
    auto& board = Board::GetInstance();
    wifi.fail_clear = true;
    assert(!ClearSavedNetworks() && board.attempts == 0 && board.saved_cellular);
    wifi.fail_clear = false;
    board.clear_preference = false;
    assert(!ClearSavedNetworks() && board.saved_cellular && wifi.networks.at(0).password == "old");
    board.clear_preference = true;
    assert(ClearSavedNetworks() && wifi.networks.empty() && !board.saved_cellular);
    FactoryReset reset;
    std::string code, message;
    uint32_t request = 0;
    assert(!reset.StartFactoryReset(code, message, &request));
    assert(!reset.reset_running_ && !voice_tts::active && reset.cleanup_count == 1);
    assert(code == "RESET_UNAVAILABLE" && reset.reset_phase_ == "failed" && reset.reset_error_ == code);
    no_memory = false;
    assert(reset.StartFactoryReset(code, message, &request) && request == 2);
    assert(code.empty() && reset.reset_error_.empty() && reset.reset_phase_ == "checking");
}
'''
        with tempfile.TemporaryDirectory() as directory:
            cpp = Path(directory)/'reset.cc'
            cpp.write_text(code)
            binary = cpp.with_suffix('')
            subprocess.run(['g++', '-std=c++17', '-Wall', '-Wextra', '-Werror', str(cpp),
                            '-o', str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=5)

    def test_onboarding_legacy_marker_is_cleared_before_progress(self):
        if not shutil.which('g++'):
            self.skipTest('g++ required')
        code = (ROOT/'main/boards/common/wzh/wzh_factory_reset.cc').read_text()
        store = (ROOT/'main/boards/common/wzh/wzh_onboarding_store.cc').read_text()
        methods = '\n'.join((queue_function(store, 'bool ResetOnboardingProgress('),
                             queue_function(code, 'bool ClearOnboarding(')))
        source = r'''
#include <cassert>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>
using nvs_handle_t=int;
constexpr int ESP_OK=0,ESP_ERR_NVS_NOT_FOUND=1,NVS_READWRITE=0;
#define pdMS_TO_TICKS(v) (v)
std::vector<std::string> calls;bool active=false,fail_legacy=false;uint64_t clock_ms=0;
std::recursive_mutex store_mutex;
constexpr char kNamespace[]="onboarding", kEpoch[]="guide_epoch";
uint32_t esp_random(){return 10;}
uint64_t Now(){return clock_ms;}void vTaskDelay(int v){clock_ms+=v;}
void StopOnboarding(){calls.push_back("stop");}bool IsOnboardingWorkerRunning(){return active;}
int nvs_open(const char* ns,int,int* h){*h=std::string(ns)=="wzh_web"?1:2;return ESP_OK;}
int nvs_erase_key(int,const char*){calls.push_back("legacy");return fail_legacy?2:ESP_OK;}
int nvs_erase_all(int){calls.push_back("progress");return ESP_OK;}
int nvs_set_u32(int,const char*,uint32_t epoch){assert(epoch==10);calls.push_back("epoch");return ESP_OK;}
int nvs_commit(int h){calls.push_back(h==1?"legacy_commit":"progress_commit");return ESP_OK;}
void nvs_close(int){}
''' + methods + r'''
int main(){
 assert(ClearOnboarding());
 assert((calls==std::vector<std::string>{"stop","legacy","legacy_commit","progress","epoch","progress_commit"}));
 calls.clear();fail_legacy=true;assert(!ClearOnboarding());
 for(const auto& call:calls)assert(call!="progress");
 calls.clear();fail_legacy=false;active=true;clock_ms=0;assert(!ClearOnboarding());
 assert((calls==std::vector<std::string>{"stop"}));
}
'''
        with tempfile.TemporaryDirectory() as directory:
            cpp=Path(directory)/'clear.cc';cpp.write_text(source);binary=cpp.with_suffix('')
            result=subprocess.run(['g++','-std=c++17','-Wall','-Wextra','-Werror',str(cpp),'-o',str(binary)],capture_output=True,text=True)
            self.assertEqual(result.returncode,0,result.stderr)
            subprocess.run([str(binary)],check=True,timeout=5)

    def test_success_and_each_failure_boundary(self):
        if not shutil.which('g++'):
            self.skipTest('g++ required')
        source = r'''
#include "wzh_factory_reset_policy.h"
#include <cassert>
#include <string>
#include <vector>
using Policy=wzh::FactoryResetPolicy;
int main(){
 for(int failure=0;failure<=4;++failure){
  std::vector<std::string> calls;Policy::Progress result;Policy::Operations op;
  op.validate=[&](){calls.push_back("validate");return failure!=1;};
  op.reset_voices=[&](){calls.push_back("voices");return failure==2?"RESET_VOICE_OFFLINE":nullptr;};
  op.clear_onboarding=[&](){calls.push_back("onboarding");return failure!=3;};
  op.clear_wifi=[&](){calls.push_back("wifi");return failure!=4;};
  op.report=[&](const auto& p){result=p;};
  const bool ok=Policy::Run(op);assert(ok==(failure==0));
  if(failure>=1&&failure<=3) for(auto& c:calls)assert(c!="wifi");
  if(failure==0){assert(calls.size()==4&&calls[1]=="voices"&&calls[2]=="onboarding"&&calls[3]=="wifi");assert(result.phase==Policy::Phase::kDone);}
  else assert(result.phase==Policy::Phase::kFailed&&!result.error.empty());
 }
}
'''
        with tempfile.TemporaryDirectory() as temp:
            cpp=Path(temp)/'reset.cc'; cpp.write_text(source)
            binary=Path(temp)/'reset'
            subprocess.run(['g++','-std=c++17','-Wall','-Wextra','-Werror',
                            '-I',str(ROOT/'main/boards/common/wzh'),str(cpp),'-o',str(binary)],check=True)
            subprocess.run([str(binary)],check=True)
