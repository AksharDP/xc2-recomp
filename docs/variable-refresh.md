# Monitor-relative frame pacing

The Frame rate limit row offers Monitor rate minus 3 FPS (`fps_limit = display-margin` in `xc2.ini`). It caps
rendered frames three FPS below the window monitor's reported refresh rate, within the existing 30–360 FPS limits.
For example, 59.94 Hz gives 56.94 FPS, 144 Hz gives 141 FPS, and 240 Hz gives 237 FPS. The calculation uses the
fractional rate and follows a monitor move or display-mode change without restarting or rewriting the setting.
If the monitor rate is unknown, it uses a 60 Hz reference, giving 57 FPS. At or below 33 Hz the 30 FPS minimum
reduces or eliminates the margin. The existing default and fixed-rate choices are unchanged.

This is a pacing control for a display/driver with adaptive sync already configured, not a VRR enable switch or
detection mechanism. NVIDIA's [Max Frame Rate guidance](https://nvidia.custhelp.com/app/answers/detail/a_id/4958)
recommends a cap slightly below the maximum display refresh to remain within its VRR range. Three FPS is this
application's explicit initial margin, not a guarantee of staying inside every display's VRR range or of never
overshooting with timer/driver scheduling. No lower VRR bound, low-frame-rate compensation or active panel state
is inferred from the nominal refresh rate.

Actual variable refresh depends on the panel, connection, OS, compositor and driver. FIFO, FIFO Relaxed, Mailbox or
Immediate availability alone does not prove VRR is active. Vulkan describes fixed and variable refresh separately from
the presentation-mode choice ([WSI specification](https://docs.vulkan.org/spec/latest/chapters/VK_KHR_surface/wsi.html)).
When supported by the Vulkan surface, `vk_present = fifo-relaxed` (`VK_PRESENT_MODE_FIFO_RELAXED_KHR`) is also selectable
under Presentation. Late frames may tear. Unsupported requests fall back to `fifo`. This pacing option does not override driver settings or
change the game's 60 Hz virtual-vsync event.
The existing cutscene/movie timing and real-time stepping remain in effect. Without the game's real-time timing
patches, the existing 60 FPS ceiling still applies.

The cap applies to rendered game frames. Frame generation can insert additional presented frames, so this choice
does not keep generated output below the display ceiling; use a suitable fixed limit around half the display rate
when generating one extra frame. It also cannot guarantee pacing when a driver/compositor adds its own limit.

## Checking the result

Run `python tests/frame_limit_test.py` for fractional and low rates, live monitor changes, fixed and legacy
limits, and cutscene timing. Run `python tests/present_modes_test.py` for mode selection and fallback.
In a live run, compare the monitor rate in the log with the frame rate limit. The initial 57 FPS estimate
can appear before the window opens. The Screen tab reports the presentation mode in use if it differs
from the request. A selected cap is a ceiling. Rendering work may keep the frame rate below it.

To verify physical adaptive sync, check the display's live refresh indicator while varying the frame rate
within its supported range. A nominal refresh rate in the log cannot confirm that the panel is following it.
