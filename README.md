# XC2 Recomp

<a href="https://recomplauncher.com/game/xc2-recomp-2"><picture><source media="(prefers-color-scheme: dark)" srcset="https://recomplauncher.com/assets/press/launcher/badge-light.svg"><img alt="Get it on RecompLauncher" src="https://recomplauncher.com/assets/press/launcher/badge-dark.svg" height="48"></picture></a>

**XC2 Recomp** is a static recompilation of *Xenoblade Chronicles 2* (Nintendo Switch, 2017) into a native x86-64 application for Windows and Linux ([docs/architecture.md](docs/architecture.md)). It is a fork of [XCX Recomp](https://github.com/jmars125/xcx-recomp), itself a fork of [TotK Recomp](https://github.com/valentderah/totk-pc-recomp) by Valiantsin Dzerakh. Most of the documentation still describes XCX.

> [!IMPORTANT]
> **No game files are included.** You need your own legally obtained copy of *Xenoblade Chronicles 2*, dumped from your own console: the base game and its last update, 3.0.1 (3.0.0 is also accepted for the Japanese release; the add-on content is optional). Instructions for obtaining those files will not be provided.
>
> The game is built from your files on your machine, so the result contains the game. It is for your own use. Do not share it.
>
> I only have an Intel integrated GPU and an NVIDIA GPU available for testing visual bugs. If you have an AMD GPU, I'd appreciate any contributions. Thanks!

## Status

Early development. The game boots to the title screen and runs New Game through the opening battle into Goldmouth
with sound, text and input. It runs at 60 fps by default; the limit goes from 30 to 360. The game defaults to 1280x720.
Game resolution ranges from 426x240 to about 3040x1710 (larger sizes are scaled down to fit the game's memory).
Restart after changing it. Lower resolutions also reduce text clarity. To keep the interface at full resolution,
lower the 3D render scale instead. See
[Known issues](#known-issues).

Report problems as issues, following [CONTRIBUTING.md](CONTRIBUTING.md).

## Features

- Native code, not emulation
- The last update (3.0.1, or 3.0.0 for the Japanese release) and all seven add-on content packs
- The American and European release (one title, 0100E95004038000, so the same files) and the Japanese release
  (0100F3400332C000, updates 3.0.0 and 3.0.1), which installs into its own folder
  ([docs/installer.md](docs/installer.md#releases))
- Built by the XC2-Setup installer from your own game: a `.nup` package (unencrypted, no keys needed; it can hold the
  update and add-on content), or NSP or XCI files with `prod.keys`
- In-game settings menu (F1) and performance overlay (F10)
- Keyboard, mouse and gamepad
- AMD FSR 1 scaling when the window is bigger than the game picture; bilinear is the other option
- AMD FSR upscaling in place of the game's temporal anti-aliasing and scaling (FSR 3.1, or FSR 4 on Radeon RX 6000 and
  newer with a recent driver, on Windows), and frame generation between drawn frames, both off by default. FSR 3.1 is
  built into the game and runs on Linux too. The performance overlay's *Upscaler* line shows the FSR version that is running
- Mods for Switch emulators and Atmosphere, in a `mods` folder next to `xc2.exe` ([docs/mods.md](docs/mods.md))
- Ultrawide game resolutions (21:9 and 32:9): a wider view of the world, menus centred and the field and battle HUD at
  the screen's edges (Fit the interface to wide screens, on by default)

## Planned

- VRR

## Known issues

- The far cloud sea's texture jumps from frame to frame when the camera moves, at any frame rate and resolution.
- The data the GPU reads is copied when each frame is submitted, so props do not slide or flicker above 30 fps. This
  takes about 1.3 GiB of extra memory; `memory = import` in `xc2.ini` saves it but makes every frame wait for the GPU
  to finish the one before it (about 25 % slower). Integrated GPUs on machines with less than 12 GB of memory
  (AMD: less than about 14 GB left beside the memory reserved for the GPU), and Linux, use import by default.

## Installing

Requirements: Windows 10 or later, or Linux 6.7 or later with glibc 2.34, an x86-64-v2 or newer CPU, a GPU with Vulkan 1.3, about 25 GiB free during setup (20 GiB after). See [Windows compatibility and test results](docs/compatibility.md).

GPUs without `VK_EXT_external_memory_host` use shadow storage.

XC2-Setup on Windows and Linux builds for x86-64-v3 when the CPU and operating system support it.
Older CPUs that meet x86-64-v2, including the Intel Core i7-3770K, can run the v2 build without AVX2.
If you move a v3 build to a PC that needs v2, preserve the modification time of `romfs/romfs.bin` when copying.
Run XC2-Setup on the destination PC and select the copied install folder. If the timestamp changed, setup
needs the original game files to extract the data again.

1. Download `XC2-Setup-<version>-windows.zip` from [Releases](../../releases/latest) and unpack it.
2. Start `XC2-Setup.exe`. If SmartScreen warns about an unsigned app, choose *More info*, then *Run anyway*.
3. Pick your game files, the language and an install folder, and press *Start*. The setup builds the game once.
4. Play `xc2.exe` from the install folder.

On Linux, download `XC2-Setup-<version>-linux.AppImage` instead, make it executable and start it; the steps are the
same and the game is `xc2` in the install folder ([docs/installer.md](docs/installer.md), "Linux release").

To update, start the setup again: when a newer release is out it says so, and *Download and update* fetches the new setup and updates your install folder with it. Running a newer `XC2-Setup.exe` on the same folder does the same. Saves and settings are kept either way. Settings are in the in-game menu and in `xc2.ini` ([xc2.ini.example](xc2.ini.example) describes most of them). Controls: [docs/controls.md](docs/controls.md).

## Credits

XC2 Recomp builds on the projects below. What was taken from each, with its license, is listed in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

- [TotK Recomp](https://github.com/valentderah/totk-pc-recomp) by Valiantsin Dzerakh, the project XCX Recomp is forked from
- [LAS Recomp](https://github.com/peiikai/LASRecomp)
- [MacNativeGames](https://github.com/ly05010419/MacNativeGames)
- [d2r-mobile](https://github.com/jhaizhou-ops/d2r-mobile) and [nxnative](https://github.com/seedds/nxnative)
- [SavageWindRecomp](https://github.com/Revivedx/SavageWindRecomp)
- [Ryujinx](https://github.com/Ryujinx/Ryujinx)
- [deko3d](https://github.com/devkitPro/deko3d)
- [hactool](https://github.com/SciresM/hactool)
- [SDL 3](https://libsdl.org), [Dear ImGui](https://github.com/ocornut/imgui), [AMD FSR 1](https://github.com/GPUOpen-Effects/FidelityFX-FSR), [Vulkan Memory Allocator](https://github.com/GPUOpen-LibrariesAndSDKs/VulkanMemoryAllocator), [libopus](https://opus-codec.org), [libvpx](https://chromium.googlesource.com/webm/libvpx), [Zstandard](https://github.com/facebook/zstd)
- The [60FPS mod for XCX DE 1.0.1](https://github.com/Fl4sh9174/Switch-Emulator-Ultrawide-FPS-Mods) by Fl4sh_ and StevensND
- [Kenney](https://kenney.nl) for the Input Prompts icon pack (CC0), whose Xbox, PlayStation and keyboard icons the XC2 button prompts are made from
- [Switchbrew](https://switchbrew.org) and the Switch homebrew community

## License

The project's own code is under the [MIT License](LICENSE); third-party code keeps its own license ([THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)). The license grants nothing for Nintendo's game.

XC2 Recomp is an independent, non-commercial fan project, not affiliated with or endorsed by Nintendo. *Xenoblade Chronicles 2* and *Nintendo Switch* are trademarks of Nintendo; Xenoblade Chronicles 2 was developed by Monolith Soft.

## Building from source

[docs/building.md](docs/building.md) lists the toolchain and the steps. Everything the build writes stays under `build\` and `generated\`, which git ignores; run `tools/check_content.py` before a commit. Testers: [docs/tester-guide.md](docs/tester-guide.md).

Most of the code and documentation is written by AI coding agents (Claude Code) under the maintainer's direction; the maintainer plays every build and decides what is merged. [AGENTS.md](AGENTS.md) holds the rules they work under.
