# Controls

Enable **Gamepad only** on the Controls tab or set `gamepad_only = 1` under `[input]` to ignore
keyboard and mouse gameplay input while a controller is connected. The mouse is released and
F1 still opens Settings. Unplugging the controller restores keyboard and mouse gameplay.
Leave this off to use all three together.

Input comes from the first SDL3 gamepad, the keyboard and the mouse, merged into one Switch controller (`runtime/input_win.c`). Buttons are ORed; each stick takes the source with the larger deflection. Keys and mouse buttons count only while the game window is in the foreground. `XC2_INPUT=none` disables both (automated runs). `XC2_*` settings can also be set in `xc2.ini` next to `xc2.exe` (`input = none`, `motion = 0`, `rumble = 0`); the environment overrides the file. `XC2_RUMBLE_STRENGTH` is the rumble strength in percent (0 to 300, default 130; 0 is the same as `rumble = 0`). `XC2_RUMBLE_CURVE` is the exponent applied to the amplitude before the strength (0.2 to 1.5, default 0.6; lower makes weak pulses stronger, 1 is linear). `XC2_RUMBLE_TRIGGERS=1` also drives the impulse triggers of an Xbox pad.

On Linux, set `pad_background` under `[input]` and restart to control gamepad input while
another window has focus. `default` keeps SDL's existing behavior. `1` allows background play
and `0` pauses gamepad input while unfocused. Use `auto` to allow background play except when
Steam sets `SteamGameId` or `SteamOverlayGameId`, so presses intended for Steam menus stay out
of the game when those menus take focus. SDL environment hints take precedence. Keyboard,
mouse and Windows behavior are unchanged.

`XC2_PAD_LAYOUT` (`pad_layout`, the *Button layout* row on the Controls tab, live) picks which face button is Switch A:

- `nintendo`: by position, as on a Switch (the table below).
- `xbox`: south A, east B, west X, north Y, as an Xbox pad labels them; on a PlayStation pad cross is A, circle B, square X, triangle Y.
- `auto` (default): `nintendo` for a pad whose east button SDL reports labelled A (Switch Pro Controller, Nintendo-layout pads), `xbox` for the others.

The log names the layout in effect (`input: gamepad layout ...`); the menu shows it under *Automatic*.

`XC2_PROMPTS` (`prompts`, the *Button prompts* row) picks the icons the game's prompts draw: `xbox`, `playstation`, `keyboard` (the keys bound, see below), `switch` (the game's own) or `auto`. That covers the controls pages the D-pad opens in the field as well: their labels show the set's icons for the keys or controller buttons bound (below), while the console drawn on them stays a Switch and the headings "While holding down L/R", which are part of the picture, keep the Switch letter. A redrawn set also moves the tutorial lines that mean a stick click to the game's click icon, so "press" the right stick shows C and not the mouse; `tools/xc2_prompts.py` writes both, and `switch` leaves the text as it is.

The Xbox and PlayStation prompts follow the layout and, from the next start, the controller buttons bound (see Remapping): a Switch button shows the icon of the first gamepad input it is bound to. With a PlayStation pad on the Xbox layout, for example, binding the face buttons by position (`bind_A = pad:east`, `bind_B = pad:south`, `bind_X = pad:north`, `bind_Y = pad:west`) puts the battle arts on triangle, square and cross and the prompts show those. Any input with an icon works, a shoulder, trigger or D-pad one too: the battle palette, the button challenge discs, the round B prompt and the controls pages draw it as they draw the keyboard's keys, a palette button in the brand colour of the icon's button (the Xbox colours, the PlayStation shapes' colours, teal for the rest). The setup draws each layout's default buttons (`prompts/<set>/`); for other bindings `runtime/prompts_keys.c` draws the set again at start into `prompts/xbox_bound/` or `prompts/playstation_bound/`, from the game's layouts, controls pages and the icons the setup keeps in `prompts/keys/`; a setup older than this keeps the layout's default buttons until it is run again. A button bound only to a paddle or to nothing keeps the icon of its default input. HOME shows the Xbox button on the Xbox set, while the PlayStation set keeps the game's house, as the PlayStation icons have no PS button; SL and SR, which only a Joy-Con has, keep the game's icons.

The keyboard prompts follow the `bind_` lines (see Remapping) from the next start, as the game loads its prompt art once. A button shows its first key, or its first mouse button when it has no key (ZL shows Z, not the right mouse button); the movement prompt shows the four `LSTICK_` keys, the D-pad prompts the `UP DOWN LEFT RIGHT` keys, and the camera prompt stays the mouse. A button without a key keeps the game's own icon. A punctuation key shows the character the keyboard layout in use puts there, as the remapping rows name it, when there is an icon for it (`: ! ? * + < > ^ " _` and the US ones); otherwise its US character. Numpad digits show the plain digit, and right Shift and Ctrl the plain key. The setup draws the default keys (`prompts/keyboard/`); for other bindings `runtime/prompts_keys.c` draws the set again at start into `prompts/keyboard_bound/`, from the game's layouts and the key icons the setup keeps in `prompts/keys/`. A setup older than this has no `prompts/keys/`: run it again, or the prompts keep the default keys. The game takes these files through its add-on content; with none installed the port lists an empty pack of its own for this, which unlocks nothing and leaves saves as they are.

The table lists where each Switch button sits; what it does is the game's own (XC2's in-game prompts show it).

