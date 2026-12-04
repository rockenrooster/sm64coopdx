#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE // cpu_set_t, sched_setaffinity
#endif

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "thread_affinity.h"

#ifdef __linux__ // Android included

#include <sched.h>
#ifdef __ANDROID__
#include <android/log.h>
#include <sys/system_properties.h>
#endif

#define MAX_CPUS 64

// The setting when none is given. Android: fast. Measured on a phone with 2 fast and 6 slow cores at
// 60 Hz, 520 s of play with a moving camera each: left to the scheduler, 8 and 5 of 86 five-second
// windows had a missed frame (two runs); with one fast core per thread 0 of 85, the game thread's time
// per tick going from 6.4 to 2.4 ms. Power from USB 918 mW against 867 and 914 mW for the scheduler:
// no more than the runs differ among themselves. With only the game thread on a fast core also 0 of
// 85, but 945 mW (the render thread then takes four times as long, on the slow cores). Elsewhere
// the scheduler's choice: nothing measured there, and no render thread unless asked for.
#ifdef __ANDROID__
#define DEFAULT_SETTING "fast"
#else
#define DEFAULT_SETTING "0"
#endif

static cpu_set_t sSet[FRAME_THREAD_COUNT];
static bool sOn[FRAME_THREAD_COUNT];

static long read_long(const char *format, int cpu) {
    char path[96];
    snprintf(path, sizeof(path), format, cpu);
    FILE *f = fopen(path, "r");
    if (!f) { return -1; }
    long value = -1;
    if (fscanf(f, "%ld", &value) != 1) { value = -1; }
    fclose(f);
    return value;
}

// The cores with at least 70% of the fastest one's speed (2 + 6 cores: the 2; 1 + 3 + 4: the 1 + 3),
// into `cores` from the fastest down, of equal ones the higher number first. Their count; 0 when the
// cores are all alike or their speeds unknown: nothing to choose then.
static int fastest_cores(int *cores) {
    static const char *sources[] = {
        "/sys/devices/system/cpu/cpu%d/cpu_capacity",
        "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq",
    };
    for (int s = 0; s < 2; s++) {
        long speed[MAX_CPUS];
        long max = 0;
        int n = 0;
        while (n < MAX_CPUS && (speed[n] = read_long(sources[s], n)) > 0) {
            if (speed[n] > max) { max = speed[n]; }
            n++;
        }
        if (n == 0) { continue; }
        int count = 0;
        for (int i = n - 1; i >= 0; i--) {
            if (speed[i] * 10 < max * 7) { continue; }
            int at = count++;
            for (; at > 0 && speed[cores[at - 1]] < speed[i]; at--) { cores[at] = cores[at - 1]; }
            cores[at] = i;
        }
        return count < n ? count : 0;
    }
    return 0;
}

static int set_cores(cpu_set_t *set, const int *cores, int count) {
    for (int i = 0; i < count; i++) { CPU_SET(cores[i], set); }
    return count;
}

// One thread's part of the setting ("0", "big" or a hex mask): the number of cores chosen, 0 for none.
static int parse_cores(const char *value, cpu_set_t *set) {
    CPU_ZERO(set);
    if (!value[0] || !strcmp(value, "0")) { return 0; }
    if (!strcmp(value, "big")) {
        int cores[MAX_CPUS];
        int count = fastest_cores(cores);
        return count >= 2 ? set_cores(set, cores, count) : 0; // one core for both threads: no
    }
    int count = 0;
    unsigned long long mask = strtoull(value, NULL, 16);
    for (int i = 0; i < MAX_CPUS; i++) {
        if (mask & (1ULL << i)) { CPU_SET(i, set); count++; }
    }
    return count;
}

static unsigned long long mask_of(const cpu_set_t *set) {
    unsigned long long mask = 0;
    for (int i = 0; i < MAX_CPUS; i++) {
        if (CPU_ISSET(i, set)) { mask |= 1ULL << i; }
    }
    return mask;
}

void frame_thread_affinity_init(void) {
    char value[128] = { 0 };
    const char *env = getenv("SM64_AFFINITY");
    if (env && env[0]) {
        snprintf(value, sizeof(value), "%s", env);
    }
#ifdef __ANDROID__
    else {
        __system_property_get("debug.sm64.affinity", value); // at most PROP_VALUE_MAX (92) bytes
    }
#endif
    if (!value[0]) { snprintf(value, sizeof(value), "%s", DEFAULT_SETTING); }

    int game = 0, rend = 0;
    if (!strcmp(value, "fast")) {
        // The fastest cores, the faster half for the game thread and the other half for the render
        // thread. With cores of their own neither thread waits behind the other, which the scheduler
        // lets happen when both may use all of them (measured: the render thread's frame work took
        // three times as long). One fast core only: the game thread's, the render thread stays free.
        int cores[MAX_CPUS];
        int count = fastest_cores(cores);
        CPU_ZERO(&sSet[FRAME_THREAD_GAME]);
        CPU_ZERO(&sSet[FRAME_THREAD_RENDER]);
        game = set_cores(&sSet[FRAME_THREAD_GAME], cores, (count + 1) / 2);
        rend = set_cores(&sSet[FRAME_THREAD_RENDER], cores + game, count - game);
    } else {
        char *render = strchr(value, ','); // "<game>,<render>"; one value: both threads
        if (render) { *render = '\0'; }
        game = parse_cores(value, &sSet[FRAME_THREAD_GAME]);
        rend = parse_cores(render ? render + 1 : value, &sSet[FRAME_THREAD_RENDER]);
        if (render) { *render = ','; }
    }
    sOn[FRAME_THREAD_GAME] = game > 0;
    sOn[FRAME_THREAD_RENDER] = rend > 0;
#ifdef __ANDROID__
    if (strcmp(value, "0")) {
        __android_log_print(ANDROID_LOG_INFO, "sm64perf", "frame threads: affinity '%s': game thread cores %llx, render thread cores %llx (0: the scheduler's choice)",
                            value, game > 0 ? mask_of(&sSet[FRAME_THREAD_GAME]) : 0ULL, rend > 0 ? mask_of(&sSet[FRAME_THREAD_RENDER]) : 0ULL);
    }
#endif
}

static __thread unsigned sCalls; // this thread's frame_thread_affinity_apply() calls

void frame_thread_affinity_apply(enum FrameThread thread) {
    if (!sOn[thread] || (sCalls++ & 127) != 0) { return; }
    sched_setaffinity(0, sizeof(sSet[thread]), &sSet[thread]); // 0: the calling thread; refused cores (cpuset) just fail
}

void frame_thread_affinity_release(void) {
    if (!sOn[FRAME_THREAD_GAME] && !sOn[FRAME_THREAD_RENDER]) { return; }
    cpu_set_t all;
    CPU_ZERO(&all);
    for (int i = 0; i < MAX_CPUS; i++) { CPU_SET(i, &all); }
    sched_setaffinity(0, sizeof(all), &all); // the system keeps to the cores the app is allowed
    sCalls = 0; // a frame thread goes back to its own cores at its next frame
}

#else

void frame_thread_affinity_init(void) { }
void frame_thread_affinity_apply(enum FrameThread thread) { (void)thread; }
void frame_thread_affinity_release(void) { }

#endif
