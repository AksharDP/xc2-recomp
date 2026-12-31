"""installer/ bookkeeping with fake steps: fresh install, resume after a failure or cancel, transient steps, update
with a newer release, xc2.ini and the event stream. No game files, no tools; stdlib only.

Run: python tests/installer_test.py
"""
import hashlib
import io
import json
import os
import re
import shutil
import sys
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest import mock

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT))
from installer import cli, ini, runner, state, steps  # noqa: E402
from installer import layout as layouts  # noqa: E402
from installer.events import LauncherReporter, Reporter  # noqa: E402
from installer.layout import Layout  # noqa: E402
sys.path.insert(0, str(ROOT / 'tools'))
import xc2_languages  # noqa: E402


class Fake(runner.Step):
    """A step whose output is <dir>/<id>.out holding its key; dir is the temp folder for a transient step."""

    def __init__(self, id, transient=False, always=False, previous=None):
        self.id, self.transient, self.always, self.previous = id, transient, always, previous

    def out(self, ctx):
        return (ctx.temp if self.transient else ctx.dest) / f'{self.id}.out'

    def key(self, ctx):
        upstream = ctx.keys[self.previous] if self.previous else ''
        return f'{self.id}:{ctx.options.inputs.get(self.id, "v1")}:{upstream}'

    def earlier_key(self, ctx, key):
        return key in ctx.options.earlier.get(self.id, ())

    def current(self, ctx, record):
        p = self.out(ctx)
        return p.is_file() and p.read_text() in (ctx.keys[self.id], *ctx.options.earlier.get(self.id, ()))

    def verify(self, ctx, record):
        ctx.options.verified.append(self.id)
        return ctx.options.verify_ok.get(self.id, True)

    def run(self, ctx):
        o = ctx.options
        o.ran.append(self.id)
        if self.id in ctx.forced:
            o.forced.append(self.id)
        if self.id == 'check':
            ctx.verify_kept(self.id)
        failure = o.fail.pop(self.id, None)
        if failure == 'error':
            raise runner.InstallError('fake.failed', step=self.id)
        if failure == 'cancel':
            raise KeyboardInterrupt
        if self.id == 'cleanup':
            for p in ctx.temp.glob('*.out'):
                p.unlink()
            return {}
        p = self.out(ctx)
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(ctx.keys[self.id])
        return {'note': self.id}


def fake_steps():
    return [Fake('check', always=True), Fake('extract'), Fake('lift', transient=True, previous='extract'),
            Fake('compile', previous='lift'), Fake('prepare', previous='compile'), Fake('cleanup', always=True)]


class Bed:
    """A dest and temp folder plus one run of the fake steps per call."""

    def __init__(self, base):
        self.dest, self.temp = base / 'dest', base / 'temp'
        self.temp.mkdir()

    def run(self, release='1.0', inputs=None, fail=None, verify_ok=None, verify=False, earlier=None):
        layout = Layout(root=Path('.'), dev=True, release=release, python=Path('python'), tools=Path('tools'),
                        recomp=Path('recomp'), llvm=Path('llvm'),
                        deps=Path('deps'), runtime=Path('rt'), runtime_lib=Path('lib'), ninja=Path('ninja'),
                        xlate=Path('xlate'))
        options = SimpleNamespace(inputs=inputs or {}, fail=dict(fail or {}), verify_ok=verify_ok or {}, ran=[],
                                  verified=[], forced=[], earlier=earlier or {})
        out = io.StringIO()
        ctx = runner.Context(layout, self.dest, self.temp, Reporter(out=out), options, state=state.load(self.dest),
                             verify=verify)
        mode = ctx.mode
        result = runner.run_steps(fake_steps(), ctx)
        events = [json.loads(line) for line in out.getvalue().splitlines()]
        return SimpleNamespace(result=result, ran=options.ran, verified=options.verified, forced=options.forced,
                               events=events, mode=mode,
                               state=state.load(self.dest))

    @staticmethod
    def skipped(r):
        return {e['step']: e['reason'] for e in r.events if e['type'] == 'step' and e['state'] == 'skipped'}


ALL = ['check', 'extract', 'lift', 'compile', 'prepare', 'cleanup']


class RunnerTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.bed = Bed(Path(self.tmp.name))

    def tearDown(self):
        self.tmp.cleanup()

    def test_fresh_install_runs_everything_and_records_it(self):
        r = self.bed.run()
        self.assertEqual((r.result, r.mode, r.ran), ('ok', 'install', ALL))
        self.assertEqual(set(r.state['steps']), {'extract', 'lift', 'compile', 'prepare'})
        self.assertEqual(r.state['steps']['compile']['note'], 'compile')
        self.assertEqual(r.state['release'], '1.0')
        started = [e['step'] for e in r.events if e['type'] == 'step' and e['state'] == 'started']
        done = [e['step'] for e in r.events if e['type'] == 'step' and e['state'] == 'done']
        self.assertEqual((started, done), (ALL, ALL))

    def test_rerun_skips_finished_steps_and_unneeded_transient(self):
        self.bed.run()
        r = self.bed.run()
        self.assertEqual((r.result, r.mode, r.ran), ('ok', 'resume', ['check', 'cleanup']))
        self.assertEqual(self.bed.skipped(r), {'extract': 'current', 'lift': 'not_needed', 'compile': 'current',
                                               'prepare': 'current'})
        self.assertEqual(r.verified, [])   # same release: no full checks

    def test_resume_after_failure(self):
        r = self.bed.run(fail={'compile': 'error'})
        self.assertEqual((r.result, r.ran), ('failed', ['check', 'extract', 'lift', 'compile']))
        error = [e for e in r.events if e['type'] == 'error'][0]
        self.assertEqual((error['id'], error['step'], error['params']), ('fake.failed', 'compile', {'step': 'compile'}))
        self.assertEqual(set(r.state['steps']), {'extract', 'lift'})
        r = self.bed.run()
        # lift's output is still in the temp folder (no cleanup ran), so only compile and later run.
        self.assertEqual((r.result, r.mode, r.ran), ('ok', 'resume', ['check', 'compile', 'prepare', 'cleanup']))

    def test_resume_after_cancel_with_transient_output_gone(self):
        r = self.bed.run(fail={'prepare': 'cancel'})
        self.assertEqual(r.result, 'cancelled')
        self.assertNotIn('prepare', r.state['steps'])
        for p in self.bed.temp.glob('*.out'):
            p.unlink()
        r = self.bed.run()
        self.assertEqual(r.ran, ['check', 'prepare', 'cleanup'])
        self.assertEqual(self.bed.skipped(r)['lift'], 'not_needed')

    def test_failed_check_writes_nothing(self):
        r = self.bed.run(fail={'check': 'error'})
        self.assertEqual(r.result, 'failed')
        self.assertFalse(self.bed.dest.exists())

    def test_removed_output_runs_again(self):
        self.bed.run()
        (self.bed.dest / 'compile.out').unlink()
        r = self.bed.run()
        self.assertEqual(r.ran, ['check', 'lift', 'compile', 'cleanup'])

    def test_update_with_new_lifter_keeps_extraction(self):
        self.bed.run(release='1.0')
        r = self.bed.run(release='1.1', inputs={'lift': 'v2'})
        self.assertEqual((r.result, r.mode), ('ok', 'update'))
        self.assertEqual(r.ran, ['check', 'lift', 'compile', 'prepare', 'cleanup'])
        self.assertEqual(r.verified, ['extract'])   # kept from another release: full check
        self.assertEqual(r.state['steps']['extract']['release'], '1.0')
        self.assertEqual(r.state['steps']['compile']['release'], '1.1')
        self.assertEqual(r.state['release'], '1.1')

    def test_update_that_changes_nothing_skips_the_rebuild(self):
        self.bed.run(release='1.0')
        r = self.bed.run(release='1.1')
        self.assertEqual(r.ran, ['check', 'cleanup'])
        self.assertEqual(r.verified, ['extract', 'compile', 'prepare'])

    def test_update_with_a_new_key_formula_keeps_the_extraction(self):
        self.bed.run(release='1.0')
        # the extraction's key changes with no change to its output: without earlier_key it would run again
        r = self.bed.run(release='1.1', inputs={'extract': 'v2'}, earlier={'extract': ['extract:v1:']})
        self.assertEqual(self.bed.skipped(r)['extract'], 'current')
        self.assertNotIn('extract', r.ran)
        self.assertEqual(r.state['steps']['extract']['key'], 'extract:v2:')   # recorded under the new key
        self.assertEqual(r.state['steps']['extract']['release'], '1.0')
        r = self.bed.run(release='1.1', inputs={'extract': 'v3'})   # a key no release named runs it
        self.assertIn('extract', r.ran)

    def test_update_with_changed_kept_files_extracts_again(self):
        self.bed.run(release='1.0')
        r = self.bed.run(release='1.1', verify_ok={'extract': False})
        self.assertEqual(r.ran, ['check', 'extract', 'cleanup'])
        self.assertEqual(r.forced, ['extract'])   # the step knows not to trust what it left behind
        warnings = [e for e in r.events if e['type'] == 'warning']
        self.assertEqual([(w['id'], w['params']) for w in warnings], [('state.output_changed', {'step': 'extract'})])

    def test_verify_option_checks_same_release(self):
        self.bed.run()
        r = self.bed.run(verify=True)
        self.assertEqual(r.verified, ['extract', 'compile', 'prepare'])

    def test_state_errors(self):
        self.bed.dest.mkdir()
        (self.bed.dest / state.NAME).write_text('{not json')
        with self.assertRaises(state.StateError) as e:
            state.load(self.bed.dest)
        self.assertEqual(e.exception.id, 'state.unreadable')
        (self.bed.dest / state.NAME).write_text(json.dumps({'format': 99, 'steps': {}}))
        with self.assertRaises(state.StateError) as e:
            state.load(self.bed.dest)
        self.assertEqual(e.exception.id, 'state.newer_format')


