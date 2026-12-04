#include <stdint.h>
#include <stdbool.h>
#include <string.h>

#ifndef _LANGUAGE_C
# define _LANGUAGE_C
#endif
#include <PR/gbi.h>

#ifdef __MINGW32__
# define FOR_WINDOWS 1
#else
# define FOR_WINDOWS 0
#endif

#if FOR_WINDOWS || defined(OSX_BUILD)
# define GLEW_STATIC
# include <GL/glew.h>
#endif

#define GL_GLEXT_PROTOTYPES 1

#include <SDL2/SDL.h>
#ifdef USE_GLES
#include <SDL2/SDL_opengles2.h>
#include <GLES3/gl3.h>
#else
#include <SDL2/SDL_opengl.h>
#endif

#include "../platform.h"
#include "../configfile.h"
#include "gfx_cc.h"
#include "gfx_rendering_api.h"
#include "gfx_opengl.h"
#include "gfx_opengl_rt.h"
#include "gfx_pc.h"
#include "pc/utils/misc.h"

void gfx_get_dimensions(uint32_t *width, uint32_t *height);

#define TEX_CACHE_STEP 512

// With the render thread (gfx_rthread.c), hash / num_inputs / used_textures belong to the game
// thread (gfx_opengl_alloc_shader) and every other field to the GL thread (gfx_opengl_build_shader).
struct ShaderProgram {
    uint64_t hash;
    GLuint opengl_program_id;
    uint8_t num_inputs;
    bool used_textures[2];
    bool gl_used_textures[2]; // GL thread's copy of used_textures
    uint8_t num_floats;
    GLint attrib_locations[7];
    GLint uniform_locations[9];
    uint8_t attrib_sizes[7];
    uint8_t num_attribs;
    bool used_noise;
    bool used_lightmap;
    bool world_geometry;
    GLuint vao; // attribute layout over opengl_vbo, offset 0 (GLES 3 / GL 3+)
    // last uniform values sent to this program (uniforms are per program state)
    struct {
        GLfloat tex_size[2][2];
        GLint tex_filter[2];
        GLint filter;
        GLfloat frame_count;
        GLfloat lightmap[3];
        int flags[SHADER_FLAG_MAX];
        f32 flag_values[SHADER_FLAG_MAX];
    } u;
};

struct GLTexture {
    GLuint gltex;
    GLfloat size[2];
    bool filter;
};

static struct ShaderProgram shader_program_pool[CC_MAX_SHADERS];
static uint16_t shader_program_pool_size = 0;
static uint16_t shader_program_pool_index = 0;
static GLuint opengl_vbo;
static GLuint opengl_vao;

static int tex_cache_size = 0;
static int num_textures = 0;
static struct GLTexture *tex_cache = NULL;

static struct ShaderProgram *opengl_prg = NULL;
static struct GLTexture *opengl_tex[2];
static int opengl_curtex = 0;

static uint32_t frame_count;

extern bool gGfxLegacy; // gfx_pc.c: old code paths (A/B test)

// Game state the GL calls read (uniforms, test switch). Normally copied from the game's globals
// when a program is loaded and when a frame starts; with the render thread the game thread
// records the values with the calls and the replay sets them (gfx_opengl_set_globals).
static struct GfxOpenGLGlobals gl_globals;
static bool gl_globals_external;

void gfx_opengl_capture_globals(struct GfxOpenGLGlobals *g) {
    memcpy(g->vertex_color, gVertexColor, sizeof(g->vertex_color));
    memcpy(g->shader_flags, gShaderFlags, sizeof(g->shader_flags));
    memcpy(g->shader_flag_values, gShaderFlagValues, sizeof(g->shader_flag_values));
    g->filtering = (int)configFiltering;
    g->legacy = gGfxLegacy;
}

void gfx_opengl_set_globals(const struct GfxOpenGLGlobals *g) {
    gl_globals = *g;
    gl_globals_external = true;
}

void gfx_opengl_use_game_globals(void) {
    gl_globals_external = false;
}

static inline void gfx_opengl_refresh_globals(void) {
    if (!gl_globals_external) { gfx_opengl_capture_globals(&gl_globals); }
}

// Vertex streaming. With GL_EXT/ARB_buffer_storage the vertex buffer is one persistent,
// coherent mapping split in segments, one per frame, each guarded by a fence; every batch
// is copied to the next free spot and drawn with glDrawArrays(first), so the per-program
// attribute layout (VAO, offset 0) never changes. Without it: glBufferData per batch.
#ifndef APIENTRY
#define APIENTRY
#endif
#ifndef GL_MAP_PERSISTENT_BIT
#define GL_MAP_PERSISTENT_BIT 0x0040
#endif
#ifndef GL_MAP_COHERENT_BIT
#define GL_MAP_COHERENT_BIT 0x0080
#endif
typedef void (APIENTRY *BufferStorageFn)(GLenum target, GLsizeiptr size, const void *data, GLbitfield flags);

#define RING_SEGMENTS 4
#define RING_SEGMENT_SIZE (2 * 1024 * 1024)
static bool use_vaos;
static bool gl_is_adreno; // GL_RENDERER: Qualcomm Adreno (see size_uniform in gfx_opengl_build_shader)
static uint8_t *ring_ptr;      // NULL: no persistent mapping
static size_t ring_pos;        // absolute byte offset of the next write
static int ring_seg;
static GLsync ring_fence[RING_SEGMENTS];
static GLuint bound_vao;
static GLuint legacy_vbo, legacy_vao; // old upload path for the A/B test when the ring is in use
static bool legacy_vbo_bound;

static void ring_enter_segment(int seg) {
    if (ring_fence[seg]) {
        glClientWaitSync(ring_fence[seg], GL_SYNC_FLUSH_COMMANDS_BIT, 1000000000ull);
        glDeleteSync(ring_fence[seg]);
        ring_fence[seg] = NULL;
    }
    ring_seg = seg;
    ring_pos = (size_t)seg * RING_SEGMENT_SIZE;
}

static void ring_next_segment(void) {
    if (ring_fence[ring_seg]) { glDeleteSync(ring_fence[ring_seg]); }
    ring_fence[ring_seg] = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    ring_enter_segment((ring_seg + 1) % RING_SEGMENTS);
}

// space for `bytes` of vertices of `stride` bytes each; returns the first vertex index
static GLint ring_alloc(size_t bytes, size_t stride) {
    size_t start = (ring_pos + stride - 1) / stride * stride;
    if (start + bytes > (size_t)(ring_seg + 1) * RING_SEGMENT_SIZE) {
        ring_next_segment();
        start = (ring_pos + stride - 1) / stride * stride;
    }
    ring_pos = start + bytes;
    return (GLint)(start / stride);
}

static bool gfx_opengl_z_is_from_0_to_1(void) {
    return false;
}

static void gfx_opengl_vertex_array_set_attribs(struct ShaderProgram *prg) {
    size_t num_floats = prg->num_floats;
    size_t pos = 0;

    for (int i = 0; i < prg->num_attribs; i++) {
        if (prg->attrib_locations[i] >= 0) {
            glEnableVertexAttribArray(prg->attrib_locations[i]);
            glVertexAttribPointer(prg->attrib_locations[i], prg->attrib_sizes[i], GL_FLOAT, GL_FALSE, num_floats * sizeof(float), (void *) (pos * sizeof(float)));
        }
        pos += prg->attrib_sizes[i];
    }
}

static void gfx_opengl_bind_vao(GLuint vao) {
    if (vao != bound_vao) {
        glBindVertexArray(vao);
        bound_vao = vao;
    }
}

