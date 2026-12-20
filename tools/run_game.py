"""Run a build of the game on a copy of the user's profile with a backed-up save and scripted input.

The user's profile (build/profile) is never written: each run makes a unique temporary copy, swaps in the save
backup, and deletes the copy afterwards. The log records how many other xc2.exe and ninja.exe processes ran, because
timings taken next to them are not comparable. Linux uses a normal SDL window. After a hard kill, pass
--cleanup-stale on the next Linux run to retry removal of abandoned copies. Live runs retain their locks.

    python tools/run_game.py build/v143 --save <backup> --seconds 15 --tag idle --env XC2_TRACE=perf
    python tools/run_game.py build/v143 --save <backup> --script <input.txt> --seconds 18 --tag fight --quiet \
        --env XC2_TRACE=perf,sched

<backup> is a folder of build/save-backup; --script defaults to tools/input/load_save.txt (title screen to the first
save slot), and a recording made with XC2_INPUT_RECORD replays the same way.
"""
import argparse
import ctypes
import os
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time
from ctypes import wintypes
from pathlib import Path

if os.name == 'nt':
    import msvcrt
else:
    import fcntl

ROOT = Path(__file__).resolve().parent.parent
PROFILE = ROOT / 'build' / 'profile'
SAVES = ROOT / 'build' / 'save-backup'
SLOTS = ROOT / 'build' / 'run-slots'
GPU_LOCK = ROOT / 'build' / '.gpu-run.lock'
LOCK_OFFSET = 1 << 16   # Windows byte-range lock sits past the holder text, so other processes can still read it
MAX_RUNS = int(os.environ.get('XC2_MAX_RUNS', '3'))   # more parallel runs exhaust device memory (16 GB RX 9070)


def count(image):
    if os.name != 'nt':
        name = image.removesuffix('.exe').encode()
        total = 0
        for comm in Path('/proc').glob('[0-9]*/comm'):
            try:
                total += comm.read_bytes().rstrip() == name
            except OSError:   # process exited or cannot be inspected
                continue
        return total
    out = subprocess.run(['tasklist', '/FI', f'IMAGENAME eq {image}', '/NH'], capture_output=True, text=True).stdout
    return sum(line.lower().startswith(image) for line in out.splitlines())


def busy():
    return count('xc2.exe') + count('ninja.exe')


def keep_in_background(proc):
    """Push the game window behind the user's windows as soon as it appears, for builds older than
    XC2_BACKGROUND_WINDOW."""
    user32 = ctypes.windll.user32
    user32.GetWindowThreadProcessId.argtypes = (wintypes.HWND, ctypes.POINTER(wintypes.DWORD))
    user32.SetWindowPos.argtypes = (wintypes.HWND, wintypes.HWND, ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_int,
                                    wintypes.UINT)
    found = []
    enum_proc = ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)

    def match(hwnd, _):
        pid = wintypes.DWORD()
        user32.GetWindowThreadProcessId(hwnd, ctypes.byref(pid))
        if pid.value == proc.pid and user32.IsWindowVisible(hwnd):
            found.append(hwnd)
        return True

    callback = enum_proc(match)
    while proc.poll() is None and not found:
        user32.EnumWindows(callback, 0)
        time.sleep(0.05)
    for hwnd in found:
        user32.SetWindowPos(hwnd, 1, 0, 0, 0, 0, 0x0001 | 0x0002 | 0x0010)   # HWND_BOTTOM; NOSIZE | NOMOVE | NOACTIVATE


def take_slot():
    """Block until one of MAX_RUNS run slots is free and hold it (a locked file) until this process exits."""
    SLOTS.mkdir(parents=True, exist_ok=True)
    while True:
        for i in range(MAX_RUNS):
            f = open(SLOTS / f'slot{i}.lock', 'a+b')
            if try_lock(f, offset=0):
                return f
            f.close()
        time.sleep(5)


