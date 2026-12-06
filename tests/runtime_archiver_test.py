"""Check runtime archive tool selection and a native compile/archive/link round trip, without game inputs."""
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tools'))
import build_game

BUILD = Path(__file__).resolve().parents[1] / 'build' / 'archiver-tests'


def temporary_build(**kwargs):
    BUILD.mkdir(parents=True, exist_ok=True)
    return tempfile.TemporaryDirectory(dir=BUILD, **kwargs)


class RuntimeArchiverTest(unittest.TestCase):
    def test_other_build_modes_do_not_require_archiver(self):
        class BeforeCompile(Exception):
            pass
        for arguments in ([], ['--make-runtime-lib', '--compile-only']):
            with self.subTest(arguments=arguments), \
                    patch.multiple(build_game, CLANG=Path(sys.executable), NINJA=Path(sys.executable)), \
                    patch.object(sys, 'argv', ['build_game.py', '--no-pgo', *arguments]), \
                    patch.object(build_game, 'runtime_archiver') as select, \
                    patch.object(build_game, 'use_cpu', side_effect=BeforeCompile):
                with self.assertRaises(BeforeCompile):
                    build_game.main()
                select.assert_not_called()

    def test_llvm_is_preferred_and_gnu_is_fallback(self):
        for windows in (False, True):
            with self.subTest(windows=windows), temporary_build() as tmp:
                directory = Path(tmp)
                llvm = directory / 'llvm-ar'
                gnu = directory / ('ar.exe' if windows else 'ar')
                gnu.touch()
                with patch.multiple(build_game, WIN=windows, UCRT=directory, AR=llvm, TOOLCHAIN_BIN=None), \
                        patch.object(build_game, 'on_path', return_value=gnu), \
                        patch.object(build_game.subprocess, 'run') as probe:
                    self.assertEqual(build_game.runtime_archiver(), gnu)
                    llvm.touch()
                    self.assertEqual(build_game.runtime_archiver(), llvm)
                    probe.assert_called_with([str(llvm), '--version'], check=True, capture_output=True, timeout=5)

    def test_explicit_toolchain_does_not_use_host_archiver(self):
        with temporary_build() as tmp:
            directory = Path(tmp)
            host = directory / 'ar'
            host.touch()
            llvm = directory / 'toolchain' / 'llvm-ar'
            with patch.multiple(build_game, AR=llvm, TOOLCHAIN_BIN=llvm.parent), \
                    patch.object(build_game, 'on_path', return_value=host), \
                    patch.object(build_game.subprocess, 'run'):
                with self.assertRaisesRegex(SystemExit, 'install llvm-ar in the selected toolchain'):
                    build_game.runtime_archiver()
                llvm.parent.mkdir()
                llvm.touch()
                self.assertEqual(build_game.runtime_archiver(), llvm)

    def test_missing_archiver_stops_before_dependency_or_compile_work(self):
        with temporary_build() as tmp:
            directory = Path(tmp)
            with patch.multiple(build_game, AR=directory/'missing-llvm-ar', UCRT=directory,
                                TOOLCHAIN_BIN=None, CLANG=Path(sys.executable), NINJA=Path(sys.executable)), \
                    patch.object(build_game, 'on_path', return_value=directory/'missing-ar'), \
                    patch.object(sys, 'argv', ['build_game.py', '--make-runtime-lib', '--no-pgo']), \
                    patch.object(build_game, 'ninja_file') as ninja, \
                    patch.object(build_game, 'run_measured') as run:
                with self.assertRaisesRegex(SystemExit, 'runtime archiver not found'):
                    build_game.main()
                ninja.assert_not_called()
                run.assert_not_called()

    def test_unrunnable_llvm_falls_back_but_explicit_toolchain_does_not(self):
        errors = (PermissionError('not executable'), OSError('invalid executable'),
                  subprocess.CalledProcessError(1, 'llvm-ar'), subprocess.TimeoutExpired('llvm-ar', 5))
        with temporary_build() as tmp:
            directory = Path(tmp)
            llvm, gnu = directory/'llvm-ar', directory/('ar.exe' if build_game.WIN else 'ar')
            llvm.touch()
            gnu.touch()
            for error in errors:
                for explicit in (False, True):
                    with self.subTest(error=type(error).__name__, explicit=explicit), \
                            patch.multiple(build_game, AR=llvm, UCRT=directory,
                                           TOOLCHAIN_BIN=directory if explicit else None), \
                            patch.object(build_game, 'on_path', return_value=gnu), \
                            patch.object(build_game.subprocess, 'run', side_effect=[error, None]) as probe:
                        if explicit:
                            with self.assertRaisesRegex(SystemExit, 'not runnable'):
                                build_game.runtime_archiver()
                            self.assertEqual(probe.call_count, 1)
                        else:
                            self.assertEqual(build_game.runtime_archiver(), gnu)
                            self.assertEqual(probe.call_count, 2)

    def test_unrunnable_archivers_stop_before_compiling(self):
        with temporary_build() as tmp:
            directory = Path(tmp)
            llvm = directory/'llvm-ar'
            llvm.touch()
            with patch.multiple(build_game, AR=llvm, UCRT=directory, TOOLCHAIN_BIN=None,
                                CLANG=Path(sys.executable), NINJA=Path(sys.executable)), \
                    patch.object(build_game, 'on_path', return_value=directory/'missing-ar'), \
                    patch.object(build_game.subprocess, 'run', side_effect=PermissionError('not executable')), \
                    patch.object(sys, 'argv', ['build_game.py', '--make-runtime-lib', '--no-pgo']), \
                    patch.object(build_game, 'ninja_file') as ninja, \
                    patch.object(build_game, 'run_measured') as compile_work:
                with self.assertRaisesRegex(SystemExit, 'not runnable'):
                    build_game.main()
                ninja.assert_not_called()
                compile_work.assert_not_called()

    def test_native_resolver_error_is_not_silently_skipped(self):
        with patch.multiple(build_game, CLANG=Path(sys.executable), AR=Path(sys.executable)), \
                patch.object(build_game, 'runtime_archiver', side_effect=SystemExit('unexpected resolver failure')):
            with self.assertRaisesRegex(SystemExit, 'unexpected resolver failure'):
                self.test_native_archive_links_and_runs()

    def test_native_archive_links_and_runs(self):
        clang = build_game.CLANG
        if not clang.is_file():
            self.skipTest('native clang is not installed')
        candidates = [build_game.AR]
        if not build_game.TOOLCHAIN_BIN:
            candidates.append(build_game.UCRT/'ar.exe' if build_game.WIN else build_game.on_path('ar'))
        if not any(path.is_file() for path in candidates):
            self.skipTest('native archiver is not installed')
        archiver = build_game.runtime_archiver()
        with temporary_build(prefix='xc2 archive ') as tmp:
            directory = Path(tmp)
            (directory/'member.c').write_text('int runtime_value(void) { return 37; }\n')
            (directory/'main.c').write_text('int runtime_value(void); int main(void) { return runtime_value() != 37; }\n')
            obj = directory/'member.o'
            lib = directory/'runtime.a'
            exe = directory/('check.exe' if build_game.WIN else 'check')
            env = dict(build_game.os.environ)
            env['PATH'] = str(clang.parent) + build_game.os.pathsep + env.get('PATH', '')
            def run(args):
                return subprocess.run([str(x) for x in args], env=env, check=True,
                                      capture_output=True, text=True, timeout=30)
            run([clang, '-march=x86-64', '-c', directory/'member.c', '-o', obj])
            run([archiver, 'rcs', lib, obj])
            self.assertIn('member.o', run([archiver, 't', lib]).stdout)
            run([clang, directory/'main.c', lib, '-o', exe])
            run([exe])


if __name__ == '__main__':
    unittest.main()
