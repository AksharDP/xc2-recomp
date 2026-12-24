# Architecture

How the Switch build of *Xenoblade Chronicles X: Definitive Edition* becomes a native Windows x86-64 program. The upstream projects it builds on are listed under Credits in the [README](../README.md).

## Starting points

Two MIT projects cover different halves of the problem:

| | LAS Recomp | MacNativeGames |
|---|---|---|
| Game | *Link's Awakening* | *Xenoblade Chronicles X: Definitive Edition* 1.0.0 + 2.0.0 |
| CPU | ARM64 lifted to C, runs on x86-64 | Original ARM64 code runs directly on Apple silicon |
| OS boundary | IPC services and SVCs | ~163 `nn::*` SDK functions replaced by symbol, 38 SVCs |
| Graphics | Own NVN layer on Vulkan, own Maxwell translator | NVN front end + Metal 4 back end, Ryujinx translator |
| Useful to us | Lifter, NEON-to-C lowering, Windows memory layer, tests | Everything XCX-specific: host behaviour, NVN front end, version tables, patches, shader list |

MacNativeGames cannot run on x86-64 as is: its CPU path executes ARM64 code natively. LAS Recomp's host only covers what *Link's Awakening* calls. The port takes the CPU half from LAS Recomp and the game half from MacNativeGames, and writes the parts neither has: a lifter that scales to XCX, and a Vulkan back end for the NVN front end.

## Pipeline

### 1. Input

- Base 1.0.0 (`0100E95004038000`) and update 3.0.1 (`0100E95004038800`), NSP or XCI, add-on content (`0100E950040390NN`), plus the keys of the user's console.
- ExeFS and RomFS extraction: MacNativeGames' Python extractor (Python 3.14 for `compression.zstd`, `.venv-py314`).
- Update merging: `tools/xc2_merge_romfs.py` walks the update's BKTR indirect and AES-CTR-EX tables and writes the patched RomFS straight from both game files.
- Verification: MacNativeGames' `expected-v*.json` hashes of ExeFS, RomFS and fonts.
- Primary version: 1.4.3, the last update; performance work targets it. It replaced all three modules of the earlier updates (new SDK 20.5.22, RELR relocations, audio renderer REV15) and builds with `--version v143`, `recomp/patches-v143.txt`. 1.2.1 is a second target on the same build path; 1.0.0, 1.1.2 and 1.2.1 share `sdk`, `subsdk0` and `rtld` byte for byte, so only `main` differs among them. Saves load on either.
- Windows driver: `tools/extract.py` runs the vendored extractors (`tools/vendor/macnativegames/`) and identifies the update by the SHA-256 of its `main`. The merge needs no temporary copy of either Program NCA.

### 2. CPU: lift ARM64 to C

- Modules: `main`, `sdk`, `subsdk0`. `rtld` is dropped and linking is done by the host, as MacNativeGames does.
- Base: LAS Recomp's hand-written decoder (`lifter.py`) and NEON/FP lowering (`simd_c.py`, `simd.h`), MIT. Output: one C function per guest function, direct calls for `BL`, an address-keyed table for indirect branches.
- Rewritten for XCX scale:
  - generator runs in parallel processes, with bounded memory per worker;
  - jump tables resolved by our own symbolic pass instead of Unicorn, which keeps GPL code out of the shipped generator;
  - `LDXP`/`STXP` (128-bit exclusive pairs) supported;
  - no 64 MB limit on `main`; `subsdk*` loaded;
  - NZCV and the six most used general registers of each function kept in C locals instead of the `Cpu`
    (`recomp/flags.py`, `recomp/regs.py`): registers are stored back where they changed, before calls, SVCs and
    exits, and reloaded after them. A call reloads only X0-X18 and X30, as AAPCS64 has the callee preserve X19-X29 and
    SP; `gen.py --no-callee-saved-trust` reloads those too.
- Coverage oracle: MacNativeGames' NSO rewriter lists every site where game code touches the OS (SVCs, TLS reads, counter reads, `x18`, exclusive windows, jump tables): 68,968 sites in 1.4.3 `main`. The lifter must handle every one.
- Memory: guest address equals host address, all below 2^39 (IPC encodes 39-bit addresses). The heap, stacks and the alias region are reserved with `MEM_WRITE_WATCH`, so the graphics back end can ask which pages the CPU wrote since the last upload (`runtime/memory.c`).
- Indirect branches go through `rt_dispatch` (`runtime/dispatch.c`), which looks the target up in the address table and tail-calls it.
- Testing: LAS Recomp's differential harness, every lifted instruction class checked against Unicorn (test-only, never linked into the game).