static inline void gfx_opengl_set_shader_uniforms(struct ShaderProgram *prg) {
    bool force = gl_globals.legacy;
    if (prg->used_noise && (force || prg->u.frame_count != (float)frame_count)) {
        prg->u.frame_count = (float)frame_count;
        glUniform1f(prg->uniform_locations[4], (float)frame_count);
    }
    if (prg->used_lightmap) {
        const uint8_t *vc = gl_globals.vertex_color;
        GLfloat c[3] = { vc[0] / 255.0f, vc[1] / 255.0f, vc[2] / 255.0f };
        if (force || memcmp(c, prg->u.lightmap, sizeof(c))) {
            memcpy(prg->u.lightmap, c, sizeof(c));
            glUniform3f(prg->uniform_locations[5], c[0], c[1], c[2]);
        }
    }
    if (prg->world_geometry) {
        if (force || memcmp(prg->u.flags, gl_globals.shader_flags, sizeof(prg->u.flags))) {
            memcpy(prg->u.flags, gl_globals.shader_flags, sizeof(prg->u.flags));
            glUniform1iv(prg->uniform_locations[6], SHADER_FLAG_MAX, gl_globals.shader_flags);
        }
        if (force || memcmp(prg->u.flag_values, gl_globals.shader_flag_values, sizeof(prg->u.flag_values))) {
            memcpy(prg->u.flag_values, gl_globals.shader_flag_values, sizeof(prg->u.flag_values));
            glUniform1fv(prg->uniform_locations[7], SHADER_FLAG_MAX, gl_globals.shader_flag_values);
        }
    }

    if (prg->uniform_locations[8] >= 0 && (force || prg->u.filter != (GLint)gl_globals.filtering)) {
        prg->u.filter = (GLint)gl_globals.filtering;
        glUniform1i(prg->uniform_locations[8], gl_globals.filtering);
    }
}

static inline void gfx_opengl_set_texture_uniforms(struct ShaderProgram *prg, const int tile) {
    if (prg && prg->gl_used_textures[tile] && opengl_tex[tile]) {
        struct GLTexture *t = opengl_tex[tile];
        bool force = gl_globals.legacy;
        if (prg->uniform_locations[tile*2 + 0] >= 0 && (force || prg->u.tex_size[tile][0] != t->size[0] || prg->u.tex_size[tile][1] != t->size[1])) {
            prg->u.tex_size[tile][0] = t->size[0];
            prg->u.tex_size[tile][1] = t->size[1];
            glUniform2f(prg->uniform_locations[tile*2 + 0], t->size[0], t->size[1]);
        }
        if (prg->uniform_locations[tile*2 + 1] >= 0 && (force || prg->u.tex_filter[tile] != (GLint)t->filter)) {
            prg->u.tex_filter[tile] = (GLint)t->filter;
            glUniform1i(prg->uniform_locations[tile*2 + 1], t->filter);
        }
    }
}

static void gfx_opengl_unload_shader(struct ShaderProgram *old_prg) {
    if (old_prg != NULL) {
        if (!use_vaos) {
            for (int i = 0; i < old_prg->num_attribs; i++)
                if (old_prg->attrib_locations[i] >= 0) glDisableVertexAttribArray(old_prg->attrib_locations[i]);
        }
        if (old_prg == opengl_prg)
            opengl_prg = NULL;
    } else {
        opengl_prg = NULL;
    }
}

static void gfx_opengl_load_shader(struct ShaderProgram *new_prg) {
    gfx_opengl_refresh_globals();
    opengl_prg = new_prg;
    glUseProgram(new_prg->opengl_program_id);
    if (use_vaos) {
        gfx_opengl_bind_vao(new_prg->vao);
    } else {
        gfx_opengl_vertex_array_set_attribs(new_prg);
    }
    gfx_opengl_set_shader_uniforms(new_prg);
    gfx_opengl_set_texture_uniforms(new_prg, 0);
    gfx_opengl_set_texture_uniforms(new_prg, 1);
}

static void append_str(char *buf, size_t *len, const char *str) {
    while (*str != '\0') buf[(*len)++] = *str++;
}

static void append_line(char *buf, size_t *len, const char *str) {
    while (*str != '\0') buf[(*len)++] = *str++;
    buf[(*len)++] = '\n';
}

static const char *shader_item_to_str(uint32_t item, bool with_alpha, bool only_alpha, bool inputs_have_alpha, bool hint_single_element) {
    if (!only_alpha) {
        switch (item) {
            case SHADER_0:
                return with_alpha ? "vec4(0.0, 0.0, 0.0, 0.0)" : "vec3(0.0, 0.0, 0.0)";
            case SHADER_1:
                return with_alpha ? "vec4(1.0, 1.0, 1.0, 1.0)" : "vec3(1.0, 1.0, 1.0)";
            case SHADER_INPUT_1:
                return with_alpha || !inputs_have_alpha ? "vInput1" : "vInput1.rgb";
            case SHADER_INPUT_2:
                return with_alpha || !inputs_have_alpha ? "vInput2" : "vInput2.rgb";
            case SHADER_INPUT_3:
                return with_alpha || !inputs_have_alpha ? "vInput3" : "vInput3.rgb";
            case SHADER_INPUT_4:
                return with_alpha || !inputs_have_alpha ? "vInput4" : "vInput4.rgb";
            case SHADER_INPUT_5:
                return with_alpha || !inputs_have_alpha ? "vInput5" : "vInput5.rgb";
            case SHADER_INPUT_6:
                return with_alpha || !inputs_have_alpha ? "vInput6" : "vInput6.rgb";
            case SHADER_INPUT_7:
                return with_alpha || !inputs_have_alpha ? "vInput7" : "vInput7.rgb";
            case SHADER_INPUT_8:
                return with_alpha || !inputs_have_alpha ? "vInput8" : "vInput8.rgb";
            case SHADER_TEXEL0:
                return with_alpha ? "texVal0" : "texVal0.rgb";
            case SHADER_TEXEL0A:
                return hint_single_element ? "texVal0.a" :
                    (with_alpha ? "vec4(texVal0.a, texVal0.a, texVal0.a, texVal0.a)" : "vec3(texVal0.a, texVal0.a, texVal0.a)");
            case SHADER_TEXEL1:
                return with_alpha ? "texVal1" : "texVal1.rgb";
            case SHADER_TEXEL1A:
                return hint_single_element ? "texVal1.a" :
                    (with_alpha ? "vec4(texVal1.a, texVal1.a, texVal1.a, texVal1.a)" : "vec3(texVal1.a, texVal1.a, texVal1.a)");
            case SHADER_COMBINED:
                return with_alpha ? "texel" : "texel.rgb";
            case SHADER_COMBINEDA:
                return hint_single_element ? "texel.a" :
                    (with_alpha ? "vec4(texel.a, texel.a, texel.a, texel.a)" : "vec3(texel.a, texel.a, texel.a)");
            case SHADER_NOISE:
                return with_alpha ? "vec4(noise)" : "vec3(noise)";
        }
    } else {
        switch (item) {
            case SHADER_0:
                return "0.0";
            case SHADER_1:
                return "1.0";
            case SHADER_INPUT_1:
                return "vInput1.a";
            case SHADER_INPUT_2:
                return "vInput2.a";
            case SHADER_INPUT_3:
                return "vInput3.a";
            case SHADER_INPUT_4:
                return "vInput4.a";
            case SHADER_INPUT_5:
                return "vInput5.a";
            case SHADER_INPUT_6:
                return "vInput6.a";
            case SHADER_INPUT_7:
                return "vInput7.a";
            case SHADER_INPUT_8:
                return "vInput8.a";
            case SHADER_TEXEL0:
                return "texVal0.a";
            case SHADER_TEXEL0A:
                return "texVal0.a";
            case SHADER_TEXEL1:
                return "texVal1.a";
            case SHADER_TEXEL1A:
                return "texVal1.a";
            case SHADER_COMBINED:
                return "texel.a";
            case SHADER_COMBINEDA:
                return "texel.a";
            case SHADER_NOISE:
                return "noise.a";
        }
    }
    return "unknown";
}

