// Render thread for the OpenGL renderer: see gfx_rthread.h.
//
// The game thread records each rendering API call (an opcode and its arguments, vertex and
// texture data copied) into the frame buffer it is filling. gfx_rthread_present() hands that
// buffer over; the render thread replays it into gfx_opengl.c, gives it back, then swaps (and,
// on Android, pumps the SDL events: SDL's pause / resume handling saves and restores the GL
// context on the thread that pumps, so that has to be the thread that owns it).
//
// What the game thread needs back right away never waits for the GL thread: a new texture's id
// is the next index (gfx_opengl.c numbers them in order) and a new shader program's pool slot
// and CPU-side info come from gfx_opengl_alloc_shader() (the GL program is built in the replay).
// Game state the GL calls read (vertex color, shader flags, filtering, the A/B test switch) is
// recorded with the calls that read it.

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <SDL2/SDL.h>

#ifdef __ANDROID__
#include <sys/resource.h>
#include <unistd.h>
#endif

#include "gfx_rthread.h"
#include "gfx_rendering_api.h"
#include "gfx_opengl_rt.h"
#include "gfx_cc.h"
#include "pc/configfile.h"
#include "pc/perf_stats.h"
#include "pc/thread_affinity.h"

extern void gfx_sdl_set_events_pumped_elsewhere(bool elsewhere);
extern void gfx_sdl_gl_make_current(bool current);
extern void gfx_sdl_gl_swap(void);
extern void gfx_sdl_gl_set_swap_interval(int interval);

enum {
    OP_UNLOAD_SHADER,
    OP_LOAD_SHADER,
    OP_BUILD_SHADER,
    OP_GLOBALS,
    OP_NEW_TEXTURE,
    OP_SELECT_TEXTURE,
    OP_UPLOAD_TEXTURE,
    OP_SAMPLER,
    OP_DEPTH_TEST,
    OP_DEPTH_MASK,
    OP_ZMODE_DECAL,
    OP_VIEWPORT,
    OP_SCISSOR,
    OP_USE_ALPHA,
    OP_DRAW,
    OP_START_FRAME,
    OP_END_FRAME,
    OP_FINISH_RENDER,
    OP_ON_RESIZE,
    OP_PRESENT, // last command of a presented frame
    OP_STOP,    // last command of the last frame
};

struct Cmd {
    uint32_t op;
    uint32_t size; // payload bytes after this header; the next command starts 8-byte aligned
};

struct ArgPtr { void *p; };
struct ArgBuild { struct ShaderProgram *prg; struct ColorCombiner cc; };
struct ArgInts { int32_t v[4]; };
struct ArgSampler { int32_t tile; int32_t linear; uint32_t cms, cmt; };
struct ArgTexture { int32_t width, height; };        // + width * height * 4 bytes
struct ArgDraw { uint32_t num_floats, num_tris; };    // + num_floats floats

struct Frame {
    uint8_t *buf;
    size_t len, cap;
    uint32_t seq;     // set when submitted
    uint64_t startNs; // when the game thread began this frame (perf log)
    uint64_t submitNs; // when the game thread submitted it (perf log)
    unsigned expOff;  // gPerfExperimentOff when it was submitted (perf A/B of render-thread changes)
};

#define NUM_FRAMES 4
#define MAX_AHEAD (NUM_FRAMES - 1)
#define FRAME_KEEP_BYTES ((size_t)8 << 20)   // a larger command buffer is freed after its replay (a normal frame: well under 1 MB)

static struct GfxRenderingAPI *sGl;          // gfx_opengl_api
static bool sActive;                         // calls are being recorded
static SDL_Thread *sThread;
static SDL_threadID sThreadId;
static SDL_mutex *sMutex;
static SDL_cond *sCondWork;                  // render thread: a frame was submitted
static SDL_cond *sCondDone;                  // game thread: a frame was given back / presented
static struct Frame sFrames[NUM_FRAMES];
static struct Frame *sFree[NUM_FRAMES];      // stack
static int sNumFree;
static struct Frame *sQueue[NUM_FRAMES];     // FIFO
static int sQueueHead, sQueueLen;
static int sInFlight;                        // submitted, not presented yet
static bool sStopped;
static SDL_atomic_t sSwapInterval;           // -1: unchanged
static SDL_atomic_t sDoneSeq;                // counts the sCondDone signals, for a spinning waiter