### 3. Host

- Portable C from MacNativeGames: threads and synchronisation, IPC, memory services, fs/RomFS, time, account, applet, audio renderer and effects. The Apple pieces (mach VM, CommonCrypto, AudioToolbox, GameController) are replaced with Win32 and SDL3.
- SDK boundary at the `nn::*` function level, matching MacNativeGames. Only `audren:u` and `sm:` are real IPC services.
- Window, keyboard and mouse: Win32 (`gfx_window.c`, `input_win.c`). Gamepad and audio output: SDL3. Voice: libopus (BSD). Movies: the SDK's `movie::Decoder` is replaced by a host VP9 decoder over libvpx (BSD, static; `runtime/ov_movie.c`), because FFmpeg from MSYS2 is a GPL build.
- zstd: most RomFS files of 1.4.3 are zstd frames. The patch set `zstd` sends the game's two decoder entry points to
  libzstd on the host (`ov_zstd.c`, `XC2_ZSTD_NATIVE`); the lifted decoder took almost three times as long.
- zlib: XC2 3.0.1 inflates the xbc1 archives of streamed assets with zlib 1.2.8. The patch set `xc2zlib` sends inflate's
  call of `inflate_fast` to zlib's own `inffast.c` compiled for the host, on the guest's structs (`ov_inflate.c`,
  `XC2_ZLIB_NATIVE`; `XC2_ZLIB_CHECK=1` runs both and compares); the lifted function took 2.8 times as long.
- Batch queue: XC2's main thread runs its character and effect stages through a queue of 256-byte items that two workers
  empty, and waits for both workers after every stage, also when it queued nothing. The patch set `xc2batch` runs the
  batch on the host (`ov_batch.c`, `XC2_BATCH_NATIVE`): empty batches return at once, and the main thread takes items too,
  waking only the worker that can run beside it.
- Settings and menu: every key with its default is in one table (`cfg.c`), read from `xc2.ini` and `XC2_*`
  variables and written back when the in-game menu changes it. The menu and the performance overlay are Dear ImGui,
  drawn into the swapchain image (`runtime/ui/`); their text is in `ui_text.c` (English, Simplified and
  Traditional Chinese; a string without a translation shows the English).
- OS calls the host makes go through `runtime/platform/` (`platform.h`, `win32.c`), so a Linux or macOS host adds one file instead of touching the rest. The split is not finished: `tools/check_platform.py` lists the Win32 uses left in the other files.

#### Threads and cores

Every guest thread is a host thread. XCX assumes Horizon's scheduler: three application cores, a thread runs only on a core in its affinity mask, and a higher-priority thread takes a core from a lower-priority one. The game keeps per-core data without locks and relies on that, so the host models it (`runtime/kernel.c`):

- Three virtual cores. A guest thread runs guest code only while it holds a core; the others wait in a priority-ordered list.
- Preemption. When a waiting thread has a better priority than a holder on a core it may use, exactly one holder is flagged. The holder checks the flag at its next SVC and at every indirect call (`rt_dispatch`: two loads when nobody waits), checks again under the kernel lock that a better thread still waits, and only then hands its core over. The indirect-call check comes from SavageWindRecomp's BotW port; checking only at SVCs left a better thread waiting up to 26 ms.
- Asynchronous preemption (from MacNativeGames 8bf0893, on unless `XC2_ASYNC_PREEMPT=0`). Game code can run for
  milliseconds with neither (`XC2_CORE_DIAG=1` measures it): a waiter that has spun 250 us suspends the holder and,
  if its host rip is in lifted code at host depth 0 (not inside a host call or SVC), moves it to `kern_ap_stub`, which
  saves the volatile registers and gives the core up there. A holder of a guest mutex counts at the priority of its
  best waiter, and one inside an SDK spin lock (TLR+0x100 `disable_count`) is not preempted: its interrupt flag is set
  and the switch happens at SVC 0x36. `XC2_ASYNC_PREEMPT=2` keeps those two without interrupting. The interruption is
  Win32 (SuspendThread, SetThreadContext); another host needs a signal handler there, as MacNativeGames has.
