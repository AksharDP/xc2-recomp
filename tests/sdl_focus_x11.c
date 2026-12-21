// Linux, isolated display only. Build with SDL3 and the X11 test libraries.
// clang -O2 -ffunction-sections -fdata-sections -Wl,--gc-sections -Iruntime -I"$VMA_INCLUDE" tests/sdl_focus_x11.c
//     runtime/input_sdl.c runtime/platform/{linux,common}.c -lSDL3 -lXtst -lX11 -lpthread -lm -o /tmp/focus
// xvfb-run -a env XC2_TEST_XVFB=1 SDL_VIDEO_DRIVER=x11 /tmp/focus
#include <SDL3/SDL.h>
#include <X11/Xlib.h>
#include <X11/extensions/XTest.h>
#include <X11/keysym.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "input_wsys.h"
#include "input_sdl.h"
#include "input_map.h"

int input_cursor_allowed(void) { return 0; }
void rt_log(const char *fmt, ...) {}

static Display *display;

static void pump(void) {
    XSync(display, False);
    SDL_Delay(25);
    SDL_Event event;
    while (SDL_PollEvent(&event)) input_sdl_event(&event);
    input_sdl_timeout();
}

static void focus(Window target) {
    XSetInputFocus(display, target, RevertToParent, CurrentTime);
    pump();
}

static void key(KeySym symbol, int down) {
    assert(XTestFakeKeyEvent(display, XKeysymToKeycode(display, symbol), down, 0));
    pump();
}

int main(void) {
    const char *test = getenv("XC2_TEST_XVFB");
    if (!test || strcmp(test, "1")) return 77;
    assert(SDL_Init(SDL_INIT_VIDEO));
    SDL_Window *w = SDL_CreateWindow("input-test", 320, 240, 0);
    assert(w);
    SDL_PropertiesID props = SDL_GetWindowProperties(w);
    display = SDL_GetPointerProperty(props, SDL_PROP_WINDOW_X11_DISPLAY_POINTER, NULL);
    Window game = SDL_GetNumberProperty(props, SDL_PROP_WINDOW_X11_WINDOW_NUMBER, 0);
    assert(game && display);
    Window other = XCreateSimpleWindow(display, DefaultRootWindow(display), 360, 10, 64, 64, 0, 0, 0);
    XMapWindow(display, other);
    input_sdl_window(w);
    focus(game);
    key(XK_w, True);
    assert(ikb_take(KEY_W));
    focus(other);
    assert(!ikb_foreground() && !ikb_take(KEY_W));
    key(XK_e, True);
    focus(game);
    assert(ikb_foreground() && ikb_down(KEY_W));
    assert(!ikb_take(KEY_E));
    key(XK_w, False);
    assert(!ikb_take(KEY_W) && input_sdl_timeout() == 100);
    key(XK_e, False);

    key(XK_w, True);
    focus(other);
    key(XK_w, False);
    focus(game);
    assert(!ikb_take(KEY_W) && input_sdl_timeout() == 100);
    XDestroyWindow(display, other);
    SDL_DestroyWindow(w);
    SDL_Quit();
    puts("Held movement, release outside the window and foreign keys passed");
}