// game thread
static struct Frame *sCur;
static uint32_t sNextTextureId;
static struct GfxOpenGLGlobals sLastGlobals;
static bool sGlobalsSent;
static int sAheadOverride;                   // 0: by vsync
static int sSkip;                            // benchmark: frames drawn and swapped per screen refresh at most; 0: all
static uint64_t sMinSwapTicks;               // SDL performance counter ticks between two swaps then
static uint32_t sSubmittedSeq;               // the last frame submitted
static uint32_t sStartedSeq;                 // the last frame the render thread has a window buffer for
static int sLate = 1;                        // vsync: begin a frame when the render thread began the one before
static uint64_t sAcquireNs;                  // render thread: time in start_frame of the frame being replayed
static struct PerfRtFrame sRtFrame;          // render thread: the frame being replayed (perf log hitch lines)
static int sSpin;                            // benchmark: the game thread waits for the render thread by spinning

// ---------------------------------------------------------------------------------------------
// Recording (game thread)

static void *emit(uint32_t op, size_t payload) {
    size_t total = (sizeof(struct Cmd) + payload + 7) & ~(size_t)7;
    struct Frame *f = sCur;
    if (f->len + total > f->cap) {
        size_t cap = f->cap ? f->cap : (1 << 20);
        while (cap < f->len + total) { cap *= 2; }
        uint8_t *buf = realloc(f->buf, cap);
        if (!buf) { abort(); }
        f->buf = buf;
        f->cap = cap;
    }
    struct Cmd *c = (struct Cmd *)(f->buf + f->len);
    c->op = op;
    c->size = (uint32_t)payload;
    f->len += total;
    return c + 1;
}

static inline void emit_ptr(uint32_t op, void *p) {
    ((struct ArgPtr *)emit(op, sizeof(struct ArgPtr)))->p = p;
}

static inline void emit_ints(uint32_t op, int a, int b, int c, int d) {
    struct ArgInts *arg = emit(op, sizeof(struct ArgInts));
    arg->v[0] = a; arg->v[1] = b; arg->v[2] = c; arg->v[3] = d;
}

// the game state the next GL calls read, when it changed
static void emit_globals(void) {
    struct GfxOpenGLGlobals g;
    memset(&g, 0, sizeof(g));
    gfx_opengl_capture_globals(&g);
    if (sGlobalsSent && memcmp(&g, &sLastGlobals, sizeof(g)) == 0) { return; }
    memcpy(emit(OP_GLOBALS, sizeof(g)), &g, sizeof(g));
    sLastGlobals = g;
    sGlobalsSent = true;
}

static bool rt_z_is_from_0_to_1(void) { return sGl->z_is_from_0_to_1(); }

static void rt_unload_shader(struct ShaderProgram *old_prg) {
    if (!sActive) { sGl->unload_shader(old_prg); return; }
    emit_ptr(OP_UNLOAD_SHADER, old_prg);
}

static void rt_load_shader(struct ShaderProgram *new_prg) {
    if (!sActive) { sGl->load_shader(new_prg); return; }
    emit_globals();
    emit_ptr(OP_LOAD_SHADER, new_prg);
}

static struct ShaderProgram *rt_create_and_load_new_shader(struct ColorCombiner *cc) {
    if (!sActive) { return sGl->create_and_load_new_shader(cc); }
    struct ShaderProgram *prg = gfx_opengl_alloc_shader(cc);
    emit_globals();
    struct ArgBuild *arg = emit(OP_BUILD_SHADER, sizeof(struct ArgBuild));
    arg->prg = prg;
    arg->cc = *cc;
    return prg;
}

// CPU-side data the game thread owns: answered directly
static struct ShaderProgram *rt_lookup_shader(struct ColorCombiner *cc) { return sGl->lookup_shader(cc); }
static void rt_shader_get_info(struct ShaderProgram *prg, uint8_t *num_inputs, bool used_textures[2]) {
    sGl->shader_get_info(prg, num_inputs, used_textures);
}

