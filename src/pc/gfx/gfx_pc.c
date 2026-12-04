#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <stdbool.h>

#ifdef __SSE__
#include <xmmintrin.h>
#endif

#define STB_IMAGE_IMPLEMENTATION
#include <stb/stb_image.h>

#ifndef _LANGUAGE_C
#define _LANGUAGE_C
#endif
#include <PR/gbi.h>

#include "config.h"
#include "macros.h"

#include "engine/lighting_engine.h"
#include "engine/math_util.h"

#include "game/object_helpers.h"
#include "game/rendering_graph_node.h"

#include "pc/configfile.h"
#include "pc/debug_context.h"
#include "pc/pc_main.h"
#include "pc/perf_stats.h"
#include "pc/platform.h"

#include "pc/fs/fs.h"

#include "pc/gfx/gfx_cc.h"
#include "pc/gfx/gfx_pc.h"
#include "pc/gfx/gfx_rendering_api.h"
#include "pc/gfx/gfx_rthread.h"
#include "pc/gfx/gfx_screen_config.h"
#include "pc/gfx/gfx_window_manager_api.h"

#define G_TX_LOADTILE_6_UNKNOWN 6

u8 gGfxPcResetTex1 = 0;

static struct TextureCache gfx_texture_cache = { 0 };
static struct ColorCombiner color_combiner_pool[CC_MAX_SHADERS] = { 0 };
static uint16_t color_combiner_pool_size = 0;
static uint16_t color_combiner_pool_index = 0;

struct RSP {
    ALIGNED16 Mat4 MP_matrix;
    ALIGNED16 Mat4 P_matrix;
    ALIGNED16 Mat4 modelview_matrix_stack[MAX_MATRIX_STACK_SIZE];
    uint32_t modelview_matrix_stack_size;

    uint32_t geometry_mode;
    int16_t fog_mul, fog_offset;
    int16_t fresnel_scale, fresnel_offset;

    struct {
        // U0.16
        uint16_t s, t;
    } texture_scaling_factor;

    bool lights_changed;
    uint8_t current_num_lights; // includes ambient light
    Vec3f current_lights_coeffs[MAX_LIGHTS];
    Vec3f current_lookat_coeffs[2]; // lookat_x, lookat_y
    Light_t current_lights[MAX_LIGHTS + 1];

    struct GfxVertex loaded_vertices[MAX_VERTICES + 4];
};
static struct RSP rsp;

struct RDP {
    const uint8_t *palette[2];
    struct UnloadedTex texture_to_load;
    struct TextureTile texture_tile[MAX_TILES];
    struct GfxTexture loaded_texture[MAX_TEXTURES];
    bool textures_changed[MAX_TEXTURES];

    uint32_t other_mode_l, other_mode_h;
    struct CombineMode combine_mode;

    struct RGBA env_color, prim_color, fog_color, fill_color;
    struct Box viewport, scissor;
    bool viewport_or_scissor_changed;
    void *z_buf_address;
    void *color_image_address;
};
static struct RDP rdp;

struct GfxState {
    struct RSP rsp;
    struct RDP rdp;
};
static struct GfxState gfx_states[MAX_GFX_STATES];
static size_t num_gfx_states;

static struct RenderingState {
    bool depth_test;
    bool depth_mask;
    bool decal_mode;
    bool alpha_blend;
    struct Box viewport, scissor;
    struct ShaderProgram *shader_program;
    struct TextureHashmapNode *textures[2];
} rendering_state;

struct GfxDimensions gfx_current_dimensions = { 0 };

static bool dropped_frame = false;

static float buf_vbo[MAX_BUFFERED * (26 * 3)] = { 0.0f }; // 3 vertices in a triangle and 26 floats per vtx
static size_t buf_vbo_len = 0;
static size_t buf_vbo_num_tris = 0;

static struct GfxWindowManagerAPI *gfx_wapi = NULL;
static struct GfxRenderingAPI *gfx_rapi = NULL;

static bool sZIsFrom0To1 = false;
static float sU8ToF[256]; // i / 255.0f: the per-vertex color conversions without a divide each

static f32 sDepthZAdd = 0;
static f32 sDepthZMult = 1;
static f32 sDepthZSub = 0;

Vec3f gLightingDir = { 0.0f, 0.0f, 0.0f };
Color gLightingColor[2] = { { 0xFF, 0xFF, 0xFF }, { 0xFF, 0xFF, 0xFF } };
Color gVertexColor = { 0xFF, 0xFF, 0xFF };
Color gFogColor = { 0xFF, 0xFF, 0xFF };
f32 gFogIntensity = 1.0f;

bool gFullbright = false;

int gShaderFlags[SHADER_FLAG_MAX] = { 0 };
f32 gDefaultShaderFlagValues[SHADER_FLAG_MAX] = {
    [SHADER_FLAG_HUE] = 0.0f,
    [SHADER_FLAG_SATURATION] = 1.0f,
    [SHADER_FLAG_BRIGHTNESS] = 1.0f,
    [SHADER_FLAG_CONTRAST] = 1.0f,
    [SHADER_FLAG_EXPOSURE] = 1.0f,
    [SHADER_FLAG_DITHERING] = 0.0f,
    [SHADER_FLAG_POSTERIZATION] = 8.0f,
    [SHADER_FLAG_SCANLINES] = 1.0f
};
f32 gShaderFlagValues[SHADER_FLAG_MAX] = { 0 };
bool gShaderFlagsEnabled = true;
static bool sShaderFlagsActive = false; // any gShaderFlags set this frame

// need inverse camera matrix to compute world space for lighting engine
static Mat4 sInverseCameraMatrix;
static bool sHasInverseCameraMatrix = false;

// 4x4 pink-black checkerboard texture to indicate missing textures
#define MISSING_W 4
#define MISSING_H 4
UNUSED static const uint8_t missing_texture[MISSING_W * MISSING_H * 4] = {
    0xFF, 0x00, 0xFF, 0xFF,  0xFF, 0x00, 0xFF, 0xFF,  0x00, 0x00, 0x00, 0xFF,  0x00, 0x00, 0x00, 0xFF,
    0xFF, 0x00, 0xFF, 0xFF,  0xFF, 0x00, 0xFF, 0xFF,  0x00, 0x00, 0x00, 0xFF,  0x00, 0x00, 0x00, 0xFF,
    0x00, 0x00, 0x00, 0xFF,  0x00, 0x00, 0x00, 0xFF,  0xFF, 0x00, 0xFF, 0xFF,  0xFF, 0x00, 0xFF, 0xFF,
    0x00, 0x00, 0x00, 0xFF,  0x00, 0x00, 0x00, 0xFF,  0xFF, 0x00, 0xFF, 0xFF,  0xFF, 0x00, 0xFF, 0xFF,
};

static bool sOnlyTextureChangeOnAddrChange = false;
static void gfx_update_loaded_texture(uint8_t tile_number, uint32_t size_bytes, const uint8_t* addr) {
    if (tile_number >= MAX_TILES) { return; }
    tile_number = rdp.texture_tile[tile_number].index;
    if (!sOnlyTextureChangeOnAddrChange) {
        rdp.textures_changed[tile_number] = true;
    } else if (!rdp.textures_changed[tile_number]) {
        rdp.textures_changed[tile_number] = rdp.loaded_texture[tile_number].addr != addr;
    }
    rdp.loaded_texture[tile_number].size_bytes = size_bytes;
    rdp.loaded_texture[tile_number].addr = addr;
}

//////////////////////////
// forward declaration //
////////////////////////
void ext_gfx_run_dl(Gfx* cmd);

//////////////////////////////////

/*static unsigned long get_time(void) {
    return 0;
}*/

static void gfx_flush(void) {
    if (buf_vbo_len > 0) {
        gPerfCounters.draws++;
        gPerfCounters.tris += buf_vbo_num_tris;
        gPerfCounters.bytes += buf_vbo_len * sizeof(float);
        gfx_rapi->draw_triangles(buf_vbo, buf_vbo_len, buf_vbo_num_tris);
        buf_vbo_len = 0;
        buf_vbo_num_tris = 0;
    }
}

static void combine_mode_update_hash(struct CombineMode* cm) {
    uint64_t hash = 5381;

    cm->hash = 0;

    hash = (hash << 5) + hash + ((u64)cm->rgb1 << 32);
    if (cm->use_alpha) {
        hash = (hash << 5) + hash + ((u64)cm->alpha1);
    }

    if (cm->use_2cycle) {
        hash = (hash << 5) + hash + ((u64)cm->rgb2 << 32);
        if (cm->use_alpha) {
            hash = (hash << 5) + hash + ((u64)cm->alpha2);
        }
    }

    hash = (hash << 5) + hash + cm->flags;

    cm->hash = hash;
}

static void color_combiner_update_hash(struct ColorCombiner* cc) {
    uint64_t hash = cc->cm.hash;

    for (int i = 0; i < 8; i++) {
        hash = (hash << 5) + hash + cc->shader_input_mapping_as_u64[i];
        hash = (hash << 5) + hash + cc->shader_commands_as_u64[i];
    }

    cc->hash = hash;
}

static struct ShaderProgram *gfx_lookup_or_create_shader_program(struct ColorCombiner* cc) {
    struct ShaderProgram *prg = gfx_rapi->lookup_shader(cc);
    if (prg == NULL) {
        gfx_rapi->unload_shader(rendering_state.shader_program);
        prg = gfx_rapi->create_and_load_new_shader(cc);
        gPerfCounters.shader_compiles++;
        rendering_state.shader_program = prg;
    }
    return prg;
}

static void gfx_generate_cc(struct ColorCombiner *cc) {
    u8 next_input_number = 0;
    u8 input_number[CC_ENUM_MAX] = { 0 };

    for  (int i = 0; i < SHADER_CMD_LENGTH; i++) {
        u8 cm_cmd = cc->cm.all_values[i];
        u8 shader_cmd = 0;
        switch (cm_cmd) {
            case CC_0:
                shader_cmd = SHADER_0;
                break;
            case CC_1:
                shader_cmd = SHADER_1;
                break;
            case CC_TEXEL0:
                shader_cmd = SHADER_TEXEL0;
                break;
            case CC_TEXEL1:
                shader_cmd = SHADER_TEXEL1;
                break;
            case CC_TEXEL0A:
                shader_cmd = SHADER_TEXEL0A;
                break;
            case CC_TEXEL1A:
                shader_cmd = SHADER_TEXEL1A;
                break;
            case CC_COMBINED:
                shader_cmd = cc->cm.use_2cycle ? SHADER_COMBINED : SHADER_0;
                break;
            case CC_COMBINEDA:
                shader_cmd = cc->cm.use_2cycle ? SHADER_COMBINEDA : SHADER_0;
                break;
            case CC_NOISE:
                shader_cmd = SHADER_NOISE;
                break;
            case CC_PRIM:
            case CC_PRIMA:
            case CC_SHADE:
            case CC_SHADEA:
            case CC_ENV:
            case CC_ENVA:
            case CC_LOD:
                if (input_number[cm_cmd] == 0) {
                    cc->shader_input_mapping[next_input_number] = cm_cmd;
                    input_number[cm_cmd] = SHADER_INPUT_1 + next_input_number;
                    next_input_number++;
                }
                shader_cmd = input_number[cm_cmd];
                break;
            default:
                shader_cmd = SHADER_0;
                break;
        }
        cc->shader_commands[i] = shader_cmd;
    }

    color_combiner_update_hash(cc);
    cc->prg = gfx_lookup_or_create_shader_program(cc);
    gfx_cc_print(cc);
}

// ---------------------------------------------------------------------------------------------
// Combiners met at run time, kept between sessions (shader_combiners.bin in the user folder) and
// built at start-up after gfx_cc_precomp's list. A program build costs 1-24 ms on an Adreno 619
// (the driver's own cache is emptied by every app update), and a combiner first met in a level
// was built in that level's first frames: those frames were late.
#define CC_SEEN_FILE "shader_combiners.bin"
#define CC_SEEN_MAGIC 0x31434353u // "SCC1": change it when what CombineMode's bytes mean changes (the programs
                                  // are made from them at start-up, so a change of the shader generator is no reason)
#define CC_SEEN_MAX 256
#define CC_SEEN_FLAGS 0x1FFu      // the CombineMode flag bits kept (not exp_old, bit 9: a perf A/B variant)

struct CcSeenEntry {
    uint8_t values[16]; // CombineMode.all_values (CC_* per combiner input)
    uint32_t flags;     // CombineMode.flags
};
static struct CcSeenEntry sCcSeenEntries[CC_SEEN_MAX];
static int sCcSeenCount = 0;
// open from start-up on: opening a file under /sdcard costs ~5 ms on Android 11 (FUSE), too much
// for the frame that meets a new combiner; a write there is a fraction of that
static FILE *sCcSeenFile;

static struct ColorCombiner *gfx_lookup_or_create_color_combiner(struct CombineMode* cm);

static bool cc_seen_entry_valid(const struct CcSeenEntry *e) {
    for (int i = 0; i < 16; i++) {
        if (e->values[i] >= CC_ENUM_MAX) { return false; }
    }
    return (e->flags & ~CC_SEEN_FLAGS) == 0 && (e->flags & 0x100u); // spec programs only (not the test paths)
}

// start-up: the valid entries of the file (built by gfx_precomp_step); the file stays closed until then
static int sCcSeenLoaded = 0;
static bool sCcSeenValid = true;

static void gfx_cc_seen_read(void) {
    FILE *f = fopen(fs_get_write_path(CC_SEEN_FILE), "rb");
    if (!f) { return; }
    uint32_t magic = 0;
    sCcSeenValid = fread(&magic, sizeof(magic), 1, f) == 1 && magic == CC_SEEN_MAGIC;
    while (sCcSeenValid && sCcSeenLoaded < CC_SEEN_MAX && fread(&sCcSeenEntries[sCcSeenLoaded], sizeof(sCcSeenEntries[0]), 1, f) == 1) {
        if (!cc_seen_entry_valid(&sCcSeenEntries[sCcSeenLoaded])) { sCcSeenValid = false; break; } // another format or a damaged file: what came before it
        sCcSeenLoaded++;
    }
    fclose(f);
}

static void gfx_cc_seen_build_item(int i) {
    struct CombineMode *cm = &rdp.combine_mode;
    memset(cm, 0, sizeof(*cm));
    memcpy(cm->all_values, sCcSeenEntries[i].values, sizeof(cm->all_values));
    cm->flags = sCcSeenEntries[i].flags;
    if (configFiltering != 2) { cm->three_point = 0; } // kept as met, built for the filter set now
    gfx_lookup_or_create_color_combiner(cm);
}

// written again from its valid entries (a session killed in the middle of a write leaves a part of
// one at the end), then kept open for the combiners this session meets first
static void gfx_cc_seen_open_for_new(void) {
    uint32_t magic = CC_SEEN_MAGIC;
    sCcSeenFile = fopen(fs_get_write_path(CC_SEEN_FILE), "wb");
    if (sCcSeenFile && (fwrite(&magic, sizeof(magic), 1, sCcSeenFile) != 1
                        || fwrite(sCcSeenEntries, sizeof(sCcSeenEntries[0]), sCcSeenLoaded, sCcSeenFile) != (size_t)sCcSeenLoaded
                        || fflush(sCcSeenFile) != 0)) {
        fclose(sCcSeenFile);
        sCcSeenFile = NULL;
    }
    sCcSeenCount = sCcSeenLoaded;
}

static void gfx_cc_seen_add(const struct CombineMode *cm) {
    if (!sCcSeenFile || sCcSeenCount >= CC_SEEN_MAX) { return; }
    struct CcSeenEntry *e = &sCcSeenEntries[sCcSeenCount];
    memcpy(e->values, cm->all_values, sizeof(e->values));
    e->flags = cm->flags;
    if (!cc_seen_entry_valid(e)) { return; }
    if (fwrite(e, sizeof(*e), 1, sCcSeenFile) != 1 || fflush(sCcSeenFile) != 0) {
        fclose(sCcSeenFile);
        sCcSeenFile = NULL;
        return;
    }
    sCcSeenCount++;
}

// Pool slots by CombineMode hash (open addressing): the pool holds 70-150 combiners from start-up
// on, and every switch of combiner searched it from the start.
#define CC_INDEX_SIZE 1024 // power of 2, at least twice CC_MAX_SHADERS
static uint16_t sCcIndex[CC_INDEX_SIZE]; // pool slot + 1; 0: empty

