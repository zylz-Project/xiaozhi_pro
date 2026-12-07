from importlib.util import find_spec
import os
import subprocess
import tempfile
import unittest
import json
from pathlib import Path
import sys
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

import enroll_ble_factory as factory
from wzh_factory_registry import load_registry, register, save_registry
from wzh_firmware_image import partition_table_bytes


class EnrollBleFactoryTests(unittest.TestCase):
    def test_device_and_local_credentials_must_match(self):
        mac = '021122334455'
        product = 'dinosaur'
        secret = factory.choose_secret({}, mac, product, None)
        self.assertEqual(len(bytes.fromhex(secret)), 32)
        registry = {mac: {'secret': secret, 'product': product}}
        self.assertEqual(factory.choose_secret(registry, mac, product, None), secret)
        self.assertEqual(factory.choose_secret(registry, mac, product, secret), secret)
        self.assertEqual(factory.choose_secret({}, mac, product, secret), secret)
        with self.assertRaises(ValueError):
            factory.choose_secret(registry, mac, product, '00' * 32 if secret != '00' * 32 else '11' * 32)

    @unittest.skipUnless(os.environ.get('IDF_PATH') and find_spec('esp_idf_nvs_partition_gen'),
                         'ESP-IDF NVS tools required')
    def test_generated_factory_nvs_and_corruption(self):
        with tempfile.TemporaryDirectory() as directory:
            source = Path(directory) / 'seed.csv'
            image = Path(directory) / 'seed.bin'
            credential = bytes(range(32))
            source.write_text('key,type,encoding,value\nwzh_ble,namespace,,\n'
                              f'secret,data,hex2bin,{credential.hex()}\ndone,data,u8,1\n')
            for nvs_version in ('1', '2'):
                with self.subTest(nvs_version=nvs_version):
                    subprocess.run([sys.executable, '-m', 'esp_idf_nvs_partition_gen',
                                    'generate', str(source), str(image), '0x3000', '--version',
                                    nvs_version], check=True, capture_output=True)
                    partition = image.read_bytes()
                    self.assertEqual(factory.read_factory_secret(partition), credential.hex())
                    # A page may have been recycled. Check an initialized,
                    # entry-free page and a valid page after an erased page.
                    self.assertIsNone(factory.read_factory_secret(
                        partition[:32] + b'\xff' * (len(partition) - 32)))
                    self.assertEqual(factory.read_factory_secret(
                        b'\xff' * 4096 + partition[:-4096]), credential.hex())
                    offset = partition.index(credential)
                    invalid = partition[:offset] + b'\xff' + partition[offset + 1:]
                    with self.assertRaisesRegex(ValueError, '蓝牙登记分区格式异常'):
                        factory.read_factory_secret(invalid)

    def test_registry_written_privately_and_rejects_public_permissions(self):
        with tempfile.TemporaryDirectory() as directory:
            registry_path = Path(directory) / 'ble_devices.json'
            data = {'021122334455': {'product': 'dinosaur', 'secret': '42' * 32}}
            save_registry(registry_path, data)
            self.assertEqual(registry_path.stat().st_mode & 0o777, 0o600)
            self.assertEqual(load_registry(registry_path), data)
            registry_path.chmod(0o644)
            with self.assertRaises(ValueError):
                load_registry(registry_path)

    def test_station_sync_merges_and_preserves_other_devices(self):
        with tempfile.TemporaryDirectory() as directory:
            registry_path = Path(directory) / 'ble_devices.json'
            first = {'mac': '021122334455', 'product': 'dinosaur', 'secret': '42' * 32}
            second = {'mac': '021122334456', 'product': 'crawling-panda', 'secret': '33' * 32}
            register(registry_path, first)
            register(registry_path, second)
            register(registry_path, first)
            with self.assertRaises(ValueError):
                register(registry_path, {**first, 'secret': '11' * 32})
            records = load_registry(registry_path)
            self.assertEqual(records[first['mac']]['secret'], first['secret'])
            self.assertEqual(records[second['mac']]['product'], second['product'])

    def test_current_build_detection_uses_the_firmware_identity(self):
        with tempfile.TemporaryDirectory() as directory:
            build = Path(directory)
            (build / 'config').mkdir()
            (build / 'config/sdkconfig.json').write_text(json.dumps({'WZH_FACTORY_BLE': True}))
            (build / 'partition_table').mkdir()
            (build / 'partition_table/partition-table.bin').write_bytes(partition_table_bytes(True))
            application = build / 'xiaozhi.bin'
            application.write_bytes(b'pre\x00wzh-crawlpanda/\x00')
            self.assertEqual(factory.built_variant(build), 'wzh-crawlpanda')
            application.write_bytes(b'wzh-crawlpanda/\x00wzh-tailredpanda/\x00')
            with self.assertRaises(ValueError):
                factory.built_variant(build)

    def test_after_flash_sync_sets_seed_once_and_does_not_reopen(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / 'ble_devices.json'
            seed = b'\xff' * factory.FACTORY_NVS_SIZE
            events = []

            def run(command, **kwargs):
                nonlocal seed
                if 'read-flash' in command:
                    data = (partition_table_bytes(True)
                            if hex(factory.PARTITION_TABLE_OFFSET) == command[-3] else seed)
                    Path(command[-1]).write_bytes(data)
                elif 'esp_idf_nvs_partition_gen' in command:
                    entry = Path(command[-3]).read_text().splitlines()[2].split(',')[-1]
                    Path(command[-2]).write_bytes(bytes.fromhex(entry).ljust(len(seed), b'\xff'))
                elif 'write-flash' in command:
                    events.append('write')
                    seed = Path(command[-1]).read_bytes()
                else:
                    self.fail(f'unexpected command {command[:3]}')

            def sync(mac, product, secret):
                self.assertEqual(load_registry(path)[mac]['secret'], secret)
                events.append('sync')

            with mock.patch.object(factory, 'version', return_value='5.3.0'), \
                    mock.patch.object(factory.subprocess, 'check_output', return_value='MAC: 02:11:22:33:44:55\n'), \
                    mock.patch.object(factory.subprocess, 'run', side_effect=run), \
                    mock.patch.object(factory, 'read_factory_secret',
                                      side_effect=lambda data: None if data == b'\xff' * len(data)
                                      else data[:32].hex()), \
                    mock.patch.object(factory, 'sync_registration', side_effect=sync) as publish:
                enroll = lambda: factory.enroll('/dev/test', 460800, 'dinosaur', path, False, sync=True)
                publish.side_effect = ValueError('station offline')
                with self.assertRaises(ValueError):
                    enroll()
                self.assertEqual(events, [])
                publish.side_effect = sync
                self.assertEqual(enroll(), '021122334455')
                self.assertEqual(enroll(), '021122334455')
                self.assertEqual(events, ['sync', 'write', 'sync'])
                path.unlink()
                self.assertEqual(enroll(), '021122334455')
                self.assertEqual(load_registry(path)['021122334455']['secret'], seed[:32].hex())
                self.assertEqual(events, ['sync', 'write', 'sync', 'sync'])