| Switch | Gamepad (by position, Nintendo layout) | Keyboard and mouse |
|---|---|---|
| Left stick | left stick | W A S D |
| Right stick | right stick | mouse; arrow keys as a second source |
| Y | west | left mouse button |
| ZL | left trigger (over 50%) | right mouse button, Z |
| ZR | right trigger (over 50%) | F, X |
| X | north | Space |
| B | south | Left Shift |
| A | east | E |
| L | left shoulder | Q |
| R | right shoulder | R |
| Left stick click | left stick click | Left Ctrl |
| Right stick click | right stick click | C |
| D-pad left, up, right, down | D-pad | 1 2 3 4 |
| Plus | Start | Tab |
| Minus | Back | M |

Esc is unbound in the game; it opens the settings menu and releases the mouse cursor (see Mouse camera). Z and X duplicate ZL and ZR so menu pages turn with two neighbouring keys; the menu tabs (L, R) are Q and R. The mouse wheel is unbound. The bindings are the tables of `input_map` in `runtime/input_map.c`: the keys (platform-neutral key ids) and one gamepad table per layout (gamepad inputs by position); `runtime/input_win.c` translates Win32 virtual keys and SDL buttons.

## Window keys

| Key | Gamepad | Action |
|---|---|---|
| F1 or Esc | Minus and Plus together | open or close the settings menu; the game gets no input while it is open |
| F10 | L3 + R3 (both stick clicks) | performance overlay: off, frame rate, full panel |
| F11 | | borderless fullscreen on or off, saved to `xc2.ini` |
| | Capture (Switch Pro Controller, Joy-Con), Share (Xbox Series), microphone button (DualSense) | screenshot |

A screenshot is the next presented frame as the window shows it, without the black bars around the picture, the settings menu or the performance overlay. It goes to `screenshots\xc2-YYYYMMDD-HHMMSS.png` next to `xc2.exe` (local time; `-2`, `-3` and so on after a name already taken), and the log gets one `gfx: screenshot` line with the path, size and the time the file took. The picture is copied on the present thread and encoded by a thread of its own (a compressed RGB PNG, about 0.15 s for 1280x720 and a second or two for 4K), so a press costs the game at most one wait for the GPU. The frame that takes a press drops it, with a log line, when two shots are still waiting to be written at that moment or the press is more than 2 s old (a minimised window); presses before the same frame make one shot. A folder that cannot be written logs `png: cannot write` and the game goes on; a file is renamed into place only once complete, so a name never holds part of a picture. Closing the game waits up to 5 s for shots already taken. The button is SDL's `MISC1`, which cannot be bound and never reaches the game; a controller that does not report it (an Xbox pad through XInput, or one behind Steam Input) cannot take screenshots this way. The keyboard has no screenshot key: F12 is a game key here, and the system's own capture (Win+Alt+PrtScn) or Steam's works on the window.

The Minus+Plus combo never reaches the game. In the menu the arrow keys, the D-pad or the left stick move, Enter or A selects, Q and E or L and R switch tabs, Esc or B goes back (Switch button names, as in the table above).

