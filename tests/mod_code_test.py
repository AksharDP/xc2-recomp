"""tools/mod_code.py: which functions go into a mod library, the switch numbers of its patch sets, what a refused set costs,
and that an interrupted run is run again. No game data: the tables are made up.

    python tests/mod_code_test.py
"""
import sys
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace

ROOT = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(ROOT / 'tools'), str(ROOT / 'recomp')]
import mod_abi  # noqa: E402
import mod_code  # noqa: E402
import patches  # noqa: E402

MODS = [('main', 0x7000000000, 0x10000), ('sdk', 0x7000200000, 0x10000)]
BASE = """set xc2a XC2_A 1
set xc2b XC2_B 0
site xc2a main 100 d503201f d503201f
site xc2b main 200 d503201f 52800000
spin main 300 310
"""


class TableTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)

    def table(self, text):
        path = Path(self.tmp.name) / 'patches.txt'
        path.write_text(text)
        return patches.load(path, MODS)

    def test_the_same_table_changes_nothing(self):
        self.assertEqual(mod_code.changed_sites(self.table(BASE), self.table(BASE), 'main'), [])

    def test_mod_sites_are_changes_and_only_add(self):
        new = self.table(BASE + 'set mod_1 M 0\nsite mod_1 main 100 d503201f 52800020\n'
                                'site mod_1 main 400 d503201f 52800020\n')
        base = self.table(BASE)
        self.assertEqual(mod_code.changed_sites(base, new, 'main'), [0x100, 0x400])
        self.assertTrue(mod_code.new_only_adds(base, new, 'main', 0x100))
        self.assertTrue(mod_code.new_only_adds(base, new, 'main', 0x400))
        self.assertEqual(mod_code.changed_sites(base, new, 'sdk'), [])

    def test_an_edited_site_of_the_port_runs_always(self):
        base, new = self.table(BASE), self.table(BASE.replace('52800000', '52800040'))
        self.assertEqual(mod_code.changed_sites(base, new, 'main'), [0x200])
        self.assertFalse(mod_code.new_only_adds(base, new, 'main', 0x200))

    def test_a_removed_site_and_a_changed_spin_wait_are_changes(self):
        base = self.table(BASE)
        self.assertEqual(mod_code.changed_sites(base, self.table(BASE.replace('site xc2b main 200 d503201f 52800000\n', '')),
                                                'main'), [0x200])
        self.assertEqual(mod_code.changed_sites(base, self.table(BASE.replace('310', '320')), 'main'), [0x310, 0x320])

    def test_sites_two_mods_patch_are_contested_and_cheats_are_not_ranked(self):
        new = self.table(BASE + 'set cheat_1 C 0\nset mod_a A 0\nset mod_b B 0\n'
                                'site cheat_1 main 100 d503201f 52800060\n'
                                'site mod_a main 100 d503201f 52800020\nsite mod_b main 100 d503201f 52800040\n'
                                'site mod_a main 400 d503201f 52800020\nsite cheat_1 main 500 d503201f 52800060\n'
                                'site mod_b main 500 d503201f 52800040\n')
        # xc2a, xc2b, cheat_1, mod_a, mod_b: only main+0x100 has two mods' sets; a cheat beside one mod is no contest
        self.assertEqual(mod_code.contested_sites(new), [('main', 0x100, [3, 4])])

    def test_the_library_lists_its_contested_sites(self):
        text = mod_code.main_text('key', 2, [], [], [('main', 0x100, [3, 4])])
        self.assertIn('pick_sets_0[] = {3, 4}', text)
        self.assertIn('{"main", 0x100, pick_sets_0, 2}', text)
        self.assertIn('&mod_rt, picks, 1}', text)

    def test_the_builds_sets_keep_their_numbers(self):
        base = self.table(BASE)
        # the mods' sets come first here, and a set the build has is gone
        new = self.table('set mod_2 M2 0\nset xc2b XC2_B 0\nset mod_1 M1 1\n')
        numbers, added = mod_code.number_sets(base, new)
        self.assertEqual(numbers, [2, 1, 3])
        self.assertEqual([s[0] for s in added], ['mod_2', 'mod_1'])


