# Mods and cheats

XC2 Recomp loads the same mods as Switch emulators and Atmosphere: replaced game files (RomFS), code patches (`.ips`,
`.pchtxt`) and Atmosphere cheat files.

## Install a mod

1. Open the `mods` folder next to `xc2.exe`. In game, press F1, go to the Mods tab and choose **Open mods folder**. The
   game creates the folder if it does not exist.
2. Unpack each mod into its own folder, `mods\<any name>\`. Keep the folders the mod came with. These layouts all work:

   | Inside the mod's folder | Where it comes from |
   |---|---|
   | `romfs\`, `exefs\`, `cheats\` | yuzu and Ryujinx mods (`load\<title id>\<mod>\` on the emulator) |
   | `atmosphere\contents\<title id>\romfs\` (also `exefs\`, `cheats\`) | mods for a Switch SD card |
   | `contents\<title id>\romfs\` or `<title id>\romfs\` | SD card mods unpacked one or two levels down |
   | `<title id>\<mod name>\romfs\` | yuzu and Ryujinx mods for an add-on content title, as their `load` folder holds them |
   | `atmosphere\exefs_patches\<name>\*.ips` | Atmosphere IPS patches |

   A mod's title id folder can also go straight into `mods`, named as it is: `mods\0100E95004039002\romfs\...` (or
   `mods\0100E95004039002\<mod name>\romfs\...`) is a mod for add-on content pack 2. Archives often hold only that
   folder, with instructions to copy it into `atmosphere\contents`.

3. Start the game. The Mods tab lists each folder, its switch and what it changes.

XC2's title ids:

| Title id | What it is |
|---|---|
| `0100E95004038000` | the base game, including the 3.0.1 update |
| `0100E95004039001` | add-on content pack 1, the one most XC2 mods use (X2plus, for example) |
| `0100E95004039002` to `...9006` | add-on content packs 2 to 6 |
| `0100E95004039063` | add-on content pack 99: streamed audio and movies |

Torna ~ The Golden Country is a separate game. It is not supported.

### Order and switches

On the Mods tab:

- A, a click, or left / right turns a mod on or off.
- The top face button or Ctrl+Up moves a mod up. The left face button or Ctrl+Down moves it down.
- If two mods change the same file, the higher one wins. That holds even when the two mods put the file under
  different add-on content titles (`0100E95004039001` and `...9002`) or one of them in a bare `romfs\` folder. A
  Switch and the emulators decide such a pair by the pack number instead, which the player cannot change. The lower
  mod's row on the tab says how many of its files higher mods override, and names the first of them; the log has a
  line for each.
- The same goes for code: where two mods' code patches (`.ips`, `.pchtxt`) change the same instruction, the higher
  mod's runs there, and the log says `mods: code at main+<offset>: <mod>'s patch runs, <other>'s does not`. Each mod's
  other instructions run as before. A mod whose patch only works as a whole may break where it loses an instruction:
  turn one of the two off. A code cheat that changes the instruction still goes first while it is on.
- Changes take effect the next time you start the game.

The menu saves the list to `xc2.ini`:

```ini
[mods]
mods_order = Better Battles|X2plus|My Music   # top first, names separated by |
mods_disabled = My Music                      # turned off
# mods_dir = D:\XC2 mods                       # a different mods folder (default: mods next to xc2.exe)
```

Folders missing from `mods_order` go below the listed ones, sorted by name.

## Where XC2 looks for files

XC2 packs nearly all its data into one archive: `bf2.arh` is the index and `bf2.ard` holds the data. Only `stream\`
(music, voices, movies) sits outside it as loose files.

When the game needs a file from the archive, it checks each add-on content pack first (`aoc1:/bdat/common.bdat`,
`aoc2:/...`, up to pack 99). If no pack has the file, it reads it from `bf2.ard`. It never checks the base game's
`romfs` for a loose copy.

That is why XC2 mods put replacement files in an add-on content title's `romfs` folder:

```
mods\
  My Balance Mod\
    atmosphere\contents\0100E95004039001\romfs\bdat\common.bdat