static void append_formula(char *buf, size_t *len, uint8_t* cmd, bool do_single, bool do_multiply, bool do_mix, bool with_alpha, bool only_alpha, bool opt_alpha) {
    if (do_single) {
        append_str(buf, len, shader_item_to_str(cmd[only_alpha * 4 + 3], with_alpha, only_alpha, opt_alpha, false));
    } else if (do_multiply) {
        append_str(buf, len, shader_item_to_str(cmd[only_alpha * 4 + 0], with_alpha, only_alpha, opt_alpha, false));
        append_str(buf, len, " * ");
        append_str(buf, len, shader_item_to_str(cmd[only_alpha * 4 + 2], with_alpha, only_alpha, opt_alpha, true));
    } else if (do_mix) {
        append_str(buf, len, "mix(");
        append_str(buf, len, shader_item_to_str(cmd[only_alpha * 4 + 1], with_alpha, only_alpha, opt_alpha, false));
        append_str(buf, len, ", ");
        append_str(buf, len, shader_item_to_str(cmd[only_alpha * 4 + 0], with_alpha, only_alpha, opt_alpha, false));
        append_str(buf, len, ", ");
        append_str(buf, len, shader_item_to_str(cmd[only_alpha * 4 + 2], with_alpha, only_alpha, opt_alpha, true));
        append_str(buf, len, ")");
    } else {
        append_str(buf, len, "(");
        append_str(buf, len, shader_item_to_str(cmd[only_alpha * 4 + 0], with_alpha, only_alpha, opt_alpha, false));
        append_str(buf, len, " - ");
        append_str(buf, len, shader_item_to_str(cmd[only_alpha * 4 + 1], with_alpha, only_alpha, opt_alpha, false));
        append_str(buf, len, ") * ");
        append_str(buf, len, shader_item_to_str(cmd[only_alpha * 4 + 2], with_alpha, only_alpha, opt_alpha, true));
        append_str(buf, len, " + ");
        append_str(buf, len, shader_item_to_str(cmd[only_alpha * 4 + 3], with_alpha, only_alpha, opt_alpha, false));
    }
}

#ifdef USE_GLES
    #define ATTR "in"
    #define VARYING_VS "out"
    #define VARYING_FS "in"
#else
    #define ATTR "attribute"
    #define VARYING_VS "varying"
    #define VARYING_FS "varying"
#endif

// Game-thread half of a new program: the pool slot and what gfx_pc reads back (lookup_shader,
// shader_get_info). No GL calls.
struct ShaderProgram *gfx_opengl_alloc_shader(struct ColorCombiner *cc) {
    struct CCFeatures ccf = { 0 };
    gfx_cc_get_features(cc, &ccf);

    struct ShaderProgram *prg = &shader_program_pool[shader_program_pool_index];
    shader_program_pool_index = (shader_program_pool_index + 1) % CC_MAX_SHADERS;
    if (shader_program_pool_size < CC_MAX_SHADERS) { shader_program_pool_size++; }

    prg->hash = cc->hash;
    prg->num_inputs = ccf.num_inputs;
    prg->used_textures[0] = ccf.used_textures[0];
    prg->used_textures[1] = ccf.used_textures[1];
    return prg;
}

