"""Exercise the production switch-and-rollback worker without Wi-Fi hardware."""
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path
from test_wzh_action_queue import queue_function
import test_firmware_runtime_optimizations as runtime_tests

ROOT=Path(__file__).resolve().parents[2]

class PortalNetworkTest(unittest.TestCase):
    def test_portal_scan_cache_keeps_the_first_security_type_and_merges_saved_networks(self):
        component = ROOT / 'project_components/esp-wifi-connect'
        methods = (component / 'wifi_configuration_ap.cc').read_text()
        record = queue_function((component / 'include/wifi_configuration_ap.h').read_text(),
                                'struct PortalAccessPoint') + ';'
        update = queue_function(methods, 'void WifiConfigurationAp::UpdateAccessPoints(')
        visit = queue_function(methods, 'uint64_t WifiConfigurationAp::VisitAccessPoints(')
        portal = (ROOT / 'main/boards/common/wzh/wzh_user_web.cc').read_text()
        scan_route = queue_function(portal, 'if (path == "/scan")')
        runtime_tests.FirmwareRuntimeOptimizationsTest.run_cpp(self, r'''
#include "cJSON.h"
#include "esp_log.h"
#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

constexpr int MALLOC_CAP_SPIRAM = 1, MALLOC_CAP_8BIT = 2, MALLOC_CAP_INTERNAL = 4;
size_t bytes_allocated = 0;
bool fail_allocation = false;
uint64_t clock_ms = 100;
int64_t esp_timer_get_time() { return clock_ms * 1000; }
void* heap_caps_malloc_prefer(size_t bytes, int count, int first, int second) {
    assert(count == 2 && first == (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    assert(second == (MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    if (fail_allocation)
        return nullptr;
    bytes_allocated = bytes;
    return std::malloc(bytes);
}
enum wifi_auth_mode_t { kOpen, kPersonal, kEnterprise };
struct wifi_ap_record_t {
    uint8_t ssid[33];
    int8_t rssi;
    wifi_auth_mode_t authmode;
};
struct WifiConfigurationAp {
    ''' + record + r'''
    std::mutex mutex_;
    std::unique_ptr<PortalAccessPoint[], decltype(&std::free)> portal_access_points_{nullptr, std::free};
    size_t portal_access_point_count_ = 0, portal_access_point_capacity_ = 0;
    uint64_t portal_scan_completed_ms_ = 0;
    void UpdateAccessPoints(const wifi_ap_record_t*, size_t);
    uint64_t VisitAccessPoints(const std::function<bool(const PortalAccessPoint&)>&);
};
''' + update + visit + r'''
using Json = std::unique_ptr<cJSON, decltype(&cJSON_Delete)>;
struct httpd_req_t {
    WifiConfigurationAp& portal;
    Json response{nullptr, cJSON_Delete};
};
int httpd_resp_send_500(httpd_req_t*) { return 500; }
int Error(httpd_req_t*, const char*, const char*, const char*) { return 401; }
int JsonResponse(httpd_req_t* req, cJSON* object) {
    // Nothing in the HTTP send path should hold the cache lock.
    assert(req->portal.mutex_.try_lock());
    req->portal.mutex_.unlock();
    req->response.reset(cJSON_Duplicate(object, true));
    return 200;
}
struct SsidItem { std::string ssid; };
struct SsidManager {
    static SsidManager& GetInstance() { static SsidManager manager; return manager; }
    std::vector<SsidItem> GetSsidList() { return {{"Home"}, {"Saved elsewhere"}}; }
};
struct Wifi {
    int scans = 0;
    std::string GetSsid() const { return "Home"; }
    bool RequestScan() { ++scans; return true; }
};
std::atomic<bool> setup_running_{false}, reset_running_{false};
std::atomic<int64_t> last_scan_ms_{0};
int Render(httpd_req_t* req, Wifi& wifi, uint64_t now, bool session = true) {
    const std::string_view path("/scan");
    const bool local_accessible = true, have_saved = true, connected = true;
    auto* portal_ = &req->portal;
    ''' + scan_route + r'''
    return 404;
}
wifi_ap_record_t AccessPoint(const std::string& name, int8_t rssi, wifi_auth_mode_t auth) {
    wifi_ap_record_t record{};
    std::memcpy(record.ssid, name.data(), std::min(name.size(), sizeof(record.ssid)));
    record.rssi = rssi;
    record.authmode = auth;
    return record;
}
const cJSON* Field(const cJSON* object, const char* name) {
    return cJSON_GetObjectItemCaseSensitive(object, name);
}
int main() {
    static_assert(sizeof(WifiConfigurationAp::PortalAccessPoint) == 40);
    WifiConfigurationAp portal;
    Wifi wifi;
    httpd_req_t request{portal};
    const std::string full_name(32, 'x');
    wifi_ap_record_t records[] = {AccessPoint("Home", -20, kEnterprise),
        AccessPoint("", -22, kOpen), AccessPoint("Home", -45, kOpen),
        AccessPoint(full_name, -60, kPersonal)};
    assert(Render(&request, wifi, 100, false) == 401 && wifi.scans == 0);
    assert(Render(&request, wifi, 100) == 200 && wifi.scans == 1);
    assert(cJSON_IsFalse(Field(request.response.get(), "fresh")));
    portal.UpdateAccessPoints(records, 4);
    assert(bytes_allocated == 160);
    assert(Render(&request, wifi, 110) == 200 && wifi.scans == 1);
    assert(cJSON_IsTrue(Field(request.response.get(), "fresh")));
    const auto* list = Field(request.response.get(), "aps");
    assert(cJSON_GetArraySize(list) == 3);
    const auto* strongest = cJSON_GetArrayItem(list, 0);
    assert(std::string_view(Field(strongest, "ssid")->valuestring) == "Home");
    assert(Field(strongest, "rssi")->valueint == -20);
    assert(Field(strongest, "auth")->valueint == kEnterprise);
    assert(cJSON_IsTrue(Field(strongest, "saved")) && cJSON_IsTrue(Field(strongest, "current")));
    assert(Field(cJSON_GetArrayItem(list, 1), "ssid")->valuestring == full_name);
    assert(cJSON_IsTrue(Field(cJSON_GetArrayItem(list, 2), "unavailable")));

    // A new fetch uses the prior complete snapshot until an update arrives.
    assert(Render(&request, wifi, 300) == 200 && wifi.scans == 1);
    assert(cJSON_GetArraySize(Field(request.response.get(), "aps")) == 3);
    wifi_ap_record_t larger[5]{};
    fail_allocation = true;
    clock_ms = 6000;
    portal.UpdateAccessPoints(larger, 5);
    assert(Render(&request, wifi, clock_ms) == 200 && wifi.scans == 2);
    assert(cJSON_IsFalse(Field(request.response.get(), "fresh")));
    assert(cJSON_GetArraySize(Field(request.response.get(), "aps")) == 3);

    portal.UpdateAccessPoints(nullptr, 0);
    assert(Render(&request, wifi, clock_ms + 100) == 200 && wifi.scans == 2);
    assert(cJSON_IsTrue(Field(request.response.get(), "fresh")));
    list = Field(request.response.get(), "aps");
    assert(cJSON_GetArraySize(list) == 2);
    assert(cJSON_IsTrue(Field(cJSON_GetArrayItem(list, 0), "current")));
    assert(cJSON_IsTrue(Field(cJSON_GetArrayItem(list, 1), "unavailable")));
}
''', use_json=True)

    def test_station_scan_request_does_not_reenter_manager_from_start_path(self):
        source = (ROOT / 'project_components/esp-wifi-connect/wifi_station.cc').read_text()
        method = queue_function(source, 'bool WifiStation::RequestScan(')
        # WifiManager::StartStation() holds its mutex while calling Start().
        # RequestScan() runs from that path, so notifying through the manager
        # here would take the same mutex again and freeze every portal request.
        self.assertNotIn('on_scan_begin_()', method)

    @unittest.skipUnless(shutil.which('g++'), 'g++ required')
    def test_first_setup_releases_scan_buffer_and_coalesces_requests(self):
        source = (ROOT / 'project_components/esp-wifi-connect/wifi_station.cc').read_text()
        methods = '\n'.join(queue_function(source, marker) for marker in (
            'bool WifiStation::RequestScan(', 'void WifiStation::HandleScanResult('))
        program = r'''
#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <vector>
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGW(...) ((void)0)
using esp_err_t = int;
constexpr int ESP_OK = 0;
int scans = 0, releases = 0, clears = 0;
bool fetch_ok = true;
bool can_allocate = true, can_count = true;
uint16_t visible = 64;
constexpr int MALLOC_CAP_SPIRAM = 1, MALLOC_CAP_8BIT = 2, MALLOC_CAP_INTERNAL = 4;
void* heap_caps_malloc_prefer(size_t bytes, int count, int first, int second) {
    assert(count == 2 && first == (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    assert(second == (MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    return can_allocate ? std::malloc(bytes) : nullptr;
}
const void* driver_buffer = nullptr;
int64_t clock_us = 100;
struct wifi_scan_config_t {};
struct wifi_ap_record_t {
    uint8_t ssid[33], bssid[6], primary, authmode;
    int8_t rssi;
};
extern "C" void __real_free(void*);
extern "C" void __wrap_free(void* data) {
    if (data && data == driver_buffer) {
        ++releases;
        driver_buffer = nullptr;
    }
    __real_free(data);
}
int64_t esp_timer_get_time() { return clock_us; }
int esp_wifi_scan_start(const wifi_scan_config_t*, bool) { ++scans; return ESP_OK; }
int esp_wifi_scan_get_ap_num(uint16_t* count) { *count = visible; return can_count ? ESP_OK : -1; }
void esp_wifi_clear_ap_list() { ++clears; }
int esp_wifi_scan_get_ap_records(uint16_t* count, wifi_ap_record_t* records) {
    assert(*count == 32);
    driver_buffer = records;
    records[0].rssi = -40;
    return fetch_ok ? ESP_OK : -1;
}
void esp_timer_start_once(void*, int64_t) { assert(false); }
struct SsidItem { std::string ssid, password; };
struct SsidManager {
    static SsidManager& GetInstance() { static SsidManager instance; return instance; }
    std::vector<SsidItem> GetSsidList() { return {}; }
};
struct WifiApRecord {
    std::string ssid, password;
    uint8_t channel, authmode, bssid[6];
};
struct WifiStation {
    std::atomic<int64_t> scan_started_us_{0};
    bool persistent_ap_ = true, was_connected_ = false;
    void* timer_handle_ = nullptr;
    int scan_current_interval_microseconds_ = 0;
    std::function<void(const wifi_ap_record_t*, size_t)> on_scan_results_;
    std::vector<WifiApRecord> connect_queue_;
    void UpdateScanInterval() { assert(false); }
    void StartConnect() { assert(false); }
    bool RequestScan(const wifi_scan_config_t* = nullptr);
    void HandleScanResult(bool succeeded = true);
};
''' + methods + r'''
int main() {
    WifiStation station;
    int published = 0;
    station.on_scan_results_ = [&](const wifi_ap_record_t* records, size_t count) {
        assert(records == driver_buffer);
        if (visible) assert(count == 32 && records[0].rssi == -40);
        else assert(count == 0 && records == nullptr);
        ++published;
    };
    assert(station.RequestScan() && station.RequestScan() && scans == 1);
    station.HandleScanResult();
    assert(published == 1 && releases == 1 && !driver_buffer);
    fetch_ok = false;
    ++clock_us;
    assert(station.RequestScan() && scans == 2);
    station.HandleScanResult();
    assert(published == 1 && releases == 2 && clears == 1 && !driver_buffer);
    fetch_ok = true; can_allocate = false;
    station.HandleScanResult();
    assert(published == 1 && clears == 2);
    visible = 0; can_count = false;
    station.HandleScanResult();
    assert(published == 1 && clears == 3);
    can_count = true;
    station.HandleScanResult(false);
    assert(published == 1 && clears == 4);
    station.HandleScanResult();
    assert(published == 2 && clears == 5); // A genuine empty scan replaces the old list.
}
'''
        with tempfile.TemporaryDirectory() as directory:
            cpp = Path(directory) / 'scan.cc'
            binary = cpp.with_suffix('')
            cpp.write_text(program)
            result = subprocess.run(['g++', '-std=c++20', '-Wall', '-Wextra', '-Werror',
                                     str(cpp), '-Wl,--wrap=free', '-o', str(binary)],
                                    capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            subprocess.run([str(binary)], check=True, timeout=5)

    def test_persistent_hotspot_leaves_radio_up_and_scans_on_demand_without_credentials(self):
        if not shutil.which('g++'):
            self.skipTest('g++ required')
        source = (ROOT/'project_components/esp-wifi-connect/wifi_station.cc').read_text()
        start = queue_function(source, 'void WifiStation::Start(')
        program = r'''
#include <cassert>
#include <string>
#include <vector>
#define ESP_LOGE(...) ((void)0)
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGW(...) ((void)0)
#define ESP_ERROR_CHECK(result) assert((result)==0)
using esp_err_t=int;
constexpr int ESP_OK=0, WIFI_EVENT_STOPPED=1, WIFI_EVENT_SCAN_DONE_BIT=2;
constexpr int WIFI_EVENT=1, ESP_EVENT_ANY_ID=2, IP_EVENT=3, IP_EVENT_STA_GOT_IP=4,
              IP_EVENT_STA_LOST_IP=5, WIFI_MODE_STA=6, WIFI_MODE_APSTA=7, ESP_TIMER_TASK=8;
constexpr int WIFI_SCAN_TYPE_ACTIVE=0;
struct wifi_scan_config_t{
    struct {struct{int min,max;}active;} scan_time;
    int scan_type,home_chan_dwell_time;
};
void xEventGroupClearBits(void*,int){}
int netif=0, mode_calls=0, radio_starts=0;
int* esp_netif_get_handle_from_ifkey(const char*) {return &netif;}
int* esp_netif_create_default_wifi_sta(){return &netif;}
int esp_netif_set_hostname(int*,const char*){return 0;}
const char* esp_err_to_name(int){return "error";}
template<class... T>int esp_event_handler_instance_register(T...) {return 0;}
int esp_wifi_set_mode(int mode){++mode_calls;assert(mode==WIFI_MODE_STA);return 0;}
int esp_wifi_start(){++radio_starts;return 0;}
int esp_wifi_set_max_tx_power(int){return 0;}
struct esp_timer_create_args_t{
    void (*callback)(void*);void* arg;int dispatch_method;const char* name;bool skip_unhandled_events;
};
int esp_timer_create(const esp_timer_create_args_t*,void**){return 0;}
struct SsidManager{
    bool saved=false;
    static SsidManager& GetInstance(){static SsidManager db;return db;}
    bool HasSavedNetworks()const{return saved;}
};
struct WifiStation{
    bool persistent_ap_=true;
    int automatic_scans=0,max_tx_power_=0;
    int* station_netif_=nullptr;
    void* event_group_=nullptr;void* timer_handle_=nullptr;
    int instance_any_id_=0,instance_got_ip_=0,instance_lost_ip_=0;
    std::string hostname_;
    static void WifiEventHandler(){}static void IpEventHandler(){}
    void RequestScan(const wifi_scan_config_t* config=nullptr){
        if(config)assert(config->scan_type==WIFI_SCAN_TYPE_ACTIVE&&config->scan_time.active.max==70&&
                         config->home_chan_dwell_time==60);
        ++automatic_scans;
    }
    void Start();
};
''' + start + r'''
int main(){
    WifiStation first;
    first.Start();
    assert(first.station_netif_==&netif&&first.automatic_scans==0&&mode_calls==0&&radio_starts==0);
    first.RequestScan();assert(first.automatic_scans==1);
    SsidManager::GetInstance().saved=true;
    WifiStation returning;
    returning.Start();assert(returning.automatic_scans==1&&mode_calls==0&&radio_starts==0);
    WifiStation standalone;standalone.persistent_ap_=false;
    standalone.Start();assert(mode_calls==1&&radio_starts==1);
}
'''
        with tempfile.TemporaryDirectory() as d:
            cpp = Path(d)/'first_join.cc'
            binary = cpp.with_suffix('')
            cpp.write_text(program)
            result = subprocess.run(['g++','-std=c++20','-Wall','-Wextra','-Werror',str(cpp),'-o',str(binary)],capture_output=True,text=True)
            self.assertEqual(result.returncode,0,result.stderr)
            subprocess.run([str(binary)],check=True,timeout=5)

    def test_first_boot_announces_provisioning_only_without_saved_networks(self):
        if not shutil.which('g++'):
            self.skipTest('g++ required')
        source=(ROOT/'main/boards/common/wifi_board.cc').read_text()
        method='\n'.join(queue_function(source, name) for name in (
            'void WifiBoard::StartNetwork(', 'void WifiBoard::AnnounceMissingWifiCredentials(',
            'void WifiBoard::CompleteDeferredWifiSetup(', 'void WifiBoard::OnWifiConnectTimeout('))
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
#define CONFIG_WIFI_CONNECT_TIMEOUT_SEC 60
constexpr int CONNECT_TIMEOUT_SEC=60;
#define ESP_LOGW(...)
int esp_read_mac(uint8_t*,int){return -1;}
void esp_timer_stop(void*){}
void esp_timer_start_once(void*,uint64_t){}
enum class WifiEvent{Scanning,Connecting,Connected,Disconnected,ConfigModeEnter,ConfigModeExit};
enum class NetworkEvent{Scanning,Connecting,Connected,Disconnected,WifiConfigModeEnter,WifiConfigModeExit};
struct WifiManagerConfig{
 std::string ssid_prefix,language,station_hostname;
 bool show_sleep_config=false,persistent_portal=false,show_ota_config=false;
 int station_scan_min_interval_seconds=0,station_scan_max_interval_seconds=0;
};
struct WifiManager{
 bool active=true,connected=false;int station_starts=0,station_stops=0;
 static WifiManager& GetInstance(){static WifiManager w;return w;}
 void Initialize(const WifiManagerConfig&){}
 void SetEventCallback(std::function<void(WifiEvent,const std::string&)>){}
 void StartPersistentPortal(){}bool IsPersistentPortalActive(){return active;}
 void StartStation(){++station_starts;}void StopStation(){++station_stops;}
 bool IsConnected(){return connected;}
 std::string GetApSsid(){return "pet";}std::string GetApWebUrl(){return "http://192.168.4.1";}
};
struct SsidManager{
 bool saved=false;static SsidManager& GetInstance(){static SsidManager s;return s;}
 bool HasSavedNetworks()const{return saved;}
};
struct Board{bool cellular=false,probing=false;int portal_ready=0;static Board& GetInstance(){static Board b;return b;}
 bool UsesCellularNetwork()const{return cellular;}bool IsNetworkProbing()const{return probing;}
 void OnLocalPortalReady(){++portal_ready;}};
constexpr int kDeviceStateIdle=1;
struct Application{
 int state=0;static Application& GetInstance(){static Application a;return a;}
 void SetDeviceState(int value){state=value;}
 void Schedule(std::function<void()> callback){callback();}
 void Alert(const char*,const char*,const char*,std::string){}
};
namespace Lang{namespace Strings{constexpr auto CONNECT_TO_HOTSPOT="ssid",ACCESS_VIA_BROWSER="url",WIFI_CONFIG_MODE="setup";}}
namespace wzh{int prompts=0,ready=0;bool onboarding_pending=false;
bool StartupOnboardingPending(){return onboarding_pending;}
void RequestWifiSetupPrompt(){++prompts;}
void MarkStartupNetworkReady(){++ready;}}
struct WifiBoard{
 std::string wifi_ssid_prefix_="WZH";int prompts=0,fallbacks=0,legacy_portals=0;bool deferred=false;void* connect_timer_=nullptr;
 bool DeferWifiSetup(){return deferred;}
 void AnnounceMissingWifiCredentials();void CompleteDeferredWifiSetup();
 void OnNetworkEvent(NetworkEvent,const std::string& = ""){}
 void EnterWifiConfigMode(){++prompts;}void TryWifiConnect(){++fallbacks;}
 void StartWifiConfigMode(){++legacy_portals;}
 static void OnWifiConnectTimeout(void*);
 void StartNetwork();
};
'''+method+r'''
int main(){
 WifiBoard first;first.StartNetwork();assert(wzh::prompts==1&&wzh::ready==1&&first.fallbacks==0);
 assert(Board::GetInstance().portal_ready==1);
 assert(Application::GetInstance().state==kDeviceStateIdle);
 SsidManager::GetInstance().saved=true;
 WifiBoard configured;configured.StartNetwork();assert(wzh::prompts==1&&wzh::ready==2&&configured.fallbacks==0);
 Board::GetInstance().cellular=true;SsidManager::GetInstance().saved=false;
 int starts=WifiManager::GetInstance().station_starts;
 WifiBoard at_cellular;at_cellular.StartNetwork();assert(wzh::prompts==1&&wzh::ready==3);
 assert(WifiManager::GetInstance().station_starts==starts+1);
 starts=WifiManager::GetInstance().station_starts;
 WifiManager::GetInstance().active=false;
 WifiBoard cellular_no_portal;cellular_no_portal.StartNetwork();
 assert(wzh::prompts==1&&wzh::ready==4&&cellular_no_portal.fallbacks==0);
 assert(WifiManager::GetInstance().station_starts==starts);
 Board::GetInstance().cellular=false;
 WifiBoard legacy;legacy.StartNetwork();assert(wzh::prompts==1&&wzh::ready==5&&legacy.fallbacks==1);
 // While modem detection is pending, bring the hotspot up but defer prompts.
 WifiManager::GetInstance().active=true;
 WifiBoard probing;probing.deferred=true;probing.StartNetwork();
 assert(wzh::prompts==1&&wzh::ready==6&&probing.fallbacks==0);
 int setup_scans=WifiManager::GetInstance().station_starts;
 probing.CompleteDeferredWifiSetup();assert(wzh::prompts==2);
 // First-time provisioning still needs the station: it is the sole owner
 // of the persistent portal's Wi-Fi scan cache.
 assert(WifiManager::GetInstance().station_starts==setup_scans+1);
 // Cellular handles its own offline fallback and announcements.
 Board::GetInstance().cellular=true;
 WifiBoard cell;cell.deferred=true;cell.StartNetwork();cell.CompleteDeferredWifiSetup();
 assert(wzh::prompts==2);
 wzh::onboarding_pending=true;
 WifiBoard first_cellular;first_cellular.deferred=true;first_cellular.StartNetwork();
 first_cellular.CompleteDeferredWifiSetup();assert(wzh::prompts==2);
 wzh::onboarding_pending=false;
 // If the portal failed, a selected Wi-Fi fallback still starts provisioning.
 Board::GetInstance().cellular=false;WifiManager::GetInstance().active=false;
 WifiBoard no_portal;no_portal.deferred=true;no_portal.StartNetwork();
 assert(no_portal.fallbacks==0);no_portal.CompleteDeferredWifiSetup();assert(no_portal.fallbacks==1);
 auto& wifi=WifiManager::GetInstance();auto& board=Board::GetInstance();
 WifiBoard::OnWifiConnectTimeout(&no_portal);
 assert(wifi.station_stops==1&&no_portal.legacy_portals==1);
 wifi.active=true;
 WifiBoard::OnWifiConnectTimeout(&configured);
 assert(configured.prompts==1&&configured.legacy_portals==0&&wifi.station_stops==1);
 board.cellular=true;WifiBoard::OnWifiConnectTimeout(&configured);
 board.cellular=false;board.probing=true;WifiBoard::OnWifiConnectTimeout(&configured);
 board.probing=false;wifi.connected=true;WifiBoard::OnWifiConnectTimeout(&configured);
 assert(configured.prompts==1&&configured.legacy_portals==0&&wifi.station_stops==1);
}
'''
        with tempfile.TemporaryDirectory() as d:
            cpp=Path(d)/'startup.cc';binary=Path(d)/'startup';cpp.write_text(program)
            result=subprocess.run(['g++','-std=c++17','-Wall','-Wextra','-Werror',str(cpp),'-o',str(binary)],capture_output=True,text=True)
            self.assertEqual(result.returncode,0,result.stderr)
            subprocess.run([str(binary)],check=True,timeout=5)

    def test_validate_save_connect_and_rollback(self):
        if not shutil.which('g++'):
            self.skipTest('g++ required')
        code=queue_function((ROOT/'project_components/esp-wifi-connect/wifi_manager.cc').read_text(),
                            'bool WifiManager::TestAndSavePortalNetwork(')
        program=r'''
#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>
#define ESP_LOGE(...) ((void)0)
#define pdMS_TO_TICKS(ms) (ms)
int64_t clock_us=0;int64_t esp_timer_get_time(){return clock_us;}
void vTaskDelay(int ms){clock_us+=int64_t(ms)*1000;}
struct Netif{};Netif temporary;bool have_netif=true;
Netif* esp_netif_get_handle_from_ifkey(const char*){return have_netif?&temporary:nullptr;}
void esp_wifi_disconnect(){}
struct Item{std::string ssid,password;};
struct SsidManager{
 std::vector<Item>items{{"old","old-pass"}};bool save_ok=true,restored=false;
 static SsidManager& GetInstance(){static SsidManager instance;return instance;}
 std::vector<Item> GetSsidList(){return items;}
 bool AddSsidChecked(const std::string&s,const std::string&p){if(!save_ok)return false;items.insert(items.begin(),{s,p});return true;}
 bool RestoreListChecked(const std::vector<Item>& old){items=old;restored=true;return true;}
};
struct Portal{bool candidate_ok=true;int failure=15;bool ConnectToWifi(const std::string&,const std::string&){return candidate_ok;}int LastConnectFailureReason()const{return failure;}};
struct WifiManager{
 std::mutex mutex_;bool persistent_portal_active_=true;Portal portal;Portal*config_ap_=&portal;
 bool reconnect_ok=true;int starts=0,stops=0;bool connected=false;std::string current;
 std::atomic<int> portal_failure_reason_{0};
 void StopStation(){++stops;connected=false;}
 void StartStation(){++starts;connected=reconnect_ok;current=SsidManager::GetInstance().items.front().ssid;}
 bool IsConnected(){return connected;}std::string GetSsid(){return current;}
 bool TestAndSavePortalNetwork(const std::string&,const std::string&,const std::function<void()>&);
 int LastPortalFailureReason()const{return portal_failure_reason_.load();}
};
'''+code+r'''
int main(){
 auto& db=SsidManager::GetInstance();int accepted=0;
 WifiManager ok;assert(ok.TestAndSavePortalNetwork("new","new-pass",[&]{++accepted;}));
 assert(accepted==1&&db.items.front().ssid=="new"&&ok.starts==1&&ok.LastPortalFailureReason()==0);
 db.items={{"old","old-pass"}};accepted=0;WifiManager wrong;wrong.portal.candidate_ok=false;
 assert(!wrong.TestAndSavePortalNetwork("new","bad",[&]{++accepted;}));
 assert(accepted==0&&db.items.size()==1&&db.items[0].password=="old-pass"&&wrong.starts==1);
 assert(wrong.LastPortalFailureReason()==15);
 assert(!wrong.TestAndSavePortalNetwork("new","bad",{}));
 have_netif=false;assert(!wrong.TestAndSavePortalNetwork("new","bad",{})&&wrong.LastPortalFailureReason()==-2);
 have_netif=true;
 db.items={{"old","old-pass"}};db.save_ok=false;WifiManager fail_save;
 assert(!fail_save.TestAndSavePortalNetwork("new","new-pass",{}));
 assert(fail_save.LastPortalFailureReason()==-1);
 assert(db.items.size()==1&&db.items[0].password=="old-pass");db.save_ok=true;
 db.items={{"old","old-pass"}};db.restored=false;clock_us=0;WifiManager failed_reconnect;
 failed_reconnect.reconnect_ok=false;
 assert(!failed_reconnect.TestAndSavePortalNetwork("new","new-pass",{}));
 assert(failed_reconnect.LastPortalFailureReason()==-2);
 assert(db.restored&&db.items.size()==1&&db.items[0].ssid=="old"&&db.items[0].password=="old-pass");
 assert(failed_reconnect.stops==2&&failed_reconnect.starts==2);
}
'''
        with tempfile.TemporaryDirectory() as d:
            cpp=Path(d)/'network.cc';binary=Path(d)/'network';cpp.write_text(program)
            result=subprocess.run(['g++','-std=c++17','-pthread','-Wall','-Wextra','-Werror',str(cpp),'-o',str(binary)],capture_output=True,text=True)
            self.assertEqual(result.returncode,0,result.stderr)
            subprocess.run([str(binary)],check=True,timeout=5)