- Host work gives the core back. Queue submits, presents, GPU waits, shader translation, `nn::fs` calls and NVN memory pool setup run without a core (`NVN_BLOCKING`, `kern_core_away`), as the Switch blocks those threads in IPC, so a thread blocked in the driver or on a file does not hold up guest threads.
- Spin waits. Loops that only another thread can end (857 in 1.4.3, 864 in 1.2.1, found by `tools/spin_waits.py`, the
  nxnative search) send their back-edges through `rt_spin_gate`, which pauses the core once per pass and hands it to a
  waiter after 50 us of polling (`XC2_SPIN`, `XC2_SPIN_HANDOFF_US`).
- Job workers. XC2 pins its job workers to virtual core 1, where they queue while the game streams an area in and the other two cores idle. `XC2_CORE_FLOAT` (on by default) lets a thread pinned to core 1 hold any of the three cores, still one thread per core; `GetThreadCoreMask` keeps reporting the game's mask.
- `XC2_FREE_CORES=1` turns the gate off, for experiments. `XC2_CORE_FLOAT` then has no effect, and `GetCurrentProcessorNumber` can report one core to several running threads.

### 4. Graphics

- NVN front end from MacNativeGames (`nvn_api_*.c`, `nvn_obj.h`, texture layout and deswizzle). The game records command buffers through it; nothing reaches the GPU until the game submits.
- Vulkan 1.3 back end in place of MacNativeGames' Metal one. At `QueueSubmitCommands` the recorded NVN commands are replayed into Vulkan command buffers (`vk_exec*.c`).
- Memory pools. Apple's unified memory let MacNativeGames use the game's pools zero-copy. The back end imports the pools as host memory (`VK_EXT_external_memory_host`). Pools bound as buffers are mirrored in device-local memory (on an integrated GPU too) and the pages the CPU wrote (write watch, above) are uploaded before a replay, from a copy the CPU takes in the submit call (as are the uniform ranges a submission binds), so the replay and the GPU may run a frame behind without reading the game's next frame (the frame guard in `nvn_api_obj.c` waits only while a pool stays imported or a first use read a pool after its submit); a mirror keeps only the 64 KiB granules the replay has used as a buffer, so the streaming staging areas and texture storage in the same pools are not uploaded (`XC2_MIRROR_LAZY`); what the GPU writes into a mirror goes back to guest memory at the submission's fence, only the bytes it changed, so CPU writes made while it ran stay (`XC2_MIRROR_WB`); idle pool regions are made read-only so the write-watch queries skip them (`vk_memory.c`). GPU-rendered textures are written back when the CPU reads them: on a pool invalidate, on a CPU copy, and for small targets once the CPU waits for a fence (`vk_texture.c`).
- Replay thread. The replay runs off the submitting thread, on a queue at most one frame behind the game; reads of GPU results wait for the newest writer instead of draining the queue (`vk_backend.c`). Everything the GPU reads from guest memory is copied in the submit call and handed over with the submission (`vk_be_submit`). It is on by default where the VRAM mirrors take those copies (Goldmouth, RTX 4070 Laptop: 78 to 100 fps); elsewhere the frame guard waits every frame and `XC2_REPLAY_ASYNC` stays off unless set.
- Frame bound (`XC2_FRAME_BOUND`, on by default). The game queues a present once the replay thread has handled the one before it. The replay used to count texture releases as presents too, so after the first release the bound never waited again and only `XC2_FLIGHT_MAX` and the replay queue held the game back; `XC2_FRAME_BOUND=0` restores that count. On the camera-turn route, eight interleaved pairs (slow window 813-1199, host present intervals) gave a 1% low of 24.5 with the bound and 21.5 without (medians 24.6 and 22.8), fps 71.2 against 69.7, and frames over 25 ms 29 against 36 per run. The bound made 12-23 waits per run against 3-4 without it. The spread across pairs is wider than these differences, so the default follows the design (one present behind) and not a measured gain.
- Replay pipeline reuse. With `pipe_keygen = 1` under `[performance]` or `XC2_PIPE_KEYGEN=1`, replay can reuse the last ready graphics pipeline in a command buffer across repeated draws and changes to dynamic polygon and depth/stencil state. It still checks the cull mode and depth test/write flags used by varying repair. Vertex and fixed-state binds that could change the pipeline invalidate this shortcut. Pending pipelines use the regular lookup. Requires `pipe_memo`. Restart to apply. Default `0`. Use `check` to compare predicted state and pipeline identity against the regular path, or `ab` with `XC2_AB` for timing.
- Dynamic vertex input. Set `pipe_vi = 1` in `[performance]` or `XC2_PIPE_VI=1` and restart to reuse up to 32 vertex layouts during replay. This costs about 59 KiB on x86-64. The renderer still emits the same commands and keeps its existing device checks. The default is `0`. Use `check` to compare every hit with a fresh description or `ab` with `XC2_AB` for timing. The pipeline log reports hits and misses when enabled.
- Recorder thread. The Vulkan calls the replay makes into its command buffer are made by a thread of their own (`vk_rec.c`, after Savage Wind Recomp and LAS Recomp): each `vkCmd*` copies its arguments into a packet of a ring and the recorder makes the calls in order; calls into other command buffers are made at once; the recorder also ends the command buffer, and the submit waits until it has. In the town on an RX 9070 the replay takes 17% less time on the submitting thread. `XC2_VK_RECORDER=0` makes every call on the submitting thread.
- Experimental queue submission. With `XC2_REC_ASYNC=1`, a recorder that ended a replay part can submit it while replay prepares the next part. Uploads and mirror preparation still run before this handoff. The queue lock reserves the recorder's turn so a present, upload or device wait cannot pass it. Only the final part signals the timeline. The default is 0. With the recorder disabled, `XC2_REC_END=0` or a nested queue lock, submission stays synchronous. Use `XC2_REC_ASYNC=ab` with `XC2_AB` to compare in one session.
- Uniform snapshot. The game rewrites per-object uniform blocks on other threads soon after it submits the frame
  that reads them, while the replay still records it. At the start of a submission's replay every uniform range it
  binds from CPU-written pools is copied, and the draws bind the copy (`vk_usnap.c`, after MacNativeGames'
  `XCX_UBO_SNAPSHOT`); without it, late draws read another object's matrix.