```

When the game asks pack 1 for `bdat/common.bdat`, it gets this file. A Switch and the emulators behave the same way, so
mods made for them work without changes. The port answers whichever pack the game asks first with the file of the
highest mod that has it, under any installed pack, so the Mods tab's order decides between mods and every mod's file
goes before the game's own.

Such a mod needs that pack installed: without it the game never asks the pack, as on a Switch, and the log says
`mods: <mod>: its files for add-on content pack N are not used, but for button prompt files: the pack is not installed`. The one exception is a
file of the button prompts (the `menu\image` layouts and the `bdat` text the setup lists in `prompts\manifest.tsv`).
With no add-on content installed the port gives the game an empty pack of its own, numbered 98, to deliver the Xbox,
PlayStation and keyboard prompts. It unlocks nothing, and the log shows it as `aoc: 0 add-on content present, and the
port's empty pack for the button prompts`. A mod's copy of one of those files, under any pack's title or in its base
`romfs\` folder, replaces the port's: a translation of `bdat\gb\common_ms.bdat` under pack 2, for example. Do not make
a mod for title `0100E95004039062`: that number is the port's.

The game mounts pack 5 (`0100E95004039005`) but never asks it for an archived file, so a mod's files under that title
are not used either; the log says `... are not used: the game does not look for files in that pack`.

A mod's base `romfs\` folder works for files the game opens directly:

- music: `stream\bgm\*.nop`
- voices: `stream\voice\...`
- movies: `stream\movie\*.webm`
- a full replacement of `bf2.arh` and `bf2.ard`

Some mods are made to go under any installed add-on content title ("extract to `atmosphere\contents\{DLC_ID}\romfs`")
and ship only a `romfs\` folder: name translations and button prompt sets, for example. Put such a folder in as it is,
`mods\<mod>\romfs\`: when the game asks the packs for a file, the port gives it the mod's base `romfs\` copy, as the
pack's title folder would, by the same order as every other mod's file. The port's own empty pack (98) takes
these files only where it serves the button prompts, so with no add-on content installed such a mod still needs a pack,
as on a Switch.

A translation mod may bring the text of a language the installed game lacks, as `romfs\bdat\<folder>\` (`jp` for
Japanese; the western release has none), and ask you to set the game to that language. The port offers a language only
when the game files or an enabled mod have its text, so such a mod makes the language available: choose it in the menu
or set `lang` in `xc2.ini` (`ja` for Japanese). The log then says `oe: an enabled mod brings the game's ja text`.

A pack's mod files load only if you installed that pack. The setup installs every pack you give it. Upper and lower case
in paths do not matter.

## Cheats

Put the Atmosphere cheat file in the mod's `cheats` folder. Its name is the first 16 hex digits of the game's build id.
For 3.0.1:

```
mods\<mod>\cheats\4F5C96E2D97F45AC.txt
```

Upper or lower case in the name does not matter. Files for other game versions have another build id and are not read.

The Cheats tab lists the cheats by mod. Every cheat starts off. Your choices are saved in `xc2.ini` under `[cheats]` as
`cheat_<hash> = 1`. The tab's **Open mods folder** button opens the mods folder the cheat files live in (one folder
per mod, `cheats` inside it); it creates the folder if it is missing.

### The port's own cheats

Above the mods' cheats, the tab lists the cheats that ship with the port, when this build has them:

| Cheat | What it does |
|---|---|
| God mode | enemy attacks land for 0 damage |
| Insta kill | the party's hits land for 9999 damage; most enemies fall in one hit, high-health foes take a few |
| One damage | the party's hits land for 1 damage, so enemies last while you try things out; Insta kill wins when both are on |

They work like code cheats: they turn on and off at once, no setup run needed, and each is saved in `xc2.ini` as
`cheat_god_mode` / `cheat_insta_kill` / `cheat_one_damage` under `[cheats]`. All start off. They only cover damage dealt in battle
through the game's damage calculation; effects that drain or set HP directly are not affected. A build made for
another game version without these patches lists none.

