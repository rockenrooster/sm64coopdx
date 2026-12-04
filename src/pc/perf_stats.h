#ifndef PERF_STATS_H
#define PERF_STATS_H

// Opt-in frame/phase timing log. Off unless SM64_PERF=1 (env) or, on Android,
// `adb shell setprop debug.sm64.perf 1` before launch. Prints one summary per
// window (5 s) to stdout / logcat tag "sm64perf".

#include <stdbool.h>
#include <stdint.h>

enum PerfPhase {
    // once per 30 Hz game tick
    PERF_NETWORK,
    PERF_GAME,
    PERF_LUA,
    PERF_AUDIO,
    // once per presented frame
    PERF_INTERP,
    PERF_GFX,     // display list -> GL calls (gfx_run)
    PERF_FLUSH,   // gfx_end_frame_render
    PERF_SWAP,    // gfx_display_frame (eglSwapBuffers / SwapWindow)
    PERF_FRAME,   // swap return to swap return
    PERF_PHASE_MAX
};

struct PerfCounters {
    uint32_t draws;
    uint32_t tris;
    uint32_t bytes;
    uint32_t programs;
    uint32_t tex_uploads;
    uint32_t shader_compiles;
};

extern bool gPerfStats;
extern struct PerfCounters gPerfCounters;

void perf_stats_init(void);
uint64_t perf_now_ns(void);
void perf_stats_add(enum PerfPhase phase, uint64_t ns);
void perf_stats_frame_end(void);

#define PERF_EXTENT(_phase, _f) { \
    uint64_t _perf_t0 = gPerfStats ? perf_now_ns() : 0; \
    _f(); \
    if (gPerfStats) { perf_stats_add(_phase, perf_now_ns() - _perf_t0); } \
}

#endif