class PickLiftTest(unittest.TestCase):
    """lift on a module of its own (tests/exefs_patches_test.py's jump table module, as tests/lift_cache_test.py makes
    it): where two mods patch one instruction, each tests the site's pick byte, a cheat keeps its switch; a branch to
    where no function starts refuses its own set only."""

    def lift(self, new):
        """mod_code.lift of the patch lines new(h) returns, h the offset of the patched function; (its result, h)."""
        import struct
        sys.path.insert(0, str(ROOT / 'tests'))
        from exefs_patches_test import JT_DATA, JT_RO, JT_TEXT, MOV_W8_100, RET, nso
        from layout import layout
        g = len(JT_TEXT)
        h = g + 8
        text = JT_TEXT + struct.pack('<5I', 0x94000000 | (((h - g) >> 2) & 0x3FFFFFF), RET, MOV_W8_100,
                                     0x94000000 | (((g - h - 4) >> 2) & 0x3FFFFFF), RET)
        tmp = Path(self.enterContext(tempfile.TemporaryDirectory()))
        (tmp / 'exefs').mkdir()
        (tmp / 'exefs' / 'main').write_bytes(nso(text, JT_RO, JT_DATA))
        mods = layout(tmp / 'exefs')
        (tmp / 'base.txt').write_text('set xc2a XC2_A 0\n')
        (tmp / 'new.txt').write_text('set xc2a XC2_A 0\n' + new(h))
        base, table = patches.load(tmp / 'base.txt', mods), patches.load(tmp / 'new.txt', mods)
        return mod_code.lift(SimpleNamespace(exefs=tmp / 'exefs'), base, table, mods), h

    def test_a_branch_to_no_function_refuses_its_own_set(self):
        for target in (0x24, 0x800):   # inside another function, and in the padding after .text
            def new(h, target=target):
                site = f'main {h:x} 52802008'
                return (f'set cheat_1 C 0\nset cheat_2 D 0\nsite cheat_1 {site} 52800008\n'
                        f'site cheat_2 {site} {0x14000000 | (target - h >> 2) & 0x3FFFFFF:08x}\n')
            with self.assertRaises(mod_code.Refused) as e:
                self.lift(new)
            self.assertEqual(e.exception.sets, {'cheat_2'})
            self.assertIn('no function starts', e.exception.why)
        # the start of a function and a host function past the module are fine targets
        for target in (8, 0x100000):
            (parts, *_), _ = self.lift(lambda h, target=target: f'set cheat_1 C 0\nsite cheat_1 main {h:x} 52802008 '
                                                                f'{0x14000000 | (target - h >> 2) & 0x3FFFFFF:08x}\n')
            self.assertEqual(len(parts), 1)

    def test_two_mods_at_one_site_test_the_pick(self):
        def new(h):
            site = f'main {h:x} 52802008'
            return (f'set cheat_1 C 0\nset mod_a A 0\nset mod_b B 0\nsite cheat_1 {site} 52800008\n'
                    f'site mod_a {site} 52804008\nsite mod_b {site} 52806008\n')
        (parts, added, _, picks), h = self.lift(new)
        self.assertEqual(picks, [('main', h, [2, 3])])   # switch numbers: xc2a 0, cheat_1 1, mod_a 2, mod_b 3
        c = '\n'.join(text for p in parts for _, text, _ in p.fns)
        self.assertIn('if (rt_patch_on[1])', c)          # the cheat, first in the file, keeps its switch
        self.assertIn('if (rt_patch_pick[0] == 1)', c)   # mod_a
        self.assertIn('if (rt_patch_pick[0] == 2)', c)   # mod_b
        self.assertNotIn('rt_patch_on[2]', c)
        self.assertIn('#define rt_patch_pick (mod_rt.patch_pick)', parts[0].text())


class PartTest(unittest.TestCase):
    def test_other_functions_are_imports_and_its_own_are_not(self):
        p = mod_code.Part(3)
        p.fns = [(0x1000, 'void f_1000(Cpu *c) {}', [14, 15]), (0x2000, 'void f_2000(Cpu *c) {}', [])]
        p.refs = {0x1000, 0x3000}
        text = p.text()
        self.assertIn('#define f_3000 (mod_imports[0])', text)
        self.assertNotIn('#define f_1000', text)
        self.assertIn('sets_1000[] = {14, 15}', text)
        self.assertIn('{0x2000ull, f_2000, 0, 0}', text)
        self.assertIn(mod_code.GENERATED_MARKER, text)


class FilesTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.work = Path(self.tmp.name) / 'work'
        self.work.mkdir()
        (self.work / 'exefs.status').write_text('AAAAAAAA\t1\tcode\tx\t\nBBBBBBBB\t2\tcode\t-\t\n', encoding='utf-8')
        (self.work / 'exefs.data').write_text('# h\nAAAAAAAA\t1\t10\t00\nBBBBBBBB\t2\t20\t00\n', encoding='utf-8')
        (self.work / 'cheats.status').write_text('CCCCCCCC\t3\tcode\t0\t\n', encoding='utf-8')

    def test_a_refused_set_costs_its_own_file_only(self):
        mod_code.refuse(self.work, {'mod_aaaaaaaa'}, 'why')
        self.assertEqual((self.work / 'exefs.status').read_text().splitlines(),
                         ['AAAAAAAA\t1\tunsupported\t-\twhy', 'BBBBBBBB\t2\tcode\t-\t'])
        self.assertEqual((self.work / 'exefs.data').read_text().splitlines(), ['# h', 'BBBBBBBB\t2\t20\t00'])
        self.assertIn('code', (self.work / 'cheats.status').read_text())

    def test_a_refused_cheat(self):
        mod_code.refuse(self.work, {'cheat_cccccccc'}, 'why')
        self.assertEqual((self.work / 'cheats.status').read_text(), 'CCCCCCCC\t3\tunsupported\t0\twhy\n')

    def test_new_constant_reads_refuse_data_writes(self):
        base = Path(self.tmp.name) / 'mod-base'
        base.mkdir()
        (base / 'folded.txt').write_text('# x\n100 110\n')
        exefs = Path(self.tmp.name) / 'exefs'
        exefs.mkdir()
        (exefs / 'main').write_bytes(bytes(0x40))
        args = SimpleNamespace(cache=Path(self.tmp.name), exefs=exefs)
        mod_code.recheck_reads(args, self.work, [(0x100, 0x104), (0x40, 0x44)])   # the second one is new; nothing writes it
        self.assertEqual((self.work / 'exefs.status').read_text().count('unsupported'), 0)
        mod_code.recheck_reads(args, self.work, [(0x20, 0x21)])
        self.assertEqual((self.work / 'exefs.status').read_text().splitlines()[0], 'AAAAAAAA\t1\tcode\tx\t')
        self.assertTrue((self.work / 'exefs.status').read_text().splitlines()[1].startswith('BBBBBBBB\t2\tunsupported'))
        self.assertNotIn('BBBBBBBB', (self.work / 'exefs.data').read_text())

    def test_without_sets_drops_their_lines(self):
        f = self.work / 'p.txt'
        f.write_text('set a A 0\nset mod_1 M 0   # x\nsite mod_1 main 10 d503201f d503201f\nsite a main 10 d503201f 0\n')
        mod_code.without_sets(f, {'mod_1'})
        self.assertEqual(f.read_text().splitlines(), ['set a A 0', 'site a main 10 d503201f 0'])

    def test_an_interrupted_publish_leaves_no_current_txt(self):
        cache = Path(self.tmp.name) / 'cache'
        (cache / 'mods').mkdir(parents=True)
        (cache / 'mods' / 'current.txt').write_text('old')
        (self.work / 'exefs.data').unlink()   # the third file is missing: the run stops between
        with self.assertRaises(OSError):
            mod_code.publish(SimpleNamespace(cache=cache), self.work, 'key', None)
        self.assertFalse((cache / 'mods' / 'current.txt').exists())


