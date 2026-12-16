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
        for control, path in [('device_profile', 'display/device_profile'), ('prompts', 'input/prompts'),
                              ('vk_present', 'display/vk_present'), ('fps', 'frame rate/fps_limit'),
                              ('render_scale', 'display/render_scale')]:
            with self.subTest(control=control):
                section, key = path.split('/')
                name = re.escape(key.upper())
                self.assertRegex(source, rf'\{{"{name}",\s*"{section}"\}}')
                meta = re.search(rf'\{{"{name}",\s*"([^"]*)",\s*"([^"]*)",\s*(?:LIVE|RESTART)\}}', source)
                self.assertIsNotNone(meta)
                default, values = meta.groups()
                choices = values.split('|')
                if control == 'vk_present':
                    # An empty INI value lets the device profile choose FIFO or Mailbox.
                    choices.append('')
                    default = ''
                elif control == 'fps':
                    default = '60'  # retain the existing launcher preset
                self.assertEqual(settings[control]['defaults'], {path: default})
                self.assertCountEqual([c['set'] for c in settings[control]['choices']],
                                      [{path: value} for value in choices])


if __name__ == '__main__':
    unittest.main()
