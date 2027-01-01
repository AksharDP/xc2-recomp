# Building from source

Windows 10 or later, an x86-64 CPU with AVX2, and a GPU meeting the Vulkan requirements below. Allow about
60 GB for the work folder. Extraction wants about 55 GB free while it runs and keeps about 35 GB afterwards.

Players who only want to play can use the [installer](installer.md) instead: it builds the game on their machine
without this toolchain.

## Toolchain

Versions are the ones the build was verified with; newer patch releases are fine.

| Tool | Version | Install | Used for |
|---|---|---|---|
| MSYS2 UCRT64 | clang/lld 23.1.3 | msys2.org installer to `C:\msys64`, packages below | compiling the generated C and the runtime |
| Visual Studio Build Tools | 2026, C++ workload, Windows SDK 10.0.26100 | winget `Microsoft.VisualStudio.BuildTools` with `--add Microsoft.VisualStudio.Workload.VCTools --includeRecommended` | the linker .NET NativeAOT calls |
| .NET SDK | 10.0 | winget `Microsoft.DotNet.SDK.10` | the shader translator (`xc2_xlate.exe`) |
| Vulkan SDK | 1.4.363 | winget `KhronosGroup.VulkanSDK` | validation layers, `vulkaninfo` |
| uv | 0.13 | standalone installer from astral.sh | the two Python environments |
| hactool | 1.4.0 @ `1d64a83` | `.venv\Scripts\python tools\build_hactool.py`, see below | NCA and update extraction |

MSYS2 packages, after `pacman -Syuu` (run it twice; the first pass updates the core and exits):

```sh
pacman -S --needed --noconfirm mingw-w64-ucrt-x86_64-{clang,lld,ninja,gcc,make,pkgconf,sdl3,opus,libvpx,zstd,vulkan-devel,\
vulkan-memory-allocator,vulkan-validation-layers,shaderc,glslang,spirv-tools} base-devel git unzip
```

`ffmpeg` from MSYS2 is a GPLv3 build and is never linked; the movies go through libvpx.

PATH:

- Add `C:\Program Files (x86)\Microsoft Visual Studio\Installer` to the user PATH: NativeAOT needs `vswhere.exe`, or
  the publish fails at the link step (MSB3073).
- Another `cmake` or `ninja` earlier on PATH (a 32-bit winlibs MinGW, for example) is picked up by accident. The build
  scripts call Ninja from `C:\msys64\ucrt64\bin` themselves; from a shell, put `C:\msys64\ucrt64\bin` first.

### hactool

`tools/build_hactool.py` fetches SciresM/hactool at `1d64a83` into `toolchain\src\hactool`, applies the two patches in
`tools/hactool/` and builds a static `toolchain\hactool\hactool.exe` with MSYS2 UCRT64 gcc (a few seconds):

- `portable.patch`: the parts of MacNativeGames' `build_hactool()` that run on Windows, the `MNG_TITLE_KEYS` variable and
  the two BKTR fixes in `nca.c` for the subsection table padding and the subsection layout of newer cumulative updates;
- `unicode.patch`: a manifest with `<activeCodePage>UTF-8</activeCodePage>`, so paths under a non-ASCII user profile
  reach it intact.

hactool reads `-k <prod.keys>`; MSYS2 shells set `HOME`, which hides its default key location, so pass `-k` there.

## Build

From the repository root, in PowerShell. Every step that depends on the game version takes it as `<ver>`: `v143` for
1.4.3 or `v121` for 1.2.1. The tools default to `v121` when `--version` is left out. Saves load on either version.

1. Python environments (once). `.venv` runs the lifter and the build; `.venv-py314` runs the extraction scripts, which
   need the stdlib `compression.zstd` of Python 3.14:

   ```powershell
   uv venv --python 3.12 .venv
   uv pip install --python .venv/Scripts/python.exe -r tools/requirements.txt
   uv venv --python 3.14 .venv-py314
   uv pip install --python .venv-py314/Scripts/python.exe -r tools/requirements-py314.txt
   ```

2. Copy `config.example.toml` to `config.local.toml` and set the paths to your base game, the update and your console's
   keys file. `config.local.toml` is ignored by git. The tools read the keys file themselves.