static uint32_t rt_new_texture(void) {
    if (!sActive) { return sGl->new_texture(); }
    uint32_t id = sNextTextureId++;
    emit_ints(OP_NEW_TEXTURE, (int)id, 0, 0, 0);
    return id;
}

static void rt_select_texture(int tile, uint32_t texture_id) {
    if (!sActive) { sGl->select_texture(tile, texture_id); return; }
    emit_ints(OP_SELECT_TEXTURE, tile, (int)texture_id, 0, 0);
}

static void rt_upload_texture(const uint8_t *rgba32_buf, int width, int height) {
    if (!sActive) { sGl->upload_texture(rgba32_buf, width, height); return; }
    size_t bytes = (size_t)width * (size_t)height * 4;
    struct ArgTexture *arg = emit(OP_UPLOAD_TEXTURE, sizeof(struct ArgTexture) + bytes);
    arg->width = width;
    arg->height = height;
    memcpy(arg + 1, rgba32_buf, bytes);
}

static void rt_set_sampler_parameters(int sampler, bool linear_filter, uint32_t cms, uint32_t cmt) {
    if (!sActive) { sGl->set_sampler_parameters(sampler, linear_filter, cms, cmt); return; }
    struct ArgSampler *arg = emit(OP_SAMPLER, sizeof(struct ArgSampler));
    arg->tile = sampler;
    arg->linear = linear_filter;
    arg->cms = cms;
    arg->cmt = cmt;
}

static void rt_set_depth_test(bool depth_test) {
    if (!sActive) { sGl->set_depth_test(depth_test); return; }
    emit_ints(OP_DEPTH_TEST, depth_test, 0, 0, 0);
}

static void rt_set_depth_mask(bool z_upd) {
    if (!sActive) { sGl->set_depth_mask(z_upd); return; }
    emit_ints(OP_DEPTH_MASK, z_upd, 0, 0, 0);
}

static void rt_set_zmode_decal(bool zmode_decal) {
    if (!sActive) { sGl->set_zmode_decal(zmode_decal); return; }
    emit_ints(OP_ZMODE_DECAL, zmode_decal, 0, 0, 0);
}

static void rt_set_viewport(int x, int y, int width, int height) {
    if (!sActive) { sGl->set_viewport(x, y, width, height); return; }
    emit_ints(OP_VIEWPORT, x, y, width, height);
}

static void rt_set_scissor(int x, int y, int width, int height) {
    if (!sActive) { sGl->set_scissor(x, y, width, height); return; }
    emit_ints(OP_SCISSOR, x, y, width, height);
}

static void rt_set_use_alpha(bool use_alpha) {
    if (!sActive) { sGl->set_use_alpha(use_alpha); return; }
    emit_ints(OP_USE_ALPHA, use_alpha, 0, 0, 0);
}

static void rt_draw_triangles(float buf_vbo[], size_t buf_vbo_len, size_t buf_vbo_num_tris) {
    if (!sActive) { sGl->draw_triangles(buf_vbo, buf_vbo_len, buf_vbo_num_tris); return; }
    size_t bytes = buf_vbo_len * sizeof(float);
    struct ArgDraw *arg = emit(OP_DRAW, sizeof(struct ArgDraw) + bytes);
    arg->num_floats = (uint32_t)buf_vbo_len;
    arg->num_tris = (uint32_t)buf_vbo_num_tris;
    memcpy(arg + 1, buf_vbo, bytes);
}

static void rt_init(void) { sGl->init(); }

static void rt_on_resize(void) {
    if (!sActive) { sGl->on_resize(); return; }
    emit(OP_ON_RESIZE, 0);
}

static void rt_start_frame(void) {
    if (!sActive) { sGl->start_frame(); return; }
    emit_globals();
    emit(OP_START_FRAME, 0);
}

static void rt_end_frame(void) {
    if (!sActive) { sGl->end_frame(); return; }
    emit(OP_END_FRAME, 0);
}

static void rt_finish_render(void) {
    if (!sActive) { sGl->finish_render(); return; }
    emit(OP_FINISH_RENDER, 0);
}