| Kind of cheat | What happens |
|---|---|
| writes memory (heap, game data, pointer chains, button conditions) | runs every frame while on, as on Atmosphere |
| changes the game's code (opcode 0 into main's code) | compiled when the game starts; turns on and off at once |
| changes code while you hold buttons (`8...` / `21000000` / `20000000`) | compiled too; active while the buttons are held |
| `{master}` code | always on |

The port runs the game as compiled C, not as ARM instructions, so a cheat cannot rewrite code while the game runs.
Instead, the game compiles the code cheats of the mods folder when it starts and one is new or edited
([New and changed code](#new-and-changed-code)).

Extended opcodes (`C...`, `F...`) are not supported. The Cheats tab shows them greyed out with the reason.

## Code patches (ExeFS)

The game reads code patches from a mod's `exefs` folder (`.pchtxt`, `.ips`, IPS32) and from
`atmosphere\exefs_patches\<name>\*.ips`. A patch is used only if it targets this game version:

- In a `.pchtxt` file, the `@nsobid-` line must name main's build id. For 3.0.1 that is
  `4F5C96E2D97F45AC288BC67613EBEF0A`. Trailing zeros can be left out.
- An `.ips` file must be named after that build id.

Code patches are compiled the same way as code cheats, when the game starts after you add or change one
([New and changed code](#new-and-changed-code)). If that fails, the whole mod stays off, because its other files may
depend on the patch. The Mods tab tells you when this happens.

A patch file may also change main's data (numbers and tables in `.rodata`, `.data` or `.bss`), alone or beside code. The
game stores those bytes when it starts, before its code runs, while the mod is on. Data the port cannot take: pointers the loader fills
in, the linker's own tables, and jump tables, whose targets are compiled into the code. A file that writes those is
refused with the reason.

When a patch changes an instruction the port patches too, the port's patch set that holds it stays off while the mod is
on (the log says `mods: <mod> replaces the port's patch set <set>; it stays off`), and the port's settings do not turn
it back on. A patch that sets the game's frame size (it replaces the port's `xc2size`), as 21:9 mods do, wins over the
port's resolution setting. The port reads that size from the patched code before the game starts. It gives the game the
graphics memory the size needs, as the emulators' larger memory layout does. It also fits the interface and the markers
to that size, as it does for its own resolution setting. With **Fit the interface to wide screens** on (`hud_center`,
the default), the HUD then reaches the screen's edges instead of keeping to a 16:9 area at the left.

The whole mod also stays off when:

- the port cannot apply one of its patch files (the Mods tab says why), or
- it brings its own code modules (`exefs\subsdk*` plugins or a replaced `exefs\main`). The port cannot load those.

Patches for 2.0.0 or any other version have a different build id, and the Mods tab lists them as made for another
version. Renaming them does not help: their offsets point at different code in 3.0.1.

## New and changed code

Nothing here needs the setup, your game files or the keys: put a mod in the folder, or change one, and start the game.
Files in `romfs` and cheats that write memory work as they are. New or changed code patches and code cheats are compiled
first: the game start takes a few seconds longer that once (about 1 s plus the compiler, which works only on the game
functions the mod changes). A progress bar shows it in the console window that opens with the game; a game started
without a console (a Linux desktop launcher, a launcher that hides it) shows nothing. Switching a mod on or off compiles
nothing.

- If something cannot be built, the game starts without it and tries again at its next start. The Mods and Cheats tabs
  say so with the reason; the log has the rest.
- `mods_build = off` under `[mods]` in `xc2.ini` turns it off.
- On Windows this uses `build-kit` and `build-cache` in the game folder. Keep them; you can delete the setup's folder
  and move the game folder. On Linux keep the AppImage file where it is.
- A game folder from a release before this one gets it when you run the new setup on it once.

## Make a mod

### Replace or add a file

1. Find the file and where the game looks for it. Set `XC2_TRACE=fs` as an environment variable, or `trace = fs` under
   `[diagnostics]` in `xc2.ini`. The log then lists every file the game opens, for example `read aoc1:/bdat/common.bdat`
   followed by reads of `bf2.ard`.
2. Get the original file:
   - Loose files (`stream\`) are in the installed `romfs\romfs.bin`.
   - Archived files are inside `bf2.arh` / `bf2.ard`. You need an XC2 archive extractor from the modding community.
   - Add-on content files are in the install's `aoc\<pack>\` folders.
3. Put your file at the same path under `mods\<your mod>\atmosphere\contents\<title id>\romfs\`. For an archived file,
   use an add-on content title id. For a loose file, use `0100E95004038000`, or put it straight under `romfs\`.
4. Restart the game and read the log. `mods: <your mod>: on, ...` lists what the game found. With `XC2_TRACE=fs`, the
   line `read from a mod <path>` (add-on content) or `rom from an overlay <path>` (base game) shows the game reading
   your file.

### Write a code patch

An IPSwitch file for 3.0.1:

```
@nsobid-4F5C96E2D97F45AC288BC67613EBEF0A
@flag offset_shift 0x100
@enabled
// <offset in main> <bytes in memory order>
00708B4C 81020091
@stop
```

`offset_shift 0x100` makes offsets count from the start of main. Without it, offsets include the 0x100-byte NSO header,
as in IPS files.

Each replaced instruction becomes a switchable alternative in the compiled code. A patch must follow these rules, or the
file is marked unsupported:

- Do not replace a `br`, `blr` or `ret` instruction.
- A replacement may end in a branch (`b`, `bl`, `b.cond`, `cbz`, `tbz`, `ret`). Only its last instruction may branch.
- A replacement must set the CPU flags the same way as the original.
- A branch into a code cave (code the file writes into main's zero padding) is copied in place of the branch. The cave
  itself may not contain branches or pc-relative instructions.
- Any other branch must stay inside the function or go to the start of one. A branch into a code cave that the same
  cheat or file does not write is refused: each cheat must bring its own cave, even when another cheat writes the same
  one.

## Troubleshooting

To find the log, open the Advanced tab and choose **Open log folder**. At start the log has one line per mod:

| Log line | Meaning |
|---|---|
| `mods: <name>: on, romfs aoc 1, ok` | in use: base game files and add-on content pack 1 files |
| `... empty` | no `romfs`, `exefs` or `cheats` files where the game looks. Check the folder depth. |
| `... ExeFS patches could not be built` | `mods_build` is off, or the lines after `modcode:` say why |
| `... its ExeFS patches are for another game version` | the patch is not for 3.0.1 |
| `... has a code module (subsdk or main), not supported` | the mod needs a code plugin the port cannot load |
| `mods: <name>: N add-on content files (...), M overridden by <other>` | a higher mod replaces M of these files, under any pack |
| `mods: code at main+<offset>: <mod>'s patch runs, <other>'s does not` | two mods change one instruction; the higher one's runs |
| `mods: <name>: its files for add-on content pack N are not used` | install that pack, or move the files under an installed pack's title |
| `mods: <name>: left out <folder>` | a title id folder holds several emulator mod folders: put each into `mods` on its own |
| `cheats: ... N not built` | code cheats that could not be built |
| `modcode: ... exit code N` | the compile of new or changed code ran; the lines after it are its output |
| `modcode: N functions and M patch sets of mods loaded, K functions in use` | the game runs these functions of your mods in place of its own |

## For developers

The mod loader is in `runtime/mods.c` (finding mods), `runtime/romfs.c` and `runtime/fs_host.c` (serving their files)
and `runtime/cheats.c` (cheats). `runtime/modcode.c` runs `tools/mod_code.py`, which makes the code cheats and patches
(`tools/cheats.py`, `tools/exefs_patches.py`) into a library of the changed functions; `runtime/fnhook.c` sends their
calls there. A source build does the same with the tools it was built with. `XC2_MODS_BUILD=always` runs it at every
start and takes the checkout's own patch table (`recomp/patches-v301.txt`) as it is now, so an edit of the port's patches
can be tried without lifting and linking the game again.