// GL half: compiles cc into prg (from gfx_opengl_alloc_shader; an evicted program in that slot
// is freed) and loads it.
void gfx_opengl_build_shader(struct ShaderProgram *prg, const struct ColorCombiner *cc) {
    struct CCFeatures ccf = { 0 };
    gfx_cc_get_features((struct ColorCombiner *)cc, &ccf);

    bool opt_alpha = cc->cm.use_alpha;
    bool opt_fog = cc->cm.use_fog;
    bool opt_texture_edge = cc->cm.texture_edge;
    bool opt_2cycle = cc->cm.use_2cycle;
    bool opt_light_map = cc->cm.light_map;
    bool world_geometry = cc->cm.world_geometry;
    // spec programs: the filter is chosen here, not per pixel from uniforms (cm.three_point)
    bool spec = cc->cm.spec;
    bool three_point = cc->cm.three_point;
#ifdef USE_GLES
    const char *tex_fn = "texture";
    // GLSL ES 3.00 has textureSize(). For the 3-point filter on an Adreno a size uniform is faster
    // (+5% uncapped on an Adreno 619 in the same-run A/B, before the 2-fetch filter); on a Mali-G615
    // it was slower (-4%), so there it stays textureSize().
    bool size_uniform = !spec || (three_point && gl_is_adreno && !cc->cm.exp_old);
#else
    const char *tex_fn = "texture2D";
    bool size_uniform = !spec || three_point;
#endif

#ifdef USE_GLES
    bool opt_dither = false;
#else
    bool opt_dither = cc->cm.use_dither;
#endif

    char vs_buf[8192];
    char fs_buf[8192];
    size_t vs_len = 0;
    size_t fs_len = 0;
    size_t num_floats = 4;

    // Vertex shader
#ifdef USE_GLES
    append_line(vs_buf, &vs_len, "#version 300 es");
#else
    append_line(vs_buf, &vs_len, "#version 120");
#endif
    append_line(vs_buf, &vs_len, ATTR " vec4 aVtxPos;");
    for (int t = 0; t < 2; t++) {
        if (ccf.used_textures[t]) {
            vs_len += sprintf(vs_buf + vs_len, ATTR " vec2 aTexCoord%d;\n", t);
            vs_len += sprintf(vs_buf + vs_len, VARYING_VS " vec2 vTexCoord%d;\n", t);
            num_floats += 2;
        }
    }
    if (opt_fog) {
        append_line(vs_buf, &vs_len, ATTR " vec4 aFog;");
        append_line(vs_buf, &vs_len, VARYING_VS " vec4 vFog;");
        num_floats += 4;
    }
    if (opt_light_map) {
        append_line(vs_buf, &vs_len, ATTR " vec2 aLightMap;");
        append_line(vs_buf, &vs_len, VARYING_VS " vec2 vLightMap;");
        num_floats += 2;
    }
    for (int i = 0; i < ccf.num_inputs; i++) {
        vs_len += sprintf(vs_buf + vs_len, ATTR " vec%d aInput%d;\n", opt_alpha ? 4 : 3, i + 1);
        vs_len += sprintf(vs_buf + vs_len, VARYING_VS " vec%d vInput%d;\n", opt_alpha ? 4 : 3, i + 1);
        num_floats += opt_alpha ? 4 : 3;
    }
    append_line(vs_buf, &vs_len, "void main() {");
    for (int t = 0; t < 2; t++) {
        if (ccf.used_textures[t]) {
            vs_len += sprintf(vs_buf + vs_len, "vTexCoord%d = aTexCoord%d;\n", t, t);
        }
    }
    if (opt_fog) {
        append_line(vs_buf, &vs_len, "vFog = aFog;");
    }
    if (opt_light_map) {
        append_line(vs_buf, &vs_len, "vLightMap = aLightMap;");
    }
    for (int i = 0; i < ccf.num_inputs; i++) {
        vs_len += sprintf(vs_buf + vs_len, "vInput%d = aInput%d;\n", i + 1, i + 1);
    }
    append_line(vs_buf, &vs_len, "gl_Position = aVtxPos;");
    append_line(vs_buf, &vs_len, "}");

    // Fragment shader
#ifdef USE_GLES
    append_line(fs_buf, &fs_len, "#version 300 es");
    append_line(fs_buf, &fs_len, "precision mediump float;");
#else
    append_line(fs_buf, &fs_len, "#version 120");
#endif

#ifdef USE_GLES
    append_line(fs_buf, &fs_len, "out vec4 fragColor;");
#endif

    for (int t = 0; t < 2; t++) {
        if (ccf.used_textures[t]) {
            fs_len += sprintf(fs_buf + fs_len, VARYING_FS " vec2 vTexCoord%d;\n", t);
        }
    }
    if (opt_fog) {
        append_line(fs_buf, &fs_len, VARYING_FS " vec4 vFog;");
    }
    if (opt_light_map) {
        append_line(fs_buf, &fs_len, VARYING_FS " vec2 vLightMap;");
    }
    for (int i = 0; i < ccf.num_inputs; i++) {
        fs_len += sprintf(fs_buf + fs_len, VARYING_FS " vec%d vInput%d;\n", opt_alpha ? 4 : 3, i + 1);
    }

    for (int t = 0; t < 2; t++) {
        if (ccf.used_textures[t]) {
            fs_len += sprintf(fs_buf + fs_len, "uniform sampler2D uTex%d;\n", t);
            if (size_uniform) { fs_len += sprintf(fs_buf + fs_len, "uniform vec2 uTex%dSize;\n", t); }
            if (!spec) { fs_len += sprintf(fs_buf + fs_len, "uniform bool uTex%dFilter;\n", t); }
        }
    }

    // 3 point texture filtering
    // Original author: ArthurCarvalho
    // Modified GLSL implementation by twinaphex, mupen64plus-libretro project.

#ifdef USE_GLES
        append_line(fs_buf, &fs_len, "#define TEX_OFFSET(off) texture(tex, texCoord - (off)/texSize)");
#else
        append_line(fs_buf, &fs_len, "#define TEX_OFFSET(off) texture2D(tex, texCoord - (off)/texSize)");
#endif

    if ((ccf.used_textures[0] || ccf.used_textures[1]) && (!spec || three_point)) {
        append_line(fs_buf, &fs_len, "vec4 filter3point(in sampler2D tex, in vec2 texCoord, in vec2 texSize) {");
        append_line(fs_buf, &fs_len, "    vec2 offset = fract(texCoord*texSize - vec2(0.5));");
        append_line(fs_buf, &fs_len, "    offset -= step(1.0, offset.x + offset.y);");
        if (spec) {
            // The same blend of the 3 texels from 2 fetches. The corner texel C and its neighbours X
            // and Y (along x, y) weigh 1 - w.x - w.y, w.x and w.y. A bilinear fetch on C's row at
            // s = w.x + w.y texels towards X is C + s (X - C), one on its column C + s (Y - C); their
            // mix by w.x / s and w.y / s is C + w.x (X - C) + w.y (Y - C). Only the texture unit's
            // lerp weight (fixed-point) differs from the 3 point fetches it replaces.
            append_line(fs_buf, &fs_len, "    vec2 w = abs(offset);");
            append_line(fs_buf, &fs_len, "    float s = w.x + w.y;");
            append_line(fs_buf, &fs_len, "    vec2 c = texCoord - offset/texSize;");
            append_line(fs_buf, &fs_len, "    vec2 d = sign(offset) * s / texSize;");
            fs_len += sprintf(fs_buf + fs_len, "    vec4 a = %s(tex, c + vec2(d.x, 0.0));\n", tex_fn);
            fs_len += sprintf(fs_buf + fs_len, "    vec4 b = %s(tex, c + vec2(0.0, d.y));\n", tex_fn);
            append_line(fs_buf, &fs_len, "    return s > 0.0 ? (w.x * a + w.y * b) / s : a;");
        } else {
            append_line(fs_buf, &fs_len, "    vec4 c0 = TEX_OFFSET(offset);");
            append_line(fs_buf, &fs_len, "    vec4 c1 = TEX_OFFSET(vec2(offset.x - sign(offset.x), offset.y));");
            append_line(fs_buf, &fs_len, "    vec4 c2 = TEX_OFFSET(vec2(offset.x, offset.y - sign(offset.y)));");
            append_line(fs_buf, &fs_len, "    return c0 + abs(offset.x)*(c1-c0) + abs(offset.y)*(c2-c0);");
        }
        append_line(fs_buf, &fs_len, "}");
    }
    if ((ccf.used_textures[0] || ccf.used_textures[1]) && !spec) {
        append_line(fs_buf, &fs_len, "vec4 sampleTex(in sampler2D tex, in vec2 uv, in vec2 texSize, in bool dofilter, in int filterMode) {");
        append_line(fs_buf, &fs_len, "    if (dofilter && filterMode == 2) {");
        append_line(fs_buf, &fs_len, "        return filter3point(tex, uv, texSize);");
#ifdef USE_GLES
        append_line(fs_buf, &fs_len, "    } else {");
        append_line(fs_buf, &fs_len, "        return texture(tex, uv);");
#else
        append_line(fs_buf, &fs_len, "    } else {");
        append_line(fs_buf, &fs_len, "        return texture2D(tex, uv);");
#endif
        append_line(fs_buf, &fs_len, "    }");
        append_line(fs_buf, &fs_len, "}");
    }

    if (world_geometry) {
        append_line(fs_buf, &fs_len, "float dither4x4(vec2 position, float brightness) {");
        append_line(fs_buf, &fs_len, "    int x = int(mod(position.x, 4.0));");
        append_line(fs_buf, &fs_len, "    int y = int(mod(position.y, 4.0));");
        append_line(fs_buf, &fs_len, "    int index = x + y * 4;");
        append_line(fs_buf, &fs_len, "    float limit = 0.0;");
        append_line(fs_buf, &fs_len, "    if (x < 8) {");
        append_line(fs_buf, &fs_len, "        if (index == 0) limit = 0.0625;");
        append_line(fs_buf, &fs_len, "        if (index == 1) limit = 0.5625;");
        append_line(fs_buf, &fs_len, "        if (index == 2) limit = 0.1875;");
        append_line(fs_buf, &fs_len, "        if (index == 3) limit = 0.6875;");
        append_line(fs_buf, &fs_len, "        if (index == 4) limit = 0.8125;");
        append_line(fs_buf, &fs_len, "        if (index == 5) limit = 0.3125;");
        append_line(fs_buf, &fs_len, "        if (index == 6) limit = 0.9375;");
        append_line(fs_buf, &fs_len, "        if (index == 7) limit = 0.4375;");
        append_line(fs_buf, &fs_len, "        if (index == 8) limit = 0.25;");
        append_line(fs_buf, &fs_len, "        if (index == 9) limit = 0.75;");
        append_line(fs_buf, &fs_len, "        if (index == 10) limit = 0.125;");
        append_line(fs_buf, &fs_len, "        if (index == 11) limit = 0.625;");
        append_line(fs_buf, &fs_len, "        if (index == 12) limit = 1.0;");
        append_line(fs_buf, &fs_len, "        if (index == 13) limit = 0.5;");
        append_line(fs_buf, &fs_len, "        if (index == 14) limit = 0.875;");
        append_line(fs_buf, &fs_len, "        if (index == 15) limit = 0.375;");
        append_line(fs_buf, &fs_len, "    }");
        append_line(fs_buf, &fs_len, "    return brightness < limit ? 0.0 : 1.0;");
        append_line(fs_buf, &fs_len, "}");

        append_line(fs_buf, &fs_len, "vec3 rgb2hsv(vec3 c) {");
        append_line(fs_buf, &fs_len, "    vec4 K = vec4(0.0, -1.0/3.0, 2.0/3.0, -1.0);");
        append_line(fs_buf, &fs_len, "    vec4 p = mix(vec4(c.bg, K.wz),");
        append_line(fs_buf, &fs_len, "                 vec4(c.gb, K.xy),");
        append_line(fs_buf, &fs_len, "                 step(c.b, c.g));");
        append_line(fs_buf, &fs_len, "    vec4 q = mix(vec4(p.xyw, c.r),");
        append_line(fs_buf, &fs_len, "                 vec4(c.r, p.yzx),");
        append_line(fs_buf, &fs_len, "                 step(p.x, c.r));");
        append_line(fs_buf, &fs_len, "    float d = q.x - min(q.w, q.y);");
        append_line(fs_buf, &fs_len, "    float e = 1.0e-10;");
        append_line(fs_buf, &fs_len, "    return vec3(");
        append_line(fs_buf, &fs_len, "        abs(q.z + (q.w - q.y) / (6.0 * d + e)), // hue");
        append_line(fs_buf, &fs_len, "        d / (q.x + e),                          // saturation");
        append_line(fs_buf, &fs_len, "        q.x                                     // value");
        append_line(fs_buf, &fs_len, "    );");
        append_line(fs_buf, &fs_len, "}");
        append_line(fs_buf, &fs_len, "");
        append_line(fs_buf, &fs_len, "vec3 hsv2rgb(vec3 c) {");
        append_line(fs_buf, &fs_len, "    vec3 p = abs(fract(c.xxx + vec3(0.0, 2.0/3.0, 1.0/3.0)) * 6.0 - 3.0);");
        append_line(fs_buf, &fs_len, "    return c.z * mix(vec3(1.0), clamp(p - 1.0, 0.0, 1.0), c.y);");
        append_line(fs_buf, &fs_len, "}");
    }

    if ((opt_alpha && opt_dither) || ccf.do_noise) {
        append_line(fs_buf, &fs_len, "uniform float uFrameCount;");

        append_line(fs_buf, &fs_len, "float random(in vec3 value) {");
        append_line(fs_buf, &fs_len, "    float random = dot(sin(value), vec3(12.9898, 78.233, 37.719));");
        append_line(fs_buf, &fs_len, "    return fract(sin(random) * 143758.5453);");
        append_line(fs_buf, &fs_len, "}");
    }

    if (opt_light_map) {
        append_line(fs_buf, &fs_len, "uniform vec3 uLightmapColor;");
    }

    if (world_geometry) {
        fs_len += sprintf(fs_buf + fs_len, "uniform int uShaderFlags[%d];\n", SHADER_FLAG_MAX);
        fs_len += sprintf(fs_buf + fs_len, "uniform float uShaderFlagValues[%d];\n", SHADER_FLAG_MAX);
    }

    if (!spec) { append_line(fs_buf, &fs_len, "uniform int uFilter;"); }

    append_line(fs_buf, &fs_len, "void main() {");

    if ((opt_alpha && opt_dither) || ccf.do_noise) {
        append_line(fs_buf, &fs_len, "float noise = floor(random(floor(vec3(gl_FragCoord.xy, uFrameCount))) + 0.5);");
    }

    for (int t = 0; t < 2; t++) {
        if (!ccf.used_textures[t]) { continue; }
        char uv[16];
        sprintf(uv, (t == 1 && opt_light_map) ? "vLightMap" : "vTexCoord%d", t);
        if (!spec) {
            fs_len += sprintf(fs_buf + fs_len, "vec4 texVal%d = sampleTex(uTex%d, %s, uTex%dSize, uTex%dFilter, uFilter);\n", t, t, uv, t, t);
        } else if (three_point && size_uniform) {
            fs_len += sprintf(fs_buf + fs_len, "vec4 texVal%d = filter3point(uTex%d, %s, uTex%dSize);\n", t, t, uv, t);
        } else if (three_point) {
            fs_len += sprintf(fs_buf + fs_len, "vec4 texVal%d = filter3point(uTex%d, %s, vec2(textureSize(uTex%d, 0)));\n", t, t, uv, t);
        } else {
            fs_len += sprintf(fs_buf + fs_len, "vec4 texVal%d = %s(uTex%d, %s);\n", t, tex_fn, t, uv);
        }
        if (t == 1 && opt_light_map) {
            append_line(fs_buf, &fs_len, "texVal0.rgb *= uLightmapColor.rgb;");
            append_line(fs_buf, &fs_len, "texVal1.rgb = texVal1.rgb * texVal1.rgb + texVal1.rgb;");
        }
    }

    append_str(fs_buf, &fs_len, (opt_alpha) ? "vec4 texel = " : "vec3 texel = ");
    for (int i = 0; i < (opt_2cycle + 1); i++) {
        u8* cmd = &cc->shader_commands[i * 8];
        if (!ccf.color_alpha_same[i] && opt_alpha) {
            append_str(fs_buf, &fs_len, "vec4(");
            append_formula(fs_buf, &fs_len, cmd, ccf.do_single[i*2+0], ccf.do_multiply[i*2+0], ccf.do_mix[i*2+0], false, false, true);
            append_str(fs_buf, &fs_len, ", ");
            append_formula(fs_buf, &fs_len, cmd, ccf.do_single[i*2+1], ccf.do_multiply[i*2+1], ccf.do_mix[i*2+1], true, true, true);
            append_str(fs_buf, &fs_len, ")");
        } else {
            append_formula(fs_buf, &fs_len, cmd, ccf.do_single[i*2+0], ccf.do_multiply[i*2+0], ccf.do_mix[i*2+0], opt_alpha, false, opt_alpha);
        }
        append_line(fs_buf, &fs_len, ";");

        if (i == 0 && opt_2cycle) {
            append_str(fs_buf, &fs_len, "texel = ");
        }
    }

    if (opt_texture_edge && opt_alpha) {
        append_line(fs_buf, &fs_len, "if (texel.a > 0.3) texel.a = 1.0; else discard;");
    }

    // TODO discard if alpha is 0?

    if (world_geometry) {
        // hue
        append_line(fs_buf, &fs_len, "if (uShaderFlags[0] == 1) {");
        append_line(fs_buf, &fs_len, "vec3 hsv = rgb2hsv(texel.rgb);");
        append_line(fs_buf, &fs_len, "hsv.x = fract(hsv.x + uShaderFlagValues[0]);");
        append_line(fs_buf, &fs_len, "vec3 finalColor = hsv2rgb(hsv);");
        append_line(fs_buf, &fs_len, "texel.rgb = finalColor;");
        append_line(fs_buf, &fs_len, "}");

        // saturation
        append_line(fs_buf, &fs_len, "if (uShaderFlags[1] == 1) {");
        append_line(fs_buf, &fs_len, "const vec3 w = vec3(0.2125, 0.7154, 0.0721);");
        append_line(fs_buf, &fs_len, "vec3 intensity = vec3(dot(texel.rgb, w));");
        append_line(fs_buf, &fs_len, "texel.rgb = mix(intensity, texel.rgb, uShaderFlagValues[1]);");
        append_line(fs_buf, &fs_len, "}");

        // brightness
        append_line(fs_buf, &fs_len, "if (uShaderFlags[2] == 1) {");
        append_line(fs_buf, &fs_len, "texel.rgb *= uShaderFlagValues[2];");
        append_line(fs_buf, &fs_len, "}");

        // contrast
        append_line(fs_buf, &fs_len, "if (uShaderFlags[3] == 1) {");
        append_line(fs_buf, &fs_len, "texel.rgb = 0.5 + uShaderFlagValues[3] * (texel.rgb - 0.5);");
        append_line(fs_buf, &fs_len, "}");

        // exposure
        append_line(fs_buf, &fs_len, "if (uShaderFlags[4] == 1) {");
#ifdef USE_GLES
        append_line(fs_buf, &fs_len, "texel.rgb = texel.rgb + (uShaderFlagValues[4] - 2.0) * texel.rgb + texel.rgb;");
#else
        append_line(fs_buf, &fs_len, "texel.rgb = texel.rgb + (uShaderFlagValues[4] - 2) * texel.rgb + texel.rgb;");
#endif
        append_line(fs_buf, &fs_len, "}");

        // dithering
        append_line(fs_buf, &fs_len, "if (uShaderFlags[5] == 1) {");
        append_line(fs_buf, &fs_len, "texel.rgb *= dither4x4(gl_FragCoord.xy, dot(texel.rgb, vec3(0.299, 0.587, 0.114)));");
        append_line(fs_buf, &fs_len, "}");

        // posterization
        append_line(fs_buf, &fs_len, "if (uShaderFlags[6] == 1) {");
#ifdef USE_GLES
        append_line(fs_buf, &fs_len, "float levels = max(1.0, uShaderFlagValues[6]);");
#else
        append_line(fs_buf, &fs_len, "int levels = int(max(1.0, uShaderFlagValues[6]));");
#endif
        append_line(fs_buf, &fs_len, "texel.rgb = floor(texel.rgb * levels) / levels;");
        append_line(fs_buf, &fs_len, "}");

        // scan lines
        append_line(fs_buf, &fs_len, "if (uShaderFlags[7] == 1) {");
        append_line(fs_buf, &fs_len, "float scan = sin(gl_FragCoord.y * 1.5) * 0.04;");
        append_line(fs_buf, &fs_len, "texel.rgb -= scan * uShaderFlagValues[7];");
        append_line(fs_buf, &fs_len, "}");
    }

    if (opt_fog) {
        if (opt_alpha) {
            append_line(fs_buf, &fs_len, "texel = vec4(mix(texel.rgb, vFog.rgb, vFog.a), texel.a);");
        } else {
            append_line(fs_buf, &fs_len, "texel = mix(texel, vFog.rgb, vFog.a);");
        }
    }

    if (opt_alpha && opt_dither) {
        append_line(fs_buf, &fs_len, "texel.a *= noise;");
    }

#ifdef USE_GLES
    if (opt_alpha) {
        append_line(fs_buf, &fs_len, "fragColor = texel;");
    } else {
        append_line(fs_buf, &fs_len, "fragColor = vec4(texel, 1.0);");
    }
#else
    if (opt_alpha) {
        append_line(fs_buf, &fs_len, "gl_FragColor = texel;");
    } else {
        append_line(fs_buf, &fs_len, "gl_FragColor = vec4(texel, 1.0);");
    }
#endif

    append_line(fs_buf, &fs_len, "}");

    vs_buf[vs_len] = '\0';
    fs_buf[fs_len] = '\0';

    /*puts("Vertex shader:");
    puts(vs_buf);
    puts("Fragment shader:");
    puts(fs_buf);
    puts("End");*/

    const GLchar *sources[2] = { vs_buf, fs_buf };
    const GLint lengths[2] = { vs_len, fs_len };
    GLint success;

    GLuint vertex_shader = glCreateShader(GL_VERTEX_SHADER);
    glShaderSource(vertex_shader, 1, &sources[0], &lengths[0]);
    glCompileShader(vertex_shader);
    glGetShaderiv(vertex_shader, GL_COMPILE_STATUS, &success);
    if (!success) {
        GLint max_length = 0;
        glGetShaderiv(vertex_shader, GL_INFO_LOG_LENGTH, &max_length);
        char error_log[1024];
        fprintf(stderr, "Vertex shader compilation failed\n");
        glGetShaderInfoLog(vertex_shader, max_length, &max_length, &error_log[0]);
        fprintf(stderr, "%s\n", &error_log[0]);
#ifdef __ANDROID__
        sys_fatal(error_log);
#else
        sys_fatal("vertex shader compilation failed (see terminal)");
#endif
    }

    GLuint fragment_shader = glCreateShader(GL_FRAGMENT_SHADER);
    glShaderSource(fragment_shader, 1, &sources[1], &lengths[1]);
    glCompileShader(fragment_shader);
    glGetShaderiv(fragment_shader, GL_COMPILE_STATUS, &success);
    if (!success) {
        GLint max_length = 0;
        glGetShaderiv(fragment_shader, GL_INFO_LOG_LENGTH, &max_length);
        char error_log[1024];
        fprintf(stderr, "Fragment shader compilation failed\n");
        glGetShaderInfoLog(fragment_shader, max_length, &max_length, &error_log[0]);
        fprintf(stderr, "%s\n", &error_log[0]);
#ifdef __ANDROID__
        sys_fatal(error_log);
#else
        sys_fatal("fragment shader compilation failed (see terminal)");
#endif
    }

    GLuint shader_program = glCreateProgram();
    glAttachShader(shader_program, vertex_shader);
    glAttachShader(shader_program, fragment_shader);
    glLinkProgram(shader_program);
    glDeleteShader(vertex_shader);   // freed with the program
    glDeleteShader(fragment_shader);

    size_t cnt = 0;

    if (prg->opengl_program_id) { // slot reused: free the evicted program
        if (prg == opengl_prg) { opengl_prg = NULL; }
        glDeleteProgram(prg->opengl_program_id);
        if (prg->vao) {
            if (prg->vao == bound_vao) { glBindVertexArray(0); bound_vao = 0; }
            glDeleteVertexArrays(1, &prg->vao);
            prg->vao = 0;
        }
    }
    memset(&prg->u, 0xff, sizeof(prg->u)); // nothing sent yet

    prg->attrib_locations[cnt] = glGetAttribLocation(shader_program, "aVtxPos");
    prg->attrib_sizes[cnt] = 4;
    ++cnt;

    for (int t = 0; t < 2; t++) {
        if (ccf.used_textures[t]) {
            char name[16];
            sprintf(name, "aTexCoord%d", t);
            prg->attrib_locations[cnt] = glGetAttribLocation(shader_program, name);
            prg->attrib_sizes[cnt] = 2;
            ++cnt;
        }
    }

    if (opt_fog) {
        prg->attrib_locations[cnt] = glGetAttribLocation(shader_program, "aFog");
        prg->attrib_sizes[cnt] = 4;
        ++cnt;
    }

    if (opt_light_map) {
        prg->attrib_locations[cnt] = glGetAttribLocation(shader_program, "aLightMap");
        prg->attrib_sizes[cnt] = 2;
        ++cnt;
    }

    for (int i = 0; i < ccf.num_inputs; i++) {
        char name[16];
        sprintf(name, "aInput%d", i + 1);
        prg->attrib_locations[cnt] = glGetAttribLocation(shader_program, name);
        prg->attrib_sizes[cnt] = opt_alpha ? 4 : 3;
        ++cnt;
    }

    prg->opengl_program_id = shader_program;
    prg->gl_used_textures[0] = ccf.used_textures[0];
    prg->gl_used_textures[1] = ccf.used_textures[1];
    prg->num_floats = num_floats;
    prg->num_attribs = cnt;

    if (use_vaos) {
        glGenVertexArrays(1, &prg->vao);
        gfx_opengl_bind_vao(prg->vao);
        glBindBuffer(GL_ARRAY_BUFFER, opengl_vbo);
        legacy_vbo_bound = false;
        gfx_opengl_vertex_array_set_attribs(prg);
    }

    glUseProgram(shader_program);
    for (int t = 0; t < 2; t++) {
        if (ccf.used_textures[t]) {
            char name[16];
            sprintf(name, "uTex%d", t);
            GLint sampler_location = glGetUniformLocation(shader_program, name);
            sprintf(name, "uTex%dSize", t);
            prg->uniform_locations[t * 2] = glGetUniformLocation(shader_program, name);
            sprintf(name, "uTex%dFilter", t);
            prg->uniform_locations[t * 2 + 1] = glGetUniformLocation(shader_program, name);
            glUniform1i(sampler_location, t);
        }
    }

    if ((opt_alpha && opt_dither) || ccf.do_noise) {
        prg->uniform_locations[4] = glGetUniformLocation(shader_program, "uFrameCount");
        prg->used_noise = true;
    } else {
        prg->used_noise = false;
    }

    if (opt_light_map) {
        prg->uniform_locations[5] = glGetUniformLocation(shader_program, "uLightmapColor");
        prg->used_lightmap = true;
    } else {
        prg->used_lightmap = false;
    }

    if (world_geometry) {
        prg->uniform_locations[6] = glGetUniformLocation(shader_program, "uShaderFlags");
        prg->uniform_locations[7] = glGetUniformLocation(shader_program, "uShaderFlagValues");
        prg->world_geometry = true;
    } else {
        prg->world_geometry = false;
    }

    prg->uniform_locations[8] = glGetUniformLocation(shader_program, "uFilter");

    gfx_opengl_load_shader(prg);
}

