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
    PERF_GFX,     // display list -> GL calls (gfx_run); with the render thread: -> recorded calls
    PERF_FLUSH,   // gfx_end_frame_render
    PERF_SWAP,    // gfx_display_frame (eglSwapBuffers / SwapWindow); render thread: wait for a free frame
    PERF_FRAME,   // swap return to swap return
    PERF_STEP,    // game time from one presented frame to the next: even steps are smooth motion (printed with its p5)
    PERF_PHASE_MAX
};

// Render thread (gfx_rthread.c), its own line ("rt ...") from its own thread
enum PerfRtPhase {
    PERF_RT_EXEC,    // replaying a frame's GL calls
    PERF_RT_SWAP,    // eglSwapBuffers
    PERF_RT_IDLE,    // waiting for the game thread's next frame
    PERF_RT_ACQUIRE, // start_frame: with vsync, the wait for a window buffer (not counted in exec)
    PERF_RT_LATENCY, // from the game thread beginning a frame to that frame's swap returning
    PERF_RT_COMPILE, // one sample per shader program built
    PERF_RT_TEXUP,   // one sample per texture uploaded
    PERF_RT_PUMP,    // pumping the SDL events (Android) and the frame hand-over bookkeeping
    PERF_RT_PRESENT, // swap return to swap return: the frame time on screen
    PERF_RT_PHASE_MAX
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
// For measuring one change against itself in one run: SM64_AB_PERF=2 (Android: `setprop
// debug.sm64.abperf 2`) sets bit 0 of this in every other window of the perf log ("[off]" / "[on]"
// lines), 3 bit 1 and so on up to 9; the code being measured takes its old path while its bit is
// set. Game thread only. Else always 0.
extern unsigned gPerfExperimentOff;

void perf_stats_init(void);
// A numeric switch, read where it is called: the environment variable `env`, else on Android the
// system property `prop` (`adb shell setprop <prop> <n>` before launch), else `def`.
int perf_read_setting(const char *env, const char *prop, int def);
// One line to where the perf log goes: logcat tag "sm64perf" on Android, else stdout ("sm64perf ...").
void perf_log_line(const char *line);
uint64_t perf_now_ns(void);
void perf_stats_add(enum PerfPhase phase, uint64_t ns);
void perf_stats_frame_end(void);
// The main loop begins: frame and window times count from here (not from start-up).
void perf_stats_main_loop_start(void);

void perf_rt_add(enum PerfRtPhase phase, uint64_t ns);
// One frame of the render thread, for its hitch line (a present later than the hitch threshold):
// where its time went, what it built, and how long the game thread took to record it.
struct PerfRtFrame {
    uint64_t idleNs, acquireNs, execNs, swapNs;
    uint64_t compileNs, texupNs;
    uint32_t compiles, texups;
    uint64_t recordNs; // the game thread: beginning the frame -> submitting it
    uint64_t queuedNs; // submitted -> the render thread taking it
    // the render thread's CPU time in exec / swap / the texture uploads, and the core it ran on with that
    // core's clock (kHz, -1: unknown) when the frame began and after its swap
    uint64_t execCpuNs, swapCpuNs, texupCpuNs;
    int coreStart, coreEnd, khzStart, khzEnd;
};
void perf_rt_frame_end(const struct PerfRtFrame *frame);
uint64_t perf_thread_cpu_ns(void); // this thread's CPU time
int perf_core(void);               // the core this thread runs on (-1: unknown)
int perf_core_khz(int core);       // its clock (kHz), when debug.sm64.cpufreq / SM64_CPUFREQ is 1; else -1

#define PERF_EXTENT(_phase, _f) { \
    uint64_t _perf_t0 = gPerfStats ? perf_now_ns() : 0; \
    _f(); \
    if (gPerfStats) { perf_stats_add(_phase, perf_now_ns() - _perf_t0); } \
}

#endif