3. Extract and verify. This writes `build\extracted\v0` (1.0.0) and `build\extracted\<ver>` for each update in
   `updates`, identified by its hash; a hash mismatch stops the run:

   ```powershell
   .venv-py314\Scripts\python tools\extract.py
   ```

   The Japanese release (title 0100F3400332C000, `tools/xc2_titles.py`) takes `--region jp`: its expected files are
   `tools/data/expected-xc2-jp-*.json` and its folders `v0jp`, `v300jp` and `v301jp`, so it sits beside the American
   and European one. The repository holds the hashes of the base game and of both updates, so these extract like the
   American and European release. `--region jp --record <update version>` writes such hashes from your files instead
   of checking against them (base 1.0.0 and the update's ExeFS and merged RomFS; check them against a second dump
   before committing). It refuses while either expected file exists, so recording a new Japanese update means removing
   `expected-xc2-jp-1.0.0.json` first. The recorded base file has its own `_comment` and fields, so compare only its
   `exefs_sha256` with the committed one (`git diff`), then restore the committed file (`git restore`). Japan's 3.0.0 and 3.0.1 mains have
   the code and data of the American and European 3.0.1, so `v300jp` and `v301jp` take `recomp\patches-v301.txt` too
   (`PATCH_TABLES` in `tools/xc2_titles.py`; pass that file to `gen.py` below). An update without a table runs as the
   console does (30 fps, 1280x720).

4. Shader translator (no game files; again whenever `tools\xlate` or `tools\vendor` changes). This publishes
   `build\xlate\xc2_xlate.exe`:

   ```powershell
   .venv\Scripts\python tools\build_xlate.py
   ```

   `build_game.py` stops when that translator was built from other sources: a stale one fails nothing, it silently
   leaves out what the runtime asks of it. `--allow-stale-translator` builds anyway.

5. Lift the modules to C, then compile and link `build\<ver>\xc2.exe`:

   ```powershell
   .venv\Scripts\python recomp\gen.py --exefs build\extracted\<ver>\exefs --out generated\<ver> --patches recomp\patches-<ver>.txt
   .venv\Scripts\python tools\build_game.py --version <ver>
   ```

   XCX's `v121` and `v143` also need the RomFS half of their frame-rate patches, written between those two commands;
   XC2's `v301`, `v300jp` and `v301jp` have none, and the tool refuses them:

   ```powershell
   .venv-py314\Scripts\python tools\make_romfs_patches.py --version <ver>
   ```

   Lifting again into the same folder translates only the chunks whose inputs changed (`generated\<ver>\<module>\lift_cache.json`,
   keyed by the generator, the module and the patch sets that fall into a chunk); a change to one patch set takes a few
   seconds instead of a whole lift. `--no-cache` or `XC2_LIFT_CACHE=0` lifts everything. Lifter changes empty the cache by
   themselves. `tests\lift_cache_test.py` checks it; anything new that a chunk's text depends on has to go into
   `chunk_key` in `recomp\gen.py`. Edit patch sets in one generated and one build folder: a new `--gen` or `--out` folder
   compiles every chunk unless `--object-cache` names a folder with their objects.
   To try an edit of `recomp\patches-v301.txt` without any of that, start a build that has been linked once with
   `XC2_MODS_BUILD=always`: the game compiles only the functions whose sites changed and runs them in place of its own
   (`tools\mod_code.py`, about 1-3 s; the XC2_ setting and default of a new set come from the table too). A build that
   ships still needs the lift. `tests\mod_code_test.py` checks the tool.

   Lifting takes about 15 s, a clean compile about 200 s on 24 threads; later builds recompile only what changed.
   The generated C is linked with ThinLTO, so small lifted functions are inlined across files (a 6 % better 1 % low on
   the issue 112 route). The first link takes about 100 s and 1.7 GiB on 20 threads; `build\<ver>\lto-cache` keeps its
   results, so a relink after a runtime change takes a second. `--no-lto` links the old way, without that pass.
   Profile-guided optimization (opt-in) takes two more builds and a training run. It gave 6.6 % more mean fps and a 9 %
   better 1 % low on the play it was trained on, but about 2 % more mean fps on other play (see `use_pgo` in
   `tools/build_game.py`). It needs the profile runtime: on MSYS2, `pacman -S mingw-w64-ucrt-x86_64-compiler-rt`.
   ```
   python tools\build_game.py --out build\pgo-gen --pgo-generate
   python tools\run_game.py build\pgo-gen --script <route> --seconds <n> --env LLVM_PROFILE_FILE=<dir>\t-%p.profraw
   C:\msys64\ucrt64\bin\llvm-profdata.exe merge -o build\v301.profdata <dir>\*.profraw
   python tools\build_game.py --pgo-use build\v301.profdata
   ```
   Train on play that covers the scenes you care about (an `XC2_INPUT_RECORD` recording replays the same play); the
   instrumented game runs at about half speed. After the generated C changes, train again: functions the old profile
   does not know get no profile. A profile saved as `build\pgo\default.profdata` is used by every v301 build that
   names no other, so it stays on through rebuilds; `--no-pgo` builds without it.
   `--patches` builds in the frame-rate, resolution and other patch sets, switchable at run time. The link copies
   `SDL3.dll`, `libiconv-2.dll` and `libopus-0.dll` next to the exe.