class AbiTest(unittest.TestCase):
    def test_the_key_follows_headers_generator_and_table(self):
        with tempfile.TemporaryDirectory() as d:
            runtime, base, recomp = (Path(d) / n for n in ('runtime', 'base', 'recomp'))
            for p in (runtime, base, recomp):
                p.mkdir()
            files = [runtime / 'cpu.h', base / 'patches.txt', base / 'folded.txt', recomp / 'gen.py']
            for f in files:
                f.write_bytes(b'a\nb\n')
            keys = {mod_abi.mod_abi(runtime, base, recomp)}
            files[0].write_bytes(b'a\r\nb\r\n')   # line ends alone do not count
            self.assertEqual({mod_abi.mod_abi(runtime, base, recomp)}, keys)
            for f in files:
                f.write_bytes(b'c\n')
                keys.add(mod_abi.mod_abi(runtime, base, recomp))
            self.assertEqual(len(keys), 5)

    def test_the_key_and_the_flags_follow_the_level(self):
        with tempfile.TemporaryDirectory() as d:
            runtime, base, recomp = (Path(d) / n for n in ('runtime', 'base', 'recomp'))
            for p in (runtime, base, recomp):
                p.mkdir()
            for f in (runtime / 'cpu.h', runtime / 'fma.c', base / 'patches.txt', base / 'folded.txt'):
                f.write_text('a\n')
            unrecorded = mod_abi.mod_abi(runtime, base, recomp)   # a mod-base from before the level was recorded
            self.assertEqual(mod_abi.level(base), 3)
            keys = {}
            for level in mod_abi.LEVELS:
                (base / mod_abi.LEVEL_FILE).write_text(f'{level}\n')
                self.assertEqual(mod_abi.level(base), level)
                keys[level] = mod_abi.mod_abi(runtime, base, recomp)
            self.assertEqual(keys[3], unrecorded)
            self.assertNotEqual(keys[2], keys[3])
            self.assertIn('-march=x86-64-v2', mod_abi.flags(2))
            self.assertFalse([f for f in mod_abi.flags(2) if f.startswith('-march=') and f != '-march=x86-64-v2'])
            self.assertIn('-march=x86-64-v3', mod_abi.flags(3))
            # runtime/fma.c goes into a level 2 library, so its text is in the level 2 key alone
            (base / mod_abi.LEVEL_FILE).write_text('2\n')
            (runtime / 'fma.c').write_text('b\n')
            self.assertNotEqual(mod_abi.mod_abi(runtime, base, recomp), keys[2])
            (base / mod_abi.LEVEL_FILE).write_text('3\n')
            self.assertEqual(mod_abi.mod_abi(runtime, base, recomp), keys[3])
            (base / mod_abi.LEVEL_FILE).write_text('4\n')
            with self.assertRaises(ValueError):
                mod_abi.mod_abi(runtime, base, recomp)


class CompileTest(unittest.TestCase):
    """compile_lib with the compiler stood in for: the flags and units of each level."""

    def compile(self, level):
        tmp = Path(self.enterContext(tempfile.TemporaryDirectory()))
        (tmp / 'mod-base').mkdir()
        if level:
            (tmp / 'mod-base' / mod_abi.LEVEL_FILE).write_text(f'{level}\n')
        calls = []

        def run(cmd, env):
            cmd = [str(c) for c in cmd]
            src = Path(cmd[cmd.index('-c') + 1]) if '-c' in cmd else None
            calls.append((cmd, src.read_text(encoding='utf-8') if src else None))
            Path(cmd[cmd.index('-o') + 1]).write_bytes(b'')

        part = mod_code.Part(0)
        part.fns.append((0x7000000100, 'void f_7000000100(Cpu *c) {}', []))
        args = SimpleNamespace(cache=tmp, sysroot=None, clang=Path('clang'), runtime=ROOT / 'runtime', progress=False)
        old, mod_code.run = mod_code.run, run
        try:
            lib = mod_code.compile_lib(args, 'key', [part], [], 0)
        finally:
            mod_code.run = old
        self.assertTrue(lib.is_file())
        return [c for c in calls if '-c' in c[0]], [c for c in calls if '-shared' in c[0]]

    def test_level_2_compiles_for_v2_with_the_runtime_fma(self):
        compiles, links = self.compile(2)
        self.assertEqual(len(links), 1)
        for cmd, _ in compiles:
            self.assertEqual([f for f in cmd if f.startswith('-march=')], ['-march=x86-64-v2'])
        fma = (ROOT / 'runtime' / 'fma.c').read_text(encoding='utf-8')
        self.assertIn(fma, [text for _, text in compiles])
        self.assertEqual(len(compiles), 3)   # part0, main, fma

    def test_level_3_and_an_unrecorded_level_compile_for_v3(self):
        for level in (3, None):
            compiles, _ = self.compile(level)
            self.assertEqual(len(compiles), 2)   # part0, main
            for cmd, _ in compiles:
                self.assertEqual([f for f in cmd if f.startswith('-march=')], ['-march=x86-64-v3'])


if __name__ == '__main__':
    unittest.main()
