#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE // sched_getcpu
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#include <windows.h>
#endif
#ifdef __linux__
#include <fcntl.h>
#include <sched.h>
#include <unistd.h>
#endif
#ifdef __ANDROID__
#include <android/log.h>
#include <sys/system_properties.h>
#endif

#include "perf_stats.h"
#include "gfx/gfx_rthread.h"

bool gPerfStats = false;
extern bool gGfxLegacy;
extern int16_t gCurrLevelNum;
static bool sAbPerf; // alternate old / new renderer code paths per window (same-run A/B)
unsigned gPerfExperimentOff = 0;
static unsigned sAbExperiment; // the bit of gPerfExperimentOff to alternate per window (same-run A/B of one change); 0: none
struct PerfCounters gPerfCounters = { 0 };

#define PERF_WINDOW_NS 5000000000ULL
#define PERF_MAX_SAMPLES 2048
#define PERF_NUM_COUNTERS (sizeof(struct PerfCounters) / sizeof(uint32_t))

static const char *sPhaseNames[PERF_PHASE_MAX] = {
    "net", "game", "lua", "audio", "interp", "gfx", "flush", "swap", "frame", "step"
};
static const char *sCounterNames[PERF_NUM_COUNTERS] = {
    "draws", "tris", "kB", "progs", "texup", "compiles"
};

static uint32_t sSamples[PERF_PHASE_MAX][PERF_MAX_SAMPLES]; // microseconds
static uint32_t sNumSamples[PERF_PHASE_MAX];
static uint64_t sCounterSum[PERF_NUM_COUNTERS];
static uint32_t sCounterMax[PERF_NUM_COUNTERS];
static uint32_t sFrames;
static uint64_t sWindowStart;
static uint64_t sLastFrameEnd;
static uint64_t sThreadCpuStart;

// Hitch lines: a frame longer than sHitchNs is logged on its own with what it spent its time on
// (SM64_PERF_HITCH_MS / debug.sm64.hitchms, default 25 ms; 0: off), at most HITCH_LINES_PER_WINDOW
// per thread and log window.
#define HITCH_LINES_PER_WINDOW 24
static uint64_t sHitchNs;
static uint64_t sFrameSum[PERF_PHASE_MAX]; // game thread: ns per phase since the last frame end
static int sHitchLines;

uint64_t perf_now_ns(void) {
#ifdef _WIN32
    static LARGE_INTEGER freq;
    LARGE_INTEGER c;
    if (!freq.QuadPart) { QueryPerformanceFrequency(&freq); }
    QueryPerformanceCounter(&c);
    return (uint64_t)((double)c.QuadPart * 1e9 / (double)freq.QuadPart);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
#endif
}

static uint64_t thread_cpu_ns(void) {
#ifdef _WIN32
    FILETIME c, e, k, u;
    if (!GetThreadTimes(GetCurrentThread(), &c, &e, &k, &u)) { return 0; }
    uint64_t kt = ((uint64_t)k.dwHighDateTime << 32) | k.dwLowDateTime;
    uint64_t ut = ((uint64_t)u.dwHighDateTime << 32) | u.dwLowDateTime;
    return (kt + ut) * 100;
#else
    struct timespec ts;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
#endif
}

uint64_t perf_thread_cpu_ns(void) { return thread_cpu_ns(); }

#ifdef __linux__
int perf_core(void) { return sched_getcpu(); }
static int sCoreKhzOn = -1;
static int sCoreKhzFd[16];
int perf_core_khz(int core) {
    if (sCoreKhzOn < 0) {
        sCoreKhzOn = perf_read_setting("SM64_CPUFREQ", "debug.sm64.cpufreq", 0);
        for (int i = 0; i < 16; i++) { sCoreKhzFd[i] = -2; }
    }
    if (!sCoreKhzOn || core < 0 || core >= 16) { return -1; }
    if (sCoreKhzFd[core] == -2) {
        char path[80];
        snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/cpufreq/scaling_cur_freq", core);
        sCoreKhzFd[core] = open(path, O_RDONLY | O_CLOEXEC);
    }
    char buf[24];
    ssize_t n = sCoreKhzFd[core] >= 0 ? pread(sCoreKhzFd[core], buf, sizeof(buf) - 1, 0) : -1;
    if (n <= 0) { return -1; }
    buf[n] = '\0';
    return atoi(buf);
}
#else
int perf_core(void) { return -1; }
int perf_core_khz(int core) { (void)core; return -1; }
#endif