class ExtractKeyTest(unittest.TestCase):
    """The extraction's key follows the output hashes alone, and accepts the keys earlier releases recorded."""

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.data = Path(self.tmp.name)

    def tearDown(self):
        self.tmp.cleanup()

    def ctx(self, data):
        layout = SimpleNamespace(expected=lambda version, region: data / f'expected-xc2-{version}.json')
        return SimpleNamespace(layout=layout, state={'version': '3.0.1'}, region=None)

    def test_only_the_output_hashes_count(self):
        real = json.loads((ROOT / 'tools' / 'data' / 'expected-xc2-3.0.1.json').read_text(encoding='utf-8'))
        path = self.data / 'expected-xc2-3.0.1.json'
        path.write_text(json.dumps(real), encoding='utf-8')
        key = steps.Extract().key(self.ctx(self.data))
        other = json.loads(json.dumps(real))
        other['_comment'] = 'reworded'
        other['romfs'].pop('files_sha256', None)
        path.write_text(json.dumps(other, indent=4), encoding='utf-8')
        self.assertEqual(steps.Extract().key(self.ctx(self.data)), key)
        other['romfs']['sha256'] = '0' * 64
        path.write_text(json.dumps(other), encoding='utf-8')
        self.assertNotEqual(steps.Extract().key(self.ctx(self.data)), key)
        path.unlink()
        self.assertTrue(steps.Extract().key(self.ctx(self.data)))   # no hashes for the version: still a key

    def test_keys_of_earlier_releases(self):
        # fingerprint_of_file gives what fingerprint gave over the file itself
        path = self.data / 'expected-xc2-3.0.1.json'
        path.write_bytes(b'{"x": 1}\n')
        self.assertEqual(steps.fingerprint_of_file('extract-1', path.name, steps.file_sha256(path)),
                         steps.fingerprint('extract-1', path))
        ctx = self.ctx(ROOT / 'tools' / 'data')
        for digest in steps.EXTRACT_1_FILES['expected-xc2-3.0.1.json']:   # 0.1.15 and 0.1.16
            self.assertTrue(steps.Extract().earlier_key(ctx, steps.fingerprint_of_file(
                'extract-1', 'expected-xc2-3.0.1.json', digest)))
        jp = steps.EXTRACT_1_FILES['expected-xc2-jp-3.0.0.json'][0]
        self.assertFalse(steps.Extract().earlier_key(ctx, steps.fingerprint_of_file(
            'extract-1', 'expected-xc2-jp-3.0.0.json', jp)))   # another version's file
        self.assertFalse(steps.Extract().earlier_key(ctx, steps.Extract().key(ctx)[::-1]))
        self.assertFalse(steps.Extract().earlier_key(ctx, None))


