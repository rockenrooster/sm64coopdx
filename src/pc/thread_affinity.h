#ifndef THREAD_AFFINITY_H
#define THREAD_AFFINITY_H

// The cores the two frame threads (game, render) may run on. Phones with fast and slow cores
// often keep both threads on the slow ones while they look lightly loaded, and move them from
// core to core: see thread_affinity.c.
//
// Setting (read once): SM64_AFFINITY, on Android also `setprop debug.sm64.affinity`. Not given:
// fast on Android, 0 elsewhere.
//   0     the scheduler decides
//   fast  the fastest cores, shared out: the faster half for the game thread, the rest for the
//         render thread (2 fast cores: one each); nothing where the cores are all alike
// For measuring, one value for both threads or two with a comma between them (the game thread's,
// the render thread's):
//   big   all the fastest cores
//   <hex> these cores, e.g. c0 (cpu6, cpu7), 3f (cpu0-5), 80 (cpu7)
// e.g. `big`, `80,40` (one fast core each), `20,10` (one slow core each), `80,0`.

enum FrameThread {
    FRAME_THREAD_GAME,
    FRAME_THREAD_RENDER,
    FRAME_THREAD_COUNT
};

// Main thread, before any other thread of the game exists.
void frame_thread_affinity_init(void);
// Each frame thread, once per frame: moves the calling thread to the cores chosen for it (a system
// call every 128th time: Android drops the choice whenever the app comes back to the foreground).
void frame_thread_affinity_apply(enum FrameThread thread);
// A new thread inherits the cores of the thread that starts it. Call this right before starting one
// (or before a library call that starts some): the calling thread may use every core again, until its
// next frame_thread_affinity_apply(), so the new thread does not share a frame thread's cores for good.
void frame_thread_affinity_release(void);

#endif
