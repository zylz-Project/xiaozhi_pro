"""Exercise the actual mini-program page lifecycle with a minimal WeChat stub."""

import shutil
import subprocess
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[2]


class DeviceLifecycleTest(unittest.TestCase):
    def test_reset_waits_for_matching_progress_and_renews_timeout_only_on_changes(self):
        if not shutil.which('node'):
            self.skipTest('node required')
        program = r'''
const assert = require('node:assert/strict')
let page, timer = 0, success = 0
const timers = new Map()
global.Page = definition => { page = definition }
global.wx = {showToast({icon}) { if (icon === 'success') ++success }}
global.setTimeout = (fn, ms) => { const id = ++timer; timers.set(id, {fn, ms}); return id }
global.clearTimeout = id => timers.delete(id)
require('./wzh-miniprogram/pages/device/device.js')
page.setData = patch => Object.assign(page.data, patch)
page.returnToConnect = async () => {}
page.data.resetReady = true
let status = {request:7, phase:'deleting_cloud', current:1, total:4}
page.client = {request: async (op, args) => {
  if (op === 'reset_factory') {
    assert.deepEqual(args, {statusPoll:true})
    return {accepted:true, statusPoll:true, request:7}
  }
  assert.equal(op, 'reset_status')
  return status
}}
;(async () => {
  const pending = page.confirmReset()
  await new Promise(resolve => setImmediate(resolve))
  assert.match(page.data.resetStage, /1\/4/)
  const deadline = page._resetTimeout
  assert.equal(timers.get(deadline).ms, 90000)
  page.onBleEvent('reset', {request:6, phase:'rebooting'})
  assert.equal(success, 0)
  await timers.get(page._resetPollTimer).fn()
  assert.equal(page._resetTimeout, deadline)
  status = {...status, current:2}
  await timers.get(page._resetPollTimer).fn()
  assert.equal(timers.has(deadline), false)
  assert.match(page.data.resetStage, /2\/4/)
  status = {...status, phase:'rebooting'}
  await timers.get(page._resetPollTimer).fn()
  await pending
  assert.equal(success, 1)
  assert.equal(page.data.resetting, false)
  assert.equal(timers.has(page._resetTimeout), false)
})().catch(error => { console.error(error); process.exitCode = 1 })
'''
        subprocess.run(['node', '-e', program], cwd=ROOT, check=True, timeout=15)

    def test_absent_temperature_and_signal_do_not_display_as_measurements(self):
        if not shutil.which('node'):
            self.skipTest('node required')
        program = r'''
const assert = require('node:assert/strict')
let page
global.Page = definition => { page = definition }
global.getApp = () => ({globalData: {}})
require('./wzh-miniprogram/pages/device/device.js')
page.setData = patch => Object.assign(page.data, patch)
const displayed = () => {
  const {temp, tempState, signalBars} = page.data.status
  return [temp, tempState, signalBars]
}
page.applyStatus({online:false, temp:0, rssi:0})
assert.deepEqual(displayed(), ['—', '未获取', 0])
page.applyStatus({online:true, temperature_c:54.6, temp:54.6, rssi:-58})
assert.deepEqual(displayed(), ['55', '偏热', 3])
page.applyStatus({volume:70})
assert.deepEqual(displayed(), ['55', '偏热', 3])
page.applyStatus({online:false, temp:null, rssi:0})
assert.deepEqual(displayed(), ['—', '未获取', 0])
page.applyStatus({online:true, transport:'cellular', temperature_c:0, temp:0, rssi:-51})
assert.deepEqual(displayed(), ['0', '正常', 0])
'''
        subprocess.run(['node', '-e', program], cwd=ROOT, check=True, timeout=15)

    def test_failed_detail_navigation_releases_connection_for_retry(self):
        if not shutil.which('node'):
            self.skipTest('node required')
        program = r'''
const assert = require('node:assert/strict')
let app, definition, failRoute = true, closed = 0
global.App = value => { app = value }
global.Page = value => { definition = value }
global.getApp = () => app
global.wx = {
  redirectTo({url, success, fail}) {
    assert.equal(url, '/pages/device/device?toy=redpanda')
    if (failRoute) fail()
    else success()
  }
}
require('./wzh-miniprogram/app.js')
require('./wzh-miniprogram/pages/connect/connect.js')
const client = {
  async connect() { return { device: { productId: 'WZH-RP01' }, status: { online: true } } },
  async close() { ++closed }
}
const page = Object.assign({}, definition, {
  client, _visible: true, _scanId: 0,
  data: structuredClone(definition.data),
  setData(patch) { Object.assign(this.data, patch) }
})
const toy = { deviceId: 'one', name: 'RedPanda-1234', product: 'redpanda' }
;(async () => {
  await page.connectTo(toy)
  assert.deepEqual([app.globalData.ble, app.globalData.lastStatus, closed], [null, null, 1])
  assert.equal(page.data.connecting, false)
  assert.equal(page.data.error, '无法打开设备详情，请重试')
  failRoute = false
  await page.connectTo(toy)
  assert.equal(app.globalData.ble, client)
  assert.equal(page.connected, true)
  assert.equal(closed, 1)
})().catch(error => { console.error(error); process.exitCode = 1 })
'''
        subprocess.run(['node', '-e', program], cwd=ROOT, check=True, timeout=15)

    def test_startup_notice_appears_persists_across_partial_update_and_clears(self):
        if not shutil.which('node'):
            self.skipTest('node required')
        program = r'''
const assert = require('assert');
let definition;
global.Page = value => { definition = value; };
global.getApp = () => ({ globalData: {} });
require('./wzh-miniprogram/pages/device/device.js');
const page = Object.assign({}, definition, {
 data: Object.assign({}, definition.data),
 setData(patch) { Object.assign(this.data, patch); },
 orbVars() { return ''; }
});
page.applyStatus({online: true, state: 'idle', startup_notice: '设备温度过高'});
assert.strictEqual(page.data.status.startupNotice, '设备温度过高');
page.applyStatus({volume: 42});
assert.strictEqual(page.data.status.startupNotice, '设备温度过高');
page.applyStatus({startup_notice: ''});
assert.strictEqual(page.data.status.startupNotice, '');
page.applyStatus({onboarding: {done: false, active: false, blocked: true, next_step: 7, step_count: 13}});
assert.strictEqual(page.data.ctaDisabled, true);
assert.strictEqual(page.data.ctaLabel, '请先完成使用教程');
page.applyStatus({onboarding: {done: true, active: false, blocked: false, next_step: 13, step_count: 13}});
assert.strictEqual(page.data.ctaDisabled, false);
page.applyStatus({onboarding: {done: 'false', next_step: 'invalid', step_count: -3}});
assert.strictEqual(page.data.status.onboarding.done, false);
'''
        subprocess.run(['node', '-e', program], cwd=ROOT, check=True, timeout=15)

    def test_show_refreshes_safe_area_and_connected_device(self):
        if not shutil.which('node'):
            self.skipTest('node required')
        program = r'''
const assert = require('assert');
let definition;
global.Page = value => { definition = value; };
let info = { windowWidth: 390, windowHeight: 800, screenTop: 44,
  statusBarHeight: 44, safeArea: { bottom: 810 } };
global.wx = {
  getWindowInfo: () => info,
  getMenuButtonBoundingClientRect: () => ({ bottom: 88 })
};
require('./wzh-miniprogram/pages/device/device.js');
let refreshed = 0, timers = 0;
const page = Object.assign({}, definition, {
  data: Object.assign({}, definition.data, { safeBottom: 0 }),
  client: {},
  setData(patch) { Object.assign(this.data, patch); },
  refreshStatus() { ++refreshed; },
  startStatusTimer() { ++timers; }
});
page.onShow();
assert.strictEqual(page.data.safeBottom, 34);
assert.strictEqual(page.data.menuBottom, 44);
assert.strictEqual(page.data.statusBarHeight, 0);
assert.strictEqual(page.data.windowHeight, 800);
assert(page.data.assistantY + 390 * 100 / 750 < 766);
assert.strictEqual(refreshed, 1);
assert.strictEqual(timers, 1);
page.client = null;
info = { windowWidth: 360, windowHeight: 760, screenTop: 0,
  statusBarHeight: 24, safeArea: { bottom: 760 } };
page.onShow();
assert.strictEqual(page.data.safeBottom, 0);
assert.strictEqual(page.data.statusBarHeight, 24);
assert.strictEqual(page.data.windowHeight, 760);
assert.strictEqual(refreshed, 1);
assert.strictEqual(timers, 1);
'''
        subprocess.run(['node', '-e', program], cwd=ROOT, check=True, timeout=15)

    def test_ios_console_uses_plain_scrolling_and_measures_space_below_header(self):
        if not shutil.which('node'):
            self.skipTest('node required')
        program = r'''
const assert = require('node:assert/strict')
const fs = require('node:fs')
let definition, platform = 'ios', measured
global.Page = value => { definition = value }
global.getApp = () => ({
  globalData: {ble: {onEvent() {}, device: null}}
})
global.wx = {
  getDeviceInfo: () => ({ platform }),
  getStorageSync() {},
  createSelectorQuery() {
    const selectors = []
    return {
      in() { return this },
      select(selector) { selectors.push(selector); return this },
      boundingClientRect() { return this },
      exec(fn) {
        assert.deepEqual(selectors, ['.sheet-more.console', '.con-head'])
        measured = () => fn([{bottom: 762}, {bottom: 128}])
      }
    }
  }
}
global.setTimeout = fn => { fn(); return 1 }
global.clearTimeout = () => {}
require('./wzh-miniprogram/pages/device/device.js')
const template = fs.readFileSync('./wzh-miniprogram/pages/device/device.wxml', 'utf8')
assert.match(template, /class="console-scroll"[^>]+scroll-y="{{true}}" enhanced="{{enhancedConsoleScroll}}"/)
const page = Object.assign({}, definition, {
  data: structuredClone(definition.data),
  setData(data, cb) { Object.assign(this.data, data); if (cb) cb() },
  syncDevice() {}, applyStatus() {}, refreshStatus() {}, refreshVoices() {}, startStatusTimer() {}
})
page.onLoad({toy: 'redpanda'})
assert.equal(page.data.enhancedConsoleScroll, false)
page.data.expanded = true
page.measureConsoleView()
measured()
assert.equal(page.data.consoleHeight, 634)
page.onConsoleScroll({detail: {scrollHeight: 1290, scrollTop: 620}})
assert.equal(page.data.assistDim, true)
platform = 'android'
page.onLoad({toy: 'redpanda'})
assert.equal(page.data.enhancedConsoleScroll, true)
'''
        subprocess.run(['node', '-e', program], cwd=ROOT, check=True, timeout=15)

    def test_background_releases_device_and_returns_to_scan_on_foreground(self):
        if not shutil.which('node'):
            self.skipTest('node required')
        program = r'''
const assert = require('node:assert/strict')
let app, definition, closed = 0, redirects = 0
global.App = value => { app = value }
global.Page = value => { definition = value }
global.getApp = () => app
global.wx = {
  redirectTo({url}) { assert.equal(url, '/pages/connect/connect'); ++redirects }
}
require('./wzh-miniprogram/app.js')
require('./wzh-miniprogram/pages/device/device.js')
const client = {
  connected: true,
  close() { if (this.connected) ++closed; this.connected = false }
}
app.setBle(client, false)
const page = Object.assign({}, definition, {
  client,
  data: structuredClone(definition.data),
  setData(patch, done) { Object.assign(this.data, patch); if (done) done() },
  cancelPhoneRecording() {},
  refreshStatus() {},
  startStatusTimer() {},
  scheduleFirstGuide() {}
})
;(async () => {
  app.filePickerClient = client
  app.onHide()
  assert.equal(closed, 0)
  app.filePickerClient = null
  page.onHide()
  app.onHide()
  assert.equal(closed, 1)
  assert.equal(app.globalData.ble, null)
  assert.equal(redirects, 0)
  page.onShow()
  await new Promise(resolve => setImmediate(resolve))
  assert.equal(redirects, 1)
  assert.equal(closed, 1)
})().catch(error => { console.error(error); process.exitCode = 1 })
'''
        subprocess.run(['node', '-e', program], cwd=ROOT, check=True, timeout=15)

    def test_guide_is_remembered_per_device_and_reset_only_after_success(self):
        if not shutil.which('node'):
            self.skipTest('node required')
        program = r'''
const assert = require('assert');
let definition, nextTimer = 1;
const timers = new Map();
global.Page = value => { definition = value; };
global.setTimeout = fn => { const id = nextTimer++; timers.set(id, fn); return id; };
global.clearTimeout = id => { timers.delete(id); };
global.wx = {
  getStorageSync() { throw new Error('guide must use the device'); },
  setStorageSync() { throw new Error('guide must use the device'); }
};
global.getApp = () => ({ globalData: {} });
require('./wzh-miniprogram/pages/device/device.js');
const deviceDone = new Map();
function open(identity, epoch) {
  const key = identity + ':' + epoch;
  const page = Object.assign({}, definition, {
    data: JSON.parse(JSON.stringify(definition.data)),
    client: { device: { identity, guide_epoch: epoch }, request: async (op, data) => {
      assert.strictEqual(op, 'guide_complete');
      assert.strictEqual(data.epoch, epoch);
      deviceDone.set(key, true);
    } },
    setData(patch, callback) { Object.assign(this.data, patch); if (callback) callback(); },
    startDeviceGuide(kind) { this.data.guideOpen = true; this.data.guideKind = kind; },
    syncRailDrift() {}
  });
  page.syncDevice();
  page.onReady();
  page.applyStatus({ online: true, wifi: { configured: true }, guide_done: deviceDone.get(key) === true });
  for (const [id, fn] of timers) { timers.delete(id); fn(); }
  return page;
}
(async () => {
  const first = open('unit-a', 4);
  assert.strictEqual(first.data.guideKind, 'first');
  await first.closeGuide(); // Explicit skip also applies across phones.
  assert.strictEqual(first.data.guideOpen, false);
  assert.strictEqual(open('unit-a', 4).data.guideOpen, false);
  assert.strictEqual(open('unit-b', 4).data.guideOpen, true);
  assert.strictEqual(open('unit-a', 5).data.guideOpen, true);
})().catch(error => { console.error(error); process.exitCode = 1; });
'''
        subprocess.run(['node', '-e', program], cwd=ROOT, check=True, timeout=15)


if __name__ == '__main__':
    unittest.main()