static const char *rt_get_name(void) { return sGl->get_name(); }
static void rt_shutdown(void) { sGl->shutdown(); }

static struct GfxRenderingAPI sRecordingApi = {
    rt_z_is_from_0_to_1,
    rt_unload_shader,
    rt_load_shader,
    rt_create_and_load_new_shader,
    rt_lookup_shader,
    rt_shader_get_info,
    rt_new_texture,
    rt_select_texture,
    rt_upload_texture,
    rt_set_sampler_parameters,
    rt_set_depth_test,
    rt_set_depth_mask,
    rt_set_zmode_decal,
    rt_set_viewport,
    rt_set_scissor,
    rt_set_use_alpha,
    rt_draw_triangles,
    rt_init,
    rt_on_resize,
    rt_start_frame,
    rt_end_frame,
    rt_finish_render,
    rt_get_name,
    rt_shutdown,
};

// ---------------------------------------------------------------------------------------------
// Replay (render thread)

// Without a persistent vertex ring (gfx_opengl_frame_upload_wanted) the vertices of all of a frame's
// draws go to the GL in one upload before its replay: each draw's at a multiple of its vertex size,
// so that it is drawn from there with glDrawArrays(first).
static uint8_t *sUpload;
static size_t sUploadCap;
static uint32_t *sUploadFirst; // first vertex of each draw, in the frame's order
static size_t sUploadFirstCap;

static bool upload_frame_vertices(const struct Frame *f) {
    size_t bytes = 0, draws = 0;
    for (int pass = 0; pass < 2; pass++) {
        size_t pos = 0, at = 0, n = 0;
        while (pos < f->len) {
            const struct Cmd *c = (const struct Cmd *)(f->buf + pos);
            pos += (sizeof(struct Cmd) + c->size + 7) & ~(size_t)7;
            if (c->op == OP_PRESENT || c->op == OP_STOP) { break; }
            if (c->op != OP_DRAW) { continue; }
            const struct ArgDraw *arg = (const struct ArgDraw *)(c + 1);
            size_t size = (size_t)arg->num_floats * sizeof(float);
            size_t stride = arg->num_tris ? size / (3 * (size_t)arg->num_tris) : 0;
            if (stride) { at = (at + stride - 1) / stride * stride; }
            if (pass == 1) {
                sUploadFirst[n] = stride ? (uint32_t)(at / stride) : 0;
                memcpy(sUpload + at, arg + 1, size);
            }
            at += size;
            n++;
        }
        if (pass == 0) {
            bytes = at;
            draws = n;
            if (draws == 0) { return false; }
            if (bytes > sUploadCap) {
                uint8_t *p = realloc(sUpload, bytes);
                if (!p) { return false; }
                sUpload = p;
                sUploadCap = bytes;
            }
            if (draws > sUploadFirstCap) {
                uint32_t *p = realloc(sUploadFirst, draws * sizeof(uint32_t));
                if (!p) { return false; }
                sUploadFirst = p;
                sUploadFirstCap = draws;
            }
        }
    }
    gfx_opengl_upload_frame_vertices(sUpload, bytes);
    return true;
}

