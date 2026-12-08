import subprocess
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[2]


class MiniProgramBleScanTest(unittest.TestCase):
    def run_js(self, script):
        subprocess.run(['node', '-e', script], cwd=ROOT, check=True, timeout=10)

    def test_incomplete_write_is_discarded_before_the_next_request(self):
        self.run_js(r'''
const assert = require('node:assert/strict')
const BleClient = require('./wzh-miniprogram/services/ble')
const client = new BleClient()
Object.assign(client, { connected: true, deviceId: 'one', serviceId: 'service', rxId: 'rx' })
const stale = {payload: 'x'.repeat(40)}
client._mtu = JSON.stringify({id:1, op:'write_old', data:stale}).length
let wire = '', writes = 0, failMarker = true
const executed = []
global.wx = {writeBLECharacteristicValue({value, success, fail}) {
  const slice = Buffer.from(value).toString()
  ++writes
  if (writes === 2 || (failMarker && slice === '\0\n')) return fail({errCode:10008})
  wire += slice
  if (wire.endsWith('\n')) {
    if (!wire.includes('\0')) {
      const frame = JSON.parse(wire)
      executed.push(frame.op)
      client._onData(Buffer.from(JSON.stringify({id:frame.id, ok:true, data:{pong:true}}) + '\n'))
    }
    wire = ''
  }
  success()
}}
;(async () => {
  await assert.rejects(client.request('write_old', stale))
  assert.equal(wire, JSON.stringify({id:1, op:'write_old', data:stale}))
  await assert.rejects(client.request('skipped'))
  assert.equal(writes, 3)
  failMarker = false
  assert.deepEqual(await client.request('ping'), {pong:true})
  assert.deepEqual(executed, ['ping'])
  assert.deepEqual(await client.request('ping'), {pong:true})
  assert.equal(writes, 6)
})().catch(error => { console.error(error); process.exitCode = 1 })
''')

    def test_pending_write_fragments_do_not_cross_a_reconnection(self):
        self.run_js(r'''
const assert = require('node:assert/strict')
const BleClient = require('./wzh-miniprogram/services/ble')
const turn = () => new Promise(resolve => setImmediate(resolve))
const writes = []
let release
global.wx = {
  writeBLECharacteristicValue: ({ deviceId, success }) => { writes.push(deviceId); release = success },
  closeBLEConnection: ({ complete }) => complete()
}
;(async () => {
  const client = new BleClient()
  Object.assign(client, { connected: true, deviceId: 'old', serviceId: 'service', rxId: 'rx' })
  const first = assert.rejects(client.request('test', { payload: 'x'.repeat(80) }))
  const queued = assert.rejects(client.request('test', {}))
  await turn()
  assert.deepEqual(writes, ['old'])
  await client.close()
  await Promise.all([first, queued])
  Object.assign(client, { connected: true, deviceId: 'replacement' })
  release()
  await turn()
  assert.deepEqual(writes, ['old'])
})().catch(error => { console.error(error); process.exitCode = 1 })
''')

    def test_recent_device_metadata_does_not_trigger_connect(self):
        self.run_js(r'''
const assert = require('node:assert/strict')
let page, scans = 0, attempts = 0
global.Page = value => { page = value }
global.getApp = () => ({ globalData: {} })
global.wx = {
  getDeviceInfo: () => ({ platform: 'ios' }),
  getStorageSync: key => key === 'panda-last-device' ? {
    deviceId: 'red', product: 'redpanda', name: 'RedPanda-0001', identity: 'instance', ts: Date.now()
  } : true
}
require('./wzh-miniprogram/pages/connect/connect.js')
page.setData = (data, done) => { Object.assign(page.data, data); if (done) done() }
const client = {
  connect: async () => { attempts++ },
  stopScan: async () => {}, close: async () => {},
  scan: async () => { scans++; return [] }
}
page.getClient = () => { page.client = client; return client }
page.onLoad({})
page.onShow()
setImmediate(() => {
  assert.equal(attempts, 0)
  assert.equal(scans, 1)
  assert.equal(page.data.connecting, false)
  assert.equal(page.data.error, '')
  assert.equal(page.data.lastName, 'RedPanda-0001')
  page.onUnload()
})
''')

    def test_closing_adapter_fences_late_connection_and_next_client_scan(self):
        self.run_js(r'''
const assert = require('node:assert/strict')
const BleClient = require('./wzh-miniprogram/services/ble')
const turn = () => new Promise(resolve => setImmediate(resolve))
let opens = 0, starts = 0, stops = 0, finishConnection, finishClose, onFound, onAdapterState
global.wx = {
  openBluetoothAdapter: ({success}) => { ++opens; success() },
  closeBluetoothAdapter: ({success, fail}) => {
    finishClose = (ok = true) => ok ? success() : fail({errCode: 10008})
  },
  createBLEConnection: ({success}) => { finishConnection = success },
  onBluetoothDeviceFound: fn => { onFound = fn },
  onBluetoothAdapterStateChange: fn => { onAdapterState = fn },
  getBluetoothAdapterState: ({success}) => success({available: true, discovering: true}),
  startBluetoothDevicesDiscovery: ({success}) => { ++starts; success() },
  stopBluetoothDevicesDiscovery: ({complete}) => { ++stops; complete() }
}
;(async () => {
  const oldClient = new BleClient()
  const old = assert.rejects(oldClient.connect('old', {product: 'redpanda'}), /已取消/)
  await turn()
  assert(finishConnection)
  const closed = oldClient.close()
  assert(finishClose, 'start closing before the mini program suspends')
  assert.strictEqual(oldClient.close(), closed)

  const nextClient = new BleClient()
  const scan = nextClient.scan(5000)
  await turn()
  assert.equal(opens, 1)
  assert.equal(starts, 0)
  finishClose()
  await closed
  await turn()
  assert.equal(opens, 2)
  assert.equal(starts, 1)
  await onAdapterState({available: false}) // Late notification from closing the previous adapter.
  finishConnection()
  await old
  assert.equal(oldClient.connected, false)
  onFound({devices: [{deviceId: 'toy', localName: 'RedPanda-0001', RSSI: -40}]})
  await nextClient.stopScan()
  assert.equal((await scan)[0].deviceId, 'toy')
  assert.equal(stops, 1)

  const cancelledScan = nextClient.scan(5000)
  await turn()
  const fallback = nextClient.close()
  finishClose(false)
  await fallback
  assert.deepEqual(await cancelledScan, [])
  assert.equal(stops, 2)
})().catch(error => { console.error(error); process.exitCode = 1 })
''')

    def test_ios_snapshot_only_admits_devices_added_during_scan(self):
        self.run_js(r'''
const assert = require('node:assert/strict')
const BleClient = require('./wzh-miniprogram/services/ble')
const { BLE } = require('./wzh-miniprogram/services/config')
const cached = {deviceId: 'cached', localName: 'RedPanda-0001', RSSI: -35}
const live = {deviceId: 'new', name: 'WZH2-r-012345671234', advertisServiceUUIDs: [BLE.SERVICE_UUID]}
const factory = {deviceId: 'factory', localName: 'WZH2-d-012345674567'}
const turn = () => new Promise(resolve => setImmediate(resolve))
let scanning = false
global.wx = {
  getDeviceInfo: () => ({platform: 'ios'}),
  openBluetoothAdapter: ({success}) => success(),
  getBluetoothDevices: ({success}) => success({devices: scanning ? [cached, live, factory] : [cached]}),
  startBluetoothDevicesDiscovery: ({success}) => { scanning = true; success() },
  stopBluetoothDevicesDiscovery: ({complete}) => { scanning = false; complete() }
}
;(async () => {
  const client = new BleClient()
  const scan = client.scan(5000)
  await turn()
  await client.stopScan()
  const devices = await scan
  assert.deepEqual(devices.map(d => [d.deviceId, d.live]), [['new', true], ['cached', false]])
  assert.equal(devices[0].product, '')
})().catch(error => { console.error(error); process.exitCode = 1 })
''')

    def test_live_reports_supplement_cached_names_without_duplicates(self):
        self.run_js(r'''
const assert = require('node:assert/strict')
const BleClient = require('./wzh-miniprogram/services/ble')
const { BLE } = require('./wzh-miniprogram/services/config')
const turn = () => new Promise(resolve => setImmediate(resolve))
let report, feedSnapshot
global.wx = {
  getDeviceInfo: () => ({ platform: 'android' }),
  onBluetoothDeviceFound: fn => { report = devices => fn({ devices }) },
  openBluetoothAdapter: ({ success }) => success(),
  startBluetoothDevicesDiscovery: options => {
    assert.equal(options.powerLevel, 'high')
    assert.equal(options.allowDuplicatesKey, true)
    assert.equal(options.interval, 0)
    assert.equal(options.services, undefined)
    options.success()
  },
  getBluetoothDevices: ({ success }) => { feedSnapshot = devices => success({ devices }) },
  stopBluetoothDevicesDiscovery: ({ complete }) => complete()
}
;(async () => {
  const client = new BleClient()
  const updates = []
  const result = client.scan(5000, devices => updates.push(devices))
  await turn()
  feedSnapshot([{ deviceId: 'red', name: 'RedPanda-0001', RSSI: -70 }])
  assert.equal(updates.at(-1)[0].live, false)

  report([
    { deviceId: 'red', name: 'Generic Peripheral', localName: 'redpanda-0001', RSSI: -55 },
    { deviceId: 'crawl', localName: 'CrawlPanda-0002', RSSI: -64 },
    { deviceId: 'dino', name: 'Dino-0003', RSSI: -67 },
    { deviceId: 'unnamed', advertisServiceUUIDs: [BLE.SERVICE_UUID], RSSI: -83 },
    { deviceId: 'other', name: 'Headphones', RSSI: -20 }
  ])
  const devices = updates.at(-1)
  assert.deepEqual(devices.map(d => d.product), ['redpanda', 'crawlPanda', 'dinosaur', ''])
  assert.equal(devices[0].name, 'redpanda-0001')
  assert.equal(devices[0].live, true)

  report([{ deviceId: 'red', RSSI: -56 }])
  assert.equal(updates.length, 2)
  report([{ deviceId: 'red', name: 'Dino-9999', RSSI: -56 }])
  assert.equal(updates.length, 2)
  feedSnapshot([{ deviceId: 'red', localName: 'Dino-9999', RSSI: -90 }])
  assert.equal(updates.length, 2)
  await client.stopScan()
  assert.equal((await result)[0].name, 'redpanda-0001')
  report([{ deviceId: 'late', localName: 'RedPanda-AAAA' }])
  assert.equal(updates.length, 2)
})().catch(error => { console.error(error); process.exitCode = 1 })
''')

    def test_failed_start_and_pending_stop_can_be_retried(self):
        self.run_js(r'''
const assert = require('node:assert/strict')
const BleClient = require('./wzh-miniprogram/services/ble')
const turn = () => new Promise(resolve => setImmediate(resolve))
let auth = 'denied', starts = 0, binds = 0, finishStop
global.wx = {
  getDeviceInfo: () => ({ platform: 'ios' }),
  getAppAuthorizeSetting: () => ({ bluetoothAuthorized: auth }),
  onBluetoothDeviceFound: () => { binds++ },
  openBluetoothAdapter: ({ success }) => success(),
  startBluetoothDevicesDiscovery: options => {
    assert.equal(options.powerLevel, undefined)
    starts++
    if (auth === 'denied') options.fail({ errCode: 10001 })
    else options.success()
  },
  stopBluetoothDevicesDiscovery: ({ complete }) => { finishStop = complete }
}
;(async () => {
  const client = new BleClient()
  const failure = assert.rejects(client.scan(5000), /微信的蓝牙权限/)
  await turn()
  finishStop()
  await failure

  auth = 'authorized'
  client.scan(5000)
  await turn()
  const stop = client.stopScan()
  await turn()
  client.scan(5000)
  assert.equal(starts, 2)
  finishStop()
  await stop

  const replacement = new BleClient()
  replacement.scan(5000)
  await turn()
  assert.equal(starts, 3)
  assert.equal(binds, 1)
  const close = replacement.close()
  await turn()
  finishStop()
  await close
})().catch(error => { console.error(error); process.exitCode = 1 })
''')

    def test_empty_discovery_and_disabled_adapter_have_distinct_outcomes(self):
        self.run_js(r'''
const assert = require('node:assert/strict')
const BleClient = require('./wzh-miniprogram/services/ble')
let available = true, discovering = false, denied = false, starts = 0
let onDeviceFound
global.wx = {
  getDeviceInfo: () => ({ platform: 'android' }),
  getAppAuthorizeSetting: () => ({ bluetoothAuthorized: denied ? 'denied' : 'authorized' }),
  onBluetoothDeviceFound: cb => { onDeviceFound = cb },
  openBluetoothAdapter: ({ success }) => success(),
  getBluetoothAdapterState: ({ success }) => success({ available, discovering }),
  startBluetoothDevicesDiscovery: ({ fail }) => {
    starts++
    fail({ errCode: 10008 })
  },
  stopBluetoothDevicesDiscovery: ({ complete }) => complete()
}
;(async () => {
  const client = new BleClient()
  assert.deepEqual(await client.scan(5), [])
  assert.equal(starts, 2)

  discovering = true
  const live = client.scan(30)
  await new Promise(resolve => setImmediate(resolve))
  onDeviceFound({ devices: [{ deviceId: 'red', localName: 'RedPanda-0123', RSSI: -55 }] })
  assert.equal((await live)[0].deviceId, 'red')
  assert.equal(starts, 3)

  available = false
  await assert.rejects(client.scan(5), /蓝牙未打开/)
  available = true; denied = true
  await assert.rejects(client.scan(5), /蓝牙权限已关闭/)
})().catch(error => { console.error(error); process.exitCode = 1 })
''')

    def test_page_restarts_scan_and_ignores_obsolete_results(self):
        self.run_js(r'''
const assert = require('node:assert/strict')
const turn = () => new Promise(resolve => setImmediate(resolve))
let page
const connectionAttempts = []
global.Page = definition => { page = definition }
global.wx = {
  getDeviceInfo: () => ({ platform: 'ios' }),
  getStorageSync: key => key === 'panda-last-device' ? { deviceId: 'red', product: 'redpanda' } : 1
}
require('./wzh-miniprogram/pages/connect/connect.js')
page.setData = (data, done) => { Object.assign(page.data, data); if (done) done() }
const rounds = []
const client = {
  stopScan: async () => {},
  scan: (timeout, found) => new Promise(resolve => rounds.push({ found, resolve })),
  close: async () => {}
}
page.getClient = () => { page.client = client; return client }
const red = { deviceId: 'red', product: 'redpanda', name: 'RedPanda-0001', RSSI: -55 }
const crawl = { deviceId: 'crawl', product: 'crawlPanda', name: 'CrawlPanda-0002', RSSI: -55 }
page.connectTo = item => { connectionAttempts.push(item.deviceId) }
;(async () => {
  page.onLoad({})
  page.onShow()
  await turn()
  rounds[0].found([{ ...red, live: false }])
  assert.equal(page.data.visibleDevices.length, 1)
  assert.equal(connectionAttempts.length, 0)

  page.onScan()
  await turn()
  assert.equal(rounds.length, 2)
  rounds[0].resolve([red])
  await turn()
  assert.equal(page.data.visibleDevices.length, 0)
  rounds[1].found([{ ...red, live: true }, crawl])
  assert.equal(page.data.visibleDevices.length, 2)
  assert.equal(connectionAttempts.length, 0)

  page.onHide()
  rounds[1].resolve([])
  page.onShow()
  await turn()
  rounds[2].resolve([red])
  await turn()
  assert.equal(page.data.visibleDevices.length, 1)
  assert.equal(page.data.scanning, false)
  assert.equal(connectionAttempts.length, 0)
  await page.onConnect({ currentTarget: { dataset: { id: 'red' } } })
  assert.deepEqual(connectionAttempts, ['red'])
  page.onUnload()
})().catch(error => { console.error(error); process.exitCode = 1 })
''')