static inline uint32_t cc_index_home(uint64_t hash) {
    return (uint32_t)((hash * 0x9E3779B97F4A7C15ULL) >> 54); // top 10 bits
}

static void cc_index_insert(uint64_t hash, uint16_t slot) {
    uint32_t i = cc_index_home(hash);
    while (sCcIndex[i]) { i = (i + 1) & (CC_INDEX_SIZE - 1); }
    sCcIndex[i] = slot + 1;
}

static struct ColorCombiner *gfx_lookup_or_create_color_combiner(struct CombineMode* cm) {
    combine_mode_update_hash(cm);

    static struct ColorCombiner *prev_combiner;
    if (prev_combiner != NULL && prev_combiner->cm.hash == cm->hash) {
        return prev_combiner;
    }

    if (!(gPerfExperimentOff & 1)) {
        for (uint32_t i = cc_index_home(cm->hash); sCcIndex[i]; i = (i + 1) & (CC_INDEX_SIZE - 1)) {
            struct ColorCombiner *c = &color_combiner_pool[sCcIndex[i] - 1];
            if (c->cm.hash == cm->hash) { return prev_combiner = c; }
        }
    } else { // perf A/B (bit 0): the old search
        for (size_t i = 0; i < color_combiner_pool_size; i++) {
            if (color_combiner_pool[i].cm.hash == cm->hash) {
                return prev_combiner = &color_combiner_pool[i];
            }
        }
    }

    gfx_flush();

    uint16_t slot = color_combiner_pool_index;
    bool reused = color_combiner_pool_size == CC_MAX_SHADERS;
    struct ColorCombiner *comb = &color_combiner_pool[slot];
    color_combiner_pool_index = (color_combiner_pool_index + 1) % CC_MAX_SHADERS;
    if (color_combiner_pool_size < CC_MAX_SHADERS) { color_combiner_pool_size++; }

    memcpy(&comb->cm, cm, sizeof(struct CombineMode));
    gfx_generate_cc(comb);
    gfx_cc_seen_add(&comb->cm);

    if (reused) { // a slot taken over drops its old combiner: index the pool again (rare)
        memset(sCcIndex, 0, sizeof(sCcIndex));
        for (uint16_t i = 0; i < color_combiner_pool_size; i++) { cc_index_insert(color_combiner_pool[i].cm.hash, i); }
    } else {
        cc_index_insert(comb->cm.hash, slot);
    }

    return prev_combiner = comb;
}

// last texture imported (bound) per tile; valid while epoch == sTexImportEpoch
struct TexImportMemo {
    const uint8_t *addr;
    uint8_t fmt, siz;
    uint32_t epoch;
};
static struct TexImportMemo sTexImportMemo[2];
static uint32_t sTexImportEpoch = 1;

// Test switch: true = the renderer's old code paths (SM64_GFX_LEGACY=1, or per frame in the A/B test)
bool gGfxLegacy = false;

void gfx_texture_cache_clear(void) {
    memset(&gfx_texture_cache, 0, sizeof(gfx_texture_cache));
    sTexImportEpoch++;
}

static bool gfx_texture_cache_lookup(int tile, struct TextureHashmapNode **n, const uint8_t *orig_addr, uint32_t fmt, uint32_t siz) {
    size_t hash = (uintptr_t)orig_addr;
#define CMPADDR(x, y) x == y

    hash = (hash >> HASH_SHIFT) & HASH_MASK;

    struct TextureHashmapNode **node = &gfx_texture_cache.hashmap[hash];
    while (node != NULL && *node != NULL && *node - gfx_texture_cache.pool < (int)gfx_texture_cache.pool_pos) {
        if (CMPADDR((*node)->texture_addr, orig_addr) && (*node)->fmt == fmt && (*node)->siz == siz) {
            gfx_rapi->select_texture(tile, (*node)->texture_id);
            *n = *node;
            return true;
        }
        node = &(*node)->next;
    }
    if (gfx_texture_cache.pool_pos >= sizeof(gfx_texture_cache.pool) / sizeof(struct TextureHashmapNode)) {
        // Pool is full. We just invalidate everything and start over.
        gfx_texture_cache.pool_pos = 0;
        node = &gfx_texture_cache.hashmap[hash];
        // puts("Clearing texture cache");
    }
    if (!node) { return false; }
    *node = &gfx_texture_cache.pool[gfx_texture_cache.pool_pos++];
    if ((*node)->texture_addr == NULL) {
        (*node)->texture_id = gfx_rapi->new_texture();
    }
    gfx_rapi->select_texture(tile, (*node)->texture_id);
    gfx_rapi->set_sampler_parameters(tile, false, 0, 0);
    (*node)->next = NULL;
    (*node)->texture_addr = orig_addr;
    (*node)->fmt = fmt;
    (*node)->siz = siz;
    (*node)->cms = 0;
    (*node)->cmt = 0;
    (*node)->linear_filter = false;
    *n = *node;
    return false;
    #undef CMPADDR
}

static void import_texture_rgba32(int tile) {
    tile = tile % MAX_TILES;
    if (!rdp.loaded_texture[tile].addr) { return; }
    uint32_t width = rdp.texture_tile[tile].line_size_bytes / 2;
    uint32_t height = (rdp.loaded_texture[tile].size_bytes / 2) / rdp.texture_tile[tile].line_size_bytes;
    gfx_rapi->upload_texture(rdp.loaded_texture[tile].addr, width, height);
}

static void import_texture_rgba16(int tile) {
    tile = tile % MAX_TILES;
    if (!rdp.loaded_texture[tile].addr) { return; }
    if (rdp.loaded_texture[tile].size_bytes * 2 > 0x2000) { return; }
    uint8_t rgba32_buf[0x2000];

    for (uint32_t i = 0; i < rdp.loaded_texture[tile].size_bytes / 2; i++) {
        uint16_t col16 = (rdp.loaded_texture[tile].addr[2 * i] << 8) | rdp.loaded_texture[tile].addr[2 * i + 1];
        uint8_t a = col16 & 1;
        uint8_t r = col16 >> 11;
        uint8_t g = (col16 >> 6) & 0x1f;
        uint8_t b = (col16 >> 1) & 0x1f;
        rgba32_buf[4*i + 0] = SCALE_5_8(r);
        rgba32_buf[4*i + 1] = SCALE_5_8(g);
        rgba32_buf[4*i + 2] = SCALE_5_8(b);
        rgba32_buf[4*i + 3] = a ? 255 : 0;
    }

    uint32_t width = rdp.texture_tile[tile].line_size_bytes / 2;
    uint32_t height = rdp.loaded_texture[tile].size_bytes / rdp.texture_tile[tile].line_size_bytes;

    gfx_rapi->upload_texture(rgba32_buf, width, height);
}

static void import_texture_ia4(int tile) {
    tile = tile % MAX_TILES;
    if (!rdp.loaded_texture[tile].addr) { return; }
    if (rdp.loaded_texture[tile].size_bytes * 8 > 0x8000) { return; }
    uint8_t rgba32_buf[0x8000];

    for (uint32_t i = 0; i < rdp.loaded_texture[tile].size_bytes * 2; i++) {
        uint8_t byte = rdp.loaded_texture[tile].addr[i / 2];
        uint8_t part = (byte >> (4 - (i % 2) * 4)) & 0xf;
        uint8_t intensity = part >> 1;
        uint8_t alpha = part & 1;
        uint8_t r = intensity;
        uint8_t g = intensity;
        uint8_t b = intensity;
        rgba32_buf[4*i + 0] = SCALE_3_8(r);
        rgba32_buf[4*i + 1] = SCALE_3_8(g);
        rgba32_buf[4*i + 2] = SCALE_3_8(b);
        rgba32_buf[4*i + 3] = alpha ? 255 : 0;
    }

    uint32_t width = rdp.texture_tile[tile].line_size_bytes * 2;
    uint32_t height = rdp.loaded_texture[tile].size_bytes / rdp.texture_tile[tile].line_size_bytes;

    gfx_rapi->upload_texture(rgba32_buf, width, height);
}

static void import_texture_ia8(int tile) {
    tile = tile % MAX_TILES;
    if (!rdp.loaded_texture[tile].addr) { return; }
    if (rdp.loaded_texture[tile].size_bytes * 4 > 0x4000) { return; }
    uint8_t rgba32_buf[0x4000];

    for (uint32_t i = 0; i < rdp.loaded_texture[tile].size_bytes; i++) {
        uint8_t intensity = rdp.loaded_texture[tile].addr[i] >> 4;
        uint8_t alpha = rdp.loaded_texture[tile].addr[i] & 0xf;
        uint8_t r = intensity;
        uint8_t g = intensity;
        uint8_t b = intensity;
        rgba32_buf[4*i + 0] = SCALE_4_8(r);
        rgba32_buf[4*i + 1] = SCALE_4_8(g);
        rgba32_buf[4*i + 2] = SCALE_4_8(b);
        rgba32_buf[4*i + 3] = SCALE_4_8(alpha);
    }

    uint32_t width = rdp.texture_tile[tile].line_size_bytes;
    uint32_t height = rdp.loaded_texture[tile].size_bytes / rdp.texture_tile[tile].line_size_bytes;

    gfx_rapi->upload_texture(rgba32_buf, width, height);
}

static void import_texture_ia16(int tile) {
    tile = tile % MAX_TILES;
    if (!rdp.loaded_texture[tile].addr) { return; }
    if (rdp.loaded_texture[tile].size_bytes * 2 > 0x2000) { return; }
    uint8_t rgba32_buf[0x2000];

    for (uint32_t i = 0; i < rdp.loaded_texture[tile].size_bytes / 2; i++) {
        uint8_t intensity = rdp.loaded_texture[tile].addr[2 * i];
        uint8_t alpha = rdp.loaded_texture[tile].addr[2 * i + 1];
        uint8_t r = intensity;
        uint8_t g = intensity;
        uint8_t b = intensity;
        rgba32_buf[4*i + 0] = r;
        rgba32_buf[4*i + 1] = g;
        rgba32_buf[4*i + 2] = b;
        rgba32_buf[4*i + 3] = alpha;
    }

    uint32_t width = rdp.texture_tile[tile].line_size_bytes / 2;
    uint32_t height = rdp.loaded_texture[tile].size_bytes / rdp.texture_tile[tile].line_size_bytes;

    gfx_rapi->upload_texture(rgba32_buf, width, height);
}

static void import_texture_i4(int tile) {
    tile = tile % MAX_TILES;
    if (!rdp.loaded_texture[tile].addr) { return; }
    if (rdp.loaded_texture[tile].size_bytes * 8 > 0x8000) { return; }
    uint8_t rgba32_buf[0x8000];

    for (uint32_t i = 0; i < rdp.loaded_texture[tile].size_bytes * 2; i++) {
        uint8_t byte = rdp.loaded_texture[tile].addr[i / 2];
        uint8_t intensity = (byte >> (4 - (i % 2) * 4)) & 0xf;
        rgba32_buf[4*i + 0] = SCALE_4_8(intensity);
        rgba32_buf[4*i + 1] = SCALE_4_8(intensity);
        rgba32_buf[4*i + 2] = SCALE_4_8(intensity);
        rgba32_buf[4*i + 3] = 255;
    }

    uint32_t width = rdp.texture_tile[tile].line_size_bytes * 2;
    uint32_t height = rdp.loaded_texture[tile].size_bytes / rdp.texture_tile[tile].line_size_bytes;

    gfx_rapi->upload_texture(rgba32_buf, width, height);
}

static void import_texture_i8(int tile) {
    tile = tile % MAX_TILES;
    if (!rdp.loaded_texture[tile].addr) { return; }
    if (rdp.loaded_texture[tile].size_bytes * 4 > 0x4000) { return; }
    uint8_t rgba32_buf[0x4000];

    for (uint32_t i = 0; i < rdp.loaded_texture[tile].size_bytes; i++) {
        uint8_t intensity = rdp.loaded_texture[tile].addr[i];
        rgba32_buf[4*i + 0] = intensity;
        rgba32_buf[4*i + 1] = intensity;
        rgba32_buf[4*i + 2] = intensity;
        rgba32_buf[4*i + 3] = 255;
    }

    uint32_t width = rdp.texture_tile[tile].line_size_bytes;
    uint32_t height = rdp.loaded_texture[tile].size_bytes / rdp.texture_tile[tile].line_size_bytes;

    gfx_rapi->upload_texture(rgba32_buf, width, height);
}

static void import_texture_ci4(int tile) {
    tile = tile % MAX_TILES;
    if (!rdp.loaded_texture[tile].addr) { return; }
    if (rdp.loaded_texture[tile].size_bytes * 8 > 0x8000) { return; }
    uint8_t rgba32_buf[0x8000];

    uint32_t palIndex = rdp.texture_tile[tile].palette;
    const uint8_t* palette;
    if (palIndex > 7)
        palette = rdp.palette[palIndex / 8];
    else
        palette = rdp.palette[palIndex / 8] + (palIndex % 8) * 16 * 2;

    for (uint32_t i = 0; i < rdp.loaded_texture[tile].size_bytes * 2; i++) {
        uint8_t byte = rdp.loaded_texture[tile].addr[i / 2];
        uint8_t idx = (byte >> (4 - (i % 2) * 4)) & 0xf;
        uint16_t col16 = (palette[idx * 2] << 8) | palette[idx * 2 + 1]; // Big endian load
        uint8_t a = col16 & 1;
        uint8_t r = col16 >> 11;
        uint8_t g = (col16 >> 6) & 0x1f;
        uint8_t b = (col16 >> 1) & 0x1f;
        rgba32_buf[4*i + 0] = SCALE_5_8(r);
        rgba32_buf[4*i + 1] = SCALE_5_8(g);
        rgba32_buf[4*i + 2] = SCALE_5_8(b);
        rgba32_buf[4*i + 3] = a ? 255 : 0;
    }

    uint32_t width = rdp.texture_tile[tile].line_size_bytes * 2;
    uint32_t height = rdp.loaded_texture[tile].size_bytes / rdp.texture_tile[tile].line_size_bytes;

    gfx_rapi->upload_texture(rgba32_buf, width, height);
}

static void import_texture_ci8(int tile) {
    tile = tile % MAX_TILES;
    if (!rdp.loaded_texture[tile].addr) { return; }
    if (rdp.loaded_texture[tile].size_bytes * 4 > 0x4000) { return; }
    uint8_t rgba32_buf[0x4000];

    for (uint32_t i = 0; i < rdp.loaded_texture[tile].size_bytes; i++) {
        uint8_t idx = rdp.loaded_texture[tile].addr[i];
        const uint8_t *palette = rdp.palette[idx / 128];
        uint16_t col16 = (palette[idx * 2] << 8) | palette[idx * 2 + 1]; // Big endian load
        uint8_t a = col16 & 1;
        uint8_t r = col16 >> 11;
        uint8_t g = (col16 >> 6) & 0x1f;
        uint8_t b = (col16 >> 1) & 0x1f;
        rgba32_buf[4*i + 0] = SCALE_5_8(r);
        rgba32_buf[4*i + 1] = SCALE_5_8(g);
        rgba32_buf[4*i + 2] = SCALE_5_8(b);
        rgba32_buf[4*i + 3] = a ? 255 : 0;
    }

    uint32_t width = rdp.texture_tile[tile].line_size_bytes;
    uint32_t height = rdp.loaded_texture[tile].size_bytes / rdp.texture_tile[tile].line_size_bytes;

    gfx_rapi->upload_texture(rgba32_buf, width, height);
}