// Replays f up to its OP_PRESENT / OP_STOP; returns that opcode (or -1 at the end).
// drop: the frame will not be presented: everything but its draws (state, textures, shaders).
static int replay(const struct Frame *f, bool drop) {
    // perf A/B (experiment bit 2): one upload a batch, as before
    bool uploaded = !drop && !(f->expOff & 4) && gfx_opengl_frame_upload_wanted() && upload_frame_vertices(f);
    size_t drawIndex = 0;
    size_t pos = 0;
    while (pos < f->len) {
        const struct Cmd *c = (const struct Cmd *)(f->buf + pos);
        const uint8_t *p = (const uint8_t *)(c + 1);
        pos += (sizeof(struct Cmd) + c->size + 7) & ~(size_t)7;
        const struct ArgInts *ints = (const struct ArgInts *)p;
        switch (c->op) {
            case OP_UNLOAD_SHADER: sGl->unload_shader(((const struct ArgPtr *)p)->p); break;
            case OP_LOAD_SHADER:   sGl->load_shader(((const struct ArgPtr *)p)->p); break;
            case OP_BUILD_SHADER: {
                const struct ArgBuild *arg = (const struct ArgBuild *)p;
                uint64_t b0 = gPerfStats ? perf_now_ns() : 0;
                gfx_opengl_build_shader(arg->prg, &arg->cc);
                if (gPerfStats) {
                    uint64_t ns = perf_now_ns() - b0;
                    perf_rt_add(PERF_RT_COMPILE, ns);
                    sRtFrame.compileNs += ns;
                    sRtFrame.compiles++;
                }
                break;
            }
            case OP_GLOBALS: gfx_opengl_set_globals((const struct GfxOpenGLGlobals *)p); break;
            case OP_NEW_TEXTURE: {
                uint32_t id = sGl->new_texture();
                if (id != (uint32_t)ints->v[0]) {
                    SDL_Log("gfx_rthread: texture id %u, expected %d", id, ints->v[0]);
                }
                break;
            }
            case OP_SELECT_TEXTURE: sGl->select_texture(ints->v[0], (uint32_t)ints->v[1]); break;
            case OP_UPLOAD_TEXTURE: {
                const struct ArgTexture *arg = (const struct ArgTexture *)p;
                uint64_t u0 = gPerfStats ? perf_now_ns() : 0;
                uint64_t uc0 = gPerfStats ? perf_thread_cpu_ns() : 0;
                sGl->upload_texture((const uint8_t *)(arg + 1), arg->width, arg->height);
                if (gPerfStats) {
                    sRtFrame.texupCpuNs += perf_thread_cpu_ns() - uc0;
                    uint64_t ns = perf_now_ns() - u0;
                    perf_rt_add(PERF_RT_TEXUP, ns);
                    sRtFrame.texupNs += ns;
                    sRtFrame.texups++;
                }
                break;
            }
            case OP_SAMPLER: {
                const struct ArgSampler *arg = (const struct ArgSampler *)p;
                sGl->set_sampler_parameters(arg->tile, arg->linear, arg->cms, arg->cmt);
                break;
            }
            case OP_DEPTH_TEST:  sGl->set_depth_test(ints->v[0]); break;
            case OP_DEPTH_MASK:  sGl->set_depth_mask(ints->v[0]); break;
            case OP_ZMODE_DECAL: sGl->set_zmode_decal(ints->v[0]); break;
            case OP_VIEWPORT:    sGl->set_viewport(ints->v[0], ints->v[1], ints->v[2], ints->v[3]); break;
            case OP_SCISSOR:     sGl->set_scissor(ints->v[0], ints->v[1], ints->v[2], ints->v[3]); break;
            case OP_USE_ALPHA:   sGl->set_use_alpha(ints->v[0]); break;
            case OP_DRAW: {
                if (drop) { break; }
                const struct ArgDraw *arg = (const struct ArgDraw *)p;
                if (uploaded) {
                    gfx_opengl_draw_uploaded(sUploadFirst[drawIndex++], arg->num_tris);
                } else {
                    sGl->draw_triangles((float *)(arg + 1), arg->num_floats, arg->num_tris);
                }
                break;
            }
            case OP_START_FRAME: {
                // with vsync, the driver waits here for the window buffer the next refresh frees
                uint64_t a0 = gPerfStats ? perf_now_ns() : 0;
                sGl->start_frame();
                if (gPerfStats) { sAcquireNs += perf_now_ns() - a0; }
                SDL_LockMutex(sMutex);
                if ((int32_t)(f->seq - sStartedSeq) > 0) {
                    sStartedSeq = f->seq;
                    SDL_AtomicAdd(&sDoneSeq, 1);
                    SDL_CondBroadcast(sCondDone);
                }
                SDL_UnlockMutex(sMutex);
                break;
            }
            case OP_END_FRAME:     sGl->end_frame(); break;
            case OP_FINISH_RENDER: sGl->finish_render(); break;
            case OP_ON_RESIZE:     sGl->on_resize(); break;
            case OP_PRESENT:
            case OP_STOP:
                return (int)c->op;
        }
    }
    return -1;
}

