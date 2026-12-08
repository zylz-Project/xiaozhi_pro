"""Verify WZH boots into station mode and keeps BLE as the provisioning entry."""
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path
from test_wzh_action_queue import queue_function

ROOT=Path(__file__).resolve().parents[2]

class WifiStartupTest(unittest.TestCase):
    def test_shared_optional_modem_does_not_select_it_on_detection(self):
        if not shutil.which('g++'):
            self.skipTest('g++ required')
        source = (ROOT / 'main/boards/common/wzh/wzh_network_board.cc').read_text()
        methods = '\n'.join(queue_function(source, name) for name in (
            'void NetworkBoard::StartNetwork(',
            'void NetworkBoard::FallbackToWifi(',
            'void NetworkBoard::AnnounceCellularFailure(',
            'void NetworkBoard::OnNetworkTick(',
            'void NetworkBoard::CompleteTransportTrial(',
            'void NetworkBoard::ForwardNetworkEvent(',
            'const char* NetworkBoard::ConnectCellularNetwork(',
            'bool NetworkBoard::BeginWifiNetworkTrial(',
            'bool NetworkBoard::FinishWifiNetworkTrial(',
            'bool NetworkBoard::ClearNetworkPreference('))
        program = r'''
#include <algorithm>
#include <atomic>
#include <cassert>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGE(...) ((void)0)
constexpr int64_t kCellularRecoveryUs = 15000000;
enum class NetworkEvent { Connected, Disconnected, ModemErrorInitFailed };
int64_t clock_us = 0;
int64_t esp_timer_get_time() { return clock_us; }
int pdMS_TO_TICKS(int ms) { return ms; }
void vTaskDelay(int ms) { clock_us += ms * 1000; }
enum class InteractionPrompt { kOfflineChat, kCellularToWifi };
InteractionPrompt last_prompt;
int prompt_count = 0;
void RequestInteractionPrompt(InteractionPrompt prompt) { last_prompt = prompt; ++prompt_count; }
struct Application {
    std::string message;
    std::function<void(bool)> pending_switch;
    std::function<bool()> switch_needed;
    bool defer_switch = false;
    static Application& GetInstance() { static Application app; return app; }
    void Schedule(std::function<void()> callback) { callback(); }
    void PrepareNetworkTransportSwitch(std::function<void(bool)> callback,
                                       std::function<bool()> needed) {
        if (!defer_switch) {
            callback(needed());
            return;
        }
        pending_switch = std::move(callback);
        switch_needed = std::move(needed);
    }
    void Alert(const char*, const char* text, const char*, std::string_view) { message = text; }
};
struct WifiManager {
    bool active = false;
    static WifiManager& GetInstance() { static WifiManager wifi; return wifi; }
    void StartStation() { active = true; }
    void StopStation() { active = false; }
    std::string GetSsid() const { return "saved Wi-Fi"; }
};
struct SsidItem { std::string ssid, password; };
struct SsidManager {
    bool saved = true;
    std::vector<SsidItem> networks{{"home", "original"}};
    static SsidManager& GetInstance() { static SsidManager ssids; return ssids; }
    bool HasSavedNetwork() const { return saved; }
    std::vector<SsidItem> GetSsidList() const { return networks; }
    bool RestoreListChecked(const std::vector<SsidItem>& list) {
        networks = list;
        return true;
    }
};
struct Modem {
    bool present = true, paused = true, can_connect = true;
    void SetPaused(bool value) { paused = value; }
    bool IsReady() const { return present && !paused && can_connect; }
    bool Absent() const { return !present; }
    bool Start(std::function<void(NetworkEvent, const std::string&)>,
               std::function<void(bool)> detection) { detection(present); return true; }
};
struct WifiBoard {
    virtual bool UsesCellularNetwork() const = 0;
    void StartNetwork() { if (!UsesCellularNetwork()) WifiManager::GetInstance().StartStation(); }
};
struct NetworkBoard : WifiBoard {
    enum class NetworkChoice { kWifi, kCellular };
    std::atomic<NetworkChoice> network_{NetworkChoice::kWifi};
    std::atomic<bool> transport_trial_{false}, cellular_saved_{false};
    int64_t cellular_recovery_deadline_us_ = 0;
    bool cellular_connected_reported_ = false;
    std::function<void(NetworkEvent, const std::string&)> cloud_network_callback_;
    const char* GetCellularOfflineHint() const { return "SIM"; }
    Modem hardware;
    Modem* cellular_ = &hardware;
    bool preference = false, fail_preference_write = false;
    std::vector<SsidItem> wifi_trial_previous_networks_;
    bool LoadCellularPreference() const { return preference; }
    bool SaveCellularPreference(bool value) {
        if (fail_preference_write) return false;
        cellular_saved_.store(preference = value);
        return true;
    }
    bool UsesCellularNetwork() const override { return network_.load() == NetworkChoice::kCellular; }
    bool IsNetworkShuttingDown() const { return false; }
    bool IsNetworkAvailable() const {
        return UsesCellularNetwork() ? cellular_->IsReady() : WifiManager::GetInstance().active;
    }
    bool HasCellularModem() const { return hardware.present; }
    bool HasSavedCellularNetwork() const { return cellular_saved_.load(); }
    bool BeginTransportTrial() { transport_trial_.store(true); return true; }
    void CompleteTransportTrial(NetworkChoice value);
    void ForwardNetworkEvent(NetworkEvent, const std::string& = {});
    void StartNetwork();
    void FallbackToWifi(bool announce);
    void AnnounceCellularFailure(bool);
    void OnNetworkTick();
    const char* ConnectCellularNetwork();
    bool BeginWifiNetworkTrial();
    bool FinishWifiNetworkTrial(bool);
    bool ClearNetworkPreference();
};
''' + methods + r'''
int main() {
    auto& wifi = WifiManager::GetInstance();
    SsidManager::GetInstance().saved = false;
    NetworkBoard fresh;
    fresh.StartNetwork();
#if CONFIG_WZH_DINOSAUR_270_SERVO
    assert(fresh.UsesCellularNetwork() && !fresh.hardware.paused && !wifi.active);
#else
    assert(!fresh.UsesCellularNetwork() && fresh.hardware.paused && wifi.active);
#endif
    assert(!fresh.HasSavedCellularNetwork());
#if CONFIG_WZH_DINOSAUR_270_SERVO
    NetworkBoard no_modem;
    no_modem.hardware.present = false;
    no_modem.StartNetwork();
    assert(!no_modem.UsesCellularNetwork() && wifi.active && prompt_count == 0);
#endif
    SsidManager::GetInstance().saved = true;
    NetworkBoard board;
    board.StartNetwork();
    assert(wifi.active && board.hardware.paused && !board.UsesCellularNetwork());
    board.hardware.can_connect = false;
    assert(board.ConnectCellularNetwork());
    assert(wifi.active && board.hardware.paused && !board.preference);
    board.hardware.can_connect = true;
    assert(!board.ConnectCellularNetwork());
    assert(!wifi.active && board.UsesCellularNetwork() && board.preference);
    assert(board.BeginWifiNetworkTrial() && board.hardware.paused);
    assert(board.FinishWifiNetworkTrial(false));
    assert(board.UsesCellularNetwork() && board.preference && !board.hardware.paused);
    board.fail_preference_write = true;
    assert(board.BeginWifiNetworkTrial());
    auto& saved_networks = SsidManager::GetInstance().networks;
    saved_networks[0].password = "candidate";
    wifi.StartStation();
    assert(!board.FinishWifiNetworkTrial(true));
    assert(saved_networks[0].password == "original" && board.preference);
    assert(!wifi.active && board.UsesCellularNetwork() && !board.hardware.paused);
    assert(board.wifi_trial_previous_networks_.empty());
    board.fail_preference_write = false;
    assert(board.BeginWifiNetworkTrial());
    assert(board.FinishWifiNetworkTrial(true));
    assert(board.hardware.paused && !board.UsesCellularNetwork() && !board.preference);
    assert(!board.ConnectCellularNetwork());
    board.StartNetwork();
    assert(board.UsesCellularNetwork() && !board.hardware.paused);
    // An established PDP session can recover before the Wi-Fi fallback timer.
    board.ForwardNetworkEvent(NetworkEvent::Connected);
    board.hardware.can_connect = false;
    board.ForwardNetworkEvent(NetworkEvent::Disconnected);
    clock_us += kCellularRecoveryUs - 1;
    board.OnNetworkTick();
    assert(board.UsesCellularNetwork() && !wifi.active);
    assert(prompt_count == 0);
    board.hardware.can_connect = true;
    board.ForwardNetworkEvent(NetworkEvent::Connected);
    ++clock_us;
    board.OnNetworkTick();
    assert(board.UsesCellularNetwork() && !wifi.active);
    assert(prompt_count == 0);
    // Without saved Wi-Fi, wait for the modem to recover. With a saved SSID,
    // fall back for this boot and keep the explicitly saved 4G preference.
    board.hardware.can_connect = false;
    SsidManager::GetInstance().saved = false;
    board.ForwardNetworkEvent(NetworkEvent::Disconnected);
    clock_us += kCellularRecoveryUs;
    board.OnNetworkTick();
    assert(board.UsesCellularNetwork() && !wifi.active);
    assert(prompt_count == 1 && last_prompt == InteractionPrompt::kOfflineChat);
    assert(Application::GetInstance().message == "请用小程序配置 Wi-Fi");
    board.OnNetworkTick();
    assert(prompt_count == 1);
    SsidManager::GetInstance().saved = true;
    auto& app = Application::GetInstance();
    int connected = 0;
    board.cloud_network_callback_ = [&](NetworkEvent event, const std::string&) {
        if (event == NetworkEvent::Connected) ++connected;
    };
    // Recovery while a switch is queued or while the old transport is closing.
    for (bool reset_started : {false, true}) {
        app.defer_switch = true;
        board.hardware.can_connect = false;
        board.ForwardNetworkEvent(NetworkEvent::Disconnected);
        clock_us += kCellularRecoveryUs;
        board.OnNetworkTick();
        assert(app.pending_switch && app.switch_needed() && board.transport_trial_);
        board.hardware.can_connect = true;
        assert(!app.switch_needed());
        std::exchange(app.pending_switch, {})(reset_started);
        assert(board.UsesCellularNetwork() && !wifi.active && !board.transport_trial_);
        assert(prompt_count == 1);
    }
    assert(connected == 2);
    app.defer_switch = false;
    board.hardware.can_connect = false;
    board.ForwardNetworkEvent(NetworkEvent::Disconnected);
    clock_us += kCellularRecoveryUs;
    board.OnNetworkTick();
    assert(!board.UsesCellularNetwork() && wifi.active && board.hardware.paused && board.preference);
    assert(prompt_count == 2 && last_prompt == InteractionPrompt::kCellularToWifi);
    assert(board.ClearNetworkPreference());
    board.StartNetwork();
    assert(wifi.active && board.hardware.paused && !board.UsesCellularNetwork());
    board.hardware.present = false;
    board.preference = true;
    board.StartNetwork();
    assert(wifi.active && board.hardware.paused && !board.UsesCellularNetwork());
}
'''
        with tempfile.TemporaryDirectory() as directory:
            cpp = Path(directory) / 'transport.cc'
            binary = Path(directory) / 'transport'
            cpp.write_text(program)
            for servo_270 in (0, 1):
                with self.subTest(servo_270=servo_270):
                    result = subprocess.run(['g++', '-std=c++17', '-Wall', '-Wextra', '-Werror',
                                             f'-DCONFIG_WZH_DINOSAUR_270_SERVO={servo_270}',
                                             str(cpp), '-o', str(binary)], capture_output=True, text=True)
                    self.assertEqual(result.returncode, 0, result.stderr)
                    subprocess.run([str(binary)], check=True, timeout=5)

    def test_wzh_legacy_entry_points_do_not_touch_station(self):
        if not shutil.which('g++'):
            self.skipTest('g++ required')
        source=(ROOT/'main/boards/common/wifi_board.cc').read_text()
        methods='\n'.join(queue_function(source, name) for name in (
            'void WifiBoard::OnWifiConnectTimeout(',
            'void WifiBoard::StartWifiConfigMode(',
            'void WifiBoard::EnterWifiConfigMode('))
        program=r'''
#define CONFIG_BOARD_TYPE_WZH_CRAWLPANDA 1
#define CONFIG_BOARD_TYPE_WZH_DINOSAUR 0
#define CONFIG_BOARD_TYPE_WZH_TAILREDPANDA 0
#define ESP_LOGI(...) ((void)0)
struct WifiBoard {
 static void OnWifiConnectTimeout(void*); void StartWifiConfigMode();
 void EnterWifiConfigMode();
};
'''+methods+r'''
int main(){ WifiBoard board; board.OnWifiConnectTimeout(&board);
 board.StartWifiConfigMode(); board.EnterWifiConfigMode(); }
'''
        with tempfile.TemporaryDirectory() as d:
            cpp=Path(d)/'entry.cc';binary=Path(d)/'entry';cpp.write_text(program)
            result=subprocess.run(['g++','-std=c++17','-Wall','-Wextra','-Werror',str(cpp),'-o',str(binary)],capture_output=True,text=True)
            self.assertEqual(result.returncode,0,result.stderr)
            subprocess.run([str(binary)],check=True,timeout=5)

    def test_wzh_boot_starts_station_without_web_provisioning(self):
        if not shutil.which('g++'):
            self.skipTest('g++ required')
        method=queue_function((ROOT/'main/boards/common/wifi_board.cc').read_text(),
                              'void WifiBoard::StartNetwork(')
        program=r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <string>
