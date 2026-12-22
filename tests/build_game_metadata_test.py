"""Check the game identity emitted by the native build without game inputs."""
from pathlib import Path
import re
import sys
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
import build_game


class GameNameTest(unittest.TestCase):
    def test_game_name_survives_module_and_path_loops(self):
        paths = {key: Path('test') / key for key in ('exefs', 'romfs', 'profile')}
        layout = [('main', 0x7000000000, 0x1000), ('sdk', 0x7000100000, 0x1000)]
        cases = [('v301', None, 'Xenoblade Chronicles 2 3.0.1'),
                 ('v301', 'Xenoblade Chronicles 2 3.0.1 (Japan)', 'Xenoblade Chronicles 2 3.0.1 (Japan)'),
                 ('custom', None, '')]
        for version, name, expected in cases:
            with self.subTest(version=version, name=name):
                glue = build_game.module_glue(layout, ['main', 'sdk'], {}, paths, version,
                                             0x0100e95004038000, name=name)
                self.assertIn(f'const char rt_game_name[] = "{expected}";', glue)
                for key, path in paths.items():
                    self.assertIn(f'const char rt_default_{key}[] = "{path.as_posix()}";', glue)

    def test_menu_header_buffer_fits_game_names(self):
        menu = (ROOT / 'runtime' / 'ui' / 'menu.cpp').read_text(encoding='utf-8')
        m = re.search(r'\bchar\s+game\[(\d+)\]', menu)
        self.assertIsNotNone(m)
        cap = int(m.group(1))
        for key, name in build_game.GAME_NAMES.items():
            with self.subTest(version=key, name=name):
                self.assertLess(len(name.encode('utf-8')), cap)


class InstallSideTest(unittest.TestCase):
    def test_sources_with_the_patch_table_are_compiled_per_install(self):
        # The prebuilt runtime library has no patches.h: such a source left in it registers no host function, and the
        # patched game jumps to an address nothing handles.
        users = {p.name for p in (ROOT / 'runtime').glob('*.c')
                 if re.search(r'^\s*#\s*include\s+"patches\.h"', p.read_text(encoding='utf-8'), re.M)}
        self.assertIn('patches.c', users)
        self.assertEqual(users - build_game.INSTALL_SIDE, set())


if __name__ == '__main__':
    unittest.main()