static int render_thread_main(void *arg) {
    (void)arg;
#ifdef __ANDROID__
    // the display priority apps may use (Process.THREAD_PRIORITY_DISPLAY); ignored if refused
    setpriority(PRIO_PROCESS, gettid(), -4);
#endif
    gfx_sdl_gl_make_current(true);
    gfx_opengl_use_game_globals(); // until the first recorded OP_GLOBALS
    uint64_t idleStart = gPerfStats ? perf_now_ns() : 0;
    uint64_t lastSwap = 0;

    for (;;) {
        SDL_LockMutex(sMutex);
        while (sQueueLen == 0) { SDL_CondWait(sCondWork, sMutex); }
        struct Frame *f = sQueue[sQueueHead];
        sQueueHead = (sQueueHead + 1) % NUM_FRAMES;
        sQueueLen--;
        SDL_UnlockMutex(sMutex);
        frame_thread_affinity_apply(FRAME_THREAD_RENDER);

        // Benchmark switch (unlimited frame rate): draw and present only sSkip frames per refresh, so
        // that the frame rate measures the CPU work of a frame and not the display's buffer queue.
        // Not for playing: the frames shown are less regular than with every frame presented.
        uint64_t now = SDL_GetPerformanceCounter();
        bool drop = sSkip && !config_vsync_effective() && configFramerateMode == RRM_UNLIMITED && now - lastSwap < sMinSwapTicks;

        uint64_t startNs = f->startNs;
        uint64_t submitNs = f->submitNs;
        sAcquireNs = 0;
        uint64_t t0 = gPerfStats ? perf_now_ns() : 0;
        uint64_t c0 = 0, c1 = 0, c2 = 0;
        if (gPerfStats) {
            c0 = perf_thread_cpu_ns();
            sRtFrame.coreStart = perf_core();
            sRtFrame.khzStart = perf_core_khz(sRtFrame.coreStart);
        }
        int end = replay(f, drop);
        uint64_t t1 = gPerfStats ? perf_now_ns() : 0;
        if (gPerfStats) { c1 = c2 = perf_thread_cpu_ns(); }

        // the buffer is free as soon as it is replayed: the game thread may refill it during the swap
        SDL_LockMutex(sMutex);
        if ((int32_t)(f->seq - sStartedSeq) > 0) { sStartedSeq = f->seq; }
        f->len = 0;
        // a frame that carried a level's textures (large with a texture pack) does not keep that size
        if (f->cap > FRAME_KEEP_BYTES) { free(f->buf); f->buf = NULL; f->cap = 0; }
        sFree[sNumFree++] = f;
        if (end != OP_PRESENT || drop) { sInFlight--; }
        SDL_AtomicAdd(&sDoneSeq, 1);
        SDL_CondBroadcast(sCondDone);
        SDL_UnlockMutex(sMutex);

        if (end == OP_STOP) { break; }
        if (end != OP_PRESENT) { continue; }

        uint64_t t2 = t1;
        if (!drop) {
            lastSwap = now;
            int interval = SDL_AtomicSet(&sSwapInterval, -1);
            if (interval >= 0) { gfx_sdl_gl_set_swap_interval(interval); }
            gfx_sdl_gl_swap();
            t2 = gPerfStats ? perf_now_ns() : 0;
            if (gPerfStats) { c2 = perf_thread_cpu_ns(); }
#ifdef __ANDROID__
            SDL_PumpEvents();
#endif
            SDL_LockMutex(sMutex);
            sInFlight--;
            SDL_AtomicAdd(&sDoneSeq, 1);
            SDL_CondBroadcast(sCondDone);
            SDL_UnlockMutex(sMutex);
        }

        if (gPerfStats) {
            perf_rt_add(PERF_RT_IDLE, t0 - idleStart);
            sRtFrame.idleNs = t0 - idleStart;
            perf_rt_add(PERF_RT_EXEC, t1 - t0 - sAcquireNs);
            perf_rt_add(PERF_RT_ACQUIRE, sAcquireNs);
            idleStart = perf_now_ns();
            if (!drop) {
                perf_rt_add(PERF_RT_LATENCY, t2 - startNs);
                perf_rt_add(PERF_RT_SWAP, t2 - t1);
                perf_rt_add(PERF_RT_PUMP, idleStart - t2);
            }
            sRtFrame.acquireNs = sAcquireNs;
            sRtFrame.execNs = t1 - t0 - sAcquireNs;
            sRtFrame.swapNs = t2 - t1;
            sRtFrame.recordNs = submitNs > startNs ? submitNs - startNs : 0;
            sRtFrame.queuedNs = t0 > submitNs ? t0 - submitNs : 0;
            sRtFrame.execCpuNs = c1 - c0;
            sRtFrame.swapCpuNs = c2 - c1;
            sRtFrame.coreEnd = perf_core();
            sRtFrame.khzEnd = perf_core_khz(sRtFrame.coreEnd);
            perf_rt_frame_end(&sRtFrame);
        }
        memset(&sRtFrame, 0, sizeof(sRtFrame));
    }

    gfx_sdl_gl_make_current(false);
    SDL_LockMutex(sMutex);
    sStopped = true;
    SDL_AtomicAdd(&sDoneSeq, 1);
    SDL_CondBroadcast(sCondDone);
    SDL_UnlockMutex(sMutex);
    return 0;
}

