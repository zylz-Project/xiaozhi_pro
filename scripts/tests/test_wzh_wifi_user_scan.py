import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path
from test_wzh_action_queue import queue_function

ROOT = Path(__file__).resolve().parents[2]


class WifiUserScanTest(unittest.TestCase):
    def test_scan_result_ownership_timeout_and_retry(self):
        if not shutil.which('g++'):
            self.skipTest('g++ required')
        source = (ROOT / 'project_components/esp-wifi-connect/wifi_station.cc').read_text()
        scan = queue_function(source, 'esp_err_t WifiStation::ScanNetworks(')
        start = queue_function(source, 'esp_err_t WifiStation::StartScan(')
        start_locked = queue_function(source, 'esp_err_t WifiStation::StartScanLocked(')
        timed_out = queue_function(source, 'bool WifiStation::ScanTimedOut(')
        complete = queue_function(source, 'void WifiStation::CompleteUserScan(')
        self.assertIn('CompleteUserScan(succeeded);', source)
        program = r'''
#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>
#include <vector>
using esp_err_t = int;
constexpr int ESP_OK=0, ESP_FAIL=1, ESP_ERR_INVALID_STATE=2, ESP_ERR_TIMEOUT=3;
constexpr int WIFI_EVENT_USER_SCAN_DONE=8, WIFI_EVENT_STOPPED=2;
constexpr int pdFALSE=0;
#define pdMS_TO_TICKS(v) (v)
#define ESP_LOGW(...) ((void)0)
constexpr int64_t kScanWatchdogUs=15000000,kScanRetryUs=500000;
std::atomic<int64_t> clock_us{1};
int64_t esp_timer_get_time() { return clock_us.load(); }
void esp_timer_stop(int) {}
void esp_timer_start_once(int,int64_t) {}
using EventBits_t = int;
struct wifi_ap_record_t { int id; };
struct Events { std::mutex mutex; std::condition_variable cv; int bits=0; };
void xEventGroupClearBits(Events* e,int bits) { std::lock_guard<std::mutex> lock(e->mutex);e->bits &= ~bits; }
void xEventGroupSetBits(Events* e,int bits) { {std::lock_guard<std::mutex> lock(e->mutex);e->bits |= bits;} e->cv.notify_all(); }
int xEventGroupWaitBits(Events* e,int bits,int,int,int ms) {
 std::unique_lock<std::mutex> lock(e->mutex);
 e->cv.wait_for(lock,std::chrono::milliseconds(ms),[&]{return (e->bits & bits)!=0;});
 return e->bits & bits;
}
std::atomic<int> started{0}; int clear_count=0; int raw_count=40;
int esp_wifi_scan_start(void*,bool) { ++started; return ESP_OK; }
int esp_wifi_scan_get_ap_num(uint16_t* n) { *n=raw_count;return ESP_OK; }
int esp_wifi_scan_get_ap_records(uint16_t* n,wifi_ap_record_t* out) {
 for(int i=0;i<*n;i++) out[i].id=i;return ESP_OK;
}
void esp_wifi_clear_ap_list() { ++clear_count; }
struct WifiStation {
 Events events; Events* event_group_=&events;
 std::mutex user_scan_mutex_,user_scan_result_mutex_;
 std::mutex scan_mutex_;
 bool scan_allowed_ = true, scan_on_start_ = true;
 int timer_handle_ = 1;
 int64_t scan_started_us_ = 0;
 std::atomic<bool> user_scan_pending_{false};
 std::vector<wifi_ap_record_t> user_scan_results_;
 esp_err_t user_scan_error_=ESP_FAIL;
 esp_err_t ScanNetworks(std::vector<wifi_ap_record_t>&,int);
 esp_err_t StartScan();
 esp_err_t StartScanLocked();
 bool ScanTimedOut() const;
 bool IsConnected() const { return false; }
 void CompleteUserScan(bool);
 void DeliverScanComplete(bool succeeded=true) {
  std::lock_guard<std::mutex> lock(scan_mutex_);
  scan_started_us_ = 0;
  CompleteUserScan(succeeded);
 }
};
''' + start + '\n' + start_locked + '\n' + timed_out + '\n' + scan + '\n' + complete + r'''
int main() {
 WifiStation s;std::vector<wifi_ap_record_t> records;int result=-1;
 std::thread t([&]{result=s.ScanNetworks(records,1000);});
 while(!started.load()) std::this_thread::yield();
 std::vector<wifi_ap_record_t> second;
 assert(s.ScanNetworks(second,10)==ESP_ERR_INVALID_STATE);
 assert(s.StartScan()==ESP_OK && started.load()==1);
 s.DeliverScanComplete(); t.join();
 assert(result==ESP_OK && records.size()==32 && records[31].id==31);
 assert(s.ScanNetworks(records,5)==ESP_ERR_TIMEOUT);
 assert(s.user_scan_pending_.load());
 assert(s.ScanNetworks(second,5)==ESP_ERR_INVALID_STATE);
 raw_count=0;s.DeliverScanComplete();
 assert(!s.user_scan_pending_.load() && clear_count==1);
 std::thread t2([&]{result=s.ScanNetworks(records,1000);});
 while(started.load()<3) std::this_thread::yield();
 raw_count=1;s.DeliverScanComplete();t2.join();
 assert(result==ESP_OK && records.size()==1);
 // A missing driver completion must not permanently reserve the scan.
 assert(s.ScanNetworks(records,5)==ESP_ERR_TIMEOUT);
 assert(started.load()==4&&s.user_scan_pending_.load());
 clock_us+=kScanWatchdogUs;
 std::thread t3([&]{result=s.ScanNetworks(records,1000);});
 while(started.load()<5) std::this_thread::yield();
 clock_us+=kScanWatchdogUs;
 assert(s.StartScan()==ESP_OK&&started.load()==5); // Active caller still owns it.
 s.DeliverScanComplete(false);t3.join();
 assert(result==ESP_FAIL&&records.empty()&&clear_count==2);
 // Expired autonomous scan can also start a new attempt.
 assert(s.StartScan()==ESP_OK&&started.load()==6);
 assert(s.StartScan()==ESP_OK&&started.load()==6);
 clock_us+=kScanWatchdogUs;
 assert(s.StartScan()==ESP_OK&&started.load()==7);
 s.scan_allowed_=false;
 assert(s.StartScan()==ESP_ERR_INVALID_STATE && started.load()==7);
}
'''
        with tempfile.TemporaryDirectory() as directory:
            cpp = Path(directory) / 'scan.cc'
            binary = Path(directory) / 'scan'
            cpp.write_text(program)
            subprocess.run(['g++', '-std=c++17', '-pthread', str(cpp), '-o', str(binary)],
                           check=True, capture_output=True, text=True)
            subprocess.run([str(binary)], check=True, timeout=5)

    def test_station_losing_ip_restarts_only_an_established_link(self):
        if not shutil.which('g++'):
            self.skipTest('g++ required')
        source = (ROOT / 'project_components/esp-wifi-connect/wifi_station.cc').read_text()
        handler = queue_function(source, 'void WifiStation::IpEventHandler(')
        start = queue_function(source, 'bool WifiStation::Start(')
        self.assertIn('esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_LOST_IP', start)
        program = r'''
#include <cassert>
#include <cstdint>
#include <cstring>
#include <functional>
#include <string>
#include <vector>
#define ESP_LOGI(...) ((void)0)
constexpr int WIFI_EVENT_CONNECTED=1,IP_EVENT_STA_LOST_IP=0;
using esp_event_base_t=int;
struct ip_event_got_ip_t { struct { int ip; } ip_info; };
void xEventGroupSetBits(int* bits,int flag){*bits|=flag;}
void xEventGroupClearBits(int* bits,int flag){*bits&=~flag;}
void esp_ip4addr_ntoa(const int*,char* out,size_t){std::strcpy(out,"192.168.1.2");}
int disconnects=0;
void esp_wifi_disconnect(){++disconnects;}
struct WifiStation {
 int events=0,*event_group_=&events,reconnect_count_=1;
 int scan_min_interval_microseconds_=5,scan_current_interval_microseconds_=15;
 bool was_connected_=false;
 std::string ip_address_,ssid_="test";
 std::vector<int> connect_queue_;
 std::function<void(int)> on_disconnected_;
 std::function<void(std::string)> on_connected_;
 static void IpEventHandler(void*,esp_event_base_t,int32_t,void*);
};
''' + handler + r'''
int main(){
 WifiStation station;int reported=0;
 station.on_disconnected_=[&](int reason){assert(reason==-1);++reported;};
 WifiStation::IpEventHandler(&station,0,IP_EVENT_STA_LOST_IP,nullptr);
 assert(disconnects==0&&reported==0);
 ip_event_got_ip_t ip{};
 WifiStation::IpEventHandler(&station,0,1,&ip);
 assert(station.events==WIFI_EVENT_CONNECTED&&station.was_connected_);
 WifiStation::IpEventHandler(&station,0,IP_EVENT_STA_LOST_IP,nullptr);
 assert(disconnects==1&&reported==1&&station.events==0&&station.ip_address_.empty());
 WifiStation::IpEventHandler(&station,0,IP_EVENT_STA_LOST_IP,nullptr);
 assert(disconnects==1&&reported==1);
}
'''
        with tempfile.TemporaryDirectory() as directory:
            cpp = Path(directory) / 'ip.cc'
            binary = Path(directory) / 'ip'
            cpp.write_text(program)
            subprocess.run(['g++', '-std=c++17', str(cpp), '-o', str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=5)


if __name__ == '__main__':
    unittest.main()
