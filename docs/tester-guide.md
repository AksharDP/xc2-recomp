# Tester guide: running XC2 Recomp on your GPU

This guide is for testing the build on a GPU other than the developer's (AMD RX 9070). You build it from source with
your own copy of the game and your own console keys. Nothing from the game is in this repository, and nothing you build
from it may be shared.

## What you need

- Windows 10 or later, an x86-64 CPU with AVX2, about 60 GB free.
- A GPU meeting the API, extension and feature requirements in [building.md](building.md), with a current driver.
- *Xenoblade Chronicles X: Definitive Edition* base game (1.0.0) and the 2.0.0 update (plus the optional add-on content), dumped from your own Switch as NSP or XCI.
- `prod.keys` dumped from your own Switch. Never send it to anyone, and never paste it into a log or an issue.

## Build

1. Follow [building.md](building.md): the toolchain, then build steps 1-6 (Python environments, `config.local.toml`
   with your own paths, extraction, the shader translator, lifting and linking, shader preparation). The result is
   `build\<ver>\xc2.exe`, with `<ver>` the game version you built (`v143` or `v121`).
2. Check the build without the game: `build\<ver>\xc2.exe --selftest` must print a pass.
3. To run the build on another of your machines, package a portable folder ([building.md](building.md), "Portable
   folder"). The folder holds game code: for your own machines only.
4. The installer ([installer.md](installer.md)) is the other route to a machine without the toolchain: it builds the
   game there from your own files. No installer release is published yet.

## Run and collect the log

Every run writes its log to `logs\xc2.log` next to `xc2.exe`; the four runs before it are kept as `xc2.1.log` to
`xc2.4.log`, and Open log folder in the settings menu's Advanced tab (F1) shows them. Copy the log before you start the
game again. A file stops at 64 MiB. Started with `2> file`, the game writes its log to that file instead.

From `cmd.exe` in the repository root, with the validation layer on:

```bat
set XC2_VK_VALIDATION=1
build\<ver>\xc2.exe
```

`XC2_VK_VALIDATION=1` turns on the Vulkan validation layer (it comes with the Vulkan SDK). It makes the game slower;
do one run with it and one without (`set XC2_VK_VALIDATION=`).

The game keeps running when another window is in front (`XC2_ASSUME_FOCUS=0` pauses it as on the Switch). Shaders the preparation did not cover compile on first use, so
the first minutes of play can stutter.
Play into the open field (load a save, walk around for a minute, fight something if you can), then close the window.

## Choosing the GPU

A laptop with an iGPU and a discrete GPU, or two cards, lists every GPU at the top of the log (`vk: gpu 0: ...`).

- `set XC2_GPU_NAME=Radeon` picks the first usable GPU whose name contains that text (case does not matter).
- `set XC2_GPU_INDEX=1` picks GPU 1 from that list.

The line `vk: using gpu N: <name>` says which one ran.

## What to send back

1. `logs\xc2.log` from each run. It contains no keys and no game files. The lines that matter most start with
   `vk caps:` (GPU, driver, features and the fallbacks taken), `vk: gpu`, `validation` and `gfx_shader:`.
2. GPU model, driver version, CPU, RAM, and whether it is a laptop. Copy system info in the settings menu's Advanced
   tab (F1) puts these and your changed settings on the clipboard. Say which game update you ran.
3. What you saw: how far it got (menu, loading, field), roughly how smooth it ran, and screenshots of anything wrong
   (black or missing areas, flickering, wrong colours, missing grass). Win+Shift+S is fine.
4. If it crashed or hung: what you were doing, and the newest `logs\crash-<date>-<time>.txt` (a crash or fatal
   error) or `logs\hang-<date>-<time>.txt` (no frame for 30 s). The game shows the file's path when it stops. It holds
   the crash report and the log's first and last lines, so it is enough on its own, even when `xc2.log` has been
   overwritten by a later run or stopped at 64 MiB. The ten newest of each are kept. The `.dmp` file beside a crash
   report is a minidump for a debugger: it holds pieces of game memory, so send it only when asked, and not in a
   public issue.
5. For a bug you can trigger again: a recording of your input (`set XC2_INPUT_RECORD=input.txt`, see
   [controls.md](controls.md), "Scripted input") and the save you started from.

## Steam Deck

Build or install on Linux ([installer.md](installer.md), "Linux release"), in Desktop Mode. The game then runs in either
mode; for Game Mode, add `xc2` from the install folder to Steam as a non-Steam game.

The game recognises the Deck (LCD and OLED) and uses its device profile for every setting `xc2.ini` does not set:
fullscreen, game resolution 1280x720 letterboxed in the 1280x800 screen, the game's own 3D scale, vsync and a 40 fps
limit. These are starting points, not measurements. What helps most:

1. The performance overlay (F10, or both stick clicks L3 + R3) in full mode: the frame rate, mean and longest frame
   time over a minute in Lookout Landing, in the Depths and in the Sky, with the settings named.
2. The same with `fps_limit` 30, 45 and 60 and `render_scale` 50, 67 and game, so the defaults can be picked from
   measurements. Steam's own performance overlay (the ... button) adds power draw and temperatures.
3. LCD or OLED, SteamOS version (`uname -r` in Desktop Mode's terminal), and the game update.
4. Anything that looks stretched or cut off: the game draws 16:9 only, so the profile keeps black bars above and
   below; `picture_fit = stretch` fills the screen instead.

`device_profile = desktop` in `xc2.ini` turns the profile off; `deck` turns it on elsewhere, to try the Deck's
settings on a PC.

On Linux the game keeps the vkBasalt layer from loading into it: with the layer the game stopped while it made its
window's swapchain (issue 444). `XC2_VKBASALT=1` keeps the layer.

## Compare command buffer sizes

For a repeatable gameplay route, warm the shader cache and set `XC2_TRACE=perf`, `XC2_AB=5` and
`XC2_SPLIT_ALT=ab`. The renderer chooses a schedule at the start of each submission. Five seconds of
game time per block gives A, B, B, A and repeats. A uses the usual settings. B keeps a submission in
one command buffer by default. To test smaller batches in B instead, set `XC2_SPLIT_ALT_DRAWS=32`
and `XC2_SPLIT_ALT_US=500`. Both thresholds must be met between passes. Zero draws disables splitting.

Compare frame intervals and replay times in the performance log. For example, `ab 0/60` and `ab 60/60`
are all-A and all-B samples when this is the only A/B switch. Leave out mixed samples and loading screens.
Use `XC2_SPLIT_ALT=1` to run just the alternate schedule, or unset it to restore the standard behavior.

## Switches for the developer's questions

Only set these when asked; each forces a fallback the build picks by itself on GPUs that need it.

| Variable | Effect |
|---|---|
| `XC2_VK_NO_FLOAT64=1` | Translate shaders without 64-bit floats |
| `XC2_VK_SSBO_ALIGN=64` | Treat storage buffers as needing 64-byte alignment |
| `XC2_VK_SUBGROUP_PIN=0` | Do not pin shaders to 32 lanes; tell the translator the GPU's own subgroup size |

Each switch makes the first launch translate every shader again.

`XC2_VARYING_REPAIR=0` (`varying_repair = 0` in `xc2.ini`) turns off interpolation repair for quads and the
opening cloud volumes. Try it when clouds or menus look wrong on a GPU whose log says
`cloud-sea interpolation repair on`. It needs no new shader translation.

To check the opening clouds, compare the title screen at 1280×720 with the default setting and with the repair
off. Look below the button prompt and along the edges of the moving clouds during the opening credits.
With the repair on, the block pattern should disappear while the rain stays visible.

On RADV with fragment shader barycentrics (the Steam Deck and other RDNA 2 or newer GPUs under Mesa), the opening
cloud volumes stay unrepaired, because the repair broke them into separately mapped triangles there (issue 444);
the log line ends in `cloud volume composite unrepaired`. `XC2_VARYING_REPAIR=geometry` repairs them through a
geometry stage instead, which has been checked on an older RADV card only.

## Isolate a shader in a graphics report

Use a disposable profile. These diagnostics deliberately omit work and can leave later draws or
dispatches reading incomplete results. Do not save during a test or use the resulting FPS as a benchmark.

For first-run flicker, record a control with no filters before narrowing the search. Use
`XC2_SHOTS=w23-52:0.05` for a sequence between 23 and 52 seconds of game time. Omit `--shot`
because it makes pipeline creation synchronous and can hide missing draws. Repeat with the same
cache and compare the log's skipped draw counts. These captures precede final window scaling.

1. Capture the affected frame with `XC2_DUMP`. In `passes.txt`, find the draw or dispatch and read its
   `input` line. The numbers on this line identify the shader inputs across translator builds. The hashes
   on the preceding line identify the translated SPIR-V.
2. Relaunch with `XC2_SKIP_FS` (fragment), `XC2_SKIP_VS` (vertex) or `XC2_SKIP_CS` (compute) set to the
   corresponding input ID. Each accepts up to 32 comma- or space-separated hexadecimal prefixes of 1–16
   digits. Prefer all 16 digits to avoid matching unrelated shaders.
3. Check the log for the first match of each prefix. The filter applies for the entire run, including
   startup, even with frame capture off. A missing effect helps locate the relevant draw but does not
   establish which shader or input caused the problem. Remove the settings and restart to restore rendering.