- Driver data. The NVN driver keeps a per-stage constant bank (c0) that shaders read for things like point size, dispatch size and base instance. The back end fills it the way the driver does.
- Shaders: the Ryujinx translator 1.3.2 with MacNativeGames' patches and ours (`tools/xlate/patches/`), built with .NET 10 NativeAOT as `xc2_xlate.exe` and run as a separate process. Its SPIR-V goes to Vulkan directly. `tools/prepare_shaders.py` and `xc2.exe --prepare-shaders` translate and compile the variants of MacNativeGames' shared list ahead of play (29,587 for 1.4.3); the rest are translated on first use and cached on disk.
- Pipelines: `VK_EXT_graphics_pipeline_library` where the driver has it. Shader stages are compiled ahead into libraries; a draw that meets a new state links them at once (fast link), and an optimised pipeline replaces the linked one when a background thread finishes it. Pipeline keys seen in play are saved and built at boot. A draw whose pipeline is not ready is skipped when one of its pass's targets was rendered in the previous frame, and waits otherwise, so one-shot passes are never lost; a full-screen draw is skipped as well rather than waiting (`XC2_PIPE_SKIP`); the stage libraries a waiting draw needs are built on idle workers in parallel (`XC2_PIPE_WAIT`). Without the extension, a missing pipeline is built on a worker and the draw waits or is skipped by the same rule.
- Resolution. Patch sets make the game read its output, swapchain and scene sizes from the patch page
  (MacNativeGames' sites); `resolution.c` sets them from `output_res` and `render_scale` and grows the texture heap
  and the application pool to match. When the window is larger than the output, `vk_fsr.c` runs AMD FSR 1 (EASU,
  RCAS) on the present. `game_taa = 0` in the INI's `[display]` section (or `XC2_GAME_TAA=0`) is a
  restart-only choice: `vk_fsr3_jitter_init` centers every camera sample, and `vk_fsr3_resolve` copies the raw scene
  over the displayed temporal result after the game's five-target draw. Its history and auxiliary targets remain
  intact. The option requires the active `xc2jit` game-code patch; otherwise TAA remains on and the log explains why.
  Temporal AMD FSR and frame generation are unavailable while game TAA is off. Window scaling remains independent:
  `upscaler = bilinear` avoids FSR 1, while `sharpness = 0` disables only its RCAS sharpening. The game's separate
  sharpening pass has its own option, below.
  For XC2 updates using the shared 3.0.1 patch table, `no_game_sharpen = 1` in the INI's `[display]` section
  (or `XC2_NO_GAME_SHARPEN=1`) disables the game's separate final scene sharpening after a restart. Patch set
  `xc2nosh` zeros its strength before `main+0x7f6c20` selects the `ENABLE_SHARPEN` shader variant and uploads the
  coefficients, preserving the rest of that pass. This leaves game temporal AA and FSR settings independent:
  `sharpness = 0` disables FSR 1's RCAS only, and `upscaler = bilinear` avoids its window scaling. Western 3.0.1 and Japanese 3.0.0/3.0.1 share this patch table (`tools/xc2_titles.py`,
  `PATCH_TABLES`); native validation so far covers Western 3.0.1 only. This component addresses the game sharpening part of issue #182.
  `aa = fxaa` or `aa = smaa` (`XC2_AA`, applies at once) adds post-process anti-aliasing, mainly for `game_taa = 0`:
  `vk_fsr3_note` follows the resolve's target 4 to the tone map, and when the tone map's pass ends `vk_aa.c` copies the
  drawn rectangle out, filters it and copies it back, before the
  HUD pass stretches the picture, so the interface is never filtered. Frames the temporal AMD FSR (`fsr3`) upscales
  are left alone; FSR 1 window scaling at the present runs after it and is independent. A draw skipped while its
  pipeline builds clears the wait for the tone map (`vk_fsr3_skipped`), so no other draw's target is taken for it. The
  filters: `shaders/aa_fxaa.comp`, our own FXAA-style edge filter in one compute pass; and SMAA 1x
  (`shaders/smaa.glsl`, iryoku's reference at preset high) in three compute passes, luma edges, blending weights from
  its area and search textures (`smaa_textures.h`, made by `tools/smaa_textures.py`) and the neighbourhood blend. The
  SMAA passes write no edge and no weight outside the drawn rectangle, so a dynamic-resolution frame does not blend
  across its border. For supersampling, `render_scale` presets 125, 150 and 200 enlarge the composition frame
  before the application pool is sized. The scene share stays at 100% so it fits its targets. The game draws
  the HUD at the same aspect ratio and the present scales the whole frame to the window. A 1280×720 output
  at 200% gives 2560×1440 and adds 698 MiB to the pool. A 1920×1080 output at 200% reaches the 3040×1710
  limit. A window as large as the resulting frame or larger gets no downsampling.
  With `XC2_FSR3`, `vk_fsr3.c` runs AMD FSR (3.1.6, or FSR Upscaling 4.1.2 on Radeon RX 6000 and
  newer with a recent driver) through the AMD FSR SDK 2.4 loader on the game's own jitter, depth and motion: the raw scene
  goes through bloom and the tone map at the render scale, and FSR takes the tone-mapped picture to the output size in
  place of the stretch at the start of the HUD pass. While it runs the materials' samplers take AMD's mip bias,
  log2(render size / output size) - 1 (`vk_sampler_scene_bias`), and the game's camera jitter gets the number of positions
  the output needs, 32 at half the size in place of the game's 8 (patch set `xc2jit`). FSR also gets the game's own
  reactivity mask: the R8 target its half-size particles and smoke write their coverage into, which the game's resolve
  reads (texture slot 9) to favour the current frame there (`XC2_FSR_REACTIVE=0` leaves it out). The game's resolve has no
  camera-cut signal, so `vk_fsr3.c` reads the camera from the scene block of the G-buffer passes (vertex c3, 0x290
  bytes) and drops FSR's history, and frame generation's, when it rotates (any axis, roll too) more than 30 degrees or
  moves more than 8 units in one frame, or spikes after a frame that was not a cut: a rotation of more than 8 degrees
  and more than four times the last frame's plus 1 degree, or a move of more than 1 unit and more than four times the
  last frame's plus 0.1 unit (`camera_cut`); a full-speed stick turn is about 2 degrees a frame. `fsr_sharpness` (0..100, default 0) turns on FSR's
  own sharpening, and `XC2_FSR_DEBUG_VIEW=1` shows FSR's debug views. The depth is standard (0 near, 1 far, finite far
  plane), as the resolve's linearization shows. With `XC2_FRAME_GEN`, `vk_fg.c` hands the swapchain to the same
  SDK's frame generation swapchain, which interpolates a frame between two drawn ones from those same inputs and the
  HUD-less picture (off by default). Without AMD's libraries (Linux has none) or where they cannot run, `vk_ffx.cpp` does
  both with the FidelityFX SDK 1.1.4's FSR 3.1.4 from source (fetched by `tools/ffx_sdk.py`): the upscaler in the same place,
  and the interpolation recorded by the present (`gfx_present.c`), which then presents twice a frame on its own
  swapchain, paced by `vk_backend.c`. `XC2_FSR_BUILTIN=1` takes these although the libraries are there, and
  `XC2_FRAME_GEN_TEST=1` shows the built-in generated picture over the left half of the game's.