#include <vector>
#define CONFIG_BOARD_TYPE_WZH_CRAWLPANDA 1
#define CONFIG_BOARD_TYPE_WZH_DINOSAUR 0
#define CONFIG_BOARD_TYPE_WZH_TAILREDPANDA 0
#define CONFIG_WZH_SYSTEM_PROMPTS 1
#define ESP_MAC_WIFI_STA 0
#define ESP_OK 0
int esp_read_mac(uint8_t*,int){return -1;}
enum class WifiEvent{Scanning,Connecting,Connected,Disconnected,ConfigModeEnter,ConfigModeExit};
enum class NetworkEvent{Scanning,Connecting,Connected,Disconnected,WifiConfigModeEnter,WifiConfigModeExit};
struct WifiManagerConfig{
 std::string ssid_prefix,language,station_hostname;
 bool show_sleep_config=false,persistent_portal=false,show_ota_config=false,allow_config_ap=true;
 int station_scan_min_interval_seconds=0,station_scan_max_interval_seconds=0;
};
struct WifiManager{
 bool active=true;int station_starts=0;bool allow_config_ap=true;
 static WifiManager& GetInstance(){static WifiManager w;return w;}
 void Initialize(const WifiManagerConfig& config){allow_config_ap=config.allow_config_ap;}
 void SetEventCallback(std::function<void(WifiEvent,const std::string&)>){}
 void StartPersistentPortal(){}bool IsPersistentPortalActive(){return active;}
 void StartStation(){++station_starts;}bool IsConnected(){return false;}
 std::string GetApSsid(){return "pet";}std::string GetApWebUrl(){return "http://192.168.4.1";}
};
struct SsidManager{
 bool saved=false;static SsidManager& GetInstance(){static SsidManager s;return s;}
 std::vector<int> GetSsidList(){return saved?std::vector<int>{1}:std::vector<int>{};}
};
constexpr int kDeviceStateIdle=1;
struct Application{
 int state=0;static Application& GetInstance(){static Application a;return a;}
 void SetDeviceState(int value){state=value;}
 void Schedule(std::function<void()> callback){callback();}
 void Alert(const char*,const char*,const char*,std::string){}
};
namespace Lang{namespace Strings{constexpr auto CONNECT_TO_HOTSPOT="ssid",ACCESS_VIA_BROWSER="url",WIFI_CONFIG_MODE="setup";}}
namespace wzh{int prompts=0,ready=0;void RequestWifiSetupPrompt(){++prompts;}
void MarkStartupNetworkReady(){++ready;}}
struct WifiBoard{
 std::string wifi_ssid_prefix_="WZH";int prompts=0,fallbacks=0;
 void OnNetworkEvent(NetworkEvent,const std::string& = ""){}
 void OnNetworkStackReady(){}
 void EnterWifiConfigMode(){++prompts;}void TryWifiConnect(){++fallbacks;}
 void StartNetwork();
};
'''+method+r'''
int main(){
 // WZH always boots into station mode: no :80 provisioning prompt or fallback,
 // even with no saved network; BLE owns credential setup.
 WifiBoard first;first.StartNetwork();assert(wzh::prompts==0&&wzh::ready==1&&first.fallbacks==0);
 assert(Application::GetInstance().state==kDeviceStateIdle);
 SsidManager::GetInstance().saved=true;
 WifiBoard configured;configured.StartNetwork();assert(wzh::prompts==0&&wzh::ready==2&&configured.fallbacks==0);
 WifiManager::GetInstance().active=false;
 WifiBoard legacy;legacy.StartNetwork();assert(wzh::prompts==0&&wzh::ready==3&&legacy.fallbacks==0);
 assert(WifiManager::GetInstance().station_starts==3);
 assert(!WifiManager::GetInstance().allow_config_ap);
}
'''
        with tempfile.TemporaryDirectory() as d:
            cpp=Path(d)/'startup.cc';binary=Path(d)/'startup';cpp.write_text(program)
            result=subprocess.run(['g++','-std=c++17','-Wall','-Wextra','-Werror',str(cpp),'-o',str(binary)],capture_output=True,text=True)
            self.assertEqual(result.returncode,0,result.stderr)
            subprocess.run([str(binary)],check=True,timeout=5)

    def test_disabled_ap_does_not_stop_station_and_other_boards_keep_ap(self):
        if not shutil.which('g++'):
            self.skipTest('g++ required')
        method=queue_function((ROOT/'project_components/esp-wifi-connect/wifi_manager.cc').read_text(),
                              'void WifiManager::StartConfigAp(')
        program=r'''