int perf_read_setting(const char *env, const char *prop, int def) {
    const char *e = getenv(env);
    if (e && e[0]) { return atoi(e); }
#ifdef __ANDROID__
    char value[PROP_VALUE_MAX] = { 0 };
    if (__system_property_get(prop, value) > 0 && value[0]) { return atoi(value); }
#else
    (void)prop;
#endif
    return def;
}

void perf_log_line(const char *line) {
#ifdef __ANDROID__
    __android_log_print(ANDROID_LOG_INFO, "sm64perf", "%s", line);
#else
    printf("sm64perf %s\n", line);
    fflush(stdout);
#endif
}

void perf_stats_init(void) {
    const char *env = getenv("SM64_PERF");
    gPerfStats = env && env[0] && env[0] != '0';
#ifdef __ANDROID__
    char prop[PROP_VALUE_MAX] = { 0 };
    if (__system_property_get("debug.sm64.perf", prop) > 0 && prop[0] != '0') { gPerfStats = true; }
    const char *ab = getenv("SM64_AB_PERF");
    if (!ab || !ab[0]) { ab = __system_property_get("debug.sm64.abperf", prop) > 0 ? prop : NULL; }
#else
    const char *ab = getenv("SM64_AB_PERF");
#endif
    if (ab && ab[0] == '1') { sAbPerf = true; }
    if (ab && ab[0] >= '2' && ab[0] <= '9') { sAbExperiment = 1u << (ab[0] - '2'); }
    if (sAbPerf || sAbExperiment) { gPerfStats = true; }
    sHitchNs = (uint64_t)perf_read_setting("SM64_PERF_HITCH_MS", "debug.sm64.hitchms", 25) * 1000000ULL;
    sWindowStart = sLastFrameEnd = perf_now_ns();
    sThreadCpuStart = thread_cpu_ns();
}

void perf_stats_main_loop_start(void) {
    sWindowStart = sLastFrameEnd = perf_now_ns();
    sThreadCpuStart = thread_cpu_ns();
    memset(sFrameSum, 0, sizeof(sFrameSum));
}

void perf_stats_add(enum PerfPhase phase, uint64_t ns) {
    sFrameSum[phase] += ns;
    if (sNumSamples[phase] < PERF_MAX_SAMPLES) {
        sSamples[phase][sNumSamples[phase]++] = (uint32_t)(ns / 1000);
    }
}

static int cmp_u32(const void *a, const void *b) {
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return (x > y) - (x < y);
}

