"""Regression tests for shared behaviors surfaced by the BLE mini program."""
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

from test_wzh_action_queue import queue_function

ROOT = Path(__file__).resolve().parents[2]


class BleParityTests(unittest.TestCase):
    def run_cpp(self, code):
        if not shutil.which('g++'):
            self.skipTest('g++ required')
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            (path / 'test.cc').write_text(code)
            subprocess.run(['g++', '-std=c++17', '-Wall', '-Wextra', '-Werror',
                            '-I', str(ROOT / 'main/boards/common/wzh'),
                            str(path / 'test.cc'), '-o', str(path / 'test')], check=True)
            subprocess.run([str(path / 'test')], check=True, timeout=10)

    def test_factory_discovery_keeps_the_existing_mini_program_name(self):
        source = (ROOT / 'main/boards/common/wzh/wzh_ble_service.cc').read_text()
        method = queue_function(source, 'void BleService::StartAdvertising(')
        self.run_cpp(r'''
#include <atomic>
#include <cassert>
#include <cstdint>
#include <string>
#include <string_view>
#define CONFIG_WZH_FACTORY_BLE 1
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGW(...) ((void)0)
constexpr int BLE_HS_FOREVER = -1, BLE_HS_EALREADY = 2;
constexpr int BLE_HS_ADV_F_DISC_GEN = 1, BLE_HS_ADV_F_BREDR_UNSUP = 2, BLE_HS_ADV_TX_PWR_LVL_AUTO = 0;
constexpr int BLE_GAP_CONN_MODE_UND = 0, BLE_GAP_DISC_MODE_GEN = 0;
struct ble_hs_adv_fields {
    int flags, name_len, name_is_complete, tx_pwr_lvl_is_present, tx_pwr_lvl;
    const uint8_t* name;
    const int* uuids128;
    int num_uuids128, uuids128_is_complete;
};
struct ble_gap_adv_params { int conn_mode, disc_mode; };
std::string primary_name;
bool factory_uuid = false;
int duration = 0, result = 0;
const int& FactoryBleUuid() { static const int uuid = 1; return uuid; }
int ble_gap_adv_rsp_set_fields(const ble_hs_adv_fields* f) {
    factory_uuid = f->num_uuids128 == 1 && f->uuids128 == &FactoryBleUuid();
    return 0;
}
int ble_gap_adv_set_fields(const ble_hs_adv_fields* f) {
    primary_name.assign(reinterpret_cast<const char*>(f->name), f->name_len);
    assert(f->name_is_complete);
    return 0;
}
int ble_gap_adv_start(int, void*, int timeout, ble_gap_adv_params*, void(*)(void*), void*) {
    duration = timeout;
    return result;
}
struct BleService {
    std::atomic<bool> started_{true};
    std::atomic<unsigned> conn_handle_{0xffff};
    std::string adv_name_ = "RedPanda-1234";
    std::string_view factory_adv_name_ = "WZH2-r-012345671234";
    bool factory_adv_next_ = false;
    int own_addr_type_ = 0;
    static void GapEvent(void*) {}
    void StartAdvertising();
};
''' + method + r'''
int main() {
    BleService ble;
    ble.StartAdvertising();
    assert(primary_name == "RedPanda-1234" && duration == 1500 && !factory_uuid);
    result = BLE_HS_EALREADY;
    ble.StartAdvertising();
    assert(ble.factory_adv_next_);
    result = 0;
    ble.StartAdvertising();
    assert(primary_name == "WZH2-r-012345671234" && duration == 1500 && factory_uuid);
    ble.conn_handle_ = 1;
    ble.StartAdvertising();
    assert(primary_name == "WZH2-r-012345671234" && !ble.factory_adv_next_);
    ble.conn_handle_ = 0xffff;
    ble.StartAdvertising();
    assert(primary_name == "RedPanda-1234" && !factory_uuid);
    ble.factory_adv_name_ = {};
    ble.StartAdvertising();
    assert(primary_name == "RedPanda-1234" && duration == BLE_HS_FOREVER);
}
''')

    def test_record_cancel_waits_for_device_and_does_not_accept_a_different_record(self):
        if not shutil.which('node'):
            self.skipTest('node required')
        code = r'''
const assert = require('assert')
let page
Page = p => { page = p }
require(process.argv[1])
const d = Object.assign({}, page, { data: structuredClone(page.data) })
d.setData = f => Object.assign(d.data, f)
d.toast = () => {}
d.refreshVoices = () => {}
global.setInterval = () => 1
global.clearInterval = () => {}
let status = {status: 'recording', request: 17}
let calls = 0
const yieldToPromise = () => new Promise(resolve => setImmediate(resolve))
d.client = {request: async (op, data) => {
  if (op === 'voice_record') return {accepted: true, request: 17}
  if (op === 'voice_record_status') return status
  if (op === 'voice_record_cancel') { assert.deepStrictEqual(data, {request: 17}); calls++; return {} }
  throw new Error(op)
}}
;(async () => {
  d.data.audioName = '测试'
  d.startRecord(); await yieldToPromise()
  assert(d.data.audioRecordPending && d.data.audioRecordCancellable)
  status = {status: 'cancelled', request: 16}
  await d.cancelDeviceRecord(); await yieldToPromise()
  assert.strictEqual(calls, 1)
  assert(d.data.audioRecordPending)
  status = {status: 'cancelled', request: 17}
  d.pollDeviceRecord(); await yieldToPromise()
  assert(!d.data.audioRecordPending && d.data.audioError.includes('已取消'))
  await d.cancelDeviceRecord()
  assert.strictEqual(calls, 1)
})().catch(e => {console.error(e);process.exitCode=1})
'''
        subprocess.run(['node', '-e', code, str(ROOT / 'wzh-miniprogram/pages/device/device.js')],
                       check=True, timeout=10)

    def test_candidate_wifi_never_overwrites_working_password_before_dhcp(self):
        source = (ROOT / 'project_components/esp-wifi-connect/wifi_manager.cc').read_text()
        method = queue_function(source, 'bool WifiManager::TestAndSaveStationNetwork(')
        self.run_cpp(r'''
#include <atomic>
#include <cassert>
#include <cstring>
#include <string>
#include <vector>
std::vector<std::string> calls;
constexpr int WIFI_STORAGE_RAM = 1, ESP_OK = 0;
constexpr int WIFI_REASON_AUTH_FAIL=202, WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT=15,
              WIFI_REASON_HANDSHAKE_TIMEOUT=204;
struct wifi_ap_record_t { unsigned char ssid[33]; };
std::string associated = "candidate";
bool storage_available = true;
int esp_wifi_set_storage(int storage) {
    assert(storage == WIFI_STORAGE_RAM);
    calls.push_back("ram"); return storage_available ? ESP_OK : 1;
}
int esp_wifi_sta_get_ap_info(wifi_ap_record_t* ap) {
    std::memcpy(ap->ssid, associated.c_str(), associated.size() + 1);
    calls.push_back("associated"); return ESP_OK;
}
struct SsidManager {
    bool save_ok = true;
    static SsidManager& GetInstance() { static SsidManager manager; return manager; }
    bool AddSsidChecked(const std::string& ssid, const std::string&) {
        assert(ssid == "candidate"); calls.push_back("save"); return save_ok;
    }
};
struct Station {
    bool got_ip = true;
    bool associated = false;
    int reason = WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT;
    bool ConnectNow(const std::string&, const std::string&) {calls.push_back("connect"); return true;}
    bool WaitForConnected(int timeout) {assert(timeout == 20000); calls.push_back("dhcp"); return got_ip;}
    bool IsAssociated() const { return associated; }
    int LastDisconnectReason() const { return reason; }
};
enum class WifiEvent { Connecting };
enum class WifiTrialFailure { None, Unavailable, Association, Authentication, Dhcp, Save };
struct WifiManager {
    bool station_starts = true;
    bool IsInitialized() { return true; }
    struct { bool allow_config_ap = false; } config_;
    std::atomic<bool> station_trial_active_{false};
    Station station, *station_ = &station;
    void StopStation() { calls.push_back("stop"); }
    bool StartStationImpl(bool scan) {assert(!scan); calls.push_back("trial"); return station_starts;}
    void StartStation() { calls.push_back("restore"); }
    void NotifyEvent(WifiEvent, const std::string&) { calls.push_back("event"); }
    bool TestAndSaveStationNetwork(const std::string&, const std::string&, int, WifiTrialFailure*);
};
''' + method + r'''
int main() {
    WifiManager manager;
    WifiTrialFailure failure;
    const auto change = [&] { calls.clear(); return manager.TestAndSaveStationNetwork("candidate", "badpass1", 20000, &failure); };
    manager.station.got_ip = false;
    assert(!change() && failure == WifiTrialFailure::Authentication);
    assert((calls == std::vector<std::string>{"ram", "stop", "trial", "event", "connect", "dhcp", "stop", "restore"}));
    manager.station.associated = true;
    assert(!change() && failure == WifiTrialFailure::Dhcp);
    manager.station.got_ip = true;
    associated = "old";
    assert(!change() && calls.back() == "restore" && failure == WifiTrialFailure::Association);
    associated = "candidate";
    SsidManager::GetInstance().save_ok = false;
    assert(!change() && calls.back() == "restore" && failure == WifiTrialFailure::Save);
    SsidManager::GetInstance().save_ok = true;
    assert(change() && calls.back() == "save" && failure == WifiTrialFailure::None);
    manager.station_starts = false;
    assert(!change() && calls.back() == "restore");
    storage_available = false;
    assert(!change() && calls.size() == 1);
    manager.station_trial_active_.store(true);
    assert(!change() && calls.empty());
}
''')

    def test_mobile_recording_and_audition_report_actual_completion(self):
        if not shutil.which('node'):
            self.skipTest('node required')
        code = r'''
const assert = require('assert')
let page
Page = p => { page = p }
let started, stopped, failed, stops = 0
wx = { getRecorderManager: () => ({
  onStart: fn => { started = fn }, onStop: fn => { stopped = fn }, onError: fn => { failed = fn },
  start: options => assert.deepStrictEqual(options, {
    duration: 20000, sampleRate: 16000, numberOfChannels: 1, format: 'wav'
  }),
  stop: () => { stops++ }
}) }
require(process.argv[1])
const d = Object.assign({}, page, { data: structuredClone(page.data) })
d.setData = f => Object.assign(d.data, f)
d.startRecordClock = () => {}
d.stopRecordClock = () => {}
d.toast = text => { d.message = text }
const yieldToPromise = () => new Promise(resolve => setImmediate(resolve))
let poll = null, cancelCount = 0, status = 'playing'
setTimeout = fn => { poll = fn; return 1 }
d.client = {request: async (op, params) => {
  if (op === 'audition') return {request: 18, accepted: true}
  if (op === 'audition_status') return {request: 18, status}
  if (op === 'audition_stop') { assert.strictEqual(params.request, 18); cancelCount++; return {} }
  throw new Error(op)
}}
;(async () => {
  d.data.audioMode = 'phone'
  d.togglePhoneRecording(); started()
  assert(d.data.audioRecording)
  d.togglePhoneRecording(); assert.strictEqual(stops, 1)
  stopped({duration: 3000, tempFilePath: 'short.wav'})
  assert(!d.data.audioRecording && !d.data.audioPhonePending && d.data.audioError.includes('不足'))
  d.togglePhoneRecording(); started()
  d.cancelPhoneRecording()
  stopped({duration: 6000, tempFilePath: 'cancelled.wav'})
  assert.strictEqual(d.data.audioMode, 'phone')
  d.togglePhoneRecording(); started()
  stopped({duration: 6000, tempFilePath: 'ready.wav'})
  assert(d.data.audioDone && d.data.audioMode === 'upload' && d.data.audioFile === 'ready.wav')
  d.togglePhoneRecording(); failed({errMsg: 'auth denied'})
  assert(!d.data.audioPhonePending && d.data.audioError.includes('设置'))
  d.onTryVoice(); await yieldToPromise()
  assert(d.data.auditioning && poll)
  d.onTryVoice(); await yieldToPromise()
  assert.strictEqual(cancelCount, 1)
  assert(d.data.auditioning)
  status = 'cancelled'; poll(); await yieldToPromise()
  assert(!d.data.auditioning && d.message.includes('停止试听'))
  status = 'complete'; d.onTryVoice(); await yieldToPromise()
  assert(!d.data.auditioning)
})().catch(e => {console.error(e);process.exitCode=1})
'''
        subprocess.run(['node', '-e', code, str(ROOT / 'wzh-miniprogram/pages/device/device.js')],
                       check=True, timeout=10)