def try_lock(f, offset=LOCK_OFFSET):
    """Take an exclusive OS lock on the open file without blocking; False if another process holds it."""
    try:
        if os.name == 'nt':
            f.seek(offset)
            msvcrt.locking(f.fileno(), msvcrt.LK_NBLCK, 1)
        else:
            fcntl.flock(f.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
    except OSError:
        return False
    return True


def holder_of(path):
    try:
        return path.read_text(encoding='utf-8', errors='replace').strip() or 'unknown'
    except OSError:
        return 'unknown'


def take_gpu_lock(exe_dir, poll=2.0):
    """Block until this process holds the machine-wide measured-run lock (build/.gpu-run.lock) and return the open
    file. The OS drops the lock when the process exits or dies, so a stale file never blocks. The file text names the
    holder (pid and build path) for the waiters."""
    GPU_LOCK.parent.mkdir(parents=True, exist_ok=True)
    f = open(GPU_LOCK, 'a+b')
    waiting = False
    while not try_lock(f):
        if not waiting:
            print(f'run_game: --quiet waits for the GPU run lock held by {holder_of(GPU_LOCK)}', flush=True)
            waiting = True
        time.sleep(poll)
    f.seek(0)
    f.truncate()
    f.write(f'pid {os.getpid()}, build {exe_dir}'.encode())
    f.flush()
    return f


def release_gpu_lock(f):
    if f is None:
        return
    try:
        if os.name == 'nt':
            f.seek(LOCK_OFFSET)
            msvcrt.locking(f.fileno(), msvcrt.LK_UNLCK, 1)
        else:
            fcntl.flock(f.fileno(), fcntl.LOCK_UN)
    except OSError:
        pass
    f.close()


def profile_copy(dest, save):
    shutil.copytree(PROFILE, dest, dirs_exist_ok=True)
    if save:
        users = [d for d in (dest / 'save').iterdir() if d.is_dir()]
        if len(users) != 1:
            sys.exit(f'run_game: expected one save directory in {dest / "save"}, found {len(users)}')
        shutil.rmtree(users[0])
        shutil.copytree(SAVES / save, users[0])


def cleanup_profile(folder):
    # Only the disposable profile is recursive. Leave the marker in place if removal failed.
    try:
        profile = folder / 'profile'
        if profile.exists():
            shutil.rmtree(profile)
        (folder / '.xc2-run').unlink(missing_ok=True)
        folder.rmdir()
    except OSError as e:
        print(f'run_game: could not remove temporary run {folder}: {e}', file=sys.stderr)


def cleanup_stale(exe_dir):
    # Linux flock survives the runner's death while the game holds the inherited descriptor.
    for folder in exe_dir.glob('.xc2-run-*'):
        marker = folder / '.xc2-run'
        if folder.is_symlink() or marker.is_symlink() or not marker.is_file():
            continue
        try:
            with marker.open('rb') as owner:
                if owner.read(32) == b'xc2-run-v1' and try_lock(owner):
                    cleanup_profile(folder)
        except FileNotFoundError:   # another runner finished between listing and opening
            continue
        except OSError as e:
            print(f'run_game: cannot check {folder}: {e}', file=sys.stderr)


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument('exe_dir', type=Path, help='build directory holding xc2 or xc2.exe')
    ap.add_argument('--save', help='directory name under build/save-backup; default: the profile as it is')
    ap.add_argument('--script', type=Path, default=ROOT / 'tools' / 'input' / 'load_save.txt', help='XC2_INPUT_SCRIPT')
    ap.add_argument('--seconds', type=float, required=True,
                    help='game time to run: the run ends once the world clock (since the first present, including title and loading) passed '
                         'this many seconds (shot is taken of that frame)')
    ap.add_argument('--tag', default='run', help='names the profile copy and the log')
    ap.add_argument('--shot', type=Path, help='PNG of the last frame; turns async pipeline builds off (boot.c)')
    ap.add_argument('--log', type=Path, help='default: <exe dir>/logs/<tag>-<unique>.log')
    ap.add_argument('--env', action='append', default=[], metavar='KEY=VALUE', help='extra environment, repeatable')
    ap.add_argument('--quiet', action='store_true', help='wait until no other xc2.exe or ninja.exe runs (benchmarks)')
    ap.add_argument('--show', action='store_true', help='Windows only: skip background placement. Linux always opens a normal window.')
    if sys.platform == 'linux':
        ap.add_argument('--cleanup-stale', action='store_true', help='retry cleanup of abandoned Linux runs before launch')
    a = ap.parse_args()
    if Path(a.tag).name != a.tag or a.tag in ('', '.', '..'):
        ap.error('--tag must be a file name')

    exe_dir = a.exe_dir.resolve()
    if sys.platform == 'linux' and a.cleanup_stale:
        cleanup_stale(exe_dir)
    gpu = slot = folder = owner = proc = None
    launching = cancelled = False

    def interrupt(signum, frame):
        nonlocal cancelled
        # Wait for Popen to return its handle before unwinding so we can always reap the child.
        if launching:
            cancelled = True
        else:
            raise KeyboardInterrupt

    previous_int = signal.signal(signal.SIGINT, interrupt)
    previous = signal.signal(signal.SIGTERM, interrupt)
    try:
        gpu = take_gpu_lock(exe_dir) if a.quiet else None
        slot = take_slot()
        if a.quiet:
            while busy():
                time.sleep(10)
        folder = Path(tempfile.mkdtemp(dir=exe_dir, prefix='.xc2-run-'))
        owner = (folder / '.xc2-run').open('x+b')
        if not try_lock(owner):
            raise RuntimeError(f'cannot lock {folder}')
        owner.write(b'xc2-run-v1')
        owner.flush()
        prof = folder / 'profile'
        profile_copy(prof, a.save)
        if a.log:
            log = a.log.resolve()
            log.parent.mkdir(parents=True, exist_ok=True)
        else:
            logs = exe_dir / 'logs'
            logs.mkdir(exist_ok=True)
            fd, path = tempfile.mkstemp(dir=logs, prefix=a.tag + '-', suffix='.log')
            os.close(fd)
            log = Path(path)

        env = dict(os.environ, XC2_ASSUME_FOCUS='1', XC2_INPUT='none', XC2_INPUT_SCRIPT=str(a.script.resolve()))
        if os.name == 'nt' and not a.show:
            env['XC2_BACKGROUND_WINDOW'] = '1'
        for kv in a.env:
            k, _, v = kv.partition('=')
            env[k] = v
        executable = 'xc2.exe' if os.name == 'nt' else 'xc2'
        args = [str(exe_dir / executable), '--profile', str(prof), '--seconds', str(a.seconds)]
        if a.shot:
            args += ['--shot', str(a.shot.resolve())]
        with open(log, 'w', encoding='utf-8', errors='replace') as f:
            f.write(f'run_game: others running before: xc2.exe {count("xc2.exe")}, ninja.exe {count("ninja.exe")}\n')
            f.flush()
            start = time.time()
            inherited = () if os.name == 'nt' else tuple(x.fileno() for x in (slot, gpu, owner) if x)
            launching = True
            proc = subprocess.Popen(args, cwd=exe_dir, env=env, stdout=f, stderr=subprocess.STDOUT, pass_fds=inherited)
            launching = False
            if cancelled:
                raise KeyboardInterrupt
            if os.name == 'nt' and not a.show:
                threading.Thread(target=keep_in_background, args=(proc,), daemon=True).start()
            rc = proc.wait()
            f.write(f'run_game: rc={rc} wall={time.time() - start:.0f}s; others running after: '
                    f'xc2.exe {count("xc2.exe")}, ninja.exe {count("ninja.exe")}\n')
    finally:
        # A parent-only interrupt leaves the game alive. Reap it before releasing any resources.
        signal.signal(signal.SIGINT, signal.SIG_IGN)
        signal.signal(signal.SIGTERM, signal.SIG_IGN)
        try:
            if proc is not None and proc.poll() is None:
                proc.terminate()
                try:
                    proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait()
            if os.name == 'nt' and owner is not None:
                owner.close()
            if folder is not None:
                cleanup_profile(folder)
        finally:
            if owner is not None:
                owner.close()
            if slot is not None:
                slot.close()
            release_gpu_lock(gpu)
            signal.signal(signal.SIGINT, previous_int)
            signal.signal(signal.SIGTERM, previous)
    print(f'{log}: rc={rc}')
    sys.exit(rc)


if __name__ == '__main__':
    main()
