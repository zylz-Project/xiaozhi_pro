"""Keep each compiled firmware identity aligned with its mini-program role."""
import json
import re
import shutil
import subprocess
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[2]


class WzhProductIdentityTest(unittest.TestCase):
    def test_ble_product_identity_matches_miniprogram(self):
        if not shutil.which('node'):
            self.skipTest('node required')
        products = json.loads(subprocess.check_output(
            ['node', '-e', "console.log(JSON.stringify(require('./wzh-miniprogram/services/products').PRODUCTS))"],
            cwd=ROOT, text=True))
        for board, product in (('wzh_crawlPanda', 'crawlPanda'),
                               ('wzh_dinosaur', 'dinosaur'),
                               ('wzh_tailRedPanda', 'redpanda')):
            with self.subTest(board=board):
                directory = ROOT / 'main/boards' / board
                config = (directory / 'config.h').read_text()
                source = (directory / (board + '.cc')).read_text()
                model = products[product]['model']
                self.assertRegex(config, r'#define PANDA_AP_PREFIX "' + products[product]['ap'] + '"')
                self.assertIn('ble.name_prefix = PANDA_AP_PREFIX;', source)
                self.assertIn(f'ble.product_id = "{model}";', source)
                self.assertEqual(len(re.findall(r'^DECLARE_BOARD\(', source, flags=re.M)), 1)
                self.assertNotIn('wake', products[product])


if __name__ == '__main__':
    unittest.main()
