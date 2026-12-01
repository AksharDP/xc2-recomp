// The debug console (dbgcon.c), on with XC2_DEBUG_CONSOLE=<folder>: commands read from <folder>/cmd.txt while the game
// runs, for finding and reaching places and enemies in test runs (docs/building.md, "Debug console").
#pragma once
#include <stddef.h>
#include <stdint.h>

void dbgcon_init(void);                              // boot.c rt_boot, before fnhook_install: its hook
int dbgcon_frame(uint64_t n, char *shot, size_t len);   // boot.c rt_frame_presented, each present: runs the commands;
                                                     // 1 with a path in shot when this present is to be saved
int dbgcon_hold(char *buttons, size_t len);          // input.c: 1 while a hold command lasts, with its buttons and sticks