static void import_texture(int tile) {
    tile = tile % MAX_TILES;
    extern s32 dynos_tex_import(void **output, void *ptr, s32 tile, void *grapi, void **hashmap, void *pool, s32 *poolpos, s32 poolsize);
    if (dynos_tex_import((void **) &rendering_state.textures[tile], (void *) rdp.loaded_texture[tile].addr, tile, gfx_rapi, (void **) gfx_texture_cache.hashmap, (void *) gfx_texture_cache.pool, (int *) &gfx_texture_cache.pool_pos, MAX_CACHED_TEXTURES)) { return; }
    uint8_t fmt = rdp.texture_tile[tile].fmt;
    uint8_t siz = rdp.texture_tile[tile].siz;

    if (!rdp.loaded_texture[tile].addr) {
#ifdef DEVELOPMENT
/*
        fprintf(stderr, "NULL texture: tile %d, format %d/%d, size %d\n",
                tile, (int)fmt, (int)siz, (int)rdp.loaded_texture[tile].size_bytes);
*/
#endif
        return;
    }

    if (gfx_texture_cache_lookup(tile, &rendering_state.textures[tile], rdp.loaded_texture[tile].addr, fmt, siz)) {
        return;
    }
    gPerfCounters.tex_uploads++;

    // the texture data is actual texture data
    //int t0 = get_time();
    if (fmt == G_IM_FMT_RGBA) {
        if (siz == G_IM_SIZ_32b) {
            import_texture_rgba32(tile);
        }
        else if (siz == G_IM_SIZ_16b) {
            import_texture_rgba16(tile);
        } else {
            sys_fatal("unsupported RGBA texture size: %u", siz);
        }
    } else if (fmt == G_IM_FMT_IA) {
        if (siz == G_IM_SIZ_4b) {
            import_texture_ia4(tile);
        } else if (siz == G_IM_SIZ_8b) {
            import_texture_ia8(tile);
        } else if (siz == G_IM_SIZ_16b) {
            import_texture_ia16(tile);
        } else {
            sys_fatal("unsupported IA texture size: %u", siz);
        }
    } else if (fmt == G_IM_FMT_CI) {
        if (siz == G_IM_SIZ_4b) {
            import_texture_ci4(tile);
        } else if (siz == G_IM_SIZ_8b) {
            import_texture_ci8(tile);
        } else {
            sys_fatal("unsupported CI texture size: %u", siz);
        }
    } else if (fmt == G_IM_FMT_I) {
        if (siz == G_IM_SIZ_4b) {
            import_texture_i4(tile);
        } else if (siz == G_IM_SIZ_8b) {
            import_texture_i8(tile);
        } else {
            sys_fatal("unsupported I texture size: %u", siz);
        }
    } else {
        sys_fatal("unsupported texture format: %u", fmt);
    }
    //int t1 = get_time();
    //printf("Time diff: %d\n", t1 - t0);
}

static void OPTIMIZE_O3 gfx_transposed_matrix_mul(VEC_OUT Vec3f res, const Vec3f a, const Mat4 b) {
    res[0] = a[0] * b[0][0] + a[1] * b[0][1] + a[2] * b[0][2];
    res[1] = a[0] * b[1][0] + a[1] * b[1][1] + a[2] * b[1][2];
    res[2] = a[0] * b[2][0] + a[1] * b[2][1] + a[2] * b[2][2];
}

static void calculate_normal_dir(const Light_t *light, Vec3f coeffs, bool applyLightingDir) {
    float light_dir[3] = {
        light->dir[0] / 127.0f,
        light->dir[1] / 127.0f,
        light->dir[2] / 127.0f
    };

    if (applyLightingDir) {
        light_dir[0] += gLightingDir[0];
        light_dir[1] += gLightingDir[1];
        light_dir[2] += gLightingDir[2];
    }

    gfx_transposed_matrix_mul(coeffs, light_dir, rsp.modelview_matrix_stack[rsp.modelview_matrix_stack_size - 1]);
    vec3f_normalize(coeffs);
}

static void OPTIMIZE_O3 gfx_sp_matrix(uint8_t parameters, const int32_t *addr) {

    Mat4 matrix;

    // remember inverse camera matrix to use for the lighting engine
    if (parameters == G_MTX_INVERSE_CAMERA_EXT) {
        if (addr) {
            memcpy(sInverseCameraMatrix, addr, sizeof(sInverseCameraMatrix));
            sHasInverseCameraMatrix = true;
        }
        return;
    }

#if 0
    // Original code when fixed point matrices were used
    for (int32_t i = 0; i < 4; i++) {
        for (int j = 0; j < 4; j += 2) {
            int32_t int_part = addr[i * 2 + j / 2];
            uint32_t frac_part = addr[8 + i * 2 + j / 2];
            matrix[i][j] = (int32_t)((int_part & 0xffff0000) | (frac_part >> 16)) / 65536.0f;
            matrix[i][j + 1] = (int32_t)((int_part << 16) | (frac_part & 0xffff)) / 65536.0f;
        }
    }
#else
    memcpy(matrix, addr, sizeof(matrix));
#endif


    if (parameters & G_MTX_PROJECTION) {
        if (parameters & G_MTX_LOAD) {
            mtxf_copy(rsp.P_matrix, matrix);
        } else {
            mtxf_mul(rsp.P_matrix, matrix, rsp.P_matrix);
        }
    } else { // G_MTX_MODELVIEW
        if ((parameters & G_MTX_PUSH) && rsp.modelview_matrix_stack_size < MAX_MATRIX_STACK_SIZE) {
            ++rsp.modelview_matrix_stack_size;
            mtxf_copy(rsp.modelview_matrix_stack[rsp.modelview_matrix_stack_size - 1], rsp.modelview_matrix_stack[rsp.modelview_matrix_stack_size - 2]);
        }
        if (parameters & G_MTX_LOAD) {
            mtxf_copy(rsp.modelview_matrix_stack[rsp.modelview_matrix_stack_size - 1], matrix);
        } else {
            mtxf_mul(rsp.modelview_matrix_stack[rsp.modelview_matrix_stack_size - 1], matrix, rsp.modelview_matrix_stack[rsp.modelview_matrix_stack_size - 1]);
        }
        rsp.lights_changed = 1;
    }
    mtxf_mul(rsp.MP_matrix, rsp.modelview_matrix_stack[rsp.modelview_matrix_stack_size - 1], rsp.P_matrix);
}

static void gfx_sp_pop_matrix(uint32_t count) {
    while (count--) {
        if (rsp.modelview_matrix_stack_size > 0) {
            --rsp.modelview_matrix_stack_size;
            if (rsp.modelview_matrix_stack_size > 0) {
                mtxf_mul(rsp.MP_matrix, rsp.modelview_matrix_stack[rsp.modelview_matrix_stack_size - 1], rsp.P_matrix);
            }
        }
    }
}

static float gfx_adjust_x_for_aspect_ratio(float x) {
    float adjusted = x * gfx_current_dimensions.x_adjust_ratio;

    // Force 2D coordinates to be aligned perfectly on the nearest pixel
    // This prevents MSAA sub-pixel gaps (e.g. on vanilla dialog boxes)
    // Skip DJUI coords (sOnlyTextureChangeOnAddrChange).
    if (!sOnlyTextureChangeOnAddrChange && rsp.P_matrix[3][3] > 0.5f && rdp.viewport.width > 0.0f) {
        float pixelX = rdp.viewport.x + (adjusted + 1.0f) * 0.5f * rdp.viewport.width;
        pixelX = floorf(pixelX + 0.5f);
        adjusted = ((pixelX - rdp.viewport.x) / rdp.viewport.width) * 2.0f - 1.0f;
    }

    return adjusted;
}

static OPTIMIZE_O3 void gfx_local_to_world_space(VEC_OUT Vec3f pos, VEC_OUT Vec3f normal) {
    if (!sHasInverseCameraMatrix) { return; }

    // strip view matrix off of the model-view matrix
    Mat4 model;
    mtxf_mul(model, rsp.modelview_matrix_stack[rsp.modelview_matrix_stack_size-1], sInverseCameraMatrix);

    // transform position to world
    Vec3f worldPos;
    worldPos[0] = pos[0] * model[0][0] + pos[1] * model[1][0] + pos[2] * model[2][0] + model[3][0];
    worldPos[1] = pos[0] * model[0][1] + pos[1] * model[1][1] + pos[2] * model[2][1] + model[3][1];
    worldPos[2] = pos[0] * model[0][2] + pos[1] * model[1][2] + pos[2] * model[2][2] + model[3][2];

    pos[0] = worldPos[0];
    pos[1] = worldPos[1];
    pos[2] = worldPos[2];

    // transform normal to world
    if (normal) {
        Vec3f worldNormal;
        worldNormal[0] = normal[0] * model[0][0] + normal[1] * model[1][0] + normal[2] * model[2][0];
        worldNormal[1] = normal[0] * model[0][1] + normal[1] * model[1][1] + normal[2] * model[2][1];
        worldNormal[2] = normal[0] * model[0][2] + normal[1] * model[1][2] + normal[2] * model[2][2];

        normal[0] = worldNormal[0];
        normal[1] = worldNormal[1];
        normal[2] = worldNormal[2];
    }
}

static void OPTIMIZE_O3 gfx_sp_vertex(size_t n_vertices, size_t dest_index, const Vtx *vertices, bool luaVertexColor) {
    if (!vertices) { return; }

#if defined(__GNUC__) || defined(__clang__)
    // The vertices lie all over the level's and the models' data, out of the cache when a frame gets
    // to them: on a phone's slow cores a fifth of this function's time was the wait for the first
    // read of each one. Ask for this load's and for as many after it now: a display list goes through
    // its vertex arrays in order, so the next load mostly begins where this one ends. (A hint only:
    // nothing is read, addresses past the data are harmless.) Display list time on a slow core -4.4%
    // (phone) and -2.0% (tablet), on a fast core no change.
    if (!gGfxLegacy) {
        const char *p = (const char *) vertices;
        const char *end = p + 2 * n_vertices * sizeof(Vtx);
        for (p += 64; p < end; p += 64) { __builtin_prefetch(p); }
    }
#endif

    Vec3f globalLightCached[2];
    Vec3f vertexColorCached;
    if ((rsp.geometry_mode & G_LIGHTING) && !(rsp.geometry_mode & G_LIGHT_MAP_EXT)) {
        for (int i = 0; i < 2; i++) {
            for (int j = 0; j < 3; j++)
                globalLightCached[i][j] = gLightingColor[i][j] / 255.0f;
        }
    }

    if (luaVertexColor) {
        if (!(rsp.geometry_mode & G_LIGHTING)) {
            for (int i = 0; i < 3; i ++) {
                vertexColorCached[i] = gVertexColor[i] / 255.0f;
            }
        }
    }

#ifdef __SSE__
    __m128 mat0 = _mm_load_ps(rsp.MP_matrix[0]);
    __m128 mat1 = _mm_load_ps(rsp.MP_matrix[1]);
    __m128 mat2 = _mm_load_ps(rsp.MP_matrix[2]);
    __m128 mat3 = _mm_load_ps(rsp.MP_matrix[3]);
#endif

    // loop invariants (the le_* getters are calls into another file)
    const enum LEMode leMode = le_get_mode();
    const bool leEnabled = le_is_enabled();
    // are we on affect all shaded surfaces mode and on a vertex colorable surface
    const bool affectAllVertexColored = (leMode == LE_MODE_AFFECT_ALL_SHADED_AND_COLORED && luaVertexColor);
    float baseR = 0, baseG = 0, baseB = 0;
    if ((rsp.geometry_mode & G_LIGHTING) && n_vertices > 0) {
        if (rsp.lights_changed) {
            bool applyLightingDir = !(rsp.geometry_mode & G_TEXTURE_GEN);
            for (int32_t i = 0; i < rsp.current_num_lights - 1; i++) {
                calculate_normal_dir(&rsp.current_lights[i], rsp.current_lights_coeffs[i], applyLightingDir);
            }
            static const Light_t lookat_x = {{0, 0, 0}, 0, {0, 0, 0}, 0, {0, 127, 0}, 0};
            static const Light_t lookat_y = {{0, 0, 0}, 0, {0, 0, 0}, 0, {127, 0, 0}, 0};
            calculate_normal_dir(&lookat_x, rsp.current_lookat_coeffs[0], applyLightingDir);
            calculate_normal_dir(&lookat_y, rsp.current_lookat_coeffs[1], applyLightingDir);
            rsp.lights_changed = false;
        }

        bool useShade = rsp.current_num_lights > 1 &&
            rsp.current_lights[rsp.current_num_lights - 2].col[0] == 0 &&
            rsp.current_lights[rsp.current_num_lights - 2].col[1] == 0 &&
            rsp.current_lights[rsp.current_num_lights - 2].col[2] == 0;
        if (gFullbright) {
            int32_t shadeIndex = rsp.current_num_lights > 1 ? rsp.current_num_lights - (useShade ? 1 : 2) : 0;
            baseR = rsp.current_lights[shadeIndex].col[0];
            baseG = rsp.current_lights[shadeIndex].col[1];
            baseB = rsp.current_lights[shadeIndex].col[2];
        } else {
            int32_t lightIndex = rsp.current_num_lights > 0 ? rsp.current_num_lights - 1 : 0;
            baseR = rsp.current_lights[lightIndex].col[0] * globalLightCached[1][0];
            baseG = rsp.current_lights[lightIndex].col[1] * globalLightCached[1][1];
            baseB = rsp.current_lights[lightIndex].col[2] * globalLightCached[1][2];
        }
    }

    for (size_t i = 0; i < n_vertices; i++, dest_index++) {
        const Vtx_t *v = &vertices[i].v;
        const Vtx_tn *vn = &vertices[i].n;
        struct GfxVertex *d = &rsp.loaded_vertices[dest_index];

#ifdef __SSE__
        __m128 ob0 = _mm_set1_ps(v->ob[0]);
        __m128 ob1 = _mm_set1_ps(v->ob[1]);
        __m128 ob2 = _mm_set1_ps(v->ob[2]);

        __m128 pos = _mm_add_ps(_mm_add_ps(_mm_add_ps(_mm_mul_ps(ob0, mat0), _mm_mul_ps(ob1, mat1)), _mm_mul_ps(ob2, mat2)), mat3);
        float x = pos[0];
        float y = pos[1];
        float z = pos[2];
        float w = pos[3];
#else
        float x = v->ob[0] * rsp.MP_matrix[0][0] + v->ob[1] * rsp.MP_matrix[1][0] + v->ob[2] * rsp.MP_matrix[2][0] + rsp.MP_matrix[3][0];
        float y = v->ob[0] * rsp.MP_matrix[0][1] + v->ob[1] * rsp.MP_matrix[1][1] + v->ob[2] * rsp.MP_matrix[2][1] + rsp.MP_matrix[3][1];
        float z = v->ob[0] * rsp.MP_matrix[0][2] + v->ob[1] * rsp.MP_matrix[1][2] + v->ob[2] * rsp.MP_matrix[2][2] + rsp.MP_matrix[3][2];
        float w = v->ob[0] * rsp.MP_matrix[0][3] + v->ob[1] * rsp.MP_matrix[1][3] + v->ob[2] * rsp.MP_matrix[2][3] + rsp.MP_matrix[3][3];
#endif

        x = gfx_adjust_x_for_aspect_ratio(x);

        short U = v->tc[0] * rsp.texture_scaling_factor.s >> 16;
        short V = v->tc[1] * rsp.texture_scaling_factor.t >> 16;

        if (rsp.geometry_mode & G_LIGHTING) {
            float r = baseR;
            float g = baseG;
            float b = baseB;

            signed char nx = vn->n[0];
            signed char ny = vn->n[1];
            signed char nz = vn->n[2];

            if (rsp.geometry_mode & G_PACKED_NORMALS_EXT) {
                unsigned short packedNormal = vn->flag;
                int xo = packedNormal >> 8;
                int yo = packedNormal & 0xFF;

                nx = xo & 0x7F;
                ny = yo & 0x7F;
                nz = (nx + ny) ^ 0x7F;

                if (nz & 0x80) {
                    nx ^= 0x7F;
                    ny ^= 0x7F;
                }

                nx = (xo & 0x80) ? -nx : nx;
                ny = (yo & 0x80) ? -ny : ny;

                SUPPORT_CHECK(absi(nx) + absi(ny) + absi(nz) == 127);
            }

            if (!gFullbright) {
                for (int32_t i = 0; i < rsp.current_num_lights - 1; i++) {
                    float intensity = 0;

                    intensity += nx * rsp.current_lights_coeffs[i][0];
                    intensity += ny * rsp.current_lights_coeffs[i][1];
                    intensity += nz * rsp.current_lights_coeffs[i][2];

                    intensity /= 127.0f;
                    if (intensity > 0.0f) {
                        r += intensity * rsp.current_lights[i].col[0] * globalLightCached[0][0];
                        g += intensity * rsp.current_lights[i].col[1] * globalLightCached[0][1];
                        b += intensity * rsp.current_lights[i].col[2] * globalLightCached[0][2];
                    }
                }
            }

            d->color.r = r > 255.0f ? 255 : (uint8_t)r;
            d->color.g = g > 255.0f ? 255 : (uint8_t)g;
            d->color.b = b > 255.0f ? 255 : (uint8_t)b;

            if (rsp.geometry_mode & G_PACKED_NORMALS_EXT) {
                float vtxR = (v->cn[0] / 255.0f);
                float vtxG = (v->cn[1] / 255.0f);
                float vtxB = (v->cn[2] / 255.0f);
                d->color.r *= vtxR;
                d->color.g *= vtxG;
                d->color.b *= vtxB;
            }

            if (rsp.geometry_mode & (G_FRESNEL_COLOR_EXT | G_FRESNEL_ALPHA_EXT)) {
                Vec3f vpos    = { v->ob[0], v->ob[1], v->ob[2] };
                Vec3f vnormal = { nx / 255.0f, ny / 255.0f, nz / 255.0f };
                // transform vpos and vnormal to world space
                gfx_local_to_world_space(vpos, vnormal);

                Vec3f viewDir = {
                    sInverseCameraMatrix[3][0] - vpos[0],
                    sInverseCameraMatrix[3][1] - vpos[1],
                    sInverseCameraMatrix[3][2] - vpos[2]
                };
                vec3f_normalize(viewDir);
                vec3f_normalize(vnormal);

                int32_t dot = (int32_t) (fabsf(vec3f_dot(vnormal, viewDir)) * 32767.0f);
                int32_t factor = ((rsp.fresnel_scale * dot) >> 15) + rsp.fresnel_offset;
                int32_t fresnel = clamp(factor << 8, 0, 0x7FFF);
                uint8_t result = (uint8_t) (fresnel >> 7);

                if (rsp.geometry_mode & G_FRESNEL_COLOR_EXT) {
                    d->color.r = d->color.g = d->color.b = result;
                }
                if (rsp.geometry_mode & G_FRESNEL_ALPHA_EXT) {
                    d->color.a = result;
                }
            }

            if (rsp.geometry_mode & G_TEXTURE_GEN) {
                float dotx = 0, doty = 0;
                dotx += nx * rsp.current_lookat_coeffs[0][0];
                dotx += ny * rsp.current_lookat_coeffs[0][1];
                dotx += nz * rsp.current_lookat_coeffs[0][2];
                doty += nx * rsp.current_lookat_coeffs[1][0];
                doty += ny * rsp.current_lookat_coeffs[1][1];
                doty += nz * rsp.current_lookat_coeffs[1][2];

                U = (int32_t)((dotx / 127.0f + 1.0f) / 4.0f * rsp.texture_scaling_factor.s);
                V = (int32_t)((doty / 127.0f + 1.0f) / 4.0f * rsp.texture_scaling_factor.t);
            }

            // if lighting engine is enabled and either we want to affect all shaded surfaces or the lighting engine geometry mode is on
            if (leEnabled && luaVertexColor && ((leMode != LE_MODE_AFFECT_ONLY_GEOMETRY_MODE) || (rsp.geometry_mode & G_LIGHTING_ENGINE_EXT))) {
                Color color = { gLEAmbientColor[0], gLEAmbientColor[1], gLEAmbientColor[2] };

                Vec3f vpos    = { v->ob[0], v->ob[1], v->ob[2] };
                Vec3f vnormal = { nx, ny, nz };

                CTX_BEGIN(CTX_LIGHTING);

                // transform vpos and vnormal to world space
                gfx_local_to_world_space(vpos, vnormal);

                le_calculate_lighting_color_with_normal(vpos, vnormal, color, 1.0f);

                CTX_END(CTX_LIGHTING);

                d->color.r *= color[0] / 255.0f;
                d->color.g *= color[1] / 255.0f;
                d->color.b *= color[2] / 255.0f;
            }
        // if lighting engine is enabled and we should affect all vertex colored surfaces or the lighting engine geometry mode is on
        } else if (leEnabled && !(rsp.geometry_mode & G_LIGHT_MAP_EXT) && (affectAllVertexColored || (rsp.geometry_mode & G_LIGHTING_ENGINE_EXT))) {
            Color color = { gLEAmbientColor[0], gLEAmbientColor[1], gLEAmbientColor[2] };

            Vec3f vpos = { v->ob[0], v->ob[1], v->ob[2] };

            CTX_BEGIN(CTX_LIGHTING);

            // transform vpos to world space
            gfx_local_to_world_space(vpos, NULL);

            // do multiplication based lighting instead of additive based lighting if we're not using the lighting engine geometry mode,
            // this is my compromise for retaining vertex colors vs lighting up darker surfaces.
            // if retaining color is the most important like on a red coin, don't use the lighting engine geometry mode.
            // if lighting up darker surfaces like in a map with prebaked lighting is the most important, use the lighting engine geometry mode.
            if (affectAllVertexColored && !(rsp.geometry_mode & G_LIGHTING_ENGINE_EXT)) {
                le_calculate_lighting_color(vpos, color, 1.0f);
            } else {
                le_calculate_vertex_lighting(v, vpos, color);
            }

            CTX_END(CTX_LIGHTING);

            // combine the colors
            if (affectAllVertexColored && !(rsp.geometry_mode & G_LIGHTING_ENGINE_EXT)) {
                d->color.r = (v->cn[0] * color[0] / 255.0f) * vertexColorCached[0];
                d->color.g = (v->cn[1] * color[1] / 255.0f) * vertexColorCached[1];
                d->color.b = (v->cn[2] * color[2] / 255.0f) * vertexColorCached[2];
            } else {
                if (luaVertexColor) {
                    d->color.r = color[0] * vertexColorCached[0];
                    d->color.g = color[1] * vertexColorCached[1];
                    d->color.b = color[2] * vertexColorCached[2];
                } else {
                    d->color.r = color[0];
                    d->color.g = color[1];
                    d->color.b = color[2];
                }
            }
        } else {
            if (!(rsp.geometry_mode & G_LIGHT_MAP_EXT) && luaVertexColor) {
                d->color.r = v->cn[0] * vertexColorCached[0];
                d->color.g = v->cn[1] * vertexColorCached[1];
                d->color.b = v->cn[2] * vertexColorCached[2];
            } else {
                d->color.r = v->cn[0];
                d->color.g = v->cn[1];
                d->color.b = v->cn[2];
            }
        }

        d->u = U;
        d->v = V;

        // trivial clip rejection
        d->clip_rej = 0;
        if (x < -w) d->clip_rej |= 1;
        if (x > w) d->clip_rej |= 2;
        if (y < -w) d->clip_rej |= 4;
        if (y > w) d->clip_rej |= 8;
        if (z < -w) d->clip_rej |= 16;
        if (z > w) d->clip_rej |= 32;

        d->x = x;
        d->y = y;
        d->z = z;
        d->w = w;

        if (rsp.geometry_mode & G_FOG) {
            if (fabsf(w) < 0.001f) {
                // To avoid division by zero
                w = 0.001f;
            }

            float winv = 1.0f / w;
            if (winv < 0.0f) {
                winv = 32767.0f;
            }

            z -= sDepthZSub;
            z *= sDepthZMult;
            z += sDepthZAdd;

            float fog_z = z * winv * rsp.fog_mul * gFogIntensity + rsp.fog_offset;

            if (fog_z < 0) fog_z = 0;
            if (fog_z > 255) fog_z = 255;
            d->fog_z = fog_z;
        }
        if (!(rsp.geometry_mode & G_FRESNEL_ALPHA_EXT)) {
            d->color.a = v->cn[3];
        }

        d->world_geometry = luaVertexColor;
    }
}