static struct ShaderProgram *gfx_opengl_create_and_load_new_shader(struct ColorCombiner* cc) {
    struct ShaderProgram *prg = gfx_opengl_alloc_shader(cc);
    gfx_opengl_build_shader(prg, cc);
    return prg;
}

static struct ShaderProgram *gfx_opengl_lookup_shader(struct ColorCombiner* cc) {
    for (size_t i = 0; i < shader_program_pool_size; i++) {
        if (shader_program_pool[i].hash == cc->hash) {
            return &shader_program_pool[i];
        }
    }
    return NULL;
}

static void gfx_opengl_shader_get_info(struct ShaderProgram *prg, uint8_t *num_inputs, bool used_textures[2]) {
    *num_inputs = prg->num_inputs;
    used_textures[0] = prg->used_textures[0];
    used_textures[1] = prg->used_textures[1];
}

static GLuint gfx_opengl_new_texture(void) {
    if (num_textures >= tex_cache_size) {
        // keep the bound textures' records: gfx_pc skips re-selecting unchanged textures
        ptrdiff_t bound[2] = { opengl_tex[0] ? opengl_tex[0] - tex_cache : -1, opengl_tex[1] ? opengl_tex[1] - tex_cache : -1 };
        tex_cache_size += TEX_CACHE_STEP;
        tex_cache = realloc(tex_cache, sizeof(struct GLTexture) * tex_cache_size);
        if (!tex_cache) sys_fatal("out of memory allocating texture cache");
        opengl_tex[0] = bound[0] >= 0 ? tex_cache + bound[0] : NULL;
        opengl_tex[1] = bound[1] >= 0 ? tex_cache + bound[1] : NULL;
    }
    glGenTextures(1, &tex_cache[num_textures].gltex);
    return num_textures++;
}