static void perf_stats_print(uint64_t now) {
    char line[1024];
    int len = 0;
    double secs = (now - sWindowStart) / 1e9;
    uint64_t cpu = thread_cpu_ns();
    if (sAbPerf) { len += snprintf(line + len, sizeof(line) - len, "[%s] ", gGfxLegacy ? "old" : "new"); }
    if (sAbExperiment) { len += snprintf(line + len, sizeof(line) - len, "[%s] ", (gPerfExperimentOff & sAbExperiment) ? "off" : "on"); }
    if (gfx_rthread_active()) { len += snprintf(line + len, sizeof(line) - len, "[rthread] "); }
    len += snprintf(line + len, sizeof(line) - len, "lvl %d %.1fs fps %.1f main-cpu %.0f%%",
                    gCurrLevelNum, secs, sFrames / secs, 100.0 * (cpu - sThreadCpuStart) / (double)(now - sWindowStart));
    sThreadCpuStart = cpu;
    double ticks = sNumSamples[PERF_GAME] / secs; // game ticks per second: 30 at the right game speed

    for (int p = 0; p < PERF_PHASE_MAX; p++) {
        uint32_t n = sNumSamples[p];
        if (n == 0) { continue; }
        qsort(sSamples[p], n, sizeof(uint32_t), cmp_u32);
        uint64_t sum = 0;
        for (uint32_t i = 0; i < n; i++) { sum += sSamples[p][i]; }
        len += snprintf(line + len, sizeof(line) - len, " | %s avg %.2f p50 %.2f p95 %.2f max %.2f",
                        sPhaseNames[p], sum / 1000.0 / n, sSamples[p][n / 2] / 1000.0,
                        sSamples[p][(n * 95) / 100] / 1000.0, sSamples[p][n - 1] / 1000.0);
        if (p == PERF_STEP) { len += snprintf(line + len, sizeof(line) - len, " p5 %.2f", sSamples[p][(n * 5) / 100] / 1000.0); }
        sNumSamples[p] = 0;
    }
    for (uint32_t c = 0; c < PERF_NUM_COUNTERS && sFrames; c++) {
        double avg = (double)sCounterSum[c] / sFrames;
        if (c == 2) {
            len += snprintf(line + len, sizeof(line) - len, " | %s %.0f/%u", sCounterNames[c], avg / 1024.0, sCounterMax[c] / 1024);
        } else if (c >= 4) { // rare events: window total
            len += snprintf(line + len, sizeof(line) - len, " | %s %llu", sCounterNames[c], (unsigned long long)sCounterSum[c]);
        } else {
            len += snprintf(line + len, sizeof(line) - len, " | %s %.0f/%u", sCounterNames[c], avg, sCounterMax[c]);
        }
        sCounterSum[c] = 0;
        sCounterMax[c] = 0;
    }
    len += snprintf(line + len, sizeof(line) - len, " | ticks %.1f", ticks);
    sFrames = 0;
    sWindowStart = now;
    sHitchLines = 0;
    if (sAbPerf) { gGfxLegacy = !gGfxLegacy; }
    gPerfExperimentOff ^= sAbExperiment;

    perf_log_line(line);
}

// Render thread window: only that thread touches these
static const char *sRtPhaseNames[PERF_RT_PHASE_MAX] = { "exec", "swap", "idle", "acquire", "latency", "compile", "texup", "pump", "present" };
static uint32_t sRtSamples[PERF_RT_PHASE_MAX][PERF_MAX_SAMPLES];
static uint32_t sRtNumSamples[PERF_RT_PHASE_MAX];
static uint32_t sRtFrames;
static uint64_t sRtWindowStart, sRtLastFrameEnd, sRtCpuStart;
static int sRtHitchLines;

void perf_rt_add(enum PerfRtPhase phase, uint64_t ns) {
    if (sRtNumSamples[phase] < PERF_MAX_SAMPLES) {
        sRtSamples[phase][sRtNumSamples[phase]++] = (uint32_t)(ns / 1000);
    }
}