static void OPTIMIZE_O3 gfx_sp_tri1(uint8_t vtx1_idx, uint8_t vtx2_idx, uint8_t vtx3_idx) {
    struct GfxVertex *v1 = &rsp.loaded_vertices[vtx1_idx];
    struct GfxVertex *v2 = &rsp.loaded_vertices[vtx2_idx];
    struct GfxVertex *v3 = &rsp.loaded_vertices[vtx3_idx];
    struct GfxVertex *v_arr[3] = {v1, v2, v3};

    if (v1->clip_rej & v2->clip_rej & v3->clip_rej) {
        // The whole triangle lies outside the visible area
        return;
    }

    if ((rsp.geometry_mode & G_CULL_BOTH) != 0) {
        float dx1 = v1->x / (v1->w) - v2->x / (v2->w);
        float dy1 = v1->y / (v1->w) - v2->y / (v2->w);
        float dx2 = v3->x / (v3->w) - v2->x / (v2->w);
        float dy2 = v3->y / (v3->w) - v2->y / (v2->w);
        float cross = dx1 * dy2 - dy1 * dx2;

        if ((v1->w < 0) ^ (v2->w < 0) ^ (v3->w < 0)) {
            // If one vertex lies behind the eye, negating cross will give the correct result.
            // If all vertices lie behind the eye, the triangle will be rejected anyway.
            cross = -cross;
        }

        // Invert culling: back becomes front and front becomes back
        if (rsp.geometry_mode & G_CULL_INVERT_EXT) {
            cross = -cross;
        }

        switch (rsp.geometry_mode & G_CULL_BOTH) {
            case G_CULL_FRONT:
                if (cross <= 0) return;
                break;
            case G_CULL_BACK:
                if (cross >= 0) return;
                break;
            case G_CULL_BOTH:
                // Why is this even an option?
                // HACK: Instead of culling both sides and displaying nothing, cull nothing and display everything
                // this is needed because of the mirror room... some custom models will set/clear cull values resulting in cull both
                break;
        }
    }

    bool depth_test = (rsp.geometry_mode & G_ZBUFFER) == G_ZBUFFER;
    if (depth_test != rendering_state.depth_test) {
        gfx_flush();
        gfx_rapi->set_depth_test(depth_test);
        rendering_state.depth_test = depth_test;
    }

    bool z_upd = (rdp.other_mode_l & Z_UPD) == Z_UPD;
    if (z_upd != rendering_state.depth_mask) {
        gfx_flush();
        gfx_rapi->set_depth_mask(z_upd);
        rendering_state.depth_mask = z_upd;
    }

    bool zmode_decal = (rdp.other_mode_l & ZMODE_DEC) == ZMODE_DEC;
    if (zmode_decal != rendering_state.decal_mode) {
        gfx_flush();
        gfx_rapi->set_zmode_decal(zmode_decal);
        rendering_state.decal_mode = zmode_decal;
    }

    if (rdp.viewport_or_scissor_changed) {
        static uint32_t x_adjust_4by3_prev;
        if (memcmp(&rdp.viewport, &rendering_state.viewport, sizeof(rdp.viewport)) != 0
            || x_adjust_4by3_prev != gfx_current_dimensions.x_adjust_4by3) {
            gfx_flush();
            gfx_rapi->set_viewport(rdp.viewport.x + gfx_current_dimensions.x_adjust_4by3, rdp.viewport.y, rdp.viewport.width, rdp.viewport.height);
            rendering_state.viewport = rdp.viewport;
        }
        if (memcmp(&rdp.scissor, &rendering_state.scissor, sizeof(rdp.scissor)) != 0
            || x_adjust_4by3_prev != gfx_current_dimensions.x_adjust_4by3) {
            gfx_flush();
            gfx_rapi->set_scissor(rdp.scissor.x + gfx_current_dimensions.x_adjust_4by3, rdp.scissor.y, rdp.scissor.width, rdp.scissor.height);
            rendering_state.scissor = rdp.scissor;
        }
        rdp.viewport_or_scissor_changed = false;
        x_adjust_4by3_prev = gfx_current_dimensions.x_adjust_4by3;
    }

    struct CombineMode* cm = &rdp.combine_mode;

    cm->use_alpha      = (rdp.other_mode_l & (G_BL_A_MEM << 18))        == 0;
    cm->texture_edge   = (rdp.other_mode_l & CVG_X_ALPHA)               == CVG_X_ALPHA;
    cm->use_dither     = (rdp.other_mode_l & G_AC_DITHER)               == G_AC_DITHER;
    cm->use_2cycle     = (rdp.other_mode_h & (3U << G_MDSFT_CYCLETYPE)) == G_CYC_2CYCLE;
    cm->use_fog        = (rdp.other_mode_l >> 30)                       == G_BL_CLR_FOG;
    cm->light_map      = (rsp.geometry_mode & G_LIGHT_MAP_EXT)          == G_LIGHT_MAP_EXT;
    cm->world_geometry = gShaderFlagsEnabled && (v1->world_geometry && v2->world_geometry && v3->world_geometry);
    if (!gGfxLegacy) {
        // Specialized programs: the texture filter is compiled in, and the shader-flag effects
        // (which do nothing while every flag is off, the default) only when a flag is on.
        cm->spec = 1;
        cm->three_point = configFiltering == 2 && (rdp.other_mode_h & (3U << G_MDSFT_TEXTFILT)) != G_TF_POINT;
        cm->world_geometry &= sShaderFlagsActive;
        cm->exp_old = cm->three_point && (gPerfExperimentOff & 2) != 0;
    } else {
        cm->spec = 0;
        cm->three_point = 0;
        cm->exp_old = 0;
    }

    if (cm->texture_edge) {
        cm->use_alpha = true;
    }

    // hack: disable 2cycle if it uses a second texture that doesn't exist
    // this is because old rom hacks were ported assuming that 2cycle didn't exist
    // and were ported incorrectly
    if (!rdp.loaded_texture[1].addr && cm->use_2cycle && gfx_cm_uses_second_texture(cm)) {
        cm->use_2cycle = false;
    }

    struct ColorCombiner *comb = gfx_lookup_or_create_color_combiner(cm);
    cm = &comb->cm;

    struct ShaderProgram *prg = comb->prg;
    if (prg != rendering_state.shader_program) {
        gfx_flush();
        gPerfCounters.programs++;
        gfx_rapi->unload_shader(rendering_state.shader_program);
        gfx_rapi->load_shader(prg);
        rendering_state.shader_program = prg;
    }
    if (cm->use_alpha != rendering_state.alpha_blend) {
        gfx_flush();
        gfx_rapi->set_use_alpha(cm->use_alpha);
        rendering_state.alpha_blend = cm->use_alpha;
    }
    uint8_t num_inputs;
    bool used_textures[2];
    gfx_rapi->shader_get_info(prg, &num_inputs, used_textures);

    for (int32_t i = 0; i < 2; i++) {
        if (used_textures[i]) {
            if (rdp.textures_changed[i]) {
                // Display lists reload the same texture all the time (every coin, every
                // tree...). Re-importing it binds the same GL texture, so skip the import
                // and, above all, the flush (one draw call each) when nothing changed.
                const uint8_t *addr = rdp.loaded_texture[i].addr;
                uint8_t fmt = rdp.texture_tile[i].fmt;
                uint8_t siz = rdp.texture_tile[i].siz;
                struct TexImportMemo *memo = &sTexImportMemo[i];
                if (addr == NULL || gGfxLegacy || memo->epoch != sTexImportEpoch || memo->addr != addr || memo->fmt != fmt || memo->siz != siz) {
                    gfx_flush();
                    uint32_t pool_pos = gfx_texture_cache.pool_pos;
                    import_texture(i);
                    if (gfx_texture_cache.pool_pos < pool_pos) {
                        sTexImportEpoch++; // pool wrapped: slots (and bound GL textures) were reused
                    }
                    memo->addr = addr;
                    memo->fmt = fmt;
                    memo->siz = siz;
                    memo->epoch = sTexImportEpoch;
                }
                rdp.textures_changed[i] = false;
            }
            bool linear_filter = configFiltering && ((rdp.other_mode_h & (3U << G_MDSFT_TEXTFILT)) != G_TF_POINT);
            struct TextureHashmapNode* tex = rendering_state.textures[i];
            if (tex) {
                if (linear_filter != tex->linear_filter || rdp.texture_tile[i].cms != tex->cms || rdp.texture_tile[i].cmt != rendering_state.textures[i]->cmt) {
                    gfx_flush();
                    gfx_rapi->set_sampler_parameters(i, linear_filter, rdp.texture_tile[i].cms, rdp.texture_tile[i].cmt);
                    tex->linear_filter = linear_filter;
                    tex->cms = rdp.texture_tile[i].cms;
                    tex->cmt = rdp.texture_tile[i].cmt;
                }
            }
        }
    }

    // Per-triangle constants of the vertex attributes. The arithmetic is the same as when it
    // was done per vertex: u8 / 255.0f comes from sU8ToF (those same quotients) and the
    // power-of-two texture shifts are exact multiplies, so the output is bit-identical.
    const bool tex_linear = (rdp.other_mode_h & (3U << G_MDSFT_TEXTFILT)) != G_TF_POINT;
    float tex_w[2], tex_h[2], tex_uls8[2], tex_ult8[2], tex_smul[2], tex_tmul[2];
    for (int32_t j = 0; j < 2; j++) {
        if (!used_textures[j]) { continue; }
        const struct TextureTile *tt = &rdp.texture_tile[j];
        tex_w[j] = (uint32_t)((tt->lrs - tt->uls + 4) / 4);
        tex_h[j] = (uint32_t)((tt->lrt - tt->ult + 4) / 4);
        tex_uls8[j] = tt->uls * 8;
        tex_ult8[j] = tt->ult * 8;
        tex_smul[j] = tt->shifts == 0 ? 1.0f : (tt->shifts <= 10 ? 1.0f / (1 << tt->shifts) : (float)(1 << (16 - tt->shifts)));
        tex_tmul[j] = tt->shiftt == 0 ? 1.0f : (tt->shiftt <= 10 ? 1.0f / (1 << tt->shiftt) : (float)(1 << (16 - tt->shiftt)));
    }

    float fog_rgb[3] = { 0 };
    if (cm->use_fog) {
        fog_rgb[0] = sU8ToF[rdp.fog_color.r] * sU8ToF[gFogColor[0]];
        fog_rgb[1] = sU8ToF[rdp.fog_color.g] * sU8ToF[gFogColor[1]];
        fog_rgb[2] = sU8ToF[rdp.fog_color.b] * sU8ToF[gFogColor[2]];
    }

    // combiner inputs: a constant color, or the vertex color / alpha
    enum { IN_CONST, IN_SHADE, IN_SHADEA };
    uint8_t in_kind[8];
    float in_rgba[8][4];
    const bool use_alpha = cm->use_alpha;
    const bool alpha_one = cm->use_fog && cm->light_map; // shade alpha is 100% for fog
    if (num_inputs > 8) { num_inputs = 8; }
    for (int j = 0; j < num_inputs; j++) {
        const struct RGBA *c = NULL;
        uint8_t all = 0;
        in_kind[j] = IN_CONST;
        switch (comb->shader_input_mapping[j]) {
            case CC_PRIM:   c = &rdp.prim_color; break;
            case CC_ENV:    c = &rdp.env_color; break;
            case CC_SHADE:  in_kind[j] = IN_SHADE; break;
            case CC_SHADEA: in_kind[j] = IN_SHADEA; break;
            case CC_PRIMA:  all = rdp.prim_color.a; break;
            case CC_ENVA:   all = rdp.env_color.a; break;
            case CC_LOD: {
                float distance_frac = (v1->w - 3000.0f) / 3000.0f;
                if (distance_frac < 0.0f) distance_frac = 0.0f;
                if (distance_frac > 1.0f) distance_frac = 1.0f;
                all = distance_frac * 255.0f;
                break;
            }
            default: break;
        }
        if (in_kind[j] == IN_CONST) {
            in_rgba[j][0] = sU8ToF[c ? c->r : all];
            in_rgba[j][1] = sU8ToF[c ? c->g : all];
            in_rgba[j][2] = sU8ToF[c ? c->b : all];
            in_rgba[j][3] = alpha_one ? 1.0f : sU8ToF[c ? c->a : all];
        }
    }

    for (int32_t i = 0; i < 3; i++) {
        const struct GfxVertex *vtx = v_arr[i];
        float z = vtx->z, w = vtx->w;
        if (sZIsFrom0To1) {
            z = (z + w) / 2.0f;
        }
        float *out = &buf_vbo[buf_vbo_len];
        *out++ = vtx->x;
        *out++ = vtx->y;
        *out++ = z;
        *out++ = w;
        for (int32_t j = 0; j < 2; j++) {
            if (used_textures[j]) {
                float u = (vtx->u - tex_uls8[j]) / 32.0f;
                float v = (vtx->v - tex_ult8[j]) / 32.0f;
                u *= tex_smul[j];
                v *= tex_tmul[j];
                if (tex_linear) {
                    // Linear filter adds 0.5f to the coordinates (why?)
                    u += 0.5f;
                    v += 0.5f;
                }
                *out++ = u / tex_w[j];
                *out++ = v / tex_h[j];
            }
        }

        if (cm->use_fog) {
            *out++ = fog_rgb[0];
            *out++ = fog_rgb[1];
            *out++ = fog_rgb[2];
            *out++ = sU8ToF[vtx->fog_z]; // fog factor (not alpha)
        }

        if (cm->light_map) {
            const struct RGBA* col = &vtx->color;
            *out++ = ( (((uint16_t)col->g) << 8) | ((uint16_t)col->r) ) / 65535.0f;
            *out++ = 1.0f - (( (((uint16_t)col->a) << 8) | ((uint16_t)col->b) ) / 65535.0f);
        }

        for (int j = 0; j < num_inputs; j++) {
            switch (in_kind[j]) {
                case IN_CONST:
                    *out++ = in_rgba[j][0];
                    *out++ = in_rgba[j][1];
                    *out++ = in_rgba[j][2];
                    if (use_alpha) { *out++ = in_rgba[j][3]; }
                    break;
                case IN_SHADE:
                    *out++ = sU8ToF[vtx->color.r];
                    *out++ = sU8ToF[vtx->color.g];
                    *out++ = sU8ToF[vtx->color.b];
                    if (use_alpha) { *out++ = cm->use_fog ? 1.0f : sU8ToF[vtx->color.a]; }
                    break;
                default: { // IN_SHADEA
                    float a = sU8ToF[vtx->color.a];
                    *out++ = a;
                    *out++ = a;
                    *out++ = a;
                    if (use_alpha) { *out++ = alpha_one ? 1.0f : a; }
                    break;
                }
            }
        }
        buf_vbo_len = out - buf_vbo;
    }
    if (++buf_vbo_num_tris == MAX_BUFFERED) {
        gfx_flush();
    }
}

