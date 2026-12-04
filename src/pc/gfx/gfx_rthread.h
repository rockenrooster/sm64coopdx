#ifndef GFX_RTHREAD_H
#define GFX_RTHREAD_H

// Render thread for the OpenGL renderer. The game thread still interprets the display lists
// (gfx_pc.c) but its rendering API calls are recorded, one buffer per frame, and a second thread
// replays them into GL and presents. The GL driver's work and the blocking eglSwapBuffers then
// overlap with the next frame's game / interpolation / display list work.
//
// On by default on Android; `adb shell setprop debug.sm64.rthread 0` (or SM64_RENDER_THREAD=0)
// turns it off, SM64_RENDER_THREAD=1 turns it on elsewhere. How many frames the game thread may
// run ahead of the screen: debug.sm64.rtahead / SM64_RT_AHEAD (default 1 with vsync, 2 without).
// debug.sm64.rtlate / SM64_RT_LATE (default 1): with vsync, the game thread begins a frame only once the
// render thread has the window buffer of the frame before (0: as soon as that frame is handed over,
// about one refresh more input latency).
// Benchmark switches (default 0), for CPU-cost runs with vsync off and an unlimited frame rate:
// debug.sm64.rtskip / SM64_RT_SKIP N: draw and swap at most N frames per screen refresh (of the others
// only the state changes run), so that the frame rate is not bound by the display's buffer queue;
// debug.sm64.rtspin / SM64_RT_SPIN 1: the game thread waits for the render thread by spinning, which
// keeps the CPU clock at its top frequency.

#include <stdbool.h>

struct GfxRenderingAPI;

bool gfx_rthread_wanted(void);
// Perf log: the game thread begins the next frame now (after the frame limiter's sleep), not when it
// handed the last one over.
void gfx_rthread_frame_begin(void);
// Call with the GL context current on this thread, after gl_api->init(). Returns the API to
// render through from now on (the recording one), or gl_api if the thread could not start.
struct GfxRenderingAPI *gfx_rthread_start(struct GfxRenderingAPI *gl_api);
// Replays everything recorded, stops the thread and makes the context current on the caller.
void gfx_rthread_stop(void);
bool gfx_rthread_active(void);
// Ends the frame being recorded: the render thread swaps after replaying it.
void gfx_rthread_present(void);
void gfx_rthread_set_swap_interval(int interval);
// Crash handler: get the context onto the crashing thread so it can draw the crash screen.
void gfx_rthread_on_crash(void);

#endif
