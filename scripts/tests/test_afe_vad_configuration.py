"""Keep the reference AFE configuration for WZH keyword recognition."""
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


class AfeVadConfigurationTest(unittest.TestCase):
    @unittest.skipUnless(shutil.which('g++'), 'g++ required')
    def test_afe_disables_noise_suppression_with_keyword_detection(self):
        source = (ROOT / 'main/audio/engines/afe_audio_engine.cc').read_text()
        start = source.index('    afe_config->ns_init = false;')
        end = source.index('    afe_config->wakenet_init', start)
        program = r'''
#include <cassert>
enum { VAD_MODE_0, VAD_MODE_2 };
struct Config {
 bool ns_init=true, vad_init=false;
 int vad_mode=-1, vad_min_noise_ms=0;
 const char* vad_model_name=nullptr;
};
Config configure(const char* vad_model_name) {
 Config config; auto* afe_config = &config;
 constexpr bool kUseAfeForVoiceProcessing = true;
''' + source[start:end] + r'''
 return config;
}
int main() {
 const auto config = configure(nullptr);
 assert(!config.ns_init && config.vad_init && config.vad_mode == VAD_MODE_2);
 assert(config.vad_min_noise_ms == 100 && !config.vad_model_name);
 assert(configure("vadnet1_medium").vad_model_name != nullptr);
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / 'afe.cc'
            exe = Path(tmp) / 'afe'
            src.write_text(program)
            subprocess.run(['g++', '-std=c++17', '-Wall', '-Wextra', '-Werror',
                            '-DCONFIG_USE_VOICE_BARGE_IN=1', str(src), '-o', str(exe)],
                           check=True)
            subprocess.run([str(exe)], check=True, timeout=5)
