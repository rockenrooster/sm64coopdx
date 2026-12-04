#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#include <windows.h>
#endif
#ifdef __ANDROID__
#include <android/log.h>
#include <sys/system_properties.h>
#endif

#include "perf_stats.h"

bool gPerfStats = false;
extern bool gGfxLegacy;
extern int16_t gCurrLevelNum;
static bool sAbPerf; // alternate old / new renderer code paths per window (same-run A/B)
struct PerfCounters gPerfCounters = { 0 };

#define PERF_WINDOW_NS 5000000000ULL
#define PERF_MAX_SAMPLES 2048
#define PERF_NUM_COUNTERS (sizeof(struct PerfCounters) / sizeof(uint32_t))

static const char *sPhaseNames[PERF_PHASE_MAX] = {
    "net", "game", "lua", "audio", "interp", "gfx", "flush", "swap", "frame"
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

void perf_stats_init(void) {
    const char *env = getenv("SM64_PERF");
    gPerfStats = env && env[0] && env[0] != '0';
#ifdef __ANDROID__
    char prop[PROP_VALUE_MAX] = { 0 };
    if (__system_property_get("debug.sm64.perf", prop) > 0 && prop[0] != '0') { gPerfStats = true; }
    if (__system_property_get("debug.sm64.abperf", prop) > 0 && prop[0] == '1') { sAbPerf = true; }
#endif
    env = getenv("SM64_AB_PERF");
    if (env && env[0] == '1') { sAbPerf = true; }
    if (sAbPerf) { gPerfStats = true; }
    sWindowStart = sLastFrameEnd = perf_now_ns();
    sThreadCpuStart = thread_cpu_ns();
}

void perf_stats_add(enum PerfPhase phase, uint64_t ns) {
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
    len += snprintf(line + len, sizeof(line) - len, "lvl %d %.1fs fps %.1f main-cpu %.0f%%",
                    gCurrLevelNum, secs, sFrames / secs, 100.0 * (cpu - sThreadCpuStart) / (double)(now - sWindowStart));
    sThreadCpuStart = cpu;

    for (int p = 0; p < PERF_PHASE_MAX; p++) {
        uint32_t n = sNumSamples[p];
        if (n == 0) { continue; }
        qsort(sSamples[p], n, sizeof(uint32_t), cmp_u32);
        uint64_t sum = 0;
        for (uint32_t i = 0; i < n; i++) { sum += sSamples[p][i]; }
        len += snprintf(line + len, sizeof(line) - len, " | %s avg %.2f p50 %.2f p95 %.2f max %.2f",
                        sPhaseNames[p], sum / 1000.0 / n, sSamples[p][n / 2] / 1000.0,
                        sSamples[p][(n * 95) / 100] / 1000.0, sSamples[p][n - 1] / 1000.0);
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
    sFrames = 0;
    sWindowStart = now;
    if (sAbPerf) { gGfxLegacy = !gGfxLegacy; }

#ifdef __ANDROID__
    __android_log_print(ANDROID_LOG_INFO, "sm64perf", "%s", line);
#else
    printf("sm64perf %s\n", line);
    fflush(stdout);
#endif
}

void perf_stats_frame_end(void) {
    uint64_t now = perf_now_ns();
    perf_stats_add(PERF_FRAME, now - sLastFrameEnd);
    sLastFrameEnd = now;

    const uint32_t *counters = (const uint32_t *)&gPerfCounters;
    for (uint32_t c = 0; c < PERF_NUM_COUNTERS; c++) {
        sCounterSum[c] += counters[c];
        if (counters[c] > sCounterMax[c]) { sCounterMax[c] = counters[c]; }
    }
    memset(&gPerfCounters, 0, sizeof(gPerfCounters));
    sFrames++;

    if (now - sWindowStart >= PERF_WINDOW_NS) { perf_stats_print(now); }
}
