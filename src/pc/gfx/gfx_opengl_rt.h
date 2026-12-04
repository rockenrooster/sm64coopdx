#ifndef GFX_OPENGL_RT_H
#define GFX_OPENGL_RT_H

// gfx_opengl.c entry points for the render thread (gfx_rthread.c). C only.

#include <stdbool.h>
#include <stdint.h>
#include "gfx_pc.h"

struct ShaderProgram;
struct ColorCombiner;

// Game state the GL calls read: copied from the game's globals unless set from a recording.
struct GfxOpenGLGlobals {
    uint8_t vertex_color[3];
    int shader_flags[SHADER_FLAG_MAX];
    float shader_flag_values[SHADER_FLAG_MAX];
    int filtering;
    bool legacy;
};
void gfx_opengl_capture_globals(struct GfxOpenGLGlobals *g);
void gfx_opengl_set_globals(const struct GfxOpenGLGlobals *g); // from now on, only these
void gfx_opengl_use_game_globals(void);                         // back to the game's globals

// create_and_load_new_shader in two halves: the pool slot and its CPU-side info (no GL),
// then the GL program (compile, link, load).
struct ShaderProgram *gfx_opengl_alloc_shader(struct ColorCombiner *cc);
void gfx_opengl_build_shader(struct ShaderProgram *prg, const struct ColorCombiner *cc);

uint32_t gfx_opengl_texture_count(void); // the id the next new_texture() returns

// A frame's vertices in one upload where there is no persistent vertex ring (gfx_opengl.c)
bool gfx_opengl_frame_upload_wanted(void);
void gfx_opengl_upload_frame_vertices(const void *data, size_t bytes);
void gfx_opengl_draw_uploaded(size_t first_vertex, size_t num_tris);

bool gfx_opengl_read_pixels(uint8_t *buf, uint32_t w, uint32_t h);

#endif