## Remapping

The *Controls* tab of the settings menu lists, under the button layout, every Switch button and the eight stick directions the keys drive (movement and camera), each with two key cells and a controller cell. Select a cell, press A or Enter, then press the new key, mouse button or controller button; Esc or five seconds without a press cancel, and a controller button cancels a key cell. Delete, Backspace or X clears the selected cell. A key another action has moves to the new one (the description names the action it left); a controller button swaps with the one it replaces. A remapped controller button is physical: from then on the face buttons (A B X Y) stay where they are in both layouts, until the buttons are put back as the layout in use has them or *Reset all buttons* is chosen. F1, F8, F10, F11 and Esc cannot be bound (the menu, the flight recorder and the window keep them). Punctuation keys are named by their place on a US keyboard; the menu shows the character the keyboard layout in use puts there.

The tab writes `xc2.ini` lines, one per Switch button or stick direction: `bind_<button> = <entry>, <entry>, ...`. The button is `A B X Y L R ZL ZR PLUS MINUS LEFT UP RIGHT DOWN LCLICK RCLICK`, or a stick direction `LSTICK_LEFT LSTICK_UP LSTICK_RIGHT LSTICK_DOWN` (movement, W A S D by default) and `RSTICK_...` (camera, the arrow keys). An entry is `pad:<name>` or `key:<name>`:

- pad names: `south east west north l r zl zr start back lstick rstick dpad_left dpad_up dpad_right dpad_down lpaddle1 rpaddle1 lpaddle2 rpaddle2` (`zl`, `zr` are the triggers; the paddles are the back buttons of an Xbox Elite, DualSense Edge or Steam Controller, upper pair 1, lower pair 2, and no Switch button has them by default)
- key names: `a` to `z`, `0` to `9`, `f2` to `f7`, `f9`, `f12`, `num0` to `num9`, `space tab enter backspace lshift rshift lctrl rctrl lalt capslock insert delete home end pageup pagedown up down left right`, `num_add num_sub num_mul num_div num_decimal`, `minus equals lbracket rbracket semicolon apostrophe comma period slash backslash grave`, `mouse_l mouse_r mouse_m mouse_x1 mouse_x2`
- `key:default` and `pad:default` keep that part's defaults (`pad:default` is each layout's own button).
- `none` leaves the button unbound.

A line replaces every default of that button, pad and keyboard, so list the keys you still want or use `key:default`. Pad names are physical positions, so a line means the same in both layouts and replaces the layout's own button for that Switch button. Stick directions take keys only: the controller's sticks and the mouse camera always work. Buttons without a line keep the table above. Names are case-insensitive. An invalid entry logs one `input: bind ...` line and is skipped; a line without a valid entry changes nothing. The `XC2_BIND_<button>` environment variables work like any other setting. A changed line applies at once (`runtime/input_win.c` builds the tables again at its next poll).

A pad that reports its face buttons swapped (A/B and X/Y, as some GuliKit models do) is fixed with:

```
bind_A = pad:south, key:E
bind_B = pad:east, key:lshift
bind_X = pad:west, key:space
bind_Y = pad:north, key:mouse_l
```

## Mouse camera

Mouse motion (raw input) becomes right-stick deflection. Each presented frame takes the counts moved since the last frame, divides by the frame time and sets the deflection to `counts per second * XC2_MOUSE_SENS / 3000` of full, held for that frame, so the turn rate does not depend on the frame rate. This is not mouselook: the game's stick curve and dead zone still apply, so very slow movements do nothing. A stick sample stops at full deflection, so past it the camera's yaw and pitch speeds are scaled instead, up to 8 times: fast movements follow the sensitivity too. The mouse deflection competes with the gamepad and arrow keys by the larger-deflection rule.

`XC2_MOUSE_SENS` (0 to 10, default 1; higher turns faster, 0 turns the mouse camera and the cursor capture off). While the window is the foreground window the cursor is hidden and confined to the client area. It is released on focus loss, minimise, while F11 changes the window, during a size or move loop and while a text entry is open. Esc releases it by hand: the cursor shows, the mouse camera and mouse buttons stop, and the window can be moved, minimised or closed. A mouse click inside the client area captures it again; that click does not reach the game. Activating the window by a click on its title bar or border does not capture, so it can be dragged or closed right away; Alt+Tab or a click in the client area captures as before. `XC2_INPUT=none` disables the capture too.