uint32_t gfx_opengl_texture_count(void) {
    return (uint32_t)num_textures;
}

static void gfx_opengl_select_texture(int tile, GLuint texture_id) {
    opengl_tex[tile] = tex_cache + texture_id;
    opengl_curtex = tile;
    glActiveTexture(GL_TEXTURE0 + tile);
    glBindTexture(GL_TEXTURE_2D, opengl_tex[tile]->gltex);
    gfx_opengl_set_texture_uniforms(opengl_prg, tile);
}

static void gfx_opengl_upload_texture(const uint8_t *rgba32_buf, int width, int height) {
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba32_buf);
    opengl_tex[opengl_curtex]->size[0] = width;
    opengl_tex[opengl_curtex]->size[1] = height;
}

static uint32_t gfx_cm_to_opengl(uint32_t val) {
    if (val & G_TX_CLAMP) {
        return GL_CLAMP_TO_EDGE;
    }
    return (val & G_TX_MIRROR) ? GL_MIRRORED_REPEAT : GL_REPEAT;
}

static void gfx_opengl_set_sampler_parameters(int tile, bool linear_filter, uint32_t cms, uint32_t cmt) {
    const GLenum filter = linear_filter ? GL_LINEAR : GL_NEAREST;
    glActiveTexture(GL_TEXTURE0 + tile);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, gfx_cm_to_opengl(cms));
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, gfx_cm_to_opengl(cmt));
    opengl_curtex = tile;
    if (opengl_tex[tile]) {
        opengl_tex[tile]->filter = linear_filter;
        gfx_opengl_set_texture_uniforms(opengl_prg, tile);
    }
}