// ---------------------------------------------------------------------------------------------
// Control (game thread)

bool gfx_rthread_wanted(void) {
#ifdef __ANDROID__
    return perf_read_setting("SM64_RENDER_THREAD", "debug.sm64.rthread", 1) != 0;
#else
    return perf_read_setting("SM64_RENDER_THREAD", "", 0) != 0;
#endif
}

bool gfx_rthread_active(void) {
    return sActive;
}

// Waits for a free buffer to record the next frame into, with at most `ahead` submitted frames
// not on screen yet (1: the next frame is recorded while the last one is replayed / swapped).
static void acquire_frame(void) {
    int ahead = sAheadOverride > 0 ? sAheadOverride : (config_vsync_effective() ? 1 : 2);
    if (ahead > MAX_AHEAD) { ahead = MAX_AHEAD; }
    // Benchmark switch: wait by spinning. A thread that sleeps part of each frame looks lightly loaded
    // to the CPU governor, which then keeps the big cores (one clock for both) at a low frequency;
    // spinning holds them at the top one, so that CPU times compare from run to run.
    bool spin = sSpin > 0;
    SDL_LockMutex(sMutex);
    // With vsync the render thread spends most of a frame waiting for a window buffer, at the start
    // of its replay. Beginning the next frame (reading the input) only once it has that buffer keeps
    // both threads working side by side, without the game running a whole refresh ahead of the screen.
    bool late = sLate && config_vsync_effective();
    while (sNumFree == 0 || sInFlight > ahead || (late && (int32_t)(sSubmittedSeq - sStartedSeq) > 0)) {
        if (spin) {
            // off the mutex, so that the render thread never has to wait for it
            int seq = SDL_AtomicGet(&sDoneSeq);
            SDL_UnlockMutex(sMutex);
            while (SDL_AtomicGet(&sDoneSeq) == seq) { SDL_CPUPauseInstruction(); }
            SDL_LockMutex(sMutex);
        } else {
            SDL_CondWait(sCondDone, sMutex);
        }
    }
    sCur = sFree[--sNumFree];
    SDL_UnlockMutex(sMutex);
    sCur->len = 0;
    sCur->startNs = gPerfStats ? perf_now_ns() : 0;
}

static void submit_frame(void) {
    if (gPerfStats) { sCur->submitNs = perf_now_ns(); }
    sCur->expOff = gPerfExperimentOff;
    SDL_LockMutex(sMutex);
    sCur->seq = ++sSubmittedSeq;
    sQueue[(sQueueHead + sQueueLen) % NUM_FRAMES] = sCur;
    sQueueLen++;
    sInFlight++;
    SDL_CondSignal(sCondWork);
    SDL_UnlockMutex(sMutex);
    sCur = NULL;
}

void gfx_rthread_present(void) {
    if (!sActive) { return; }
    emit(OP_PRESENT, 0);
    submit_frame();
    acquire_frame();
}

void gfx_rthread_frame_begin(void) {
    if (sActive && gPerfStats && sCur && sCur->len == 0) { sCur->startNs = perf_now_ns(); }
}

