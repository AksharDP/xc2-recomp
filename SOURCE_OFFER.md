# LGPL-2.1 and Corresponding Source Offer

XC2 Recomp's own code is MIT-licensed (`LICENSE`). Certain binary releases and
developer builds incorporate or link against components under the GNU Lesser
General Public License v2.1 (LGPL-2.1) or later.

## Written Offer for Corresponding Source Code

For any binary release of XC2 Recomp that includes or statically links LGPL-2.1
or GPL-3.0-with-exception components, the distributor of that release offers to
provide, upon request, for at least **three (3) years** from the date of
distribution, a complete machine-readable copy of the corresponding source code
for those components (and, where required by LGPL-2.1 §6, object files or build
scripts sufficient to relink a modified version of the library), for a charge no
more than the cost of physically performing source distribution.

To request corresponding source for an official release, open a request on the
release repository's issue tracker (or contact the specific distributor who
provided the binary to you):

- Upstream repository: https://github.com/AksharDP/xc2-recomp

> [!NOTE]
> Anyone who builds and redistributes their own binaries of XC2 Recomp is
> independently responsible for fulfilling this LGPL-2.1 source offer for the
> binaries they distribute.

## Pinned Component Sources

| Component | License | Where Used | Pinned Upstream Source |
|---|---|---|---|
| `libfuse` `3.15.0` (statically linked inside `AppImage/type2-runtime` `20251108`) | LGPL-2.1 | Linux AppImage header (`tools/make_release_linux.py`) | https://github.com/libfuse/libfuse/releases/tag/fuse-3.15.0, with the patch and build scripts of https://github.com/AppImage/type2-runtime/releases/tag/20251108 (`patches/libfuse/`, `scripts/`); license text in `licenses/libfuse-LGPL2.txt` |
| `glibc` `2.31` (`libc_nonshared.a`, `crt*.o`, headers, link stubs) | LGPL-2.1+ | Linux release sysroot (`llvm/sysroot/`) | Steam Runtime 3 "sniper" SDK snapshot `3.0.20261021.266025`: https://repo.steampowered.com/steamrt-images-sniper/snapshots/3.0.20261021.266025/ (Debian `copyright` in `licenses/glibc-copyright.txt`) |
| `libgcc` / `libstdc++` (GCC 10 in Linux release; GCC 16.2.0 in MSYS2 source builds) | GPL-3.0 with GCC Runtime Library Exception | Linux release sysroot and MSYS2 developer builds | Steam Runtime 3 "sniper" SDK snapshot `3.0.20261021.266025` / MSYS2 UCRT64 (`licenses/libstdc++-copyright.txt`) |
| `libiconv` `1.19` (`libiconv-2.dll`, unmodified) | LGPL-2.1+ | **Developer builds only** (`MSYS2 mingw-w64-ucrt-x86_64-sdl3` imports it). The Windows installer release ships the upstream `SDL3-3.4.18-win32-x64.zip`, which does **not** import `libiconv-2.dll`. | https://repo.msys2.org/mingw/ucrt64/ and https://www.gnu.org/software/libiconv/ |

## Additional Build-Time / Bundled License Notes

- **Python / OpenSSL:** CPython 3.14.9 (Windows embeddable) and
  `python-build-standalone` `20261026` (Linux) include OpenSSL (Apache-2.0),
  libffi, SQLite, zlib, and Tcl/Tk 9.0.4. Full sources are available from
  https://www.python.org/downloads/release/python-3149/ and
  https://github.com/astral-sh/python-build-standalone/releases/tag/20261026.
- **PyPI wheels in installer releases:** Releases bundle only `numpy==2.5.4`
  (BSD-3-Clause; includes OpenBLAS, BSD-3-Clause) and `lz4==4.4.5`
  (BSD-3-Clause). `cryptography`, `cffi`, and `pycparser` are no longer bundled.
- **Original icon:** `runtime/xc2.ico` is generated deterministically from
  `tools/make_icon.py` (original cyan X mark, no game artwork).
- **AMD FidelityFX:** Releases compile only the MIT-licensed FidelityFX SDK
  1.1.4 source (`tools/ffx_sdk.py`); optional prebuilt signed AMD DLLs
  (`amd_fidelityfx_*.dll`) are no longer downloaded or redistributed.
