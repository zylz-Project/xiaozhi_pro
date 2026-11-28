import tempfile
import unittest
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

import enroll_ble_factory as factory


class EnrollBleFactoryTests(unittest.TestCase):
    def test_retry_reuses_seed_and_unregistered_partition_is_never_overwritten(self):
        mac = '021122334455'
        product = 'dinosaur'
        empty = b'\xff' * factory.FACTORY_NVS_SIZE
        secret = factory.choose_secret({}, mac, product, empty, False)
        self.assertEqual(len(bytes.fromhex(secret)), 32)
        registry = {mac: {'secret': secret, 'product': product}}
        seeded = bytes.fromhex(secret) + empty[32:]
        self.assertEqual(factory.choose_secret(registry, mac, product, empty, False), secret)
        self.assertEqual(factory.choose_secret(registry, mac, product, seeded, True), secret)
        with self.assertRaises(ValueError):
            factory.choose_secret(registry, mac, product, seeded, False)
        with self.assertRaises(ValueError):
            factory.choose_secret({}, mac, product, seeded, True)

    def test_registry_written_privately_and_rejects_public_permissions(self):
        with tempfile.TemporaryDirectory() as directory:
            registry_path = Path(directory) / 'ble_devices.json'
            data = {'021122334455': {'product': 'dinosaur', 'secret': '42' * 32}}
            factory.save_registry(registry_path, data)
            self.assertEqual(registry_path.stat().st_mode & 0o777, 0o600)
            self.assertEqual(factory.load_registry(registry_path), data)
            registry_path.chmod(0o644)
            with self.assertRaises(ValueError):
                factory.load_registry(registry_path)