6. Prepare the shaders (once per build folder and translator). It needs `refs\MacNativeGames` (`tools\fetch_refs.sh`)
   for the shared shader list:

   ```powershell
   .venv-py314\Scripts\python tools\prepare_shaders.py build\<ver> --version <ver>
   ```

   Without this step the first launch compiles shaders and pipelines during play and stutters until the caches fill.
   The AMD driver keeps its pipeline cache per exe path and holds a limited amount: preparing another build folder can
   evict this one's. `xc2.exe --warm-shaders` rebuilds it from the shader cache.

7. Run. The game keeps running behind other windows; `XC2_ASSUME_FOCUS=0` passes focus loss to it as on the Switch.

   ```powershell
   build\<ver>\xc2.exe
   ```

Settings live in `xc2.ini` next to `xc2.exe` ([xc2.ini.example](../xc2.ini.example) lists them). Saves go to
`build\profile` for `v121` and `build\profile-<ver>` for other versions (`build_game.py --profile` changes it).

### Portable folder

`.venv\Scripts\python tools\package_build.py --version <ver>` writes `build\<ver>-portable`, which runs on another of
your machines without MSYS2, Python or .NET. `romfs.bin` stays out unless you pass `--with-romfs`; otherwise put it in
`romfs\` next to the exe or point `XC2_ROMFS` at its folder. Run `xc2.exe --prepare-shaders` once in the copied
folder. The folder holds code and data derived from your game: for your own machines only.

The portable packager includes firmware fonts and RomFS patches when present; neither is required for XC2's
American/European build in any of its languages, Korean included; whether Chinese text on the Japanese release asks
for the shared fonts is unchecked. Optional FSR DLLs
found beside the source executable are included. The folder keeps its own profile; existing saves are not copied.

## Linux

The runtime builds and runs on x86-64 Linux with a window, input and menu on SDL3 (`*_sdl.c`) in place of the Win32
files (`*_win.c`); `runtime/platform/linux.c` implements `platform.h`. Status: the selftest and the probes pass; 1.2.1
plays at 60 fps on RADV (RX 7800 XT) and NVIDIA (RTX 3060); 1.4.3 builds, probes and plays on RADV (RX 6600, and the
Vega 7 of a Ryzen 5 4600G at about 34 fps). Long play sessions and the Steam Deck itself are not verified yet.

Requirements:

- Linux 6.7 or later: the write watch uses userfaultfd write protection with `PAGEMAP_SCAN`. SteamOS 3.8 qualifies.
- A Vulkan 1.3 driver, or Vulkan 1.2 with `VK_KHR_dynamic_rendering`, `VK_KHR_synchronization2`,
  `VK_EXT_extended_dynamic_state` and `VK_EXT_extended_dynamic_state2` and their feature bits.
  Both paths also need `VK_KHR_swapchain`, `VK_KHR_push_descriptor`, `VK_EXT_depth_clip_control`
  and the features in `runtime/vk_require.h`, including subgroup ballot, shuffle and vote operations
  declared by the current translator. Setup and runtime require subgroup support in fragment and compute
  shaders. Vertex and geometry support is optional: without it, the runtime refuses a vertex or geometry
  shader that uses subgroup operations and skips its draws. `VK_EXT_external_memory_host` is optional; without it,
  CPU-visible pools use shadow storage. The unresolved write-back race in issue #115 still applies.
- Packages on Arch:

  ```sh
  pacman -S --needed clang lld ninja make sdl3 opus libvpx zstd vulkan-headers vulkan-icd-loader \
      vulkan-validation-layers shaderc glslang spirv-tools dotnet-sdk uv git
  ```

  Vulkan Memory Allocator is a single header (AUR `vulkan-memory-allocator`). Without it, `build_game.py` fetches the
  version the Windows release pins (3.4.0) into `toolchain/vma/` on first use and checks its hash.

The steps are the Windows ones with POSIX paths: `.venv/bin/python` in place of `.venv\Scripts\python`, and `xc2` in
place of `xc2.exe`. `build_game.py` takes clang, lld and Ninja from PATH (or the ones in `<dir>/bin` with
`--toolchain <dir>`) and links against the system libraries, with `libstdc++` static and an `$ORIGIN` rpath;
`build_hactool.py` builds `hactool` with make. `tools/prepare_shaders.py` reads the shader list from
`refs/MacNativeGames` at `origin/HEAD`, which must be the pinned commit with its history (the list format changed later).

`--make-runtime-lib` checks that an archiver runs successfully with `--version` before compiling (a five-second
timeout bounds each check). It prefers `llvm-ar`. If LLVM is missing or cannot run, it tries GNU `ar` from
MSYS2 UCRT64 on Windows or PATH on Linux. The runtime library contains native objects; generated ThinLTO
objects are linked separately. With an explicit `--toolchain`, install `llvm-ar` in that toolchain's `bin/`;
the build does not substitute a host archiver. Executable builds and `--compile-only` do not require an archiver.

Memory: on Windows the GPU imports guest memory and `GetWriteWatch` tracks the CPU's writes to it. On Linux,
re-protecting imported memory invalidates the driver's userptr buffer on every submit (about 1.3 ms per 16 MiB on
amdgpu), and importing pins the pages, which drops their write protection. Each CPU-visible pool therefore gets a
host-visible copy (shadow storage, `runtime/vk_memory.c`): the pages the CPU wrote go in before each submit, and the GPU's
writes come back at its fence. In play that costs about 0.2 ms a frame and doubles the memory of those pools (about
1.1 GB). A discrete NVIDIA GPU skips the copy by default (the cost measured was amdgpu's) and imports as on Windows
instead (a pool whose import fails falls back to a shadow instead of having no GPU buffer); `XC2_SHADOW=1` turns it on there too, and `XC2_SHADOW=1` turns it on under Windows. The Steam Deck's RADV has `VK_EXT_external_memory_host` as
well: the shadow copies are chosen for the measured cost above, not for a missing extension.

The Deck's GPU (Van Gogh) has no native ASTC, so its textures go through the compute decoder (`runtime/vk_astc.c`,
`XC2_ASTC`) as on desktop AMD GPUs without it; frame times measured there include it.

## Checks

Before a commit:

- `python tools/check_content.py --staged`: nothing game-derived is staged. CI runs the same check;
  `git config core.hooksPath .githooks` runs it before each local commit and refuses pushes to `master` or `main`.
- `build\<ver>\xc2.exe --selftest`: layout, dispatch table and host-function registry, without game files.

`python tests/vk_dispatch_test.py` checks all 19 renderer entry points against a fake driver, including each
missing-function failure in both core and extension modes. It also compiles the actual command recorder and checks
that neither its direct calls nor its replay imports bypass the dispatch table. It runs on x86-64 Windows and Linux
with Clang, `nm`, Vulkan and VMA headers; `CC`, `VULKAN_INCLUDE_DIR` and `VMA_INCLUDE_DIR` can select those tools and
headers. Missing dependencies skip locally and fail when `XC2_TEST_REQUIRE_DEPS=1`, as in the focused CI job.
Neither test needs a GPU or game files. The loader publishes a table only when every entry point resolves.

`XC2_VK_KHR_DISPATCH=1` exercises KHR dynamic-rendering/synchronization2 and EXT dynamic-state entry points on a
Vulkan 1.3 device. It requires and enables `VK_KHR_dynamic_rendering`, `VK_KHR_synchronization2`,
`VK_EXT_extended_dynamic_state` and `VK_EXT_extended_dynamic_state2`, including both dynamic-state feature bits.
This includes final driver calls made by the command recorder. `XC2_VK_API=1.2` additionally caps the requested instance and effective device API at 1.2: feature
queries, VMA, the menu and command dispatch then use the extension path. Subgroup pinning is disabled
on this path, and translated shaders use the GPU's natural subgroup size. This diagnostic cap on a
modern GPU does not prove compatibility with a physical Vulkan 1.2-only driver.

CPU checks also cover loader versions, every required extension/feature, the actual device-creation
chain, negotiated VMA version and rejection before device creation when the 1.2 path is incomplete:
`python tests/vk_require_test.py`, `python tests/vk_device_test.py` and
`python tests/vk_image_require_test.py`.

Native evidence (November 28, 2026): Windows 11, RTX 5060 Ti, driver 621.24. Four runs of 30 seconds
from first present completed: core 1.3, forced 1.2 with recording, forced 1.2 direct commands with
host import hidden, and forced 1.2 across all seven settings tabs. The opening runs reached the
King Crustip tutorial; they were not long combat tests. Each used a copied profile, with the
original unchanged. The build compiled 130 runtime/SDK objects and reused 108 unchanged lifted
objects from the retained 3.0.1 renderer fixture. All 9,378 SPIR-V files in the retained shader
cache passed `spirv-val --target-env vulkan1.2`; that cache is not proof that every game shader
was exercised. The desktop had no Khronos validation layer, so its zero validation counter
does not establish layer-clean execution. Physical 1.2-only hardware, resize/present-mode changes,
all FSR providers and long gameplay remain unverified. The shadow write-back race in #115 is
unresolved. These results do not establish compatibility with every Windows PC.

A subsequent test loaded portable Khronos validation layer 1.4.363 into the exact published runtime
head for both core 1.3 and forced 1.2. Both reported float samplers bound to `VK_FORMAT_R8_UINT`
(`VUID-vkCmdDrawIndexed-format-07753`), ten messages before the layer's duplicate limit. Both
produced their final screenshot but stalled during process exit with one thread remaining; each
needed explicit cleanup. The 1.2 case's raw exit code after cleanup is not a successful natural
exit. Original profile hashes remained unchanged. These common failures mean neither path has
passed layer-enabled validation; the initial four successful runs above used no validation layer.

The lifter (`recomp/`) and the CPU headers (`runtime/cpu.h`, `runtime/simd.h`) are checked against Unicorn. Every lifter
change passes these, all run with `.venv`:

| Test | Checks | Game files |
|---|---|---|
| `tests\diff\lift.py` | instructions sampled from the extracted modules; `--coverage` lists every word the lifter rejects or traps | yes |
| `tests\diff\simd.py` | the whole FP/SIMD encoding space | no |
| `tests\diff\atomic.py` | exclusive load/store sequences and ARMv8.1 atomics | no |
| `tests\diff\func.py` | whole functions as the generator emits them, loops, jump tables and calls included (calls go to a stub that checks the registers at the call) | yes |
| `tests\flags_check.py` | the function-local flag helpers of `runtime\cpu.h` against its packed ones | no |
| `tests\excl_mt.py` | the exclusive monitor helpers under contention, on several threads; the ABA cases print "known", as the compare-and-swap monitor misses them | no |
| `tests\ui_text_test.py` | the catalog of the settings menu and the overlay: English for every id, the same printf conversions in every language; lists the texts without a Chinese translation (CI runs it) | no |
| `tests\prompts_text_test.py` | the stick click lines `tools\xc2_prompts.py` moves to the click's icon, on a made-up message table | no |
| `tests\jumptables_check.py` | `recomp/jumptables.py` against a Unicorn oracle; must report 0 disagreements, on 1.4.3 too | yes |
| `tests\pulse_loop_check.py` | the actual additive UI controller, decoder and sampler against synthetic analytic animation profiles; loop/restart/context checks | yes |

`tests\pulse_loop_check.py --exefs build\extracted\v301\exefs` uses the player's Western 3.0.1 modules and
Unicorn, not recorded game assets. It checks 30 fps, 120 fps and uneven steps, including cumulative position and
rotation, clamped alpha, inactive components, restart state and shared callback context. The generator also validates
the patch expansions. Generated C and results stay under `build/pulse-loop-check/`; CI does not run this game-dependent
check. It does not by itself establish the cause of a particular in-game UI report.

CI's Python tests (`.github/workflows/python-tests.yml`) run the installer, generator and mod tool tests that need no
game files, compiler or window, on the Python and packages of the setup (`tools/requirements-installer.txt`).

`--cflags=-march=x86-64-v2` runs `lift.py`, `simd.py`, `atomic.py` and `func.py` on the code a `--cpu v2` build gets, with
the software fused multiply-add of `runtime\fma.c`; a change to that file or to the FP lowering passes both levels.

`lift.py`, `simd.py` and `func.py` split their cases into chunks over `--jobs` worker processes (default: every logical
processor). Each chunk seeds its own generator from `--seed`, so a run gives the same cases with any number of jobs. The
tests with game files read `build\extracted\v301\exefs` when it exists, else `v121`; `--exefs` picks another. Without
MSYS2 or `CC`, tests use the clang of `toolchain\llvm-mingw-*`.

Runtime probes, each a mode of `xc2.exe` (the list is at the top of `runtime/main.c`): `--probe-kernel`,
`--probe-vkexec`, `--probe-nvn-tex` and `--probe-shader` cover most runtime changes. `--probe-vkexec` and
`--probe-shader` read XC2's shader census, so run the census below with `--version v301` once first. `--probe-vkexec` has a
feedback part: a draw that samples the target it writes must match a reference draw texel for texel. With
`XC2_VK_VALIDATION=sync` the layer also checks synchronization (its `VkLayer_khronos_validation.json` must be found through
`VK_LAYER_PATH`, which names the directory that holds it). `--probe-fsr` runs
AMD's upscaler alone (1280x720 to 1920x1080, two flat frames, the result checked), needs no game files, and prints the
version that ran: the one the FSR libraries next to `xc2.exe` pick (see below), or the built-in FSR 3.1.4 without them or
with `XC2_FSR_BUILTIN=1`. The built-in effects come from AMD's FidelityFX SDK 1.1.4: the first runtime build fetches
the folders it needs with git, applies `tools\ffx_sdk.patch` and compiles the shaders with glslangValidator
(`tools\ffx_sdk.py`, into `toolchain\`).

`--probe-draw-stats` checks omitted-draw accounting without game data or Vulkan device commands. The run summary's
`draws skipped` counts nonempty replay draw commands that record no Vulkan draw because of the replay: missing
shaders, pending pipelines and unsupported inputs. `culled` counts the ones the game asked to leave out (render
disabled or a failed render condition, an empty scissor) and the ones `XC2_ONLY_PROG` leaves out, so a rise in
`draws skipped` points at the replay. Empty direct draws and dispatches are in neither. An indirect draw is counted as recorded even if its GPU-side count is zero. This measures
replay command omission, not fragment coverage, GPU-side culling, or rendering correctness.

AMD's FSR libraries: `tools\build_game.py` copies what it finds next to `xc2.exe` for a developer build, from
`build\ffx-sdk-2.4.0\Kits\FidelityFX\signedbin\` or `build\ffx-dlls\`: `amd_fidelityfx_loader_vk.dll`,
`amd_fidelityfx_upscaler_vk.dll`, `amd_fidelityfx_framegeneration_vk.dll`. `tools\make_release.py` downloads the same
tagged files and pins their sha256. Without them the game uses its built-in FSR 3.1 and has no FSR 4.

Shaders: `.venv-py314\Scripts\python tools\shader_census.py --version <ver> --translate` extracts every Maxwell shader
to `build\<ver>\shaders\` and runs it through the translator and `spirv-val`; failure groups go to `failures.txt`.
For XC2 (`v301`) the census reads the shader archives in `bf2.ard`: the engine's `.wishp` libraries by default,
models and effects too with `--all`.
`tools\xlate_smoke.py` checks the translator alone, without game files.

### Timing runtime functions without the game

With `XC2_CALLCAP=<folder>` the game records, for each frame over `XC2_CALLCAP_MS` (default 10) ms, the calls that
frame made to `inflate_fast` (the host zlib loop), `nvn_deswizzle`, the write-watch query of the mirror capture and
`mem_copy_par`: each call's inputs, its time and its result (or a hash of it), one `.ccap` file per frame
(`runtime/callcap.h` has the format). It stops after `XC2_CALLCAP_FILES` (default 300) files; a frame holds at most
`XC2_CALLCAP_MB` (default 256) MiB. Capturing copies and hashes every input, so frames run slower while it is on, and
the files hold game data: keep them under `build/`.

`python tools\callbench.py <folder>` compiles `tests\callbench\callbench.c` with this checkout's runtime code and replays
every call: the time per frame there, the time the game measured, and how many results differ from the game's (any is
a failure, exit 1). `--runtime <dir or git rev>` builds from another runtime; `--base <rev> --cand <rev>` runs both in
alternate rounds and compares the median per kind, so a change to one of these functions is judged on the game's own
data in seconds. Copies are replayed on cold buffers of the captured size and alignment (the bytes are not recorded),
and write-watch queries on a region of the captured size with the same pages written.

### Debug console

`XC2_DEBUG_CONSOLE=<folder>` (or `debug_console = <folder>` under `[diagnostics]` in `xc2.ini`) lets a test run take commands while the
game runs: at most every 200 ms a present runs the lines of `<folder>/cmd.txt`, appends their output to
`<folder>/out.txt` and deletes the command file. `python tools\debug_console.py <folder> "near 200" ...` writes the
file, waits and prints the answer. It is meant for reaching a place quickly in a reproduction, for example an enemy
a bug report names:

```
> near 300
  player -4.71 14.11 -183.81
  slot  406 <enemy name>             Lv  91  en020401     arrange  659   127.3 away  pos -111.08 3.94 -253.08