static void gfx_opengl_set_depth_test(bool depth_test) {
    if (depth_test) {
        glEnable(GL_DEPTH_TEST);
    } else {
        glDisable(GL_DEPTH_TEST);
    }
}

static void gfx_opengl_set_depth_mask(bool z_upd) {
    glDepthMask(z_upd ? GL_TRUE : GL_FALSE);
}

static void gfx_opengl_set_zmode_decal(bool zmode_decal) {
    if (zmode_decal) {
        glPolygonOffset(-2, -2);
        glEnable(GL_POLYGON_OFFSET_FILL);
    } else {
        glPolygonOffset(0, 0);
        glDisable(GL_POLYGON_OFFSET_FILL);
    }
}

static void gfx_opengl_set_viewport(int x, int y, int width, int height) {
    glViewport(x, y, width, height);
}

static void gfx_opengl_set_scissor(int x, int y, int width, int height) {
    glScissor(x, y, width, height);
}

static void gfx_opengl_set_use_alpha(bool use_alpha) {
    if (use_alpha) {
        glEnable(GL_BLEND);
    } else {
        glDisable(GL_BLEND);
    }
}

static void gfx_opengl_draw_triangles(float buf_vbo[], size_t buf_vbo_len, size_t buf_vbo_num_tris) {
    //printf("flushing %d tris\n", buf_vbo_num_tris);
    size_t bytes = sizeof(float) * buf_vbo_len;
    if (ring_ptr && !gl_globals.legacy && opengl_prg) {
        gfx_opengl_bind_vao(opengl_prg->vao);
        GLint first = ring_alloc(bytes, opengl_prg->num_floats * sizeof(float));
        memcpy(ring_ptr + (size_t)first * opengl_prg->num_floats * sizeof(float), buf_vbo, bytes);
        glDrawArrays(GL_TRIANGLES, first, 3 * buf_vbo_num_tris);
        return;
    }
    if (ring_ptr && opengl_prg) {
        // A/B test with the ring in use: the old path (one buffer, attributes set per program)
        static struct ShaderProgram *legacy_layout;
        gfx_opengl_bind_vao(legacy_vao);
        if (!legacy_vbo_bound) { glBindBuffer(GL_ARRAY_BUFFER, legacy_vbo); legacy_vbo_bound = true; }
        if (legacy_layout != opengl_prg) {
            for (GLuint i = 0; i < 8; i++) { glDisableVertexAttribArray(i); }
            gfx_opengl_vertex_array_set_attribs(opengl_prg);
            legacy_layout = opengl_prg;
        }
    } else if (use_vaos && opengl_prg) {
        gfx_opengl_bind_vao(opengl_prg->vao);
    }
    glBufferData(GL_ARRAY_BUFFER, bytes, buf_vbo, GL_STREAM_DRAW);
    glDrawArrays(GL_TRIANGLES, 0, 3 * buf_vbo_num_tris);
}

// Without the vertex ring (no buffer storage: the Android emulator, GLES 3.0 phones without the
// extension) the render thread can upload a whole frame's vertices at once: each batch at a
// multiple of its vertex size, drawn with glDrawArrays(first) as with the ring. One glBufferData
// a frame instead of one a batch (on the emulator every GL call is a message to the host).
bool gfx_opengl_frame_upload_wanted(void) {
    return ring_ptr == NULL && !gl_globals.legacy;
}

void gfx_opengl_upload_frame_vertices(const void *data, size_t bytes) {
    glBufferData(GL_ARRAY_BUFFER, bytes, data, GL_STREAM_DRAW);
}

void gfx_opengl_draw_uploaded(size_t first_vertex, size_t num_tris) {
    if (use_vaos && opengl_prg) { gfx_opengl_bind_vao(opengl_prg->vao); }
    glDrawArrays(GL_TRIANGLES, (GLint)first_vertex, 3 * num_tris);
}