static void gfx_sp_geometry_mode(uint32_t clear, uint32_t set) {
    rsp.geometry_mode &= ~clear;
    rsp.geometry_mode |= set;
}

static void gfx_calc_and_set_viewport(const Vp_t *viewport) {
    // 2 bits fraction
    float width = 2.0f * viewport->vscale[0] / 4.0f;
    float height = 2.0f * viewport->vscale[1] / 4.0f;
    float x = (viewport->vtrans[0] / 4.0f) - width / 2.0f;
    float y = SCREEN_HEIGHT - ((viewport->vtrans[1] / 4.0f) + height / 2.0f);

    width *= RATIO_X;
    height *= RATIO_Y;
    x *= RATIO_X;
    y *= RATIO_Y;

    rdp.viewport.x = x;
    rdp.viewport.y = y;
    rdp.viewport.width = width;
    rdp.viewport.height = height;

    rdp.viewport_or_scissor_changed = true;
}

static void gfx_sp_movemem(uint8_t index, uint16_t offset, const void* data) {
    if (!data) { return; }
    switch (index) {
        case G_MV_VIEWPORT:
            gfx_calc_and_set_viewport((const Vp_t *) data);
            break;
#if 0
        case G_MV_LOOKATY:
        case G_MV_LOOKATX:
            memcpy(rsp.current_lookat + (index - G_MV_LOOKATY) / 2, data, sizeof(Light_t));
            //rsp.lights_changed = 1;
            break;
#endif
#ifdef F3DEX_GBI_2
        case G_MV_LIGHT: {
            int lightidx = offset / 24 - 2;
            if (lightidx >= 0 && lightidx <= MAX_LIGHTS) { // skip lookat
                // NOTE: reads out of bounds if it is an ambient light
                memcpy(rsp.current_lights + lightidx, data, sizeof(Light_t));
            }
            break;
        }
#else
        case G_MV_L0:
        case G_MV_L1:
        case G_MV_L2:
        case G_MV_L3:
        case G_MV_L4:
        case G_MV_L5:
        case G_MV_L6:
            // NOTE: reads out of bounds if it is an ambient light
            memcpy(rsp.current_lights + (index - G_MV_L0) / 2, data, sizeof(Light_t));
            break;
#endif
    }
}

#ifdef F3DEX_GBI_2E
static void gfx_sp_copymem(uint8_t idx, uint16_t dstofs, uint16_t srcofs, UNUSED uint8_t words) {
    if (idx == G_MV_LIGHT) {
        const int srcidx = srcofs / 24 - 2;
        const int dstidx = dstofs / 24 - 2;
        if (srcidx <= MAX_LIGHTS && dstidx <= MAX_LIGHTS) {
            memcpy(rsp.current_lights + dstidx, rsp.current_lights + srcidx, sizeof(Light_t));
        }
    }
}
#endif

static void gfx_sp_moveword(uint8_t index, uint16_t offset, uint32_t data) {
    switch (index) {
        case G_MW_NUMLIGHT:
#ifdef F3DEX_GBI_2
            rsp.current_num_lights = data / 24 + 1; // add ambient light
#else
            // Ambient light is included
            // The 31th bit is a flag that lights should be recalculated
            rsp.current_num_lights = (data - 0x80000000U) / 32;
#endif
            rsp.lights_changed = 1;
            break;
        case G_MW_FOG:
            rsp.fog_mul = (int16_t)(data >> 16);
            rsp.fog_offset = (int16_t)data;

            // Alter depth buffer to deal with new near plane
            sDepthZAdd = (gProjectionMaxNearValue - gProjectionVanillaNearValue) + gProjectionMaxNearValue;
            sDepthZMult = (gProjectionVanillaFarValue - gProjectionMaxNearValue) / (gProjectionVanillaFarValue - gProjectionVanillaNearValue);
            sDepthZSub = gProjectionVanillaNearValue;

            break;
        case G_MW_FX:
            if (offset == G_MWO_FRESNEL) {
                rsp.fresnel_scale = (int16_t)(data >> 16);
                rsp.fresnel_offset = (int16_t)data;
            }
            break;
        case G_MW_LIGHTCOL: {
            int light_num = offset / 24;
            // data = packed color
            if (light_num >= 0 && light_num <= MAX_LIGHTS) {
                rsp.current_lights[light_num].col[0] = (uint8_t)(data >> 24);
                rsp.current_lights[light_num].col[1] = (uint8_t)(data >> 16);
                rsp.current_lights[light_num].col[2] = (uint8_t)(data >> 8);
            }
            break;
        }
    }
}

static void gfx_sp_texture(uint16_t sc, uint16_t tc, UNUSED uint8_t level, UNUSED uint8_t tile, UNUSED uint8_t on) {
    rsp.texture_scaling_factor.s = sc;
    rsp.texture_scaling_factor.t = tc;
}

static void gfx_dp_set_scissor(UNUSED uint32_t mode, uint32_t ulx, uint32_t uly, uint32_t lrx, uint32_t lry) {
    float x = ulx / 4.0f * RATIO_X;
    float y = (SCREEN_HEIGHT - lry / 4.0f) * RATIO_Y;
    float width = (lrx - ulx) / 4.0f * RATIO_X;
    float height = (lry - uly) / 4.0f * RATIO_Y;

    rdp.scissor.x = x;
    rdp.scissor.y = y;
    rdp.scissor.width = width;
    rdp.scissor.height = height;

    rdp.viewport_or_scissor_changed = true;
}

static void gfx_dp_set_texture_image(UNUSED uint32_t format, uint32_t size, UNUSED uint32_t width, const void* addr) {
    rdp.texture_to_load.addr = addr;
    rdp.texture_to_load.siz = size;
}

static void gfx_dp_set_tile(uint8_t fmt, uint32_t siz, uint32_t line, uint32_t tmem, uint8_t tile, uint32_t palette, uint32_t cmt, uint32_t maskt, uint32_t shiftt, uint32_t cms, uint32_t masks, uint32_t shifts) {
    rdp.texture_tile[tile].fmt = fmt;
    rdp.texture_tile[tile].siz = siz;
    rdp.texture_tile[tile].cms = cms;
    rdp.texture_tile[tile].cmt = cmt;
    rdp.texture_tile[tile].shifts = shifts;
    rdp.texture_tile[tile].shiftt = shiftt;
    rdp.texture_tile[tile].masks = masks;
    rdp.texture_tile[tile].maskt = maskt;
    rdp.texture_tile[tile].line_size_bytes = line * 8;
    rdp.texture_tile[tile].tmem = tmem;
    rdp.texture_tile[tile].palette = palette;
    // For some reason toad player's face breaks without this line, everything else is fine though
    rdp.texture_tile[tile].index = (tile == G_TX_LOADTILE ? tmem/256 : (tile == G_TX_LOADTILE_6_UNKNOWN ? 1 : 0));
    if (!sOnlyTextureChangeOnAddrChange) {
        rdp.textures_changed[0] = true;
        rdp.textures_changed[1] = true;
    }
}

static void gfx_dp_set_tile_size(uint8_t tile, uint16_t uls, uint16_t ult, uint16_t lrs, uint16_t lrt) {
    rdp.texture_tile[tile].uls = uls;
    rdp.texture_tile[tile].ult = ult;
    rdp.texture_tile[tile].lrs = lrs;
    rdp.texture_tile[tile].lrt = lrt;
    if (!sOnlyTextureChangeOnAddrChange) {
        rdp.textures_changed[0] = true;
        rdp.textures_changed[1] = true;
    }
}

static void gfx_dp_load_tlut(uint8_t tile, uint32_t high_index) {
    SUPPORT_CHECK(rdp.texture_to_load.siz == G_IM_SIZ_16b);
    if (rdp.texture_tile[tile].tmem == 256) {
        rdp.palette[0] = rdp.texture_to_load.addr;
        if (high_index == 255) {
            rdp.palette[1] = rdp.texture_to_load.addr + 256;
        }
    } else {
        rdp.palette[1] = rdp.texture_to_load.addr;
    }
}

static void gfx_dp_load_block(uint8_t tile, uint32_t uls, uint32_t ult, uint32_t lrs, UNUSED uint32_t dxt) {
    //if (tile == 1) return;
    SUPPORT_CHECK(uls == 0);
    SUPPORT_CHECK(ult == 0);

    // The lrs field rather seems to be number of pixels to load
    uint32_t word_size_shift = 0;
    switch (rdp.texture_to_load.siz) {
        case G_IM_SIZ_4b:
            word_size_shift = 0; // Or -1? It's unused in SM64 anyway.
            break;
        case G_IM_SIZ_8b:
            word_size_shift = 0;
            break;
        case G_IM_SIZ_16b:
            word_size_shift = 1;
            break;
        case G_IM_SIZ_32b:
            word_size_shift = 2;
            break;
    }
    uint32_t size_bytes = (lrs + 1) << word_size_shift;
    gfx_update_loaded_texture(tile, size_bytes, rdp.texture_to_load.addr);
}

static void gfx_dp_load_tile(uint8_t tile, uint32_t uls, uint32_t ult, uint32_t lrs, uint32_t lrt) {
    SUPPORT_CHECK(uls == 0);
    SUPPORT_CHECK(ult == 0);

    uint32_t word_size_shift = 0;
    switch (rdp.texture_to_load.siz) {
        case G_IM_SIZ_4b:
            word_size_shift = 0; // Or -1? It's unused in SM64 anyway.
            break;
        case G_IM_SIZ_8b:
            word_size_shift = 0;
            break;
        case G_IM_SIZ_16b:
            word_size_shift = 1;
            break;
        case G_IM_SIZ_32b:
            word_size_shift = 2;
            break;
    }

    uint32_t size_bytes = (((lrs >> G_TEXTURE_IMAGE_FRAC) + 1) * ((lrt >> G_TEXTURE_IMAGE_FRAC) + 1)) << word_size_shift;
    gfx_update_loaded_texture(tile, size_bytes, rdp.texture_to_load.addr);
    rdp.texture_tile[tile].uls = uls;
    rdp.texture_tile[tile].ult = ult;
    rdp.texture_tile[tile].lrs = lrs;
    rdp.texture_tile[tile].lrt = lrt;
}

static void gfx_dp_set_combine_mode(uint32_t rgb1, uint32_t alpha1, uint32_t rgb2, uint32_t alpha2) {
    //printf(">>> combine: %08x %08x %08x %08x\n", rgb1, alpha1, rgb2, alpha2);
    memset(&rdp.combine_mode, 0, sizeof(struct CombineMode));

    rdp.combine_mode.rgb1 = rgb1;
    rdp.combine_mode.alpha1 = alpha1;

    rdp.combine_mode.rgb2 = rgb2;
    rdp.combine_mode.alpha2 = alpha2;

    rdp.combine_mode.flags = 0;
}

static void gfx_dp_set_env_color(uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    rdp.env_color.r = r;
    rdp.env_color.g = g;
    rdp.env_color.b = b;
    rdp.env_color.a = a;
}

static void gfx_dp_set_env_rgb(uint8_t r, uint8_t g, uint8_t b) {
    rdp.env_color.r = r;
    rdp.env_color.g = g;
    rdp.env_color.b = b;
}

