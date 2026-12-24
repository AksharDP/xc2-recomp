"""Check the launcher's system requirements and INI choices without an installed game."""
import json
from pathlib import Path
import re
import unittest


ROOT = Path(__file__).resolve().parents[1]


class LauncherSettingsTest(unittest.TestCase):
    def test_system_requirements(self):
        manifest = json.loads((ROOT / 'recomplauncher.json').read_text(encoding='utf-8'))
        steps = (ROOT / 'installer/steps.py').read_text(encoding='utf-8')
        header = (ROOT / 'runtime/vk_require.h').read_text(encoding='utf-8')
        api = re.search(r'^#define\s+VK_REQUIRE_API\s+VK_API_VERSION_(\d+)_(\d+)', header, re.M)
        self.assertIsNotNone(api)
        for platform, field in [('windows', 'version'), ('linux', 'glibc')]:
            system = manifest['system'][platform]
            self.assertEqual(system['graphics']['vulkan'], '.'.join(api.groups()))
            name = 'WINDOWS_NEEDED' if platform == 'windows' else 'GLIBC_NEEDED'
            minimum = re.search(rf'^{name}\s*=\s*\((\d+),\s*(\d+)\)', steps, re.M)
            self.assertIsNotNone(minimum)
            version = system[field].split('.')
            if len(version) == 1:
                version.append('0')
            self.assertEqual(tuple(version), minimum.groups())
        game = manifest['folders']['game'][0]['path']
        for program in manifest['start']['program']:
            self.assertEqual('{install}/' + program.rsplit('/', 1)[0], game)

    def test_runtime_choices(self):
        manifest = json.loads((ROOT / 'recomplauncher.json').read_text(encoding='utf-8'))
        source = (ROOT / 'runtime/cfg.c').read_text(encoding='utf-8')
        settings = {s['id']: s for s in manifest['settings']}
        self.assertEqual(len(settings), len(manifest['settings']))
        for control, path in [('lang', 'language/lang'), ('menu_lang', 'language/menu_lang'),
                              ('device_profile', 'display/device_profile'), ('prompts', 'input/prompts'),
                              ('vk_present', 'display/vk_present'), ('fps', 'frame rate/fps_limit'),
                              ('render_scale', 'display/render_scale'), ('game_taa', 'display/game_taa'),
                              ('game_sharpening', 'display/no_game_sharpen'), ('aa', 'display/aa'),
                              ('upscaler', 'display/fsr3'), ('frame_gen', 'display/frame_gen'),
                              ('window_scaling', 'display/upscaler')]:
            with self.subTest(control=control):
                section, key = path.split('/')
                name = re.escape(key.upper())
                self.assertRegex(source, rf'\{{"{name}",\s*"{section}"\}}')
                meta = re.search(rf'\{{"{name}",\s*"([^"]*)",\s*"([^"]*)",\s*(?:LIVE|RESTART)\}}', source)
                self.assertIsNotNone(meta)
                default, values = meta.groups()
                choices = values.split('|')
                if control in ('lang', 'menu_lang'):
                    choices.append('')  # Automatic uses the system locale or display language.
                elif control == 'vk_present':
                    # An empty INI value lets the device profile choose FIFO or Mailbox.
                    choices.append('')
                    default = ''
                elif control in ('fps', 'render_scale'):
                    choices.append('')  # Let the device profile set this value.
                    if control == 'fps':
                        default = '60'  # retain the existing launcher preset
                self.assertEqual(settings[control]['defaults'], {path: default})
                self.assertCountEqual([c['set'] for c in settings[control]['choices']],
                                      [{path: value} for value in choices])

    def test_scaling_controls(self):
        manifest = json.loads((ROOT / 'recomplauncher.json').read_text(encoding='utf-8'))
        settings = {s['id']: s for s in manifest['settings']}
        source = (ROOT / 'runtime/cfg.c').read_text(encoding='utf-8')
        for key in ('sharpness', 'fsr_sharpness'):
            path = 'display/' + key
            setting = settings[key]
            default = setting['defaults'][path]
            self.assertIn('{"%s", "%s", "0..100", LIVE}' % (key.upper(), default), source)
            self.assertEqual(setting['slider'], dict(key=path, min=0, max=100, step=5, format='%.0f'))
        self.assertEqual(settings['upscaler']['when'], {'display/game_taa': '1'})
        for control in ('frame_gen', 'fsr_sharpness'):
            self.assertEqual(settings[control]['when'], {'display/game_taa': '1', 'display/fsr3': '1'})
        self.assertEqual(settings['sharpness']['when'], {'display/upscaler': 'fsr'})
        self.assertEqual({c['label']: c['set']['display/no_game_sharpen']
                          for c in settings['game_sharpening']['choices']}, {'On': '0', 'Off': '1'})


if __name__ == '__main__':
    unittest.main()