> tpto 406 10
  to -101.08 5.94 -253.08
```

| Command | What it does |
|---|---|
| `near [R]` | enemies within R (default 300) of the player, nearest first: object slot, name, level, model, `CHR_EnArrange` row, distance, position |
| `objs` | every object with a position: slot, handle, model name, position |
| `tp X Y Z`, `tpto SLOT [D]` | moves the player (the party follows) to a position, or D (default 8) units beside an object |
| `hold MS BUTTONS` | holds buttons (the names of `XC2_INPUT_SCRIPT`, [controls.md](controls.md)), `LSTICK x y`, `RSTICK x y` for MS milliseconds |
| `shot` | saves the next present at full size as `<folder>/fNNNNN.png` |
| `bdat TABLE ID`, `bdat TABLE FIELD = VALUE` | a row of a game data table loaded in memory, or the rows whose field has a value |
| `bchars` | the battle manager's characters |
| `peek A N`, `pokef A F ...`, `poke64 A V` | reads or writes guest memory (addresses in hex) |
| `findf X Z TOL`, `findq V`, `findp A BACK`, `finds TEXT` | searches the guest heap for a position, a word, pointers into an object, text |
| `gcall OFF [A0 [A1]]` | calls `main+OFF` on a game thread and prints its result |

The commands from `near` to `gcall` know the structures of XC2 3.0.1's main module; on any other build the console
logs that and answers only the memory commands. Moving the player into the air or over a cliff makes the game warp
the party back. Writes are not checked: a wrong address or value can crash the game. The output holds game text, so
keep the folder under `build/`.

## Reverse engineering (optional)

- Ghidra 12.1.2 with Adubbz's Ghidra-Switch-Loader in `toolchain\ghidra\` (JDK 21) opens the game modules (NSO).
- `tools\fetch_refs.sh` clones the upstream projects this port builds on into `refs\`, read-only.