void perf_rt_frame_end(const struct PerfRtFrame *frame) {
    uint64_t now = perf_now_ns();
    if (!sRtWindowStart) {
        sRtWindowStart = sRtLastFrameEnd = now;
        sRtCpuStart = thread_cpu_ns();
        return;
    }
    uint64_t presentNs = now - sRtLastFrameEnd;
    perf_rt_add(PERF_RT_PRESENT, presentNs);
    sRtLastFrameEnd = now;
    sRtFrames++;
    if (frame && sHitchNs && presentNs > sHitchNs && sRtHitchLines < HITCH_LINES_PER_WINDOW) {
        sRtHitchLines++;
        char hl[420];
        snprintf(hl, sizeof(hl), "hitch rt %.1f ms | idle %.2f acquire %.2f exec %.2f swap %.2f | compiles %u %.2f ms texups %u %.2f ms | game record %.2f queued %.2f | lvl %d"
                 " | cpu exec %.2f swap %.2f texup %.2f | core %d->%d khz %d->%d | end %.3f",
                 presentNs / 1e6, frame->idleNs / 1e6, frame->acquireNs / 1e6, frame->execNs / 1e6, frame->swapNs / 1e6,
                 frame->compiles, frame->compileNs / 1e6, frame->texups, frame->texupNs / 1e6,
                 frame->recordNs / 1e6, frame->queuedNs / 1e6, gCurrLevelNum,
                 frame->execCpuNs / 1e6, frame->swapCpuNs / 1e6, frame->texupCpuNs / 1e6,
                 frame->coreStart, frame->coreEnd, frame->khzStart, frame->khzEnd, now / 1e6);
        perf_log_line(hl);
    }
    if (now - sRtWindowStart < PERF_WINDOW_NS) { return; }
    sRtHitchLines = 0;

    char line[1000];
    int len = 0;
    double secs = (now - sRtWindowStart) / 1e9;
    uint64_t cpu = thread_cpu_ns();
    len += snprintf(line + len, sizeof(line) - len, "rt %.1fs fps %.1f rt-cpu %.0f%%",
                    secs, sRtFrames / secs, 100.0 * (cpu - sRtCpuStart) / (double)(now - sRtWindowStart));
    sRtCpuStart = cpu;
    for (int p = 0; p < PERF_RT_PHASE_MAX; p++) {
        uint32_t n = sRtNumSamples[p];
        if (n == 0) { continue; }
        qsort(sRtSamples[p], n, sizeof(uint32_t), cmp_u32);
        uint64_t sum = 0;
        for (uint32_t i = 0; i < n; i++) { sum += sRtSamples[p][i]; }
        len += snprintf(line + len, sizeof(line) - len, " | %s avg %.2f p50 %.2f p95 %.2f p99 %.2f max %.2f",
                        sRtPhaseNames[p], sum / 1000.0 / n, sRtSamples[p][n / 2] / 1000.0,
                        sRtSamples[p][(n * 95) / 100] / 1000.0, sRtSamples[p][(n * 99) / 100] / 1000.0,
                        sRtSamples[p][n - 1] / 1000.0);
        sRtNumSamples[p] = 0;
    }
    sRtFrames = 0;
    sRtWindowStart = now;
    perf_log_line(line);
}

void perf_stats_frame_end(void) {
    uint64_t now = perf_now_ns();
    uint64_t frameNs = now - sLastFrameEnd;
    perf_stats_add(PERF_FRAME, frameNs);
    sLastFrameEnd = now;

    if (sHitchNs && frameNs > sHitchNs && sHitchLines < HITCH_LINES_PER_WINDOW) {
        sHitchLines++;
        char hl[320];
        snprintf(hl, sizeof(hl), "hitch game %.1f ms | net %.2f game %.2f lua %.2f audio %.2f interp %.2f gfx %.2f flush %.2f swap %.2f | draws %u texups %u compiles %u | lvl %d",
                 frameNs / 1e6, sFrameSum[PERF_NETWORK] / 1e6, sFrameSum[PERF_GAME] / 1e6, sFrameSum[PERF_LUA] / 1e6,
                 sFrameSum[PERF_AUDIO] / 1e6, sFrameSum[PERF_INTERP] / 1e6, sFrameSum[PERF_GFX] / 1e6,
                 sFrameSum[PERF_FLUSH] / 1e6, sFrameSum[PERF_SWAP] / 1e6,
                 gPerfCounters.draws, gPerfCounters.tex_uploads, gPerfCounters.shader_compiles, gCurrLevelNum);
        perf_log_line(hl);
    }
    memset(sFrameSum, 0, sizeof(sFrameSum));

    const uint32_t *counters = (const uint32_t *)&gPerfCounters;
    for (uint32_t c = 0; c < PERF_NUM_COUNTERS; c++) {
        sCounterSum[c] += counters[c];
        if (counters[c] > sCounterMax[c]) { sCounterMax[c] = counters[c]; }
    }
    memset(&gPerfCounters, 0, sizeof(gPerfCounters));
    sFrames++;

    if (now - sWindowStart >= PERF_WINDOW_NS) { perf_stats_print(now); }
}