#include <cassert>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#define ESP_LOGE(...) ((void)0)
#define ESP_LOGW(...) ((void)0)
#define ESP_LOGI(...) ((void)0)
enum class WifiEvent { Disconnected, ConfigModeEnter };
struct Station { int stops=0; void Stop(){++stops;} };
struct Portal {
 int starts=0;
 void SetSsidPrefix(const std::string&){} void SetLanguage(const std::string&){}
 void SetShowOtaConfig(bool){} void SetShowSleepConfig(bool){}
 void OnExitRequested(std::function<void()> callback){exit=callback;}
 bool Start(){++starts;return true;}
 std::function<void()> exit;
};
struct WifiManager {
 std::mutex mutex_; bool initialized_=true,config_mode_active_=false;
 bool persistent_portal_active_=false,station_active_=true;
 struct Config { bool allow_config_ap=true,show_ota_config=false,show_sleep_config=false;
  std::string ssid_prefix,language; } config_;
 Station station; Station* station_=&station;
 Portal portal; Portal* config_ap_=&portal;
 std::function<void()> before_config_ap_;
 void NotifyEvent(WifiEvent){} void StopConfigAp(){}
 void StartConfigAp();
};
'''+method+r'''
int main(){
 WifiManager wzh; wzh.config_.allow_config_ap=false; wzh.config_ap_=nullptr;
 wzh.StartConfigAp(); assert(wzh.station_active_ && wzh.station.stops==0);
 WifiManager legacy; legacy.StartConfigAp();
 assert(!legacy.station_active_ && legacy.station.stops==1);
 assert(legacy.config_mode_active_ && legacy.portal.starts==1);
}
'''
        with tempfile.TemporaryDirectory() as d:
            cpp=Path(d)/'disabled.cc';binary=Path(d)/'disabled';cpp.write_text(program)
            result=subprocess.run(['g++','-std=c++17','-pthread','-Wall','-Wextra','-Werror',str(cpp),'-o',str(binary)],capture_output=True,text=True)
            self.assertEqual(result.returncode,0,result.stderr)
            subprocess.run([str(binary)],check=True,timeout=5)