- Cloud-sea interpolation. The cloud sea is drawn as a few quads tens of thousands of units wide, partly behind the camera; clipped against the near plane, their perspective-corrected attributes lose precision and shimmer with the camera jitter. Where the device has `fragmentShaderBarycentric`, quad draws without culling get a repaired shader pair (`vk_varying.c`, after the behaviour of Eden's BarycentricVaryingPass): the vertex stage also outputs its clip position, and the fragment stage computes the perspective weights itself from the three original vertices' clip positions (`pervertexKHR`) and its position in the host viewport (appended to the support buffer), then interpolates the raw per-vertex values instead of taking the host's interpolated ones. A device without `fragmentShaderBarycentric` but with `geometryShader` (Intel's Windows driver) gets the same values from a generated pass-through geometry stage, which sees the triangle before clipping and hands every fragment the three vertices' values as flat arrays; it declines pairs whose vertex stage writes clip or cull distances, the layer or the viewport index, or whose fragment stage reads a built-in that stage would have to write. The pairs are cached and built as whole pipelines, not from stage libraries. The rule is the draw's shape, not the cloud sea's shaders: every quad pipeline without culling whose fragment shader has a smooth input the pass can rewrite takes it, the menus' included. One triangle pipeline takes it too, the opening cloud volume composite (`cloud_volume_composite` in `vk_pipeline.c`), except through barycentrics on RADV, where the repaired composite broke into separately mapped triangles on the Steam Deck. `XC2_VARYING_REPAIR=0` turns it off; `XC2_VARYING_REPAIR=geometry` takes the geometry stage on a device with barycentrics too. `tests/varying_repair.py` checks the rewrite on synthetic shaders.
- Occlusion queries never block the CPU; a result that is not ready counts as visible.
- ASTC textures are uploaded as they are where the device reports `textureCompressionASTC_LDR`, and decoded by a compute shader everywhere else (`vk_astc.c`, `XC2_ASTC`). The CPU decoder (`tex_astc*.c`) is the fallback and the test oracle.
- Draw state. A draw whose program, bound state and textures repeat reuses the previous draw's shaders and skips rebuilding its descriptor sets; descriptor sets are written through update templates (`vk_exec_draw.c`, `vk_pipeline.c`).
- Allocation: Vulkan Memory Allocator. Debugging: Vulkan validation layers, per-pass frame dumps (`XC2_DUMP`, `vk_dump.c`) and a flight recorder (`XC2_FLIGHT`). RenderDoc hides `VK_EXT_external_memory_host` from the application; the back end then uses shadow storage (`runtime/vk_require.h`), which should let it capture (not yet tried).

Maxwell behaviour the back end has to match, and the XCX bugs other ports fixed: [maxwell.md](maxwell.md).

Why Vulkan rather than D3D12 or wgpu:

- The translator emits SPIR-V, which Vulkan consumes as is. D3D12 would add a SPIR-V to DXIL step; wgpu would add SPIR-V to WGSL through Naga and drop features the game uses (bindless textures, some atomics).
- LAS Recomp's Vulkan back end is a working reference on Windows.
- The same back end runs on Linux.

### 5. Toolchain

- Generated C: MSYS2 UCRT64 Clang + LLD. The generated code uses GNU extensions (`__int128`, `musttail`, vector types) that `cl.exe` cannot compile.
- Host code: the same Clang, C11.
- Builds: `tools/build_game.py` writes a Ninja file and runs MSYS2 Ninja. Every object is hashed before linking, because a faulty RAM module once flipped bits in stored objects.
- Analysis: Ghidra with the Switch loader, Capstone, `llvm-objdump`.
- Players: the installer ([installer.md](installer.md)) builds the game code on the player's machine with a bundled llvm-mingw, so no recompiled code is ever distributed.