void gfx_rthread_set_swap_interval(int interval) {
    SDL_AtomicSet(&sSwapInterval, interval);
}

struct GfxRenderingAPI *gfx_rthread_start(struct GfxRenderingAPI *gl_api) {
    if (sActive) { return &sRecordingApi; }
    sGl = gl_api;
    if (!sMutex) {
        sMutex = SDL_CreateMutex();
        sCondWork = SDL_CreateCond();
        sCondDone = SDL_CreateCond();
        if (!sMutex || !sCondWork || !sCondDone) { return gl_api; }
    }
    sNumFree = 0;
    for (int i = 0; i < NUM_FRAMES; i++) { sFree[sNumFree++] = &sFrames[i]; }
    sQueueHead = sQueueLen = 0;
    sInFlight = 0;
    sStopped = false;
    sGlobalsSent = false;
    sNextTextureId = gfx_opengl_texture_count();
    SDL_AtomicSet(&sSwapInterval, -1);
    sAheadOverride = perf_read_setting("SM64_RT_AHEAD", "debug.sm64.rtahead", 0);
    sSpin = perf_read_setting("SM64_RT_SPIN", "debug.sm64.rtspin", 0);
    sLate = perf_read_setting("SM64_RT_LATE", "debug.sm64.rtlate", 1);
    sSubmittedSeq = sStartedSeq = 0;
    sSkip = perf_read_setting("SM64_RT_SKIP", "debug.sm64.rtskip", 0);
    SDL_DisplayMode mode;
    int hz = (SDL_GetCurrentDisplayMode(0, &mode) == 0 && mode.refresh_rate > 0) ? mode.refresh_rate : 60;
    // a little faster than the screen, so that no refresh goes without a new frame
    sMinSwapTicks = sSkip > 0 ? SDL_GetPerformanceFrequency() * 15 / ((uint64_t)hz * sSkip * 16) : 0;

    gfx_sdl_gl_make_current(false);
    sThread = SDL_CreateThread(render_thread_main, "sm64render", NULL);
    if (!sThread) {
        gfx_sdl_gl_make_current(true);
        SDL_Log("gfx_rthread: could not start the render thread: %s", SDL_GetError());
        return gl_api;
    }
    sThreadId = SDL_GetThreadID(sThread);
#ifdef __ANDROID__
    gfx_sdl_set_events_pumped_elsewhere(true);
#endif
    sActive = true;
    acquire_frame();
    SDL_Log("gfx_rthread: render thread started (ahead %d)", sAheadOverride);
    return &sRecordingApi;
}

static bool stop_thread(uint32_t timeoutMs) {
    emit(OP_STOP, 0);
    submit_frame();
    sActive = false;
    uint32_t start = SDL_GetTicks();
    SDL_LockMutex(sMutex);
    while (!sStopped) {
        if (timeoutMs) {
            uint32_t elapsed = SDL_GetTicks() - start;
            if (elapsed >= timeoutMs || SDL_CondWaitTimeout(sCondDone, sMutex, timeoutMs - elapsed) == SDL_MUTEX_TIMEDOUT) { break; }
        } else {
            SDL_CondWait(sCondDone, sMutex);
        }
    }
    bool stopped = sStopped;
    SDL_UnlockMutex(sMutex);
    return stopped;
}

void gfx_rthread_stop(void) {
    if (!sActive) { return; }
    stop_thread(0);
    SDL_WaitThread(sThread, NULL);
    sThread = NULL;
    gfx_sdl_set_events_pumped_elsewhere(false);
    gfx_sdl_gl_make_current(true);
    gfx_opengl_use_game_globals();
}

void gfx_rthread_on_crash(void) {
    if (!sActive) { return; }
    if (SDL_ThreadID() == sThreadId) {
        // crashed in the render thread: the context is current here, render directly
        sActive = false;
    } else if (stop_thread(2000)) {
        SDL_DetachThread(sThread);
        sThread = NULL;
        gfx_sdl_gl_make_current(true);
    } else {
        return; // the render thread is stuck: no crash screen
    }
    gfx_sdl_set_events_pumped_elsewhere(false);
    gfx_opengl_use_game_globals();
}