static void gfx_dp_set_prim_color(uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    rdp.prim_color.r = r;
    rdp.prim_color.g = g;
    rdp.prim_color.b = b;
    rdp.prim_color.a = a;
}

static void gfx_dp_set_fog_color(uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    rdp.fog_color.r = r;
    rdp.fog_color.g = g;
    rdp.fog_color.b = b;
    rdp.fog_color.a = a;
}

static void gfx_dp_set_fill_color(uint32_t packed_color) {
    uint16_t col16 = (uint16_t)packed_color;
    uint32_t r = col16 >> 11;
    uint32_t g = (col16 >> 6) & 0x1f;
    uint32_t b = (col16 >> 1) & 0x1f;
    uint32_t a = col16 & 1;
    rdp.fill_color.r = SCALE_5_8(r);
    rdp.fill_color.g = SCALE_5_8(g);
    rdp.fill_color.b = SCALE_5_8(b);
    rdp.fill_color.a = a * 255;
}

static void gfx_draw_rectangle(int32_t ulx, int32_t uly, int32_t lrx, int32_t lry) {
    uint32_t saved_other_mode_h = rdp.other_mode_h;
    uint32_t cycle_type = (rdp.other_mode_h & (3U << G_MDSFT_CYCLETYPE));

    if (cycle_type == G_CYC_COPY) {
        rdp.other_mode_h = (rdp.other_mode_h & ~(3U << G_MDSFT_TEXTFILT)) | G_TF_POINT;
    }

    // U10.2 coordinates
    float ulxf = ulx;
    float ulyf = uly;
    float lrxf = lrx;
    float lryf = lry;

    ulxf = ulxf / (4.0f * HALF_SCREEN_WIDTH) - 1.0f;
    ulyf = -(ulyf / (4.0f * HALF_SCREEN_HEIGHT)) + 1.0f;
    lrxf = lrxf / (4.0f * HALF_SCREEN_WIDTH) - 1.0f;
    lryf = -(lryf / (4.0f * HALF_SCREEN_HEIGHT)) + 1.0f;

    ulxf = gfx_adjust_x_for_aspect_ratio(ulxf);
    lrxf = gfx_adjust_x_for_aspect_ratio(lrxf);

    struct GfxVertex* ul = &rsp.loaded_vertices[MAX_VERTICES + 0];
    struct GfxVertex* ll = &rsp.loaded_vertices[MAX_VERTICES + 1];
    struct GfxVertex* lr = &rsp.loaded_vertices[MAX_VERTICES + 2];
    struct GfxVertex* ur = &rsp.loaded_vertices[MAX_VERTICES + 3];

    ul->x = ulxf;
    ul->y = ulyf;
    ul->z = -1.0f;
    ul->w = 1.0f;

    ll->x = ulxf;
    ll->y = lryf;
    ll->z = -1.0f;
    ll->w = 1.0f;

    lr->x = lrxf;
    lr->y = lryf;
    lr->z = -1.0f;
    lr->w = 1.0f;

    ur->x = lrxf;
    ur->y = ulyf;
    ur->z = -1.0f;
    ur->w = 1.0f;

    // The coordinates for texture rectangle shall bypass the viewport setting
    struct Box default_viewport = {0, 0, gfx_current_dimensions.width, gfx_current_dimensions.height};
    struct Box viewport_saved = rdp.viewport;
    uint32_t geometry_mode_saved = rsp.geometry_mode;

    rdp.viewport = default_viewport;
    rdp.viewport_or_scissor_changed = true;
    rsp.geometry_mode = 0;

    gfx_sp_tri1(MAX_VERTICES + 0, MAX_VERTICES + 1, MAX_VERTICES + 3);
    gfx_sp_tri1(MAX_VERTICES + 1, MAX_VERTICES + 2, MAX_VERTICES + 3);

    rsp.geometry_mode = geometry_mode_saved;
    rdp.viewport = viewport_saved;
    rdp.viewport_or_scissor_changed = true;

    if (cycle_type == G_CYC_COPY) {
        rdp.other_mode_h = saved_other_mode_h;
    }
}

static void gfx_dp_texture_rectangle(int32_t ulx, int32_t uly, int32_t lrx, int32_t lry, UNUSED uint8_t tile, int16_t uls, int16_t ult, int16_t dsdx, int16_t dtdy, bool flip) {
    struct CombineMode saved_combine_mode = rdp.combine_mode;
    if ((rdp.other_mode_h & (3U << G_MDSFT_CYCLETYPE)) == G_CYC_COPY) {
        // Per RDP Command Summary Set Tile's shift s and this dsdx should be set to 4 texels
        // Divide by 4 to get 1 instead
        dsdx >>= 2;

        // Color combiner is turned off in copy mode
        gfx_dp_set_combine_mode(
            color_comb_rgb  (G_CCMUX_0, G_CCMUX_0, G_CCMUX_0, G_CCMUX_TEXEL0, 0),
            color_comb_alpha(G_CCMUX_0, G_CCMUX_0, G_CCMUX_0, G_ACMUX_TEXEL0, 0),
            color_comb_rgb  (G_CCMUX_0, G_CCMUX_0, G_CCMUX_0, G_CCMUX_TEXEL0, 1),
            color_comb_alpha(G_CCMUX_0, G_CCMUX_0, G_CCMUX_0, G_ACMUX_TEXEL0, 1));

        // Per documentation one extra pixel is added in this modes to each edge
        lrx += 1 << 2;
        lry += 1 << 2;
    }

    // uls and ult are S10.5
    // dsdx and dtdy are S5.10
    // lrx, lry, ulx, uly are U10.2
    // lrs, lrt are S10.5
    if (flip) {
        dsdx = -dsdx;
        dtdy = -dtdy;
    }
    int16_t width = !flip ? lrx - ulx : lry - uly;
    int16_t height = !flip ? lry - uly : lrx - ulx;
    float lrs = ((uls << 7) + dsdx * width) >> 7;
    float lrt = ((ult << 7) + dtdy * height) >> 7;

    struct GfxVertex* ul = &rsp.loaded_vertices[MAX_VERTICES + 0];
    struct GfxVertex* ll = &rsp.loaded_vertices[MAX_VERTICES + 1];
    struct GfxVertex* lr = &rsp.loaded_vertices[MAX_VERTICES + 2];
    struct GfxVertex* ur = &rsp.loaded_vertices[MAX_VERTICES + 3];
    ul->u = uls;
    ul->v = ult;
    lr->u = lrs;
    lr->v = lrt;
    if (!flip) {
        ll->u = uls;
        ll->v = lrt;
        ur->u = lrs;
        ur->v = ult;
    } else {
        ll->u = lrs;
        ll->v = ult;
        ur->u = uls;
        ur->v = lrt;
    }

    gfx_draw_rectangle(ulx, uly, lrx, lry);

    u32 cflags = rdp.combine_mode.flags;
    rdp.combine_mode = saved_combine_mode;
    rdp.combine_mode.flags = cflags;
}

static void gfx_dp_fill_rectangle(int32_t ulx, int32_t uly, int32_t lrx, int32_t lry) {
    if (rdp.color_image_address == rdp.z_buf_address) {
        // Don't clear Z buffer here since we already did it with glClear
        return;
    }
    uint32_t mode = (rdp.other_mode_h & (3U << G_MDSFT_CYCLETYPE));

    if (mode == G_CYC_COPY || mode == G_CYC_FILL) {
        // Per documentation one extra pixel is added in this modes to each edge
        lrx += 1 << 2;
        lry += 1 << 2;
    }

    for (int32_t i = MAX_VERTICES; i < MAX_VERTICES + 4; i++) {
        struct GfxVertex* v = &rsp.loaded_vertices[i];
        v->color = rdp.fill_color;
    }

    struct CombineMode saved_combine_mode = rdp.combine_mode;
    gfx_dp_set_combine_mode(
        color_comb_rgb  (G_CCMUX_0, G_CCMUX_0, G_CCMUX_0, G_CCMUX_SHADE, 0),
        color_comb_alpha(G_CCMUX_0, G_CCMUX_0, G_CCMUX_0, G_ACMUX_SHADE, 0),
        color_comb_rgb  (G_CCMUX_0, G_CCMUX_0, G_CCMUX_0, G_CCMUX_SHADE, 1),
        color_comb_alpha(G_CCMUX_0, G_CCMUX_0, G_CCMUX_0, G_ACMUX_SHADE, 1));
    gfx_draw_rectangle(ulx, uly, lrx, lry);

    u32 cflags = rdp.combine_mode.flags;
    rdp.combine_mode = saved_combine_mode;
    rdp.combine_mode.flags = cflags;
}

static void gfx_dp_set_z_image(void *z_buf_address) {
    rdp.z_buf_address = z_buf_address;
}

static void gfx_dp_set_color_image(UNUSED uint32_t format, UNUSED uint32_t size, UNUSED uint32_t width, void* address) {
    rdp.color_image_address = address;
}

static void gfx_sp_set_other_mode(uint32_t shift, uint32_t num_bits, uint64_t mode) {
    uint64_t mask = (((uint64_t)1 << num_bits) - 1) << shift;
    uint64_t om = rdp.other_mode_l | ((uint64_t)rdp.other_mode_h << 32);
    om = (om & ~mask) | mode;
    rdp.other_mode_l = (uint32_t)om;
    rdp.other_mode_h = (uint32_t)(om >> 32);
}

static inline void *seg_addr(uintptr_t w1) {
    return (void *) w1;
}

#define C0(pos, width) ((cmd->words.w0 >> (pos)) & ((1U << width) - 1))
#define C1(pos, width) ((cmd->words.w1 >> (pos)) & ((1U << width) - 1))

static void OPTIMIZE_O3 gfx_run_dl(Gfx* cmd) {
    if (!cmd) { return; }

    for (;;) {
        uint32_t opcode = cmd->words.w0 >> 24;

        switch (opcode) {
            // RSP commands:
            case G_MTX:
#ifdef F3DEX_GBI_2
                gfx_sp_matrix(C0(0, 8) ^ G_MTX_PUSH, (const int32_t *) seg_addr(cmd->words.w1));
#else
                gfx_sp_matrix(C0(16, 8), (const int32_t *) seg_addr(cmd->words.w1));
#endif
                break;
            case (uint8_t)G_POPMTX:
#ifdef F3DEX_GBI_2
                gfx_sp_pop_matrix(cmd->words.w1 / 64);
#else
                gfx_sp_pop_matrix(1);
#endif
                break;
            case G_MOVEMEM:
#ifdef F3DEX_GBI_2
                gfx_sp_movemem(C0(0, 8), C0(8, 8) * 8, seg_addr(cmd->words.w1));
#else
                gfx_sp_movemem(C0(16, 8), 0, seg_addr(cmd->words.w1));
#endif
                break;
            case (uint8_t)G_MOVEWORD:
#ifdef F3DEX_GBI_2
                gfx_sp_moveword(C0(16, 8), C0(0, 16), cmd->words.w1);
#else
                gfx_sp_moveword(C0(0, 8), C0(8, 16), cmd->words.w1);
#endif
                break;
#ifdef F3DEX_GBI_2E
            case (uint8_t)G_COPYMEM:
                gfx_sp_copymem(C0(0, 8), C0(8, 8) * 8, C0(16, 8) * 8, C1(0, 8));
                break;
#endif
            case (uint8_t)G_TEXTURE:
#ifdef F3DEX_GBI_2
                gfx_sp_texture(C1(16, 16), C1(0, 16), C0(11, 3), C0(8, 3), C0(1, 7));
#else
                gfx_sp_texture(C1(16, 16), C1(0, 16), C0(11, 3), C0(8, 3), C0(0, 8));
#endif
                break;
            case G_VTX:
#ifdef F3DEX_GBI_2
                gfx_sp_vertex(C0(12, 8), C0(1, 7) - C0(12, 8), seg_addr(cmd->words.w1), true);
#elif defined(F3DEX_GBI) || defined(F3DLP_GBI)
                gfx_sp_vertex(C0(10, 6), C0(16, 8) / 2, seg_addr(cmd->words.w1), true);
#else
                gfx_sp_vertex((C0(0, 16)) / sizeof(Vtx), C0(16, 4), seg_addr(cmd->words.w1), true);
#endif
                break;
            case G_DL:
                if (C0(16, 1) == 0) {
                    // Push return address
                    gfx_run_dl((Gfx *)seg_addr(cmd->words.w1));
                } else {
                    cmd = (Gfx *)seg_addr(cmd->words.w1);
                    --cmd; // increase after break
                }
                break;
            case (uint8_t)G_ENDDL:
                return;
#ifdef F3DEX_GBI_2
            case G_GEOMETRYMODE:
                gfx_sp_geometry_mode(~C0(0, 24), cmd->words.w1);
                break;
#else
            case (uint8_t)G_SETGEOMETRYMODE:
                gfx_sp_geometry_mode(0, cmd->words.w1);
                break;
            case (uint8_t)G_CLEARGEOMETRYMODE:
                gfx_sp_geometry_mode(cmd->words.w1, 0);
                break;
#endif
            case (uint8_t)G_TRI1:
#ifdef F3DEX_GBI_2
                gfx_sp_tri1(C0(16, 8) / 2, C0(8, 8) / 2, C0(0, 8) / 2);
#elif defined(F3DEX_GBI) || defined(F3DLP_GBI)
                gfx_sp_tri1(C1(16, 8) / 2, C1(8, 8) / 2, C1(0, 8) / 2);
#else
                gfx_sp_tri1(C1(16, 8) / 10, C1(8, 8) / 10, C1(0, 8) / 10);
#endif
                break;
#if defined(F3DEX_GBI) || defined(F3DLP_GBI)
            case (uint8_t)G_TRI2:
                gfx_sp_tri1(C0(16, 8) / 2, C0(8, 8) / 2, C0(0, 8) / 2);
                gfx_sp_tri1(C1(16, 8) / 2, C1(8, 8) / 2, C1(0, 8) / 2);
                break;
#endif
            case (uint8_t)G_SETOTHERMODE_L:
#ifdef F3DEX_GBI_2
                gfx_sp_set_other_mode(31 - C0(8, 8) - C0(0, 8), C0(0, 8) + 1, cmd->words.w1);
#else
                gfx_sp_set_other_mode(C0(8, 8), C0(0, 8), cmd->words.w1);
#endif
                break;
            case (uint8_t)G_SETOTHERMODE_H:
#ifdef F3DEX_GBI_2
                gfx_sp_set_other_mode(63 - C0(8, 8) - C0(0, 8), C0(0, 8) + 1, (uint64_t) cmd->words.w1 << 32);
#else
                gfx_sp_set_other_mode(C0(8, 8) + 32, C0(0, 8), (uint64_t) cmd->words.w1 << 32);
#endif
                break;

            // RDP Commands:
            case G_SETTIMG:
                gfx_dp_set_texture_image(C0(21, 3), C0(19, 2), C0(0, 10), seg_addr(cmd->words.w1));
                break;
            case G_LOADBLOCK:
                gfx_dp_load_block(C1(24, 3), C0(12, 12), C0(0, 12), C1(12, 12), C1(0, 12));
                break;
            case G_LOADTILE:
                gfx_dp_load_tile(C1(24, 3), C0(12, 12), C0(0, 12), C1(12, 12), C1(0, 12));
                break;
            case G_SETTILE:
                gfx_dp_set_tile(C0(21, 3), C0(19, 2), C0(9, 9), C0(0, 9), C1(24, 3), C1(20, 4), C1(18, 2), C1(14, 4), C1(10, 4), C1(8, 2), C1(4, 4), C1(0, 4));
                break;
            case G_SETTILESIZE:
                gfx_dp_set_tile_size(C1(24, 3), C0(12, 12), C0(0, 12), C1(12, 12), C1(0, 12));
                break;
            case G_LOADTLUT:
                gfx_dp_load_tlut(C1(24, 3), C1(14, 10));
                break;
            case G_SETENVCOLOR:
                gfx_dp_set_env_color(C1(24, 8), C1(16, 8), C1(8, 8), C1(0, 8));
                break;
            case G_SETENVRGB:
                gfx_dp_set_env_rgb(C1(24, 8), C1(16, 8), C1(8, 8));
                break;
            case G_SETPRIMCOLOR:
                gfx_dp_set_prim_color(C1(24, 8), C1(16, 8), C1(8, 8), C1(0, 8));
                break;
            case G_SETFOGCOLOR:
                gfx_dp_set_fog_color(C1(24, 8), C1(16, 8), C1(8, 8), C1(0, 8));
                break;
            case G_SETFILLCOLOR:
                gfx_dp_set_fill_color(cmd->words.w1);
                break;
            case G_SETCOMBINE: {
                // the 4 combiner words depend on the command's 56 bits only (w0 bits 0-23, w1 bits 0-31):
                // decoded once per distinct command, kept direct-mapped
                struct CombineDecoded { uint64_t key; uint32_t words[4]; bool valid; };
                static struct CombineDecoded sDecoded[64];
                uint64_t key = ((uint64_t)(cmd->words.w0 & 0xFFFFFF) << 32) | (uint32_t)cmd->words.w1;
                struct CombineDecoded *d = &sDecoded[(uint32_t)((key * 0x9E3779B97F4A7C15ULL) >> 58)];
                if (!d->valid || d->key != key || (gPerfExperimentOff & 1)) {
                    d->words[0] = color_comb_rgb  (C0(20, 4), C1(28, 4), C0(15, 5), C1(15, 3), 0);
                    d->words[1] = color_comb_alpha(C0(12, 3), C1(12, 3), C0(9, 3),  C1(9, 3),  0);
                    d->words[2] = color_comb_rgb  (C0(5, 4),  C1(24, 4), C0(0, 5),  C1(6, 3),  1);
                    d->words[3] = color_comb_alpha(C1(21, 3), C1(3, 3),  C1(18, 3), C1(0, 3),  1);
                    d->key = key;
                    d->valid = true;
                }
                gfx_dp_set_combine_mode(d->words[0], d->words[1], d->words[2], d->words[3]);
                break;
            }
            // G_SETPRIMCOLOR, G_CCMUX_PRIMITIVE, G_ACMUX_PRIMITIVE, is used by Goddard
            // G_CCMUX_TEXEL1, LOD_FRACTION is used in Bowser room 1
            case G_TEXRECT:
            case G_TEXRECTFLIP:
            {
                int32_t lrx, lry, tile, ulx, uly;
                uint32_t uls, ult, dsdx, dtdy;
                tile = 0;
#ifdef GBI_NO_MULTI_COMMANDS
                lrx = (int32_t) (C0(13, 11) << 21) >> 19;
                lry = (int32_t) (C0(4, 9) << 23) >> 21;
                ulx = (int32_t) (C1(21, 11) << 21) >> 19;
                uly = (int32_t) (C1(12, 9) << 23) >> 21;
                uls = 0;
                ult = 0;
                dsdx = C1(4, 8) << 6;
                dtdy = (C1(0, 4) << 10) | (C0(0, 4) << 6);
#else
#ifdef F3DEX_GBI_2E
                lrx = (int32_t)(C0(0, 24) << 8) >> 8;
                lry = (int32_t)(C1(0, 24) << 8) >> 8;
                ++cmd;
                ulx = (int32_t)(C0(0, 24) << 8) >> 8;
                uly = (int32_t)(C1(0, 24) << 8) >> 8;
                ++cmd;
                uls = C0(16, 16);
                ult = C0(0, 16);
                dsdx = C1(16, 16);
                dtdy = C1(0, 16);
#else
                lrx = C0(12, 12);
                lry = C0(0, 12);
                tile = C1(24, 3);
                ulx = C1(12, 12);
                uly = C1(0, 12);
                ++cmd;
                uls = C1(16, 16);
                ult = C1(0, 16);
                ++cmd;
                dsdx = C1(16, 16);
                dtdy = C1(0, 16);
#endif
#endif
                gfx_dp_texture_rectangle(ulx, uly, lrx, lry, tile, uls, ult, dsdx, dtdy, opcode == G_TEXRECTFLIP);
                break;
            }
            case G_FILLRECT:
#ifdef GBI_NO_MULTI_COMMANDS
            {
                int32_t lrx, lry, ulx, uly;
                uly = (int32_t) (C0(12, 12) << 20) >> 18;
                lry = (int32_t) (C0(0, 12) << 20) >> 18;
                ulx = (int32_t) (C1(16, 16) << 16) >> 14;
                lrx = (int32_t) (C1(0, 16) << 16) >> 14;
                gfx_dp_fill_rectangle(ulx, uly, lrx, lry);
                break;
            }
#else
#ifdef F3DEX_GBI_2E
            {
                int32_t lrx, lry, ulx, uly;
                lrx = (int32_t)(C0(0, 24) << 8) >> 8;
                lry = (int32_t)(C1(0, 24) << 8) >> 8;
                ++cmd;
                ulx = (int32_t)(C0(0, 24) << 8) >> 8;
                uly = (int32_t)(C1(0, 24) << 8) >> 8;
                gfx_dp_fill_rectangle(ulx, uly, lrx, lry);
                break;
            }
#else
                gfx_dp_fill_rectangle(C1(12, 12), C1(0, 12), C0(12, 12), C0(0, 12));
                break;
#endif
#endif
            case G_SETSCISSOR:
                gfx_dp_set_scissor(C1(24, 2), C0(12, 12), C0(0, 12), C1(12, 12), C1(0, 12));
                break;
            case G_SETZIMG:
                gfx_dp_set_z_image(seg_addr(cmd->words.w1));
                break;
            case G_SETCIMG:
                gfx_dp_set_color_image(C0(21, 3), C0(19, 2), C0(0, 11), seg_addr(cmd->words.w1));
                break;
            default:
                ext_gfx_run_dl(cmd);
                break;
        }
        ++cmd;
    }
}