`XC2_STICK_DEADZONE` (0 to 50, default 8) is the gamepad stick dead zone in percent of full deflection, the same for both sticks. It is round: a stick inside the circle reads centred, and the rest of its travel is scaled to start at 0 at the edge, so full deflection still reaches full. Raise it for a stick that drifts. The game's own dead zone applies after it. `XC2_LSTICK_DEADZONE` and `XC2_RSTICK_DEADZONE` (the *Left/Right stick dead zone* rows on the Controls tab) set one stick each and fall back to `XC2_STICK_DEADZONE` while unset, so a worn stick can get a larger zone than the other. With a gamepad connected each row shows its stick's deflection now, before the dead zone (*stick now*): let go of the stick and set the row a few percent above the value it rests at.

`XC2_WALK_KEY` (a key name as in the bind lines, default `none`) and `XC2_WALK_SCALE` (0.2 to 0.9, default 0.51; the *Walk key* and *Walk scale* rows): while the key is held, the keyboard's stick samples are scaled to that fraction of full tilt, so the keyboard can walk as well as run. The gamepad and the mouse camera keep their own values. The default is just above half because 32767 * 0.5 is one short of the 16384 the stick direction bits need. The menu and the text entry keep the game's input blocked after they close until every button is up and every stick axis is centred, so a part-way keyboard tilt does not leak through either.

`XC2_TEST_PAD=<lx>,<ly>,<rx>,<ry>` (test runs) attaches an SDL virtual gamepad before the first scan whose sticks rest at these raw SDL axis values (-32768..32767, down is +y). It goes through the same mapping and dead zone as a real pad, so drift and full deflection can be checked without a controller.

The stick direction bits (`StickLLeft` to `StickRDown`) are derived from the sticks at 50% deflection. A gamepad plugged in later is picked up within one second; with none connected the log says `input: no gamepad`.

## Scripted input

`XC2_INPUT_SCRIPT=<file>` replays presses. It is ORed with real input and still applies under `XC2_INPUT=none`. Use one event per line. Leading spaces and tabs and an optional UTF-8 BOM at the start of the file are accepted. `#` starts a comment.

```
<frame> <button> [hold_frames]            # A B X Y L R ZL ZR PLUS MINUS LEFT UP RIGHT DOWN LCLICK RCLICK CAPTURE; hold defaults to 4
<frame> LSTICK|RSTICK <x> <y> [hold_frames]   # -32767..32767, up is +y
@<ms> <button> [hold_ms]                  # timed on the world clock
@<ms> LSTICK|RSTICK <x> <y> [hold_ms]
```

`<frame>` counts 60 Hz ticks of game time since the first present. `@<ms>` counts milliseconds of the world clock,
which also starts at the first present. Both clocks include the title screen and loading; neither detects when a
save finishes loading. A different load duration can therefore shift later scripted actions. Tick and timed events
remain active together in a mixed script. A timed event missed between input polls applies once; an expired tick
event is skipped. Each event logs once (`input: script frame N tick T: A`). `CAPTURE` presses the Capture button, so a script can take screenshots; it is not recorded. `tools/input/load_save.txt` loads the first save from the title screen.

`XC2_INPUT_RECORD=<file>` (`input_record` in `xc2.ini`, or Input recording in the menu) writes the merged input in the same format, one line per button press and per stick segment: events before the world clock starts by tick, the rest timed; a button or stick held at the first present is cut there and goes on as a timed event. The file replays as a script, which makes it the repro to attach to a bug report.

## RenderDoc capture (unverified)

`XC2_RDOC=<frame>[,...]` (`runtime/rdoc_win.c`; `XC2_RDOC_DIR`, `XC2_RDOC_DLL`) loads RenderDoc before `vkCreateInstance`. RenderDoc hides `VK_EXT_external_memory_host`, which the back end uses for guest pool imports (`runtime/vk_memory.c`); without it the device choice now falls back to shadow storage (host-visible copies of the pools, `vk_require.h`), which should let a capture start. Not yet tried under RenderDoc.