class CleanupLanguageTest(unittest.TestCase):
    def cleanup(self, root, requested=None, mode='update'):
        dest, temp = root / 'game', root / 'work'
        dest.mkdir(exist_ok=True)
        temp.mkdir(exist_ok=True)
        ctx = SimpleNamespace(dest=dest, temp=temp, mode=mode, options=SimpleNamespace(lang=requested),
                              lang=requested or 'en-US', languages=['en-US', 'ko'], state={'lang': 'en-US'},
                              layout=SimpleNamespace(ini_example=None),
                              reporter=SimpleNamespace(progress=lambda *a, **kw: None))
        with mock.patch.object(steps, 'installed_languages', return_value=ctx.languages), \
                mock.patch.object(steps, 'write_mod_command'):
            steps.Cleanup().run(ctx)
        return (dest / 'xc2.ini').read_text(encoding='utf-8')

    def test_untouched_updates_preserve_current_language_and_auto(self):
        for mode in ('update', 'resume'):
            for name in ('xc2.ini', 'xcx.ini'):
                for language in ('lang = ko\n', 'lang = \n', '# lang = en-US\n'):
                    with self.subTest(mode=mode, name=name, language=language), tempfile.TemporaryDirectory() as tmp:
                        root = Path(tmp)
                        dest = root / 'game'
                        dest.mkdir()
                        before = '[language]\n' + language + 'game_langs = en-US\n[input]\nprompts = playstation\n'
                        (dest / name).write_text(before, encoding='utf-8')
                        after = self.cleanup(root, mode=mode)
                        self.assertEqual(after, before.replace('game_langs = en-US\n', 'game_langs = en-US ko\n'))
                        if name == 'xcx.ini':
                            self.assertFalse((dest / name).exists())

    def test_launcher_languages_survive_update(self):
        manifest = json.loads((ROOT / 'recomplauncher.json').read_text(encoding='utf-8'))
        settings = {s['id']: s for s in manifest['settings']}
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            self.cleanup(root, mode='install')
            config = root / 'game' / 'xc2.ini'
            for game in settings['lang']['choices']:
                for menu in settings['menu_lang']['choices']:
                    lang = game['set']['language/lang']
                    overlay = menu['set']['language/menu_lang']
                    with self.subTest(lang=lang, overlay=overlay):
                        config.write_text(f'[language]\nlang = {lang}\nmenu_lang = {overlay}\ngame_langs = ja\n',
                                          encoding='utf-8')
                        after = self.cleanup(root)
                        self.assertEqual(ini.get_language(after), lang)
                        self.assertEqual(ini.get_value(after, 'menu_lang'), overlay)
                        self.assertEqual(ini.get_value(after, 'game_langs'), 'en-US ko')

    def test_explicit_language_choice_still_wins(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            dest = root / 'game'
            dest.mkdir()
            (dest / 'xc2.ini').write_text('[language]\nlang = en-US\n', encoding='utf-8')
            self.assertEqual(ini.get_language(self.cleanup(root, requested='ko')), 'ko')

    def test_missing_config_is_initialized_for_install_and_update(self):
        for mode in ('install', 'update', 'resume'):
            with self.subTest(mode=mode), tempfile.TemporaryDirectory() as tmp:
                self.assertEqual(ini.get_language(self.cleanup(Path(tmp), mode=mode)), 'en-US')


class IniTest(unittest.TestCase):
    EXAMPLE = '[display]\n# vk_present = mailbox\n\n[language]\n# locale = en-US\n# lang = en-US\n# x = 1\n'

    def test_example_line_is_activated(self):
        out = ini.set_language(self.EXAMPLE, 'fr')
        self.assertIn('\nlang = fr\n', out)
        self.assertNotIn('# lang', out)
        self.assertIn('# locale = en-US', out)

    def test_active_line_is_rewritten_and_the_rest_kept(self):
        text = '[display]\nvk_present = fifo\n[language]\n  LANG =  ja  \nfps60 = 0\n'
        out = ini.set_language(text, 'de')
        self.assertEqual(out, '[display]\nvk_present = fifo\n[language]\n  lang =  de\nfps60 = 0\n')
        self.assertEqual(ini.get_language(out), 'de')

    def test_later_copies_of_the_key_are_removed(self):
        # the runtime takes the last value, so a second active line would undo the one written
        text = '[language]\ngame_langs = en-US ko\nlang = fr\nxcx_game_langs = de\n# game_langs = it\n'
        out = ini.set_value(text, 'game_langs', 'ja zh-CN zh-TW')
        self.assertEqual(out, '[language]\ngame_langs = ja zh-CN zh-TW\nlang = fr\n# game_langs = it\n')
        self.assertEqual(ini.get_value(out, 'game_langs'), 'ja zh-CN zh-TW')

    def test_languages_without_text_are_not_offered(self):
        # Neither release has Dutch, Portuguese or Russian text; asking for one gave a black screen (GitHub issue 107).
        # The game knows no zh-Hans or zh-Hant: Chinese is zh-CN and zh-TW.
        for code in ('nl', 'pt', 'pt-BR', 'ru', 'zh-Hans', 'zh-Hant'):
            self.assertNotIn(code, ini.LANGUAGES)
        self.assertFalse(set(ini.DROPPED_LANGUAGES) & set(ini.LANGUAGES))
        self.assertTrue(set(ini.REPLACED.values()) <= set(ini.LANGUAGES))

    def test_recorded_and_default_language(self):
        self.assertIsNone(ini.recorded_language('ru'))
        self.assertIsNone(ini.recorded_language(None))
        self.assertEqual(ini.recorded_language('zh-Hans'), 'zh-CN')
        self.assertEqual(ini.recorded_language('zh-Hant'), 'zh-TW')
        self.assertEqual(ini.recorded_language('de'), 'de')
        self.assertEqual(ini.default_language(['en-GB', 'en-US', 'ko']), 'en-US')
        self.assertEqual(ini.default_language(['ja', 'zh-CN', 'zh-TW']), 'ja')

    def test_only_unchecked_languages_warn_about_fonts(self):
        # Korean uses the game's own font (bf2.arh menu/font/standard_kr.wifnt) and main imports no nn::pl function
        self.assertEqual(ini.FONTS_UNCHECKED, ('zh-CN', 'zh-TW'))
        self.assertFalse(set(ini.FONTS_UNCHECKED) & set(xc2_languages.languages(['fr', 'gb', 'ge', 'it', 'kr', 'sp'])))

    def test_codes_match_the_runtime(self):
        # runtime/cfg.c's XC2_LANG values and runtime/ov_system.c game_codes are the installer's codes
        cfg = (ROOT / 'runtime' / 'cfg.c').read_text(encoding='utf-8')
        values = re.search(r'\{"LANG", "", "([^"]+)"', cfg).group(1).split('|')
        self.assertEqual(sorted(values), sorted(ini.LANGUAGES))
        ov = (ROOT / 'runtime' / 'ov_system.c').read_text(encoding='utf-8')
        codes = re.findall(r'"([^"]+)"', re.search(r'game_codes\[\] = \{([^}]+)\}', ov).group(1))
        self.assertEqual(sorted(codes), sorted(ini.LANGUAGES))

    def test_each_release_offers_every_language_it_has_text_for(self):
        # the bdat folders of bf2.arh (tools/xc2_languages.py): the Americas and Europe base, its update 3.0.1 (adds
        # kr) and the Japanese base. The 3.0.1 NACP also lists ja and both Chinese, whose folders that release lacks.
        import xc2_languages   # on the path through installer.ini
        us_base = ['fr', 'gb', 'ge', 'it', 'sp']
        self.assertEqual(xc2_languages.languages(us_base),
                         ['en-US', 'en-GB', 'fr', 'fr-CA', 'de', 'it', 'es', 'es-419'])
        self.assertEqual(xc2_languages.languages(us_base + ['kr']),
                         ['en-US', 'en-GB', 'fr', 'fr-CA', 'de', 'it', 'es', 'es-419', 'ko'])
        self.assertEqual(xc2_languages.languages(['cn', 'jp', 'tw']), ['ja', 'zh-CN', 'zh-TW'])
        self.assertEqual(xc2_languages.languages(['nl', 'pt', 'ru']), [])
        self.assertEqual(set(xc2_languages.FOLDER.values()), {'gb', 'jp', 'fr', 'ge', 'it', 'sp', 'kr', 'cn', 'tw'})

    def test_the_in_game_menu_names_every_text_folder(self):
        # runtime/ui/menu.cpp row_game_lang: one entry per text folder; en-GB, fr-CA and es-419 show as their folder's
        import xc2_languages   # on the path through installer.ini
        menu = (ROOT / 'runtime' / 'ui' / 'menu.cpp').read_text(encoding='utf-8')
        row = re.search(r'row_game_lang\(void\) \{(.*?)\};', menu, re.S).group(1)
        codes = re.findall(r'\{"([^"]+)", UI_MENU_LANGNAME_', row)
        self.assertEqual(sorted(xc2_languages.FOLDER[c] for c in codes), sorted(set(xc2_languages.FOLDER.values())))

    def test_game_langs_is_written_beside_lang(self):
        example = self.EXAMPLE + '# game_langs = en-US\n'
        out = ini.set_value(ini.set_language(example, 'ja'), 'game_langs', 'ja zh-CN zh-TW')
        self.assertIn('\nlang = ja\n', out)
        self.assertIn('\ngame_langs = ja zh-CN zh-TW\n', out)
        self.assertEqual(ini.get_value(out, 'game_langs'), 'ja zh-CN zh-TW')
        self.assertEqual(ini.get_language(out), 'ja')   # `lang` does not match the game_langs line
        again = ini.set_value(out, 'game_langs', 'en-US ko')
        self.assertEqual(again.count('game_langs'), 1)
        with tempfile.TemporaryDirectory() as d:
            path = ini.write(d, 'en-US', game_langs=['en-US', 'ko'])
            self.assertEqual(ini.get_value(path.read_text(), 'game_langs'), 'en-US ko')

    def test_missing_section_is_added(self):
        self.assertEqual(ini.set_language('fps60 = 0\n', 'fr'), 'fps60 = 0\n\n[language]\nlang = fr\n')
        self.assertEqual(ini.set_language('[language]\nlocale = de-DE\n', 'fr'),
                         '[language]\nlang = fr\nlocale = de-DE\n')

    def test_write_keeps_user_lines(self):
        with tempfile.TemporaryDirectory() as d:
            d = Path(d)
            example = d / 'xc2.ini.example'
            example.write_text(self.EXAMPLE)
            path = ini.write(d / '', 'en-GB', example)
            self.assertEqual(ini.get_language(path.read_text()), 'en-GB')
            path.write_text(path.read_text().replace('# vk_present = mailbox', 'vk_present = fifo'))
            ini.write(d, 'ja', example)
            text = path.read_text()
            self.assertIn('vk_present = fifo', text)
            self.assertEqual(ini.get_language(text), 'ja')


def fake_release(root, version='1.0+abc'):
    """A folder release_layout reads as a release: VERSION, the Python file and one file per other kit item."""
    for name in layouts.KIT_ITEMS:
        if '.' in name or name == 'VERSION':
            (root / name).parent.mkdir(parents=True, exist_ok=True)
            (root / name).write_text(version + '\n' if name == 'VERSION' else name)
        else:
            (root / name).mkdir(parents=True, exist_ok=True)
            (root / name / 'f.txt').write_text(name)
    layouts.release_python(root).parent.mkdir(parents=True, exist_ok=True)
    layouts.release_python(root).write_bytes(b'')
    (root / 'XC2-Setup.exe').write_bytes(b'launcher')
    (root / 'installer' / '__pycache__').mkdir()
    (root / 'installer' / '__pycache__' / 'x.pyc').write_bytes(b'')
    return layouts.release_layout(root)


# KitTest and CleanupTest adapted from totk-pc-recomp tests/installer_test.py @ e7c901b and 35c590b (MIT,
# Copyright (c) 2026 Valiantsin Dzerakh).
@unittest.skipUnless(steps.os.name == 'nt', 'the build kit is Windows-only')
class KitTest(unittest.TestCase):
    """The build kit: the setup's release folder copied into the install folder, the later steps and the mod
    command pointed at it, and an unfinished setup's temp folder taken over."""

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        base = Path(self.tmp.name)
        self.setup, self.dest = base / 'XC2-Setup', base / 'game'
        self.dest.mkdir()
        self.layout = fake_release(self.setup)
        self.missing = mock.patch.object(Layout, 'missing', lambda self: [])
        self.missing.start()

    def tearDown(self):
        self.missing.stop()
        self.tmp.cleanup()

    def ctx(self, layout):
        return SimpleNamespace(layout=layout, dest=self.dest, reporter=Reporter(out=io.StringIO()))

    def install(self):
        ctx = self.ctx(self.layout)
        kit = steps.Kit()
        self.assertFalse(kit.current(ctx, {}))
        kit.run(ctx)
        kit.settle(ctx)
        return ctx, kit

    def test_copies_the_release_and_the_next_steps_run_from_it(self):
        ctx, kit = self.install()
        folder = self.dest / 'build-kit'
        self.assertEqual(ctx.layout.root, folder.resolve())
        self.assertEqual(ctx.layout.release, '1.0+abc')
        self.assertEqual(sorted(p.name for p in folder.iterdir()), sorted(layouts.KIT_ITEMS))
        self.assertFalse((folder / 'installer' / '__pycache__').exists())
        self.assertFalse((self.dest / 'build-kit.new').exists() or (self.dest / 'build-kit.old').exists())
        self.assertTrue(kit.current(self.ctx(self.layout), {}))

    def test_a_setup_run_from_the_kit_keeps_it(self):
        ctx, kit = self.install()
        (self.dest / 'build-kit' / 'tools' / 'mark').write_text('kept')
        self.assertTrue(kit.current(ctx, {}))
        kit.run(ctx)
        kit.settle(ctx)
        self.assertEqual((self.dest / 'build-kit' / 'tools' / 'mark').read_text(), 'kept')

    def test_a_newer_setup_replaces_the_kit(self):
        self.install()
        (self.dest / 'build-kit' / 'tools' / 'old-only').write_text('old')
        self.layout = fake_release(Path(self.tmp.name) / 'XC2-Setup-2', '1.1+def')
        ctx, _ = self.install()
        self.assertEqual(ctx.layout.release, '1.1+def')
        self.assertFalse((self.dest / 'build-kit' / 'tools' / 'old-only').exists())

    def test_mod_command_is_relative_to_the_install_folder(self):
        ctx, _ = self.install()
        cmd = steps.mod_command(ctx)
        kit = Path('build-kit')
        self.assertEqual(cmd[:2], [str(kit / 'python' / 'python.exe'), str(kit / 'tools' / 'mod_code.py')])
        self.assertEqual(cmd[cmd.index('--clang') + 1], str(kit / 'llvm' / 'bin' / 'clang.exe'))
        self.assertEqual(cmd[cmd.index('--runtime') + 1], str(kit / 'runtime'))
        self.assertEqual(cmd[cmd.index('--cache') + 1], 'build-cache')
        self.assertFalse(any(str(self.dest) in a or str(self.setup) in a for a in cmd))

    def test_dev_mode_has_no_kit(self):
        ctx = self.ctx(SimpleNamespace(dev=True, release='x', root=ROOT))
        kit = steps.Kit()
        self.assertTrue(kit.current(ctx, {}))
        self.assertEqual(kit.run(ctx), {})
        kit.settle(ctx)
        self.assertFalse((self.dest / 'build-kit').exists())

    def test_temp_folder_of_an_unfinished_setup_moves_in(self):
        old = layouts.temp_folder(self.setup / 'temp', self.dest)
        (old / 'gen').mkdir(parents=True)
        (old / 'gen' / '.install-key').write_text('k')
        temp = layouts.temp_for(self.layout, self.dest)
        self.assertEqual(temp, self.dest / 'build-cache' / 'work')
        self.assertIn('moved', steps.adopt_old_temp(self.layout, self.dest, temp))
        self.assertEqual((temp / 'gen' / '.install-key').read_text(), 'k')
        self.assertFalse(old.exists())
        self.assertIsNone(steps.adopt_old_temp(self.layout, self.dest, temp))   # once: the new one exists now

    def test_no_temp_folder_to_take_over(self):
        temp = layouts.temp_for(self.layout, self.dest)
        self.assertIsNone(steps.adopt_old_temp(self.layout, self.dest, temp))
        self.assertFalse(temp.exists())


class CleanupTest(unittest.TestCase):
    """The cleanup empties the temp folder and writes the command the game builds its mods' code with."""

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        base = Path(self.tmp.name)
        self.dest, temp, root = base / 'game', base / 'temp', base / 'release'
        self.dest.mkdir()
        temp.mkdir()
        self.root = root
        layout = SimpleNamespace(ini_example=ROOT / 'xc2.ini.example', dev=False, root=root, tools=root / 'tools',
                                 python=root / 'python' / 'python.exe', runtime=root / 'runtime',
                                 clang=root / 'llvm' / 'bin' / 'clang.exe', sysroot=None)
        self.ctx = SimpleNamespace(reporter=Reporter(out=io.StringIO()), dest=self.dest, temp=temp, lang='en-US',
                                   languages=None, state={}, layout=layout, mode='install',
                                   options=SimpleNamespace(lang='en-US'))

    def tearDown(self):
        self.tmp.cleanup()

    def lines(self):
        steps.Cleanup().run(self.ctx)
        return (self.dest / 'build-cache' / 'modcode.txt').read_text(encoding='utf-8').splitlines()

    @mock.patch.dict(os.environ, {'APPIMAGE': ''})
    def test_empties_temp_and_writes_the_mod_command(self):
        for name in ('gen', 'build', 'check', 'logs'):
            (self.ctx.temp / name).mkdir()
        lines = self.lines()
        self.assertEqual([p.name for p in self.ctx.temp.iterdir()], ['logs'])
        self.assertEqual(lines, [str(self.root / 'python' / 'python.exe'), str(self.root / 'tools' / 'mod_code.py'),
                                 '--cache', 'build-cache', '--runtime', str(self.root / 'runtime'), '--clang',
                                 str(self.root / 'llvm' / 'bin' / 'clang.exe')])

    def test_appimage_mod_command_starts_the_appimage(self):
        # The AppImage's mount, where its Python lives, is gone once the setup exits
        appimage = Path(self.tmp.name) / 'XC2-Setup-x86_64.AppImage'
        appimage.write_bytes(b'')
        with mock.patch.dict('os.environ', {'APPIMAGE': str(appimage)}):
            self.assertEqual(self.lines(), [str(appimage.resolve()), '--mod-code', '--cache', 'build-cache'])

    def test_appimage_variable_without_the_file_keeps_the_python_command(self):
        with mock.patch.dict('os.environ', {'APPIMAGE': str(Path(self.tmp.name) / 'gone.AppImage')}):
            self.assertEqual(self.lines()[1], str(self.root / 'tools' / 'mod_code.py'))


class LiftTest(unittest.TestCase):
    """Lift.run with the generator replaced: the mods stay out of it, and gen/ of an unfinished run stays."""

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        base = Path(self.tmp.name)
        self.dest, self.temp = base / 'game', base / 'temp'
        (self.dest / 'mods' / 'A' / 'exefs').mkdir(parents=True)
        (self.dest / 'mods' / 'A' / 'exefs' / 'x.pchtxt').write_text('1')
        (self.temp / 'gen').mkdir(parents=True)
        (self.temp / 'gen' / 'kept').write_text('x')
        self.calls, self.code = [], 0
        rep = SimpleNamespace(progress=lambda *a, **k: None, log=lambda *a: None)
        layout = SimpleNamespace(recomp=ROOT / 'recomp', tools=ROOT / 'tools')
        self.ctx = SimpleNamespace(dest=self.dest, temp=self.temp, layout=layout, reporter=rep,
                                   keys={'lift': 'k', 'extract': 'e'}, state={}, region=None)
        self.patcher = mock.patch.object(steps, 'run_tool', self.run_tool)
        self.patcher.start()

    def tearDown(self):
        self.patcher.stop()
        self.tmp.cleanup()

    def run_tool(self, ctx, step, script, args, parse=None):
        self.calls.append(script.name)
        return self.code, 'log'

    def test_lifts_without_the_mods(self):
        steps.Lift().run(self.ctx)
        self.assertEqual(self.calls, ['gen.py'])
        self.assertTrue((self.temp / 'gen' / 'kept').is_file())
        self.assertEqual((self.temp / 'gen' / steps.STAMP).read_text().strip(), 'k')

    def test_the_key_does_not_follow_the_mods(self):
        before = steps.Lift().key(self.ctx)
        (self.dest / 'mods' / 'A' / 'exefs' / 'x.pchtxt').write_text('2')
        self.assertEqual(before, steps.Lift().key(self.ctx))

    def test_a_failed_lift_leaves_no_stamp(self):
        self.code = 1
        (self.temp / 'gen' / steps.STAMP).write_text('old')
        with self.assertRaises(steps.InstallError):
            steps.Lift().run(self.ctx)
        self.assertFalse((self.temp / 'gen' / steps.STAMP).exists())


class DestinationLockTest(unittest.TestCase):
    def test_busy_destination_blocks_before_state_load(self):
        with tempfile.TemporaryDirectory() as tmp, mock.patch.object(cli.signal, 'signal'):
            dest = Path(tmp) / 'install'
            with state.lock_destination(dest), mock.patch.object(state, 'load') as read, mock.patch('sys.stdout', io.StringIO()) as out:
                self.assertEqual(cli.main(['--dest', str(dest), '--temp', tmp]), 1)
                self.assertIn('check.dest_locked', out.getvalue())
                read.assert_not_called()
                with state.lock_destination(Path(tmp) / 'other'):
                    pass
            with state.lock_destination(dest):
                pass


class EventsTest(unittest.TestCase):
    def test_lines_are_json_and_the_log_is_english(self):
        with tempfile.TemporaryDirectory() as d:
            out = io.StringIO()
            rep = Reporter(out=out, log_path=Path(d) / 'x.log')
            rep.step('check', 'started')
            rep.progress('extract', 'copy', 0, 10, 'bytes')
            rep.progress('extract', 'copy', 5, 10, 'bytes')    # throttled
            rep.progress('extract', 'copy', 10, 10, 'bytes')   # last one always goes out
            rep.error('check.disk_space', {'path': 'D:\\x', 'need_gb': 40, 'free_gb': 3}, step='check')
            rep.close()
            events = [json.loads(line) for line in out.getvalue().splitlines()]
            self.assertEqual([e['type'] for e in events], ['step', 'progress', 'progress', 'error'])
            self.assertEqual([e.get('done') for e in events[1:3]], [0, 10])
            self.assertTrue(all('t' in e for e in events))
            log = (Path(d) / 'x.log').read_text(encoding='utf-8')
            self.assertIn('40 GB needed, 3 GB free', log)
            self.assertIn('[check.disk_space]', log)

    def test_launcher_lines_count_steps_and_phases(self):
        out = io.StringIO()
        rep = LauncherReporter(out=out, err=io.StringIO())
        rep.emit('start', steps=['check', 'extract'])
        rep.step('extract', 'started')
        rep.progress('extract', 'copy', 5, 10, 'bytes')
        self.assertEqual(out.getvalue().splitlines(),
                         ['progress 0.500 Extracting the game', 'progress 0.750 Copying the game data'])

    def test_launcher_error_goes_to_stderr_as_text(self):
        out, err = io.StringIO(), io.StringIO()
        rep = LauncherReporter(out=out, err=err)
        rep.error('check.disk_space', {'path': 'D:\\x', 'need_gb': 40, 'free_gb': 3}, step='check')
        self.assertEqual(out.getvalue(), '')
        self.assertIn('40 GB needed, 3 GB free', err.getvalue())

    def test_launcher_identifies_one_bad_file(self):
        out, err = io.StringIO(), io.StringIO()
        rep = LauncherReporter(out=out, err=err, inputs={'base': Path('a'), 'update': Path('b'),
                                                       'dlc2': Path('same'), 'torna': Path('same')})
        rep.error('check.not_game_file', {'input': 'base'})
        rep.error('check.base_not_game', {'detail': 'bad\r\nwrong-input keys injected'})
        rep.error('check.update_is_base', {})
        rep.error('check.input_damaged', {'input': 'base', 'path': 'b', 'detail': 'short'})
        rep.error('check.dlc_not_game', {'path': 'same'})
        rep.error('check.dlc_not_game', {'path': 'unnamed'})
        rep.error('check.exefs_failed', {'input': 'base', 'log': 'extract.log'})
        messages = err.getvalue().splitlines()
        self.assertEqual(len(messages), 7)
        self.assertEqual(out.getvalue().splitlines(), [
            f'wrong-input {name} {text}' for name, text in zip(('base', 'base', 'update', 'update'), messages)])

    def test_launcher_sparse_addons_and_legacy_arguments(self):
        def fail(steps, ctx):
            self.assertEqual(ctx.options.dlc, [Path(p) for p in files])
            ctx.reporter.error('check.input_missing', {'input': 'dlc', 'path': str(ctx.options.dlc[-1])})
            return 'failed'

        with tempfile.TemporaryDirectory() as tmp, mock.patch.object(cli.signal, 'signal'), \
                mock.patch.object(cli, 'run_steps', side_effect=fail):
            for slot in ('dlc3', 'torna', None):
                files = ['older.nup', 'group.nup', 'again.nup']
                args = ['--dlc', *files[:2], '--dlc=' + files[2], '--temp', tmp, '--progress-lines', '--dest', tmp]
                if slot:
                    files.append('extra pack.nup')
                    args.append(f'--{slot}={files[-1]}')
                out, err = io.StringIO(), io.StringIO()
                with mock.patch('sys.stdout', out), mock.patch('sys.stderr', err):
                    self.assertEqual(cli.main(args), 1)
                self.assertIn(files[-1], err.getvalue())
                self.assertEqual(out.getvalue(), f'wrong-input {slot} {err.getvalue()}' if slot else '')

    def test_catalog_has_every_id_the_code_uses(self):
        catalog = json.loads((ROOT / 'installer' / 'text' / 'en.json').read_text(encoding='utf-8'))
        used = set()
        for path in (ROOT / 'installer').glob('*.py'):
            source = path.read_text(encoding='utf-8')   # gui.py holds non-ASCII text; the code page cannot decode it
            used |= set(re.findall(r"InstallError\('([a-z_.]+)'", source))
            used |= set(re.findall(r"warning\('([a-z_.]+)'", source))
            used |= {f'phase.{s}.{p}' for s, p in re.findall(r"progress\('(\w+)', '(\w+)'[,)]", source)}
        self.assertEqual(sorted(i for i in used if i not in catalog), [])


def make_nup(path, packages, compress=True):
    """Write a small .nup (a55uka/nup SPEC.md v1) for the tests: packages are (title id, version, kind,
    {'exefs': {path: bytes}, 'romfs': {path: bytes}}). Files go in as zstd frames when compression.zstd is there."""
    import hashlib
    import struct
    try:
        from compression import zstd
    except ImportError:
        zstd = None
    pool, dirs, files, refs, records = bytearray(), [], [], [], []

    def intern(text):
        data = text.encode()
        pool.extend(data)
        return len(pool) - len(data), len(data)

    def add_dir(label, node):
        dirs.append([intern(label), node, 0, 0])
        return len(dirs) - 1

    for title, version, kind, trees in packages:
        root = {k: {} for k in trees}
        for top, mapping in trees.items():
            for p, data in mapping.items():
                d = root[top]
                *parents, leaf = p.split('/')
                for part in parents:
                    d = d.setdefault(part, {})
                d[leaf] = data
        records.append([title, version, kind, add_dir('', root)])
    i = 0
    while i < len(dirs):   # breadth first: each directory's children take one contiguous run of slots
        node = dirs[i][1]
        dirs[i][2], dirs[i][3] = len(refs), len(node)
        for label in sorted(node, key=str.encode):
            if isinstance(node[label], dict):
                refs.append(('d', add_dir(label, node[label])))
            else:
                files.append((intern(label), node[label]))
                refs.append(('f', len(files) - 1))
        i += 1
    index_of = {id(d[1]): k for k, d in enumerate(dirs)}
    for rec in records:
        root = dirs[rec[3]][1]
        rec += [index_of[id(root[top])] if top in root else 0xFFFFFFFF for top in ('exefs', 'romfs')]
    toc_size = 0x30 + 0x40 * len(records) + 0x18 * len(dirs) + 0x50 * len(files) + 4 * len(refs) + len(pool)
    blob = -(-(0x80 + toc_size) // 16) * 16
    toc, extents, at = bytearray(), bytearray(), blob
    stored = []
    for _, data in files:
        packed = zstd.compress(data) if zstd and compress and data else data
        codec = 1 if packed is not data else 0
        stored.append((at if data else 0, packed, codec))
        extents.extend(packed + bytes(-len(packed) % 16))
        at += len(packed) + (-len(packed) % 16)
    pool_off = toc_size - len(pool)
    toc += struct.pack('<4sIQQQQQ', b'TOC\x01', len(records), len(dirs), len(files), pool_off, len(pool), 0)
    for title, version, kind, root, exefs, romfs in records:
        toc += struct.pack('<QIIIIBBHIQI20s', title, root, exefs, romfs, version, kind, 0, 0, 0, 0, 0, bytes(20))
    for (off, n), _, first, count in dirs:
        toc += struct.pack('<IIIIQ', off, n, first, count, 0)
    for ((off, n), data), (extent, packed, codec) in zip(files, stored):
        toc += struct.pack('<IIQQQ32sBBH12s', off, n, len(data), extent, len(packed), hashlib.sha256(data).digest(),
                           codec, 0, 0, bytes(12))
    toc += struct.pack(f'<{len(refs)}I', *(i if k == 'd' else len(dirs) + i for k, i in refs)) + pool
    body = bytes(toc) + bytes(blob - 0x80 - len(toc)) + bytes(extents)
    head = struct.pack('<4sHHQQ32sQQII16s32s', b'NUP\x01', 0x80, 1, 0x80, len(toc), hashlib.sha256(toc).digest(),
                       blob, 0x80 + len(body), len(records), 0, bytes(16), bytes(32))
    Path(path).write_bytes(head + body)


XC2 = 0x0100E95004038000   # the Americas and Europe release (tools/xc2_titles.py)
BASE_ROMFS = {'bf2.arh': b'base arh', 'stream/a.bin': b'a' * 33, 'old.bin': b'o', 'empty.bin': b''}
UPDATE_ROMFS = {'bf2.arh': b'update arh!', 'stream/a.bin': b'b' * 40, 'new.bin': b'n' * 17}
UPDATE_EXEFS = {'main': b'update main', 'main.npdm': b'npdm'}


class NupTest(unittest.TestCase):
    """A .nup instead of NSP files (tools/xc2_nup.py, installer/steps.py): read without keys, the update laid over the
    base game, the RomFS written as one image with index.json and checked against its files digest."""

    def setUp(self):
        import xc2_nup
        self.nup = xc2_nup
        self.tmp = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, self.tmp, ignore_errors=True)
        self.path = self.tmp / 'game.nup'
        make_nup(self.path, [(XC2, 0, 0, {'exefs': {'main': b'base main', 'main.npdm': b'npdm'},
                                          'romfs': BASE_ROMFS}),
                             (XC2 + 0x800, 0x110000, 1, {'exefs': UPDATE_EXEFS, 'romfs': UPDATE_ROMFS}),
                             (XC2 + 0x1001, 0, 2, {'romfs': {'aoc.bin': b'dlc'}})])

    def test_launcher_matches_selected_update_source(self):
        other = self.tmp / 'other.nup'
        for version, field in ((0x100000, 'base'), (0x120000, 'update')):
            make_nup(other, [(XC2 + 0x800, version, 1, {'exefs': UPDATE_EXEFS})])
            ctx = SimpleNamespace(options=SimpleNamespace(base=self.path, update=other), state={}, temp=self.tmp)
            with mock.patch.object(steps, 'known_versions', return_value=['3.0.1']), \
                    mock.patch.object(steps, 'expected_of', return_value={}), \
                    mock.patch.object(steps.extract, 'exefs_problems', return_value=[]), \
                    mock.patch.object(steps.extract, 'identify_update', side_effect=ValueError), \
                    self.assertRaises(runner.InstallError) as cm:
                steps.Check().versions(ctx)
            self.assertEqual(cm.exception.id, 'check.update_wrong_version')
            rep = LauncherReporter(inputs={'base': self.path, 'update': other})
            self.assertEqual(rep.wrong_input(cm.exception.id, cm.exception.params), field)

    def test_launcher_addon_errors(self):
        rep = LauncherReporter(inputs={'base': self.path, 'dlc4': self.tmp / 'extra.nsp'})
        with mock.patch.object(steps, 'nup_packages', return_value=[
                (self.nup.Nup(self.path), SimpleNamespace(title='0000000000000000'))]), \
                self.assertRaises(runner.InstallError) as cm:
            steps.nup_aoc([], steps.xc2_titles.DEFAULT)
        self.assertEqual(cm.exception.params['title'], '0000000000000000')
        self.assertEqual(rep.wrong_input(cm.exception.id, cm.exception.params), 'base')

    def test_packages_and_layered_romfs(self):
        n = self.nup.Nup(self.path)
        self.assertEqual([(p.kind, p.title) for p in n.packages],
                         [(0, '0100E95004038000'), (1, '0100E95004038800'), (2, '0100E95004039001')])
        layered = self.nup.layered_romfs([n])
        self.assertEqual(sorted(layered), sorted({**BASE_ROMFS, **UPDATE_ROMFS}))
        self.assertEqual(n.read(layered['bf2.arh'][1]), b'update arh!')
        self.assertEqual(n.read(layered['old.bin'][1]), b'o')

    def test_crafted_tables_and_data_are_refused_cleanly(self):
        import hashlib
        import struct
        # a zstd frame larger than its record says stops at the record's size, not at the end of the frame
        big = self.tmp / 'big.nup'
        make_nup(big, [(XC2 + 0x1001, 0, 2, {'romfs': {'x.bin': bytes(4 << 20)}})])
        n = self.nup.Nup(big)
        e = n.packages[0].romfs['x.bin']
        if e.codec == self.nup.ZSTD:
            out = io.BytesIO()
            with self.assertRaises(self.nup.NupError), n.path.open('rb') as f:
                n.copy(f, self.nup.NupFile(1, e.extent, e.stored, e.sha256, e.codec), out)
            self.assertLessEqual(len(out.getvalue()), 1)
        # a name that is not UTF-8 (the table's hash made to match)
        bad = self.tmp / 'bad.nup'
        make_nup(bad, [(XC2 + 0x1001, 0, 2, {'romfs': {'Zname.bin': b'x'}})])
        data = bytearray(bad.read_bytes())
        data[data.index(b'Zname.bin')] = 0xFF
        toc_size = struct.unpack_from('<Q', data, 16)[0]
        data[24:56] = hashlib.sha256(bytes(data[0x80:0x80 + toc_size])).digest()
        bad.write_bytes(bytes(data))
        with self.assertRaises(self.nup.NupError):
            self.nup.Nup(bad)
        # folders nested deeper than Python's recursion limit
        deep = self.tmp / 'deep.nup'
        make_nup(deep, [(XC2 + 0x1001, 0, 2, {'romfs': {'/'.join(['d'] * 1200) + '/x.bin': b'x'}})])
        self.assertEqual(len(self.nup.Nup(deep).packages[0].romfs), 1)

    def test_romfs_image_index_and_digest(self):
        import romfs_files_digest
        from extract import romfs_verified
        n = self.nup.Nup(self.path)
        out = self.tmp / 'romfs'
        report = self.nup.write_romfs(self.nup.layered_romfs([n]), out)
        image = (out / 'romfs.bin').read_bytes()
        self.assertEqual(json.loads((out / 'index.json').read_text()), report)
        self.assertEqual(len(image), report['romfs_size'])
        for item in report['files']:
            self.assertEqual(item['offset'] % 16, 0)
            want = {**BASE_ROMFS, **UPDATE_ROMFS}[item['path']]
            self.assertEqual(image[item['offset']:item['offset'] + item['size']], want)
        # the digest tool reads the same value from the image as the .nup's table gives
        self.assertEqual(romfs_files_digest.digest(out)[0], report['files_sha256'])
        expected = {'romfs': {'size': 1, 'sha256': 'x', 'files_sha256': report['files_sha256']}}
        self.assertTrue(romfs_verified(out, expected))
        self.assertFalse(romfs_verified(out, {'romfs': {'size': 1, 'sha256': 'x'}}))
        self.assertFalse(romfs_verified(out, {'romfs': {'size': 1, 'sha256': 'x', 'files_sha256': '0' * 64}}))
        # NSP files over an install a .nup wrote: the NSP path merges again rather than keeping the .nup's image,
        # whose size and SHA-256 are not the merged RomFS's
        self.assertTrue(steps.romfs_from_nup(out))
        self.assertFalse(steps.merged_romfs_verified(out, expected))
        ctx = SimpleNamespace(options=SimpleNamespace(base=None, update=None), dest=self.tmp, state={'inputs': {}})
        st = (out / 'romfs.bin').stat()
        record = dict(romfs_size=st.st_size, romfs_mtime_ns=st.st_mtime_ns)
        with (mock.patch.object(steps, 'expected_update', return_value=expected),
              mock.patch.object(steps.extract, 'exefs_problems', return_value=[])):
            self.assertTrue(steps.Extract().current(ctx, record))
            self.assertFalse(steps.Extract().current(ctx, dict(record, romfs_size=0)))
            ctx.options.base = self.tmp / 'base.nsp'
            self.assertFalse(steps.Extract().current(ctx, record))
        self.assertFalse(steps.romfs_from_nup(self.tmp / 'nowhere'))
        merged = self.tmp / 'merged'
        merged.mkdir()
        (merged / 'romfs.bin').write_bytes(b'image')
        (merged / 'index.json').write_text(json.dumps({'romfs_size': 1, 'romfs_sha256': 'x', 'files': []}))
        self.assertFalse(steps.romfs_from_nup(merged))
        self.assertTrue(steps.merged_romfs_verified(merged, expected))

    def test_damage_is_refused(self):
        data = bytearray(self.path.read_bytes())
        broken = self.tmp / 'broken.nup'
        broken.write_bytes(bytes(data[:-16]))   # cut short
        with self.assertRaises(self.nup.NupError):
            self.nup.Nup(broken)
        toc = bytearray(data)
        toc[0x90] ^= 1   # inside the table of contents
        broken.write_bytes(bytes(toc))
        with self.assertRaises(self.nup.NupError):
            self.nup.Nup(broken)
        n = self.nup.Nup(self.path)
        entry = self.nup.layered_romfs([n])['stream/a.bin'][1]
        blob = bytearray(data)
        blob[entry.extent + entry.stored // 2] ^= 0xFF   # inside a file's data
        broken.write_bytes(bytes(blob))
        with self.assertRaises(self.nup.NupError):
            self.nup.Nup(broken).read(entry)
        self.assertFalse(self.nup.is_nup(ROOT / 'README.md'))
        self.assertTrue(self.nup.is_nup(self.path))

    def test_loose_names_stay_in_their_folder(self):
        problem = self.nup.loose_names_problem
        self.assertIsNone(problem(['main', 'main.npdm', 'stream/a.bin', 'a.b.c', 'CONSOLE.bin', 'com10']))
        for bad in (['C:evil'], ['a:stream'], ['dir/CON'], ['nul.txt'], ['aux .bin'], ['x.'], ['.. /up'], ['dir/x '],
                    ['a?b'], ['tab\there'], ['A.bin', 'a.bin'], ['a', 'a/b'], ['A/b', 'a']):
            with self.subTest(paths=bad):
                self.assertIsNotNone(problem(bad))
        # a crafted add-on whose file names a drive: refused before any file is written
        crafted = self.tmp / 'crafted.nup'
        make_nup(crafted, [(XC2 + 0x1001, 0, 2, {'romfs': {'ok.bin': b'fine', 'C:evil.bin': b'escape'}})])
        n = self.nup.Nup(crafted)
        out = self.tmp / 'aoc'
        with self.assertRaises(self.nup.NupError):
            self.nup.write_tree(n, n.packages[0].romfs, out)
        self.assertFalse(out.exists())
        self.nup.write_tree(self.nup.Nup(self.path), self.nup.Nup(self.path).packages[2].romfs, out)
        self.assertEqual((out / 'aoc.bin').read_bytes(), b'dlc')

    def test_release_update_and_addons(self):
        catalog = json.loads((ROOT / 'installer' / 'text' / 'en.json').read_text(encoding='utf-8'))
        nups = steps.open_nups([('base', self.path)])
        region = steps.nup_region(nups)
        self.assertEqual(region.key, 'us')
        self.assertEqual([i for _, _, i in steps.nup_aoc(nups, region)], [1])
        base_only = self.tmp / 'base.nup'
        make_nup(base_only, [(XC2, 0, 0, {'romfs': BASE_ROMFS})])
        update_only = self.tmp / 'update.nup'
        make_nup(update_only, [(XC2 + 0x800, 0x110000, 1, {'exefs': UPDATE_EXEFS, 'romfs': UPDATE_ROMFS})])
        with self.assertRaises(runner.InstallError) as cm:
            steps.nup_region(steps.open_nups([('base', base_only)]))
        self.assertEqual(cm.exception.id, 'check.nup_no_update')
        catalog[cm.exception.id].format(**cm.exception.params)
        self.assertEqual(steps.nup_region(steps.open_nups([('base', base_only)]), need_update=False).key, 'us')
        # a .nup of the base game alone with the update in a second .nup
        pair = steps.open_nups([('base', base_only), ('update', update_only)])
        self.assertEqual(steps.nup_region(pair).key, 'us')
        layered = self.nup.layered_romfs(pair)
        self.assertEqual(layered['bf2.arh'][0].read(layered['bf2.arh'][1]), b'update arh!')

    def test_both_release_scripts_check_the_nup_digests_first(self):
        # tools/make_release.py check_nup_digests stops a release that offers a .nup its expected files cannot check;
        # the Windows and the Linux release both run it before they touch the release folder (a script that would go
        # on fails at its first folder made, not by starting a release build)
        import make_release
        import make_release_linux
        for script in (make_release, make_release_linux):
            out = self.tmp / script.__name__
            with self.subTest(script=script.__name__), \
                    mock.patch.object(make_release, 'check_nup_digests', side_effect=SystemExit('no digest')), \
                    mock.patch.object(Path, 'mkdir', side_effect=AssertionError('the release folder was made')), \
                    mock.patch.object(sys, 'argv', [script.__name__, '--out', str(out)]):
                with self.assertRaises(SystemExit):
                    script.main()
                self.assertFalse(out.exists())

    def test_update_without_npdm_is_refused_before_anything_is_written(self):
        catalog = json.loads((ROOT / 'installer' / 'text' / 'en.json').read_text(encoding='utf-8'))
        base_only = self.tmp / 'base.nup'
        make_nup(base_only, [(XC2, 0, 0, {'exefs': {'main': b'base main', 'main.npdm': b'npdm'},
                                          'romfs': BASE_ROMFS})])
        no_npdm = self.tmp / 'update.nup'
        make_nup(no_npdm, [(XC2 + 0x800, 0x110000, 1, {'exefs': {'main': b'update main'}, 'romfs': UPDATE_ROMFS})])
        with self.assertRaises(runner.InstallError) as cm:
            steps.nup_region(steps.open_nups([('base', base_only), ('update', no_npdm)]))
        self.assertEqual(cm.exception.id, 'check.nup_no_npdm')
        self.assertEqual(cm.exception.params['path'], str(no_npdm))
        catalog[cm.exception.id].format(**cm.exception.params)
        # Extract.from_nup takes the update through nup_parts too: the installed ExeFS stays as it is
        dest = self.tmp / 'install'
        (dest / 'exefs').mkdir(parents=True)
        (dest / 'exefs' / 'main').write_bytes(b'installed')
        reporter = SimpleNamespace(progress=lambda *a, **k: None, log=lambda *a: None, log_path=None)
        ctx = SimpleNamespace(options=SimpleNamespace(base=str(base_only), update=str(no_npdm), dlc=None),
                              state={'inputs': {}}, dest=dest, temp=self.tmp / 'temp', forced=set(),
                              save=lambda: None, reporter=reporter)
        with self.assertRaises(runner.InstallError) as cm:
            steps.Extract().from_nup(ctx, {})
        self.assertEqual(cm.exception.id, 'check.nup_no_npdm')
        self.assertEqual((dest / 'exefs' / 'main').read_bytes(), b'installed')
        # an add-on .nup picked as the update: the update comes from the game's .nup, or there is none
        dlc_only = self.tmp / 'dlc.nup'
        make_nup(dlc_only, [(XC2 + 0x1001, 0, 2, {'romfs': {'aoc.bin': b'dlc'}})])
        self.assertEqual(steps.nup_region(steps.open_nups([('base', self.path), ('update', dlc_only)])).key, 'us')
        with self.assertRaises(runner.InstallError) as cm:
            steps.nup_region(steps.open_nups([('base', base_only), ('update', dlc_only)]))
        self.assertEqual(cm.exception.id, 'check.nup_no_update')

    def test_addons_from_two_nups(self):
        base, update = self.tmp / 'base.nup', self.tmp / 'update.nup'
        make_nup(base, [(XC2, 0, 0, {'romfs': BASE_ROMFS}), (XC2 + 0x1001, 0, 2, {'romfs': {'aoc.bin': b'one'}})])
        make_nup(update, [(XC2 + 0x800, 0x110000, 1, {'romfs': UPDATE_ROMFS}),
                          (XC2 + 0x1001, 0, 2, {'romfs': {'aoc.bin': b'two'}})])
        reporter = SimpleNamespace(progress=lambda *a, **k: None, log=lambda *a: None, log_path=None)
        ctx = SimpleNamespace(options=SimpleNamespace(base=str(base), update=str(update), dlc=None), state={},
                              dest=self.tmp / 'install', reporter=reporter)
        # an index in both .nup files is unpacked once, from the update .nup
        with mock.patch.object(steps, 'game_region', lambda c: steps.xc2_titles.of_title('0100E95004038000')):
            self.assertEqual(steps.Dlc().from_nup(ctx), [1])
        self.assertEqual((ctx.dest / 'aoc' / '1' / 'aoc.bin').read_bytes(), b'two')
        # replacing the update .nup unpacks its add-ons again
        before = steps.Dlc().key(ctx)
        make_nup(update, [(XC2 + 0x800, 0x110000, 1, {'romfs': UPDATE_ROMFS}),
                          (XC2 + 0x1001, 0, 2, {'romfs': {'aoc.bin': b'a newer add-on'}})])
        self.assertNotEqual(steps.Dlc().key(ctx), before)

    def test_failed_writes_are_reported_and_cleaned_up(self):
        n = self.nup.Nup(self.path)
        reporter = SimpleNamespace(log_path=None)
        blocked = self.tmp / 'blocked'
        blocked.write_bytes(b'')   # a file where the output folder goes
        with self.assertRaises(runner.InstallError) as cm:
            steps.nup_write_tree(SimpleNamespace(reporter=reporter), n, n.packages[2].romfs, blocked, 'dlc')
        self.assertEqual(cm.exception.id, 'extract.nup_failed')
        # a damaged file leaves no half-written image behind
        sources = self.nup.layered_romfs([n])
        e = sources['old.bin'][1]
        sources['old.bin'] = (n, self.nup.NupFile(e.size, e.extent, e.stored, '0' * 64, e.codec))
        out = self.tmp / 'install' / 'romfs'
        out.parent.mkdir()
        with self.assertRaises(self.nup.NupError):
            self.nup.write_romfs(sources, out)
        self.assertEqual(list(out.parent.iterdir()), [])

    def test_developer_extraction(self):
        # tools/extract.py: the folders docs/building.md names, from the .nup alone
        import extract
        sha = lambda data: hashlib.sha256(data).hexdigest()
        modules = {'sdk': b'sdk', 'subsdk0': b'subsdk0', 'rtld': b'rtld', 'main.npdm': b'npdm'}
        base, update = ({'main': main, **modules} for main in (b'base main', b'update main'))
        make_nup(self.path, [(XC2, 0, 0, {'exefs': base, 'romfs': BASE_ROMFS}),
                             (XC2 + 0x800, 0x110000, 1, {'exefs': update, 'romfs': UPDATE_ROMFS})])
        digest = self.nup.romfs_digest(self.nup.layered_romfs([self.nup.Nup(self.path)]))
        expected = {
            '1.0.0': dict(version=0, display_version='1.0.0', exefs_sha256={k: sha(v) for k, v in base.items()}, romfs={}),
            '3.0.1': dict(version=0x110000, display_version='3.0.1', exefs_sha256={k: sha(v) for k, v in update.items()},
                          romfs={'size': 1, 'sha256': 'x', 'files_sha256': digest})}
        out = self.tmp / 'extracted'
        with mock.patch.object(extract, 'load_expected', return_value=expected), \
                mock.patch.object(extract, 'say') as say:
            self.assertEqual(extract.extract_packages([self.path], out), out / 'v301')
            self.assertFalse(any('add-on' in c.args[0] for c in say.call_args_list))
            addon = self.tmp / 'addon.nup'   # add-on content is named as skipped, not written
            make_nup(addon, [(XC2 + 0x1001, 0, 2, {'romfs': {'aoc.bin': b'dlc'}})])
            extract.extract_packages([self.path, addon], out)
            self.assertEqual(sum('add-on content skipped (1 package' in c.args[0] for c in say.call_args_list), 1)
            self.assertEqual(sorted(p.name for p in (out / 'v301').iterdir()), ['exefs', 'romfs'])
            self.assertEqual((out / 'v0' / 'exefs' / 'main').read_bytes(), b'base main')
            self.assertEqual((out / 'v301' / 'exefs' / 'main').read_bytes(), b'update main')
            self.assertTrue(extract.romfs_verified(out / 'v301' / 'romfs', expected['3.0.1']))
            image = out / 'v301' / 'romfs' / 'romfs.bin'
            before = image.stat().st_mtime_ns
            extract.extract_packages([self.path], out)   # again: what verifies stays
            self.assertEqual(image.stat().st_mtime_ns, before)
            whole = image.read_bytes()
            for damaged in (whole[:-1], bytes([whole[0] ^ 1]) + whole[1:]):   # index.json still matches
                image.write_bytes(damaged)
                with self.assertRaisesRegex(ValueError, 'does not match its index.json'):
                    extract.extract_packages([self.path], out)
                self.assertEqual(image.read_bytes(), damaged)
            image.write_bytes(whole)
            (out / 'v301' / 'exefs' / 'main').write_bytes(b'mine')   # what does not is refused, not replaced
            with self.assertRaises(ValueError):
                extract.extract_packages([self.path], out)
            self.assertEqual((out / 'v301' / 'exefs' / 'main').read_bytes(), b'mine')
            # an update without main.npdm leaves nothing behind that would stop the corrected package
            bad, retry = self.tmp / 'no-npdm.nup', self.tmp / 'retry'
            make_nup(bad, [(XC2, 0, 0, {'exefs': base, 'romfs': BASE_ROMFS}),
                           (XC2 + 0x800, 0x110000, 1, {'exefs': {k: v for k, v in update.items() if k != 'main.npdm'},
                                                       'romfs': UPDATE_ROMFS})])
            with self.assertRaisesRegex(ValueError, 'main.npdm'):
                extract.extract_packages([bad], retry)
            self.assertEqual(list((retry / 'v301').iterdir()), [])
            self.assertEqual(extract.extract_packages([self.path], retry), retry / 'v301')
            # a re-signed main.npdm is accepted
            resigned = self.tmp / 'resigned.nup'
            make_nup(resigned, [(XC2, 0, 0, {'exefs': base, 'romfs': BASE_ROMFS}),
                                (XC2 + 0x800, 0x110000, 1, {'exefs': {**update, 'main.npdm': b'other'},
                                                            'romfs': UPDATE_ROMFS})])
            self.assertTrue(extract.extract_packages([resigned], self.tmp / 'resigned').is_dir())
            expected['3.0.1']['romfs']['files_sha256'] = '0' * 64
            with self.assertRaises(ValueError):
                extract.extract_packages([self.path], self.tmp / 'other')
            self.assertFalse((self.tmp / 'other' / 'v301').exists())
            base_only = self.tmp / 'base.nup'
            make_nup(base_only, [(XC2, 0, 0, {'exefs': base, 'romfs': BASE_ROMFS})])
            with self.assertRaises(ValueError):
                extract.extract_packages([base_only], self.tmp / 'none')
            self.assertFalse((self.tmp / 'none').exists())

    def test_developer_extraction_uses_the_configured_folder(self):
        import extract
        config = self.tmp / 'config.local.toml'
        work = (self.tmp / 'work').as_posix()
        with mock.patch.object(extract, 'ROOT', self.tmp), mock.patch.object(extract, 'extract_packages') as run:
            def called(*argv):
                with mock.patch.object(sys, 'argv', ['extract.py', *map(str, argv)]):
                    extract.main()
                return run.call_args.args
            self.assertEqual(called(self.path)[1], (self.tmp / 'build' / 'extracted').resolve())   # no config file
            config.write_text(f"[input]\nbase = 'a.nup'\nupdates = ['b.nup']\n[work]\ndir = '{work}'\n", encoding='utf-8')
            self.assertEqual(called(), ([Path('a.nup'), Path('b.nup')], (self.tmp / 'work' / 'extracted').resolve()))
            self.assertEqual(called('--out', self.tmp / 'x')[1], (self.tmp / 'x').resolve())
            config.write_text("[input]\nbase = 'a.nup'\n[work]\ndir = 'here'\n", encoding='utf-8')
            self.assertEqual(called()[1], (self.tmp / 'here' / 'extracted').resolve())
            config.write_text("[work]\ndir = 'here'\n", encoding='utf-8')
            with self.assertRaises(SystemExit):
                called()

    def test_reused_release_drops_old_packages_and_has_the_notices_license(self):
        # tools/make_release.py --from: what NOTICE and SOURCE_OFFER.md say holds for a folder made from an older one
        import make_release
        src, out = self.tmp / 'old', self.tmp / 'new'
        site = 'python/Lib/site-packages/'
        gone = [site + n for n in ('cryptography/x.pyd', 'cryptography-50.0.2.dist-info/METADATA', 'cffi/api.py',
                                   'cffi-2.1.1.dist-info/METADATA', '_cffi_backend.cp314-win_amd64.pyd',
                                   'pycparser/c_ast.py', 'pycparser-3.11.dist-info/METADATA')]
        kept = [site + n for n in ('numpy/__init__.py', 'numpy/f2py/cffi/keep.py', 'lz4/block.py')] + [
            'python/python.exe', 'llvm/bin/clang.exe', 'licenses/python-LICENSE.txt', 'runtime/deps/include/a.h',
            'bin/ninja.exe', 'bin/SDL3.dll', 'bin/libopus-0.dll', 'bin/xc2_xlate.exe', 'bin/xc2_xlate.id']
        for name in gone + kept:
            (src / name).parent.mkdir(parents=True, exist_ok=True)
            (src / name).write_bytes(b'x')
        ninja = self.tmp / 'COPYING'
        ninja.write_bytes(b'ninja licence')
        with mock.patch.object(make_release, 'fetch', return_value=ninja) as fetch:
            make_release.take_prebuilt(out, src)
        fetch.assert_called_once_with('ninja-license')
        self.assertEqual((out / 'licenses' / 'ninja-COPYING.txt').read_bytes(), b'ninja licence')
        self.assertEqual([n for n in gone if (out / n).exists()], [])
        self.assertEqual([n for n in kept if not (out / n).exists()], [])

    def test_window_rejects_non_nup_and_asks_no_keys(self):
        from installer import guilogic
        form = guilogic.Form(base=str(self.path), lang='en-US', dest=str(self.tmp / 'install'))
        self.assertEqual(form.problems(), [])
        self.assertEqual(guilogic.probe_inputs(str(self.path), ''), (str(self.path), None))
        self.assertNotIn('--keys', guilogic.probe_command('python', (str(self.path), None)))
        nsp = self.tmp / 'game.nsp'
        nsp.write_bytes(b'PFS0')
        self.assertIn('ui.not_nup_base', guilogic.Form(base=str(nsp), lang='en-US', dest=str(self.tmp / 'x')).problems())


def gpu(name, api=(1, 4, 0), type_=1, usable=True, missing=(), host_import=True):
    """A device of the host check's JSON (installer/hostcheck.c); type_ is a VkPhysicalDeviceType."""
    return {'name': name, 'api': list(api), 'type': type_, 'vendor': 0, 'usable': usable, 'missing': list(missing),
            'host_import': host_import}


def host(cpu_level=3, windows=(10, 0, 26100), arch='x64', loader=True, devices=None):
    return {'cpu_level': cpu_level, 'x86_64_v3': cpu_level >= 3, 'windows': list(windows), 'native_arch': arch,
            'loader': loader, 'instance': 0, 'devices': [gpu('Iris Xe')] if devices is None else devices}


class HostVerdictTest(unittest.TestCase):
    """installer/steps.py judge_host on made-up PCs: the game's rules for the processor level (runtime/cpu_level.h),
    Windows and each GPU (runtime/vk_require.h, vk_device.c pick_device)."""

    @classmethod
    def setUpClass(cls):
        from installer import steps
        cls.steps = steps
        cls.catalog = json.loads((ROOT / 'installer' / 'text' / 'en.json').read_text(encoding='utf-8'))

    def judge(self, h, v2_runtime=True):
        tag, warnings = self.steps.judge_host(h, v2_runtime)
        for wid, params in warnings:
            self.assertIn(wid, self.catalog)
            self.catalog[wid].format(**params)   # every placeholder of the text is given
        return tag, [w for w, _ in warnings]

    def refused(self, h, v2_runtime=True):
        with self.assertRaises(self.steps.InstallError) as cm:
            self.steps.judge_host(h, v2_runtime)
        e = cm.exception
        self.assertIn(e.id, self.catalog)
        self.catalog[e.id].format(**e.params)
        return e.id, e.params

    def test_current_pc_builds_v3_without_warnings(self):
        self.assertEqual(self.judge(host()), ('v3', []))

    def test_processor_without_avx2_builds_v2(self):
        self.assertEqual(self.judge(host(cpu_level=2)), ('v2', ['warn.cpu_v2']))

    def test_processor_without_avx2_needs_the_v2_runtime(self):
        self.assertEqual(self.refused(host(cpu_level=2), v2_runtime=False)[0], 'check.cpu_no_avx2')

    def test_processor_below_v2_is_refused(self):
        self.assertEqual(self.refused(host(cpu_level=1))[0], 'check.cpu_too_old')

    def test_windows_before_10_is_refused_and_10_1507_accepted(self):
        for old in ((6, 1, 7601), (6, 3, 9600)):
            self.assertEqual(self.refused(host(windows=old)), ('check.windows_old', {'version': '.'.join(map(str, old))}))
        self.assertEqual(self.judge(host(windows=(10, 0, 10240)))[0], 'v3')

    def test_windows_on_arm_warns_and_uses_emulated_cpu_level(self):
        for level in (2, 3):
            with self.subTest(level=level):
                tag, warnings = self.judge(host(arch='arm64', cpu_level=level))
                self.assertEqual(tag, f'v{level}')
                self.assertIn('warn.arm64_emulated', warnings)
        self.assertEqual(self.refused(host(arch='arm64', cpu_level=1))[0], 'check.cpu_too_old')
        self.assertEqual(self.refused(host(arch='arm64', cpu_level=2), v2_runtime=False)[0], 'check.cpu_no_avx2')

    def test_no_loader_or_no_device(self):
        self.assertEqual(self.refused(host(loader=False, devices=[]))[0], 'check.vulkan_missing')
        self.assertEqual(self.refused(host(devices=[]))[0], 'check.vulkan_no_device')

    def test_vulkan_1_2_only_is_refused_as_too_old(self):
        h = host(devices=[gpu('GTX 760', api=(1, 2, 175), type_=2, usable=False, missing=['Vulkan 1.3'])])
        self.assertEqual(self.refused(h), ('check.vulkan_too_old', {'devices': 'GTX 760 (1.2)'}))

    def test_missing_requirements_are_named_per_gpu(self):
        h = host(devices=[gpu('Old iGPU', usable=False, missing=['VK_EXT_depth_clip_control', 'geometryShader'])])
        self.assertEqual(self.refused(h), ('check.vulkan_unusable',
                                           {'devices': 'Old iGPU: VK_EXT_depth_clip_control, geometryShader'}))

    def test_laptop_plays_on_the_usable_gpu(self):
        h = host(devices=[gpu('dGPU', type_=2, usable=False, missing=['geometryShader']), gpu('iGPU', host_import=False)])
        self.assertEqual(self.judge(h), ('v3', ['warn.no_host_import']))

    def test_discrete_gpu_is_the_one_judged_for_host_import(self):
        h = host(devices=[gpu('iGPU', host_import=False), gpu('dGPU', type_=2)])
        self.assertEqual(self.judge(h), ('v3', []))

    def test_software_renderer_warns(self):
        h = host(devices=[gpu('llvmpipe', type_=4)])
        self.assertEqual(self.judge(h), ('v3', ['warn.software_vulkan']))

    def test_the_compile_step_follows_the_level(self):
        """A processor without AVX2: the host check plans again with the compile key of that level, and the compile
        step links the v2 library; on others nothing changes."""
        with tempfile.TemporaryDirectory() as d:
            root = Path(d)
            (root / 'libxc2rt.a').write_text('v3')
            (root / 'libxc2rt-v2.a').write_text('v2')
            for level, tag, lib in ((3, 'v3', 'libxc2rt.a'), (2, 'v2', 'libxc2rt-v2.a')):
                with self.subTest(level=level):
                    layout = Layout(root=root, dev=True, release='1.0', python=root, tools=root / 'tools',
                                    recomp=root / 'recomp', llvm=root / 'llvm', deps=None, runtime=root / 'rt',
                                    runtime_lib=root / 'libxc2rt.a', ninja=root, xlate=root)
                    ctx = runner.Context(layout, root / 'dest', root / f'temp{level}', Reporter(out=io.StringIO()),
                                         SimpleNamespace(inputs={}))
                    compile_step = self.steps.Compile()
                    upstream = Fake('lift')
                    ctx.steps = [upstream, compile_step]
                    ctx.plan()
                    before = ctx.keys['compile']
                    run = mock.Mock(side_effect=[SimpleNamespace(returncode=0, stdout='', stderr=''),
                                                 SimpleNamespace(returncode=0, stdout=json.dumps(host(cpu_level=level)),
                                                                 stderr='')])
                    with mock.patch.object(self.steps.subprocess, 'run', run):
                        self.steps.Check().host(ctx)
                    self.assertEqual(ctx.keys['compile'] == before, level == 3)
                    self.assertEqual(self.steps.cpu_tag(ctx), tag)
                    self.assertEqual(self.steps.cpu_runtime_lib(layout, tag).name, lib)
                    with mock.patch.object(self.steps, 'run_tool', return_value=(1, root / 'log')) as tool, \
                            mock.patch.object(Layout, 'expected', lambda self, *a: root / 'expected.json'), \
                            self.assertRaises(self.steps.InstallError):
                        compile_step.run(ctx)
                    args = tool.call_args.args[3]
                    self.assertEqual(args[args.index('--cpu') + 1], tag)
                    self.assertEqual(Path(args[args.index('--runtime-lib') + 1]).name, lib)

    def test_older_host_check_output_is_judged_as_before(self):
        old = {'x86_64_v3': True, 'loader': True, 'instance': 0,
               'devices': [{'name': 'RX 6600', 'api': [1, 3, 260], 'type': 2}]}
        self.assertEqual(self.judge(old), ('v3', []))
        self.assertEqual(self.refused(dict(old, x86_64_v3=False))[0], 'check.cpu_too_old')


if __name__ == '__main__':
    unittest.main()