static void gfx_sp_reset(void) {
    rsp.modelview_matrix_stack_size = 1;
    rsp.current_num_lights = 2;
    rsp.lights_changed = true;
    num_gfx_states = 0;
}

void gfx_get_dimensions(uint32_t *width, uint32_t *height) {
    gfx_wapi->get_dimensions(width, height);
    if (configForce4By3) {
        *width = gfx_current_dimensions.aspect_ratio * *height;
    }
}

// The start-up programs: gfx_cc_precomp's list, then those of earlier sessions (shader_combiners.bin)
// The programs known to be needed at start-up: gfx_cc_precomp's list, then the combiners of earlier
// sessions (shader_combiners.bin). gfx_precomp_step records up to maxItems of them (with the render
// thread: queued, built there before the frame they are recorded in), so that the loading screen
// spreads them over its frames instead of one frame waiting for all of them (a Galaxy Tab's loading
// screen held one frame 2 refreshes longer); gfx_precomp_programs() does the rest at once.
static size_t sPrecompNext;
static bool sPrecompStarted, sPrecompDone;
static uint64_t sPrecompT0;
static uint32_t sPrecompCompiles0;
static int sPrecompSteps;

bool gfx_precomp_step(size_t maxItems) {
    if (sPrecompDone) { return true; }
    if (!sPrecompStarted) {
        sPrecompStarted = true;
        sPrecompT0 = perf_now_ns();
        sPrecompCompiles0 = gPerfCounters.shader_compiles;
        gfx_cc_seen_read();
    }
    size_t listCount = gfx_cc_precomp_count();
    size_t total = listCount + (size_t)sCcSeenLoaded;
    for (size_t k = 0; k < maxItems && sPrecompNext < total; k++, sPrecompNext++) {
        if (sPrecompNext < listCount) {
            gfx_cc_precomp_item(sPrecompNext);
        } else {
            gfx_cc_seen_build_item((int)(sPrecompNext - listCount));
        }
    }
    sPrecompSteps++;
    if (sPrecompNext < total) { return false; }

    sPrecompDone = true;
    gfx_cc_seen_open_for_new();
    char line[224];
    snprintf(line, sizeof(line), "shader combiners: %u start-up programs (%d combiners from %s) %s in %d step(s), %.1f ms%s%s",
             gPerfCounters.shader_compiles - sPrecompCompiles0, sCcSeenLoaded, CC_SEEN_FILE,
             gfx_rthread_active() ? "queued for the render thread" : "built", sPrecompSteps, (perf_now_ns() - sPrecompT0) / 1e6,
             sCcSeenValid ? "" : ", rest of the file not valid", sCcSeenFile ? "" : ", not writable: new ones not kept");
    perf_log_line(line);
    return true;
}

void gfx_precomp_programs(void) {
    gfx_precomp_step(SIZE_MAX);
}

void gfx_init(struct GfxWindowManagerAPI *wapi, struct GfxRenderingAPI *rapi, const char *window_title) {
    gfx_wapi = wapi;
    gfx_rapi = rapi;
    gfx_wapi->init(window_title);
    gfx_rapi->init();
    sZIsFrom0To1 = gfx_rapi->z_is_from_0_to_1();
    for (int i = 0; i < 256; i++) { sU8ToF[i] = i / 255.0f; }

    // The programs known to be needed are not built here, before the loading starts (53-291 ms on an
    // Adreno 619 warm / after an update, 0.3-2.3 s on the Android emulator): the loading screen records a
    // few per frame (gfx_precomp_step) and the render thread builds them while the game loads.
    // SM64_PRECOMP_EARLY / debug.sm64.precompearly 1: all here, as before (A/B).
    bool precompEarly = perf_read_setting("SM64_PRECOMP_EARLY", "debug.sm64.precompearly", 0) != 0;
    if (precompEarly) { gfx_precomp_programs(); }

    // OpenGL through SDL: replay the GL calls and present on a render thread (gfx_rthread.h)
    extern struct GfxRenderingAPI gfx_opengl_api;
    extern struct GfxWindowManagerAPI gfx_sdl;
    if (rapi == &gfx_opengl_api && wapi == &gfx_sdl && gfx_rthread_wanted()) {
        gfx_rapi = gfx_rthread_start(rapi);
    }


    gGfxInited = true;
}

struct GfxRenderingAPI *gfx_get_current_rendering_api(void) {
    return gfx_rapi;
}

void gfx_start_frame(void) {
    if (gGfxPcResetTex1 > 0) {
        gGfxPcResetTex1--;
        rdp.loaded_texture[1].addr = NULL;
        rdp.loaded_texture[1].size_bytes = 0;
    }
    gfx_wapi->handle_events();
    gfx_wapi->get_dimensions(&gfx_current_dimensions.width, &gfx_current_dimensions.height);
    if (gfx_current_dimensions.height == 0) {
        // Avoid division by zero
        gfx_current_dimensions.height = 1;
    }
    if (configForce4By3
        && ((4.0f / 3.0f) * gfx_current_dimensions.height) < gfx_current_dimensions.width) {
        gfx_current_dimensions.x_adjust_4by3 = (gfx_current_dimensions.width - (4.0f / 3.0f) * gfx_current_dimensions.height) / 2;
        gfx_current_dimensions.width = (4.0f / 3.0f) * gfx_current_dimensions.height;
    } else { gfx_current_dimensions.x_adjust_4by3 = 0; }
    gfx_current_dimensions.aspect_ratio = ((float)gfx_current_dimensions.width / (float)gfx_current_dimensions.height);
    gfx_current_dimensions.x_adjust_ratio = (4.0f / 3.0f) / gfx_current_dimensions.aspect_ratio;
}

void gfx_run(Gfx *commands) {
    gfx_sp_reset();

    sHasInverseCameraMatrix = false;

    // DynOS / Lua texture overrides and re-uploads only change between frames
    sTexImportEpoch++;

    // so do the shader flags (Lua)
    sShaderFlagsActive = false;
    for (int i = 0; i < SHADER_FLAG_MAX; i++) { sShaderFlagsActive |= gShaderFlags[i] != 0; }

    //puts("New frame");

    if (!gfx_wapi->start_frame()) {
        dropped_frame = true;
        return;
    }
    dropped_frame = false;

    //double t0 = gfx_wapi->get_time();
    gfx_rapi->start_frame();
    gfx_run_dl(commands);
}

void gfx_end_frame_render(void) {
    gfx_flush();
    gfx_rapi->end_frame();
}

// Test (SM64_AB / debug.sm64.abtest, render thread off): render this frame's display list with the
// old and the new code paths and compare the pictures; a line per tested frame. Mode 1: the legacy
// renderer paths (gGfxLegacy) against the new ones, which must match exactly. Mode 2: the old and
// new side of the program change under test (gPerfExperimentOff bit 1, CombineMode.exp_old).
void gfx_ab_test_frame(Gfx *commands, int mode) {
    extern bool gfx_opengl_read_pixels(uint8_t *buf, uint32_t w, uint32_t h);
    if (gfx_rthread_active()) { return; } // reads pixels back: needs the GL context here
    uint32_t w = gfx_current_dimensions.width + 2 * gfx_current_dimensions.x_adjust_4by3;
    uint32_t h = gfx_current_dimensions.height;
    uint8_t *a = malloc((size_t)w * h * 4);
    uint8_t *b = malloc((size_t)w * h * 4);
    bool legacy = gGfxLegacy;
    unsigned expOff = gPerfExperimentOff;
    if (a && b) {
        if (mode == 2) { gPerfExperimentOff |= 2; } else { gGfxLegacy = true; }
        gfx_run(commands);
        gfx_end_frame_render();
        bool okA = gfx_opengl_read_pixels(a, w, h);
        if (mode == 2) { gPerfExperimentOff &= ~2u; } else { gGfxLegacy = false; }
        gfx_run(commands);
        gfx_end_frame_render();
        bool okB = gfx_opengl_read_pixels(b, w, h);
        uint32_t diff = 0, maxd = 0, d1 = 0, d2 = 0, d3 = 0;
        for (size_t i = 0; okA && okB && i < (size_t)w * h * 4; i++) {
            uint32_t d = a[i] > b[i] ? a[i] - b[i] : b[i] - a[i];
            if (d) {
                diff++;
                if (d > maxd) { maxd = d; }
                if (d == 1) { d1++; } else if (d == 2) { d2++; } else { d3++; }
            }
        }
        char line[200];
        snprintf(line, sizeof(line), "abtest %d %ux%u: %u of %u channels differ (by 1: %u, 2: %u, more: %u), max %u%s",
                 mode, w, h, diff, w * h * 4, d1, d2, d3, maxd, (okA && okB) ? "" : " (read failed)");
        perf_log_line(line);
        // SM64_AB_DUMP / debug.sm64.abdump N: the Nth tested frame's two pictures to abtest_old.rgba and
        // abtest_new.rgba in the user folder (raw RGBA, bottom row first)
        static int sTested = 0;
        if (++sTested == perf_read_setting("SM64_AB_DUMP", "debug.sm64.abdump", 0)) {
            const char *names[2] = { "abtest_old.rgba", "abtest_new.rgba" };
            uint8_t *bufs[2] = { a, b };
            for (int i = 0; i < 2; i++) {
                FILE *f = fopen(fs_get_write_path(names[i]), "wb");
                if (f) { fwrite(bufs[i], 1, (size_t)w * h * 4, f); fclose(f); }
            }
            perf_log_line("abtest: pictures written");
        }
    }
    gGfxLegacy = legacy;
    gPerfExperimentOff = expOff;
    free(a);
    free(b);
}

void gfx_display_frame(void) {
    if (gfx_rthread_active()) {
        if (!dropped_frame) { gfx_rapi->finish_render(); }
        gfx_rthread_present();
        return;
    }
    gfx_wapi->swap_buffers_begin();
    if (!dropped_frame) {
        gfx_rapi->finish_render();
        gfx_wapi->swap_buffers_end();
    }
}

void gfx_end_frame(void) {
    gfx_end_frame_render();
    gfx_display_frame();
}

void gfx_shutdown(void) {
    if (gfx_rthread_active()) {
        extern struct GfxRenderingAPI gfx_opengl_api;
        gfx_rthread_stop();
        gfx_rapi = &gfx_opengl_api;
    }
    if (gfx_rapi) {
        if (gfx_rapi->shutdown) gfx_rapi->shutdown();
        gfx_rapi = NULL;
    }
    if (gfx_wapi) {
        if (gfx_wapi->shutdown) gfx_wapi->shutdown();
        gfx_wapi = NULL;
    }
    gGfxInited = false;
}

  /////////////////////////
 // v custom for djui v //
/////////////////////////

