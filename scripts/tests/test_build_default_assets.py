import importlib.util
import json
import struct
import tempfile
import unittest
from unittest import mock
from pathlib import Path


ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location(
    "build_default_assets", ROOT / "scripts" / "build_default_assets.py"
)
BUILD = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(BUILD)


class BuildDefaultAssetsTest(unittest.TestCase):
    @staticmethod
    def neural_models(folder):
        for directory, prefix in [('nsnet_model/nsnet2', 'nsnet2'),
                                  ('vadnet_model/vadnet1_medium', 'vadn1')]:
            model = folder / directory
            model.mkdir(parents=True)
            for name in ['_MODEL_INFO_', prefix+'_index', prefix+'_data']:
                (model/name).write_bytes((directory+'/'+name).encode())

    def test_selected_neural_weights_are_in_the_packed_model_table(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            self.neural_models(root)
            config = root/'sdkconfig'
            config.write_text('CONFIG_VOICE_BARGE_IN_NEURAL_FRONTEND=y\n'
                              'CONFIG_SR_NSN_NSNET2=y\nCONFIG_SR_VADN_VADNET1_MEDIUM=y\n')
            paths = BUILD.get_neural_model_paths(config, root)
            assets = root/'assets'
            assets.mkdir()
            self.assertEqual(BUILD.process_sr_models([], [], root/'work', assets, paths), 'srmodels.bin')
            data = (assets/'srmodels.bin').read_bytes()
            self.assertEqual(struct.unpack_from('<I', data)[0], 2)
            position = 4
            packaged = {}
            for _ in range(2):
                name, count = struct.unpack_from('<32sI', data, position)
                position += 36
                files = {}
                for _ in range(count):
                    filename, offset, length = struct.unpack_from('<32sII', data, position)
                    position += 40
                    files[filename.rstrip(b'\0').decode()] = data[offset:offset+length]
                packaged[name.rstrip(b'\0').decode()] = files
            self.assertEqual(set(packaged), {'nsnet2', 'vadnet1_medium'})
            self.assertEqual(packaged['nsnet2']['nsnet2_data'], b'nsnet_model/nsnet2/nsnet2_data')
            self.assertEqual(packaged['vadnet1_medium']['vadn1_data'],
                             b'vadnet_model/vadnet1_medium/vadn1_data')
            with mock.patch.object(BUILD, 'pack_models', side_effect=RuntimeError('pack failure')):
                with self.assertRaises(ValueError):
                    BUILD.process_sr_models([], [], root/'work', assets, paths)

    def test_required_neural_models_cannot_silently_disappear(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            config = root/'sdkconfig'
            config.write_text('CONFIG_VOICE_BARGE_IN_NEURAL_FRONTEND=y\n')
            with self.assertRaises(ValueError):
                BUILD.get_neural_model_paths(config, root)
            config.write_text('CONFIG_SR_NSN_NSNET2=y\nCONFIG_SR_VADN_VADNET1_MEDIUM=y\n')
            with self.assertRaises(ValueError):
                BUILD.get_neural_model_paths(config, root)
            self.neural_models(root)
            (root/'vadnet_model/vadnet1_medium/vadn1_data').unlink()
            with self.assertRaises(ValueError):
                BUILD.get_neural_model_paths(config, root)
            config.write_text('CONFIG_SR_NSN_WEBRTC=y\nCONFIG_SR_VADN_WEBRTC=y\n')
            self.assertEqual(BUILD.get_neural_model_paths(config, root), [])

    def test_realtime_frontend_requires_only_nsnet2_and_excludes_unselected_vadnet(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            self.neural_models(root)
            config = root/'sdkconfig'
            config.write_text('CONFIG_VOICE_BARGE_IN_NEURAL_FRONTEND=y\n'
                              'CONFIG_SR_NSN_NSNET2=y\nCONFIG_SR_VADN_WEBRTC=y\n')
            # VADNet need not exist on this route; stale model folders must not
            # accidentally pull its weights back into the resource partition.
            (root/'vadnet_model/vadnet1_medium/vadn1_data').unlink()
            paths = BUILD.get_neural_model_paths(config, root)
            self.assertEqual([Path(p).name for p in paths], ['nsnet2'])
            assets = root/'assets'
            assets.mkdir()
            BUILD.process_sr_models([], [], root/'work', assets, paths)
            data = (assets/'srmodels.bin').read_bytes()
            self.assertEqual(struct.unpack_from('<I', data)[0], 1)
            self.assertEqual(struct.unpack_from('<32s', data, 4)[0].rstrip(b'\0'), b'nsnet2')

    def test_neural_only_assets_are_built_without_a_wake_word(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            self.neural_models(root)
            config = root/'sdkconfig'
            config.write_text('CONFIG_WAKE_WORD_DISABLED=y\nCONFIG_SR_NSN_NSNET2=y\n'
                              'CONFIG_SR_VADN_VADNET1_MEDIUM=y\n')
            args = ['build_default_assets.py', '--sdkconfig', str(config),
                    '--esp_sr_model_path', str(root), '--noto_fonts_path', str(root),
                    '--output', str(root/'assets.bin')]
            with mock.patch('sys.argv', args), mock.patch.object(
                    BUILD, 'build_assets_integrated', return_value=True) as pack:
                BUILD.main()
            self.assertEqual({Path(p).name for p in pack.call_args.kwargs['neural_model_paths']},
                             {'nsnet2', 'vadnet1_medium'})

    def test_wakenet_and_local_commands_package_both_models_without_custom_wake(self):
        with tempfile.TemporaryDirectory() as directory:
            directory = Path(directory)
            sdkconfig = directory / 'sdkconfig'
            sdkconfig.write_text('\n'.join([
                'CONFIG_USE_AFE_WAKE_WORD=y', 'CONFIG_WZH_OFFLINE_COMMANDS=y',
                'CONFIG_WZH_OFFLINE_COMMAND_THRESHOLD=50',
                'CONFIG_SR_WN_WN9_XIAOLONGXIAOLONG_TTS=y',
                'CONFIG_SR_MN_CN_MULTINET7_QUANT=y',
                # Stale settings must not add the former wake phrase.
                'CONFIG_CUSTOM_WAKE_WORD="ni hao xiao zhi"',
                'CONFIG_CUSTOM_WAKE_WORD_DISPLAY="你好小智"',
                'CONFIG_CUSTOM_WAKE_WORD_THRESHOLD=50',
            ]))
            for name in ['wakenet_model/wn9_xiaolongxiaolong_tts',
                         'multinet_model/mn7_cn', 'multinet_model/fst']:
                (directory / name).mkdir(parents=True)
            args = ['build_default_assets.py', '--sdkconfig', str(sdkconfig),
                    '--esp_sr_model_path', str(directory),
                    '--noto_fonts_path', str(directory),
                    '--output', str(directory / 'assets.bin')]
            with mock.patch('sys.argv', args), mock.patch.object(
                    BUILD, 'build_assets_integrated', return_value=True) as pack:
                BUILD.main()
            wn_paths, mn_paths = pack.call_args.args[:2]
            info = pack.call_args.args[6]
            self.assertEqual([Path(p).name for p in wn_paths], ['wn9_xiaolongxiaolong_tts'])
            self.assertEqual({Path(p).name for p in mn_paths}, {'mn7_cn', 'fst'})
            self.assertEqual(info['threshold'], 0.5)
            self.assertEqual(info['commands'], BUILD.wzh_offline_commands())

    def test_custom_wake_remains_compatible_with_local_commands(self):
        custom = dict(wake_word='ni hao xiao zhi', display='你好小智', threshold=0.6)
        info = BUILD.make_multinet_model_info(['mn7_cn'], custom, {'threshold': 0.5})
        self.assertEqual(len(info['commands']), 1 + len(BUILD.wzh_offline_commands()))
        self.assertEqual(info['commands'][0]['text'], '你好小智')
        self.assertEqual(info['threshold'], 0.6)
        self.assertEqual(info['commands'][1:], BUILD.wzh_offline_commands())

    def test_offline_commands_package_multinet_without_wakenet(self):
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp)
            cfg = folder / 'sdkconfig'
            cfg.write_text('CONFIG_BOARD_TYPE_WZH_TAILREDPANDA=y\n'
                           'CONFIG_WAKE_WORD_DISABLED=y\nCONFIG_WZH_OFFLINE_COMMANDS=y\n'
                           'CONFIG_SR_MN_CN_MULTINET7_QUANT=y\n'
                           'CONFIG_WZH_DINO_KEYWORD_BARGE_IN=y\n'
                           'CONFIG_SR_WN_WN9L_NI3HAO3XING1BAO3_TTS3=y\n')
            for name in ('multinet_model/mn7_cn', 'multinet_model/fst'):
                (folder / name).mkdir(parents=True)
            args = ['build_default_assets.py', '--sdkconfig', str(cfg),
                    '--esp_sr_model_path', tmp, '--noto_fonts_path', tmp,
                    '--output', str(folder / 'assets.bin')]
            with mock.patch('sys.argv', args), mock.patch.object(
                    BUILD, 'build_assets_integrated', return_value=True) as pack:
                BUILD.main()
            wake_models, local_models = pack.call_args.args[:2]
            self.assertEqual(wake_models, [])
            self.assertEqual({Path(path).name for path in local_models}, {'mn7_cn', 'fst'})
            commands = pack.call_args.args[6]['commands']
            self.assertTrue({'local:shake_head', 'local:interrupt'} <=
                            {command['text'] for command in commands})
            self.assertEqual([command['command'] for command in commands
                              if command['text'] == 'local:chat_wake'], ['xiao wu', 'xiao wu xiao wu'])

    def test_local_commands_reject_english_model_and_invalid_threshold(self):
        with self.assertRaises(ValueError):
            BUILD.make_multinet_model_info(['mn7_en'], None, {'threshold': 0.5})
        with tempfile.TemporaryDirectory() as directory:
            sdkconfig = Path(directory) / 'sdkconfig'
            sdkconfig.write_text('CONFIG_WZH_OFFLINE_COMMANDS=y\n'
                                 'CONFIG_WZH_OFFLINE_COMMAND_THRESHOLD=0\n')
            with self.assertRaises(ValueError):
                BUILD.read_local_command_config(sdkconfig)

    def test_each_wzh_variant_keeps_ble_and_disables_wake_word(self):
        configs = sorted((ROOT / 'main/boards').glob('wzh_*/config*.json'))
        self.assertEqual(len(configs), 6)
        for path in configs:
            for variant in json.loads(path.read_text())['builds']:
                with self.subTest(path=path, variant=variant['name']):
                    config = set(variant['sdkconfig_append'])
                    self.assertIn('CONFIG_BT_NIMBLE_ENABLED=y', config)
                    self.assertIn('CONFIG_WAKE_WORD_DISABLED=y', config)
                    self.assertIn('CONFIG_WZH_OFFLINE_COMMANDS=y', config)
                    self.assertIn('CONFIG_SR_MN_CN_MULTINET7_QUANT=y', config)
                    self.assertEqual(variant['default_wake_word'], 'disabled')
                    if not {'CONFIG_VOICE_BARGE_IN_VADNET_EXPERIMENT=y',
                            'CONFIG_WZH_DINO_OFFICIAL_ASR_PROBE=y'} & config:
                        self.assertIn('CONFIG_WZH_DINO_KEYWORD_BARGE_IN=y', config)

    def test_text_font_metadata_uses_bundle_charset_size_and_bpp(self):
        with tempfile.TemporaryDirectory() as directory:
            assets = Path(directory)
            BUILD.generate_index_json(
                str(assets),
                None,
                "font_noto_sans_common_20_4.bin",
                None,
                font_bundle_id="noto-v1",
            )
            index = json.loads((assets / "index.json").read_text(encoding="utf-8"))
            self.assertEqual(
                index["text_font_meta"],
                {"charset": "common", "size": 20, "bpp": 4, "bundle": "noto-v1"},
            )

    def test_wzh_commands_are_packaged_for_local_dispatch(self):
        commands = BUILD.wzh_offline_commands()
        with tempfile.TemporaryDirectory() as directory:
            BUILD.generate_index_json(
                directory, None, None, None,
                multinet_model_info={"language": "cn", "commands": commands},
            )
            index = json.loads((Path(directory) / "index.json").read_text())
        packaged = index["multinet_model"]["commands"]
        self.assertEqual(len({entry["command"] for entry in packaged}), len(commands))
        self.assertTrue(
            {"local:happy", "local:affection", "local:eat", "local:sleepy",
             "local:shake_head", "local:look_left", "local:look_right",
             "local:stop", "local:quiet", "local:rest", "local:wake"}
            <= {entry["text"] for entry in packaged},
        )
        self.assertTrue(all(entry["action"] == "wake" for entry in packaged))

    def test_text_font_requires_bundle(self):
        with tempfile.TemporaryDirectory() as directory:
            with self.assertRaises(ValueError):
                BUILD.generate_index_json(
                    directory, None, "font_noto_sans_common_20_4.bin", None
                )


if __name__ == "__main__":
    unittest.main()