static inline bool gl_version_is_supported(int major, int minor, bool is_es) {
    if (is_es) {
        return major >= 2;
    }
    return (major > 2) || (major == 2 && minor >= 1);
}

static inline bool gl_get_version(int *major, int *minor, bool *is_es) {
    const char *vstr = (const char *)glGetString(GL_VERSION);
    if (!vstr || !vstr[0]) return false;

    if (!strncmp(vstr, "OpenGL ES ", 10)) {
        vstr += 10;
        *is_es = true;
    } else if (!strncmp(vstr, "OpenGL ES-CM ", 13)) {
        vstr += 13;
        *is_es = true;
    }

    return (sscanf(vstr, "%d.%d", major, minor) == 2);
}

static void gfx_opengl_init(void) {
#if FOR_WINDOWS || defined(OSX_BUILD)
    GLenum err;
    if ((err = glewInit()) != GLEW_OK)
        sys_fatal("could not init GLEW:\n%s", glewGetErrorString(err));
#endif

    tex_cache_size = TEX_CACHE_STEP;
    tex_cache = calloc(tex_cache_size, sizeof(struct GLTexture));
    if (!tex_cache) sys_fatal("out of memory allocating texture cache");

    // check GL version
    int vmajor = 0;
    int vminor = 0;
    bool is_es = false;
    if (!gl_get_version(&vmajor, &vminor, &is_es) || !gl_version_is_supported(vmajor, vminor, is_es)) {
        sys_fatal("OpenGL 2.1+ is required.\nReported version: %s%d.%d", is_es ? "ES" : "", vmajor, vminor);
    }

    glGenBuffers(1, &opengl_vbo);

    glBindBuffer(GL_ARRAY_BUFFER, opengl_vbo);

    if (vmajor >= 3 && !is_es) {
        glGenVertexArrays(1, &opengl_vao);
        glBindVertexArray(opengl_vao);
        bound_vao = opengl_vao;
    }

    // GLES 3 and GL 3+: one VAO per program; with buffer storage, a persistent vertex ring
    use_vaos = vmajor >= 3;
    BufferStorageFn buffer_storage = NULL;
    if (SDL_GL_ExtensionSupported("GL_EXT_buffer_storage")) {
        buffer_storage = (BufferStorageFn)SDL_GL_GetProcAddress("glBufferStorageEXT");
    } else if (SDL_GL_ExtensionSupported("GL_ARB_buffer_storage")) {
        buffer_storage = (BufferStorageFn)SDL_GL_GetProcAddress("glBufferStorage");
    }
    const char *no_ring = getenv("SM64_NO_PERSISTENT");
    if (use_vaos && buffer_storage && !(no_ring && no_ring[0] == '1')) {
        const GLbitfield flags = GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT | GL_MAP_COHERENT_BIT;
        const GLsizeiptr size = (GLsizeiptr)RING_SEGMENTS * RING_SEGMENT_SIZE;
        while (glGetError() != GL_NO_ERROR) {}
        buffer_storage(GL_ARRAY_BUFFER, size, NULL, flags);
        ring_ptr = glGetError() == GL_NO_ERROR ? glMapBufferRange(GL_ARRAY_BUFFER, 0, size, flags) : NULL;
        if (ring_ptr) {
            glGenBuffers(1, &legacy_vbo);
            glGenVertexArrays(1, &legacy_vao);
        } else { // immutable storage is unusable for glBufferData: start over with a plain buffer
            glDeleteBuffers(1, &opengl_vbo);
            glGenBuffers(1, &opengl_vbo);
            glBindBuffer(GL_ARRAY_BUFFER, opengl_vbo);
        }
    }
    const char *renderer = (const char *)glGetString(GL_RENDERER);
    gl_is_adreno = renderer && strstr(renderer, "Adreno") != NULL;
    SDL_Log("gfx_opengl: %s, GL%s %d.%d, %s, vertex %s", renderer ? renderer : "?", is_es ? " ES" : "", vmajor, vminor,
           use_vaos ? "VAO per program" : "attributes per program", ring_ptr ? "ring (persistent mapping)" : "glBufferData per batch");

    glDepthFunc(GL_LEQUAL);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
}

bool gfx_opengl_check_compatibility(void) {
    // check GL version
    int vmajor = 0;
    int vminor = 0;
    bool is_es = false;
    if (!gl_get_version(&vmajor, &vminor, &is_es)) {
        return false;
    }
    return gl_version_is_supported(vmajor, vminor, is_es);
}

static void gfx_opengl_on_resize(void) {
}

static void gfx_opengl_start_frame(void) {
    gfx_opengl_refresh_globals();
    frame_count++;
    if (ring_ptr) { ring_next_segment(); }

    glDisable(GL_SCISSOR_TEST);
    glDepthMask(GL_TRUE); // Must be set to clear Z-buffer
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glEnable(GL_SCISSOR_TEST);
}

#ifndef __ANDROID__
#include <stb/stb_image_write.h> // implementation lives in data/dynos_bin_tex.cpp

// Test hook: SM64_SHOT_AT="20,40" SM64_SHOT_DIR="out" writes out/shot_<secs>.png
// from the back buffer at those run times (seconds since the first frame).
static void gfx_opengl_maybe_capture(void) {
    static const char *at = NULL;
    static double start = -1;
    if (start < 0) {
        at = getenv("SM64_SHOT_AT");
        start = clock_elapsed_f64();
    }
    if (!at || !*at) { return; }
    int secs = atoi(at);
    if (clock_elapsed_f64() - start < secs) { return; }
    const char *comma = strchr(at, ',');
    at = comma ? comma + 1 : NULL;

    GLint vp[4];
    glGetIntegerv(GL_VIEWPORT, vp);
    uint32_t w = 0, h = 0;
    gfx_get_dimensions(&w, &h);
    uint8_t *px = malloc((size_t)w * h * 4);
    if (!px) { return; }
    glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px);
    const char *dir = getenv("SM64_SHOT_DIR");
    char path[512];
    snprintf(path, sizeof(path), "%s/shot_%d.png", dir ? dir : ".", secs);
    stbi_flip_vertically_on_write(1);
    stbi_write_png(path, w, h, 4, px, w * 4);
    free(px);
}
#endif

bool gfx_opengl_read_pixels(uint8_t *buf, uint32_t w, uint32_t h) {
    while (glGetError() != GL_NO_ERROR) {}
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, buf);
    return glGetError() == GL_NO_ERROR;
}

static void gfx_opengl_end_frame(void) {
#ifndef __ANDROID__
    gfx_opengl_maybe_capture();
#endif
}

static void gfx_opengl_finish_render(void) {
}

static const char* gfx_opengl_get_name(void) {
    return "OpenGL";
}

static void gfx_opengl_shutdown(void) {
}

struct GfxRenderingAPI gfx_opengl_api = {
    gfx_opengl_z_is_from_0_to_1,
    gfx_opengl_unload_shader,
    gfx_opengl_load_shader,
    gfx_opengl_create_and_load_new_shader,
    gfx_opengl_lookup_shader,
    gfx_opengl_shader_get_info,
    gfx_opengl_new_texture,
    gfx_opengl_select_texture,
    gfx_opengl_upload_texture,
    gfx_opengl_set_sampler_parameters,
    gfx_opengl_set_depth_test,
    gfx_opengl_set_depth_mask,
    gfx_opengl_set_zmode_decal,
    gfx_opengl_set_viewport,
    gfx_opengl_set_scissor,
    gfx_opengl_set_use_alpha,
    gfx_opengl_draw_triangles,
    gfx_opengl_init,
    gfx_opengl_on_resize,
    gfx_opengl_start_frame,
    gfx_opengl_end_frame,
    gfx_opengl_finish_render,
    gfx_opengl_get_name,
    gfx_opengl_shutdown
};