static const struct {
    uint8_t LOAD_BLOCK;
    uint8_t SHIFT;
    uint8_t INCR;
    uint8_t LINE_NIBBLES;
} G_IM_SIZ_[] = {
    [G_IM_SIZ_4b]  = { G_IM_SIZ_4b_LOAD_BLOCK,  G_IM_SIZ_4b_SHIFT,  G_IM_SIZ_4b_INCR,  1                           },
    [G_IM_SIZ_8b]  = { G_IM_SIZ_8b_LOAD_BLOCK,  G_IM_SIZ_8b_SHIFT,  G_IM_SIZ_8b_INCR,  2 * G_IM_SIZ_8b_LINE_BYTES  },
    [G_IM_SIZ_16b] = { G_IM_SIZ_16b_LOAD_BLOCK, G_IM_SIZ_16b_SHIFT, G_IM_SIZ_16b_INCR, 2 * G_IM_SIZ_16b_LINE_BYTES },
    [G_IM_SIZ_32b] = { G_IM_SIZ_32b_LOAD_BLOCK, G_IM_SIZ_32b_SHIFT, G_IM_SIZ_32b_INCR, 2 * G_IM_SIZ_32b_LINE_BYTES },
};

static bool    sDjuiClip   = 0;
static uint8_t sDjuiClipX1 = 0;
static uint8_t sDjuiClipY1 = 0;
static uint8_t sDjuiClipX2 = 0;
static uint8_t sDjuiClipY2 = 0;

static bool sDjuiOverride = false;
static struct TextureInfo sDjuiOverrideTexture;

static void OPTIMIZE_O3 djui_gfx_dp_execute_clipping(void) {
    if (!sDjuiClip) { return; }
    sDjuiClip = false;

    size_t start_index = 0;
    size_t dest_index = 4;

    float minX = rsp.loaded_vertices[start_index].x;
    float maxX = rsp.loaded_vertices[start_index].x;
    float minY = rsp.loaded_vertices[start_index].y;
    float maxY = rsp.loaded_vertices[start_index].y;

    float minU = rsp.loaded_vertices[start_index].u;
    float maxU = rsp.loaded_vertices[start_index].u;
    float minV = rsp.loaded_vertices[start_index].v;
    float maxV = rsp.loaded_vertices[start_index].v;

    for (size_t i = start_index; i < dest_index; i++) {
        struct GfxVertex* d = &rsp.loaded_vertices[i];
        minX = fmin(minX, d->x);
        maxX = fmax(maxX, d->x);
        minY = fmin(minY, d->y);
        maxY = fmax(maxY, d->y);

        minU = fmin(minU, d->u);
        maxU = fmax(maxU, d->u);
        minV = fmin(minV, d->v);
        maxV = fmax(maxV, d->v);
    }

    float midY = (minY + maxY) / 2.0f;
    float midX = (minX + maxX) / 2.0f;
    float midU = (minU + maxU) / 2.0f;
    float midV = (minV + maxV) / 2.0f;
    for (size_t i = start_index; i < dest_index; i++) {
        struct GfxVertex* d = &rsp.loaded_vertices[i];
        if (d->x <= midX) {
            d->x += (maxX - minX) * (sDjuiClipX1 / 255.0f);
        } else {
            d->x -= (maxX - minX) * (sDjuiClipX2 / 255.0f);
        }
        if (d->y <= midY) {
            d->y += (maxY - minY) * (sDjuiClipY2 / 255.0f);
        } else {
            d->y -= (maxY - minY) * (sDjuiClipY1 / 255.0f);
        }

        if (d->u <= midU) {
            d->u += (maxU - minU) * (sDjuiClipX1 / 255.0f);
        } else {
            d->u -= (maxU - minU) * (sDjuiClipX2 / 255.0f);
        }
        if (d->v <= midV) {
            d->v += (maxV - minV) * (sDjuiClipY1 / 255.0f);
        } else {
            d->v -= (maxV - minV) * (sDjuiClipY2 / 255.0f);
        }
    }
}

static void OPTIMIZE_O3 djui_gfx_dp_execute_override(void) {
    if (!sDjuiOverride) { return; }
    sDjuiOverride = false;

    const Texture *texture = sDjuiOverrideTexture.texture;
    uint32_t width = sDjuiOverrideTexture.width;
    uint32_t height = sDjuiOverrideTexture.height;
    uint8_t fmt = sDjuiOverrideTexture.format;
    uint8_t siz = sDjuiOverrideTexture.size;

    if (siz > G_IM_SIZ_32b) { return; }

    // This is gDPLoadTextureBlock, but with some shortcuts and without texture size limitations
    gfx_dp_set_texture_image(fmt, G_IM_SIZ_[siz].LOAD_BLOCK, width, texture);
    gfx_dp_set_tile(fmt, siz, 0, 0, G_TX_LOADTILE, 0, 0, 0, 0, 0, 0, 0);
    gfx_dp_load_block(0, 0, 0, ((width * height + G_IM_SIZ_[siz].INCR) >> G_IM_SIZ_[siz].SHIFT) - 1, 0);
    gfx_dp_set_tile(fmt, siz, (((width * G_IM_SIZ_[siz].LINE_NIBBLES) + 15) >> 4), 0, G_TX_RENDERTILE, 0, rdp.texture_tile[0].cmt, 0, 0, rdp.texture_tile[0].cms, 0, 0);
}

static void OPTIMIZE_O3 djui_gfx_dp_execute_djui(uint32_t opcode) {
    switch (opcode) {
        case G_TEXOVERRIDE_DJUI: djui_gfx_dp_execute_override(); break;
        case G_TEXCLIP_DJUI:     djui_gfx_dp_execute_clipping(); break;
    }
}

static void gfx_sp_copy_playerpart_to_color(uint8_t color, uint32_t idx) {
    SUPPORT_CHECK(color == G_COL_PRIM || color == G_COL_ENV);

    if (idx >= 1 && idx <= MAX_LIGHTS) {
        Light_t *l = (rsp.current_lights + (idx - 1));
        struct RGBA *target_color = NULL;
        switch (color) {
            case G_COL_PRIM: target_color = &rdp.prim_color; break;
            case G_COL_ENV:  target_color = &rdp.env_color;  break;
        }

        target_color->r = l->col[0];
        target_color->g = l->col[1];
        target_color->b = l->col[2];
    }
}

static void OPTIMIZE_O3 djui_gfx_dp_set_clipping(uint32_t x1, uint32_t y1, uint32_t x2, uint32_t y2) {
    sDjuiClipX1 = x1;
    sDjuiClipY1 = y1;
    sDjuiClipX2 = x2;
    sDjuiClipY2 = y2;
    sDjuiClip   = true;
}

static void OPTIMIZE_O3 djui_gfx_dp_set_override(void* texture, uint32_t w, uint32_t h, uint8_t fmt, uint8_t siz) {
    sDjuiOverrideTexture.texture = texture;
    sDjuiOverrideTexture.width = w;
    sDjuiOverrideTexture.height = h;
    sDjuiOverrideTexture.format = fmt;
    sDjuiOverrideTexture.size = siz;
    sDjuiOverride = (texture != NULL);
}

/*static void OPTIMIZE_O3 djui_gfx_sp_simple_vertex(size_t n_vertices, size_t dest_index, const Vtx *vertices) {
    gfx_sp_vertex(n_vertices, dest_index, vertices, false);
    return;
}*/

static void OPTIMIZE_O3 djui_gfx_sp_simple_tri1(uint8_t vtx1_idx, uint8_t vtx2_idx, uint8_t vtx3_idx) {
    gfx_sp_tri1(vtx1_idx, vtx2_idx, vtx3_idx);
    return;
}

static void gfx_sp_load_or_save_state(uint8_t cmd, uint32_t state) {

    // Load state
    if (cmd == G_STATE_LOAD) {
        if (num_gfx_states == 0) {
            return;
        }

        num_gfx_states--;
        struct GfxState *gfx_state = &gfx_states[num_gfx_states];

        if (state & G_STATE_GEOMETRY_MODE) {
            rsp.geometry_mode = gfx_state->rsp.geometry_mode;
        }
        if (state & G_STATE_COMBINE_MODE) {
            gfx_dp_set_combine_mode(
                gfx_state->rdp.combine_mode.rgb1,
                gfx_state->rdp.combine_mode.alpha1,
                gfx_state->rdp.combine_mode.rgb2,
                gfx_state->rdp.combine_mode.alpha2
            );
        }
        if (state & G_STATE_OTHER_MODE_L) {
            rdp.other_mode_l = gfx_state->rdp.other_mode_l;
        }
        if (state & G_STATE_OTHER_MODE_H) {
            rdp.other_mode_h = gfx_state->rdp.other_mode_h;
        }
        if (state & G_STATE_ENV_COLOR) {
            rdp.env_color = gfx_state->rdp.env_color;
        }
        if (state & G_STATE_PRIM_COLOR) {
            rdp.prim_color = gfx_state->rdp.prim_color;
        }
        if (state & G_STATE_FOG_COLOR) {
            rdp.fog_color = gfx_state->rdp.fog_color;
            rsp.fog_mul = gfx_state->rsp.fog_mul;
            rsp.fog_offset = gfx_state->rsp.fog_offset;
        }
        if (state & G_STATE_FILL_COLOR) {
            rdp.fill_color = gfx_state->rdp.fill_color;
        }
        if (state & G_STATE_FRESNEL) {
            rsp.fresnel_scale = gfx_state->rsp.fresnel_scale;
            rsp.fresnel_offset = gfx_state->rsp.fresnel_offset;
        }
        if (state & G_STATE_TEXTURES) {
            rsp.texture_scaling_factor = gfx_state->rsp.texture_scaling_factor;
            rdp.texture_to_load = gfx_state->rdp.texture_to_load;
            memcpy(rdp.palette, gfx_state->rdp.palette, sizeof(rdp.palette));
            memcpy(rdp.texture_tile, gfx_state->rdp.texture_tile, sizeof(rdp.texture_tile));
            memcpy(rdp.loaded_texture, gfx_state->rdp.loaded_texture, sizeof(rdp.loaded_texture));
            for (s32 i = 0; i != ARRAY_COUNT(rdp.textures_changed); ++i) {
                rdp.textures_changed[i] = true;
            }
        }
        if (state & G_STATE_LIGHTS) {
            rsp.current_num_lights = gfx_state->rsp.current_num_lights;
            memcpy(rsp.current_lights, gfx_state->rsp.current_lights, sizeof(rsp.current_lights));
            rsp.lights_changed = true;
        }
        if (state & G_STATE_VIEWPORT) {
            rdp.viewport = gfx_state->rdp.viewport;
            rdp.viewport_or_scissor_changed = true;
        }
        if (state & G_STATE_SCISSOR) {
            rdp.scissor = gfx_state->rdp.scissor;
            rdp.viewport_or_scissor_changed = true;
        }
        if (state & G_STATE_Z_BUFFER) {
            rdp.z_buf_address = gfx_state->rdp.z_buf_address;
        }
        if (state & G_STATE_COLOR_IMAGE) {
            rdp.color_image_address = gfx_state->rdp.color_image_address;
        }
        return;
    }

    // Save state
    if (cmd == G_STATE_SAVE) {
        if (num_gfx_states == MAX_GFX_STATES) {
            return;
        }

        struct GfxState *gfx_state = &gfx_states[num_gfx_states];
        num_gfx_states++;

        if (state & G_STATE_GEOMETRY_MODE) {
            gfx_state->rsp.geometry_mode = rsp.geometry_mode;
        }
        if (state & G_STATE_COMBINE_MODE) {
            gfx_state->rdp.combine_mode = rdp.combine_mode;
        }
        if (state & G_STATE_OTHER_MODE_L) {
            gfx_state->rdp.other_mode_l = rdp.other_mode_l;
        }
        if (state & G_STATE_OTHER_MODE_H) {
            gfx_state->rdp.other_mode_h = rdp.other_mode_h;
        }
        if (state & G_STATE_ENV_COLOR) {
            gfx_state->rdp.env_color = rdp.env_color;
        }
        if (state & G_STATE_PRIM_COLOR) {
            gfx_state->rdp.prim_color = rdp.prim_color;
        }
        if (state & G_STATE_FOG_COLOR) {
            gfx_state->rdp.fog_color = rdp.fog_color;
            gfx_state->rsp.fog_mul = rsp.fog_mul;
            gfx_state->rsp.fog_offset = rsp.fog_offset;
        }
        if (state & G_STATE_FILL_COLOR) {
            gfx_state->rdp.fill_color = rdp.fill_color;
        }
        if (state & G_STATE_FRESNEL) {
            gfx_state->rsp.fresnel_scale = rsp.fresnel_scale;
            gfx_state->rsp.fresnel_offset = rsp.fresnel_offset;
        }
        if (state & G_STATE_TEXTURES) {
            gfx_state->rsp.texture_scaling_factor = rsp.texture_scaling_factor;
            gfx_state->rdp.texture_to_load = rdp.texture_to_load;
            memcpy(gfx_state->rdp.palette, rdp.palette, sizeof(rdp.palette));
            memcpy(gfx_state->rdp.texture_tile, rdp.texture_tile, sizeof(rdp.texture_tile));
            memcpy(gfx_state->rdp.loaded_texture, rdp.loaded_texture, sizeof(rdp.loaded_texture));
        }
        if (state & G_STATE_LIGHTS) {
            gfx_state->rsp.current_num_lights = rsp.current_num_lights;
            memcpy(gfx_state->rsp.current_lights, rsp.current_lights, sizeof(rsp.current_lights));
        }
        if (state & G_STATE_VIEWPORT) {
            gfx_state->rdp.viewport = rdp.viewport;
        }
        if (state & G_STATE_SCISSOR) {
            gfx_state->rdp.scissor = rdp.scissor;
        }
        if (state & G_STATE_Z_BUFFER) {
            gfx_state->rdp.z_buf_address = rdp.z_buf_address;
        }
        if (state & G_STATE_COLOR_IMAGE) {
            gfx_state->rdp.color_image_address = rdp.color_image_address;
        }
        return;
    }
}

void gfx_pc_precomp_shader(uint32_t rgb1, uint32_t alpha1, uint32_t rgb2, uint32_t alpha2, uint32_t flags) {
    gfx_dp_set_combine_mode(rgb1, alpha1, rgb2, alpha2);

    struct CombineMode* cm = &rdp.combine_mode;
    cm->flags = flags;
    cm->spec = 1; // what gfx_sp_tri1 asks for (bilinear-filtered textures)
    cm->three_point = configFiltering == 2;

    gfx_lookup_or_create_color_combiner(cm);
}

void gfx_pc_precomp_combiner(const uint8_t values[16], uint32_t flags) {
    struct CombineMode* cm = &rdp.combine_mode;
    memset(cm, 0, sizeof(*cm));
    memcpy(cm->all_values, values, sizeof(cm->all_values));
    cm->flags = flags;
    if (configFiltering != 2) { cm->three_point = 0; }
    gfx_lookup_or_create_color_combiner(cm);
}

void OPTIMIZE_O3 ext_gfx_run_dl(Gfx* cmd) {
    uint32_t opcode = cmd->words.w0 >> 24;
    switch (opcode) {
        case G_TEXCLIP_DJUI:
            djui_gfx_dp_set_clipping(C0(16, 8), C0(8, 8), C1(16, 8), C1(8, 8));
            break;
        case G_TEXOVERRIDE_DJUI:
            djui_gfx_dp_set_override(seg_addr(cmd->words.w1), 1 << C0(16, 8), 1 << C0(8, 8), C0(4, 4), C0(0, 4));
            break;
        case G_VTX_EXT:
#ifdef F3DEX_GBI_2
            gfx_sp_vertex(C0(12, 8), C0(1, 7) - C0(12, 8), seg_addr(cmd->words.w1), false);
#elif defined(F3DEX_GBI) || defined(F3DLP_GBI)
            gfx_sp_vertex(C0(10, 6), C0(16, 8) / 2, seg_addr(cmd->words.w1), false);
#else
            gfx_sp_vertex((C0(0, 16)) / sizeof(Vtx), C0(16, 4), seg_addr(cmd->words.w1), false);
#endif
            break;
        case G_TRI2_EXT:
            djui_gfx_sp_simple_tri1(C0(16, 8) / 2, C0(8, 8) / 2, C0(0, 8) / 2);
            djui_gfx_sp_simple_tri1(C1(16, 8) / 2, C1(8, 8) / 2, C1(0, 8) / 2);
            break;
        case G_TEXADDR_DJUI:
            sOnlyTextureChangeOnAddrChange = !(C0(0, 24) & 0x01);
            break;
        case G_EXECUTE_DJUI:
            djui_gfx_dp_execute_djui(cmd->words.w1);
            break;
        case G_PPARTTOCOLOR:
            gfx_sp_copy_playerpart_to_color(C0(16, 8), cmd->words.w1);
            break;
        case G_STATE_EXT:
            gfx_sp_load_or_save_state(C0(16, 8), cmd->words.w1);
            break;
    }
}
