/*
 * QEMU Geforce NV2A PGRAPH internal definitions
 *
 * Copyright (c) 2012 espes
 * Copyright (c) 2015 Jannik Vogel
 * Copyright (c) 2018-2024 Matt Borgerson
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, see <http://www.gnu.org/licenses/>.
 */

#ifndef HW_XBOX_NV2A_PGRAPH_H
#define HW_XBOX_NV2A_PGRAPH_H

#include "xemu-config.h"
#include "qemu/osdep.h"
#include "qemu/bitmap.h"
#include "qemu/units.h"
#include "qemu/thread.h"
#include "cpu.h"

#include "surface.h"
#include "texture.h"
#include "util.h"
#include "vsh_regs.h"

typedef struct Nv2aVshProgram_ Nv2aVshProgram;

typedef struct NV2AState NV2AState;
typedef struct PGRAPHNullState PGRAPHNullState;
typedef struct PGRAPHGLState PGRAPHGLState;
typedef struct PGRAPHVkState PGRAPHVkState;
struct NV2APresentFrame;

typedef struct VertexAttribute {
    bool dma_select;
    hwaddr offset;

    /* inline arrays are packed in order?
     * Need to pass the offset to converted attributes */
    unsigned int inline_array_offset;

    float inline_value[4];

    unsigned int format;
    unsigned int size; /* size of the data type */
    unsigned int count; /* number of components */
    uint32_t stride;

    bool needs_conversion;

    float *inline_buffer;
    bool inline_buffer_populated;
} VertexAttribute;

typedef struct Surface {
    bool draw_dirty;
    bool buffer_dirty;
    bool write_enabled_cache;
    unsigned int pitch;

    hwaddr offset;
} Surface;

typedef struct KelvinState {
    hwaddr object_instance;
} KelvinState;

typedef struct ContextSurfaces2DState {
    hwaddr object_instance;
    hwaddr dma_image_source;
    hwaddr dma_image_dest;
    unsigned int color_format;
    unsigned int source_pitch, dest_pitch;
    hwaddr source_offset, dest_offset;
} ContextSurfaces2DState;

typedef struct ImageBlitState {
    hwaddr object_instance;
    hwaddr context_surfaces;
    unsigned int operation;
    unsigned int in_x, in_y;
    unsigned int out_x, out_y;
    unsigned int width, height;
} ImageBlitState;

typedef struct BetaState {
  hwaddr object_instance;
  uint32_t beta;
} BetaState;

typedef struct GPUProperties {
    struct {
        short tri;
        short tri_strip0;
        short tri_strip1;
        short tri_fan;
    } geom_shader_winding;
} GPUProperties;

typedef struct PGRAPHRenderer {
    CONFIG_DISPLAY_RENDERER type;
    const char *name;
    struct {
        void (*early_context_init)(void);
        void (*init)(NV2AState *d, Error **errp);
        void (*finalize)(NV2AState *d);
        void (*clear_report_value)(NV2AState *d);
        void (*clear_surface)(NV2AState *d, uint32_t parameter);
        void (*draw_begin)(NV2AState *d);
        void (*draw_end)(NV2AState *d);
        void (*flip_stall)(NV2AState *d);
        void (*flush_draw)(NV2AState *d);
        void (*get_report)(NV2AState *d, uint32_t parameter);
        void (*image_blit)(NV2AState *d);
        void (*pre_savevm_trigger)(NV2AState *d);
        void (*pre_savevm_wait)(NV2AState *d);
        void (*pre_shutdown_trigger)(NV2AState *d);
        void (*pre_shutdown_wait)(NV2AState *d);
        void (*process_pending)(NV2AState *d);
        void (*process_pending_reports)(NV2AState *d);
        /* deterministic mode: have PFIFO deliver pending reports (opt.) */
        void (*request_report_delivery)(NV2AState *d);
        /* ...and deliver any pending at these VRAM bytes, PFIFO (opt.) */
        void (*report_guard)(NV2AState *d, hwaddr addr, hwaddr len);
        /* ...the same for a direct RAM reader on the vCPU thread (opt.) */
        void (*report_sync_read)(NV2AState *d, hwaddr addr, hwaddr len);
        /* deliver the reports issued before a semaphore release (opt.) */
        void (*flush_pending_reports)(NV2AState *d);
        void (*surface_flush)(NV2AState *d);
        void (*surface_update)(NV2AState *d, bool upload, bool color_write, bool zeta_write);
        void (*set_surface_scale_factor)(NV2AState *d, float scale);
        float (*get_surface_scale_factor)(NV2AState *d);
        int (*get_framebuffer_surface)(NV2AState *d);
        /* Metal-native presentation: IOSurface handoff instead of a
         * GL texture name. Optional; NULL when unsupported. */
        bool (*get_present_frame)(NV2AState *d,
                                  struct NV2APresentFrame *frame);
        /* Push-model present: read the last frame
         * the PFIFO thread published at flip, with no sync round trip.
         * Returns false (UI falls back to get_present_frame) when push
         * is inactive or nothing has been published yet. Optional; NULL
         * on renderers without a push slot (GL/null). */
        bool (*get_present_frame_pushed)(NV2AState *d,
                                         struct NV2APresentFrame *frame);
        /* Non-consuming counterpart to get_present_frame_pushed: reads the
         * step the next _pushed read would consume without advancing the
         * cursor. Debug-only (the push-present refuter). Optional. */
        bool (*get_present_frame_peek)(NV2AState *d,
                                       struct NV2APresentFrame *frame);
        GPUProperties *(*get_gpu_properties)(void);
    } ops;
} PGRAPHRenderer;

typedef struct PGRAPHState {
    QemuMutex lock;
    QemuMutex renderer_lock;

    uint32_t pending_interrupts;
    uint32_t enabled_interrupts;

    int frame_time;
    int draw_time;

    /* subchannels state we're not sure the location of... */
    ContextSurfaces2DState context_surfaces_2d;
    ImageBlitState image_blit;
    KelvinState kelvin;
    BetaState beta;

    hwaddr dma_color, dma_zeta;
    Surface surface_color, surface_zeta;
    unsigned int surface_type;
    SurfaceShape surface_shape;
    SurfaceShape last_surface_shape;

    struct {
        int width;
        int height;
    } surface_binding_dim;

    hwaddr dma_a, dma_b;
    bool texture_dirty[NV2A_MAX_TEXTURES];

    bool texture_matrix_enable[NV2A_MAX_TEXTURES];

    hwaddr dma_state;
    hwaddr dma_notifies;
    hwaddr dma_semaphore;

    hwaddr dma_report;
    hwaddr report_offset;
    bool zpass_pixel_count_enable;

    hwaddr dma_vertex_a, dma_vertex_b;

    uint32_t primitive_mode;

    uint32_t vertex_state_shader_v0[4];
    uint32_t program_data[NV2A_MAX_TRANSFORM_PROGRAM_LENGTH][VSH_TOKEN_SIZE];
    bool program_data_dirty;
    float vsh_carry_fog[4];
    bool vsh_carry_cache_dirty;
    Nv2aVshProgram *vsh_carry_cached_programs[NV2A_MAX_TRANSFORM_PROGRAM_LENGTH];

    uint32_t vsh_constants[NV2A_VERTEXSHADER_CONSTANTS][4];
    bool vsh_constants_dirty[NV2A_VERTEXSHADER_CONSTANTS];

    /* lighting constant arrays */
    uint32_t ltctxa[NV2A_LTCTXA_COUNT][4];
    bool ltctxa_dirty[NV2A_LTCTXA_COUNT];
    uint32_t ltctxb[NV2A_LTCTXB_COUNT][4];
    bool ltctxb_dirty[NV2A_LTCTXB_COUNT];
    uint32_t ltc1[NV2A_LTC1_COUNT][4];
    bool ltc1_dirty[NV2A_LTC1_COUNT];
    /* Savestate shadow of ltctxa[CM_COL][3] (nv2a/pgraph-methods). */
    uint32_t material_alpha_vmstate;

    // should figure out where these are in lighting context
    float light_infinite_half_vector[NV2A_MAX_LIGHTS][3];
    float light_infinite_direction[NV2A_MAX_LIGHTS][3];
    float light_local_position[NV2A_MAX_LIGHTS][3];
    float light_local_attenuation[NV2A_MAX_LIGHTS][3];

    float specular_params[6];
    float specular_params_back[6];

    float point_params[8];

    VertexAttribute vertex_attributes[NV2A_VERTEXSHADER_ATTRIBUTES];
    uint16_t compressed_attrs;
    uint16_t uniform_attrs;
    uint16_t swizzle_attrs;

    unsigned int inline_array_length;
    uint32_t inline_array[NV2A_MAX_BATCH_LENGTH];

    unsigned int inline_elements_length;
    uint32_t inline_elements[NV2A_MAX_BATCH_LENGTH];
    /*
     * The range of inline_elements[0..length) while length > 0, kept by
     * its writers (pgraph_note_inline_elements) and rescanned after a load
     * (pgraph_rescan_inline_elements), so renderers need no pass over a
     * draw's indices to find it.
     */
    uint32_t inline_elements_min, inline_elements_max;

    unsigned int inline_buffer_length;

    unsigned int draw_arrays_length;
    unsigned int draw_arrays_min_start;
    unsigned int draw_arrays_max_count;
    /* FIXME: Unknown size, possibly endless, 1250 will do for now */
    /* Keep in sync with size used in nv2a.c */
    int32_t draw_arrays_start[1250];
    int32_t draw_arrays_count[1250];
    bool draw_arrays_prevent_connect;

    uint32_t regs_[0x2000];
    DECLARE_BITMAP(regs_dirty, 0x2000 / sizeof(uint32_t));

    bool clearing; // FIXME: Internal
    /* QMP GPU counters on (gpu_counters.c): the method path's one test */
    bool gc_on;
    /*
     * XEMU_RENDER_NULL_RAM=request (vk/renderer.c): render_skip (qatomic)
     * asks the renderer to skip draws; QMP xemu-render-next clears it for
     * the VM's next run (render_armed_runs, main loop), pgraph.c.
     */
    bool render_on_request;
    bool render_skip;
    int render_armed_runs;
    unsigned int render_drawn_flips;  /* qatomic: frames drawn, ever */
    bool waiting_for_nop;
    bool waiting_for_flip;
    /* after a load: the next flush drops renderer state, no write-back */
    bool flush_discard;
    bool waiting_for_context_switch;
    /*
     * Deterministic inline pusher only: the subchannel whose CTX_CACHE1-5
     * pgraph_method last copied to CTX_SWITCH1-5 in this run, or -1. Nothing
     * else writes those registers mid-run, so the copy can be skipped while
     * the subchannel repeats; every inline run starts at -1.
     */
    int ctx_switch_subch;

    bool flush_pending;
    QemuEvent flush_complete;

    bool sync_pending;
    QemuEvent sync_complete;

    bool framebuffer_in_use;

    enum {
        PGRAPH_RENDERER_SWITCH_PHASE_IDLE,
        PGRAPH_RENDERER_SWITCH_PHASE_REQUESTED,
        PGRAPH_RENDERER_SWITCH_PHASE_STARTED,
        PGRAPH_RENDERER_SWITCH_PHASE_CPU_WAITING,
    } renderer_switch_phase;
    QemuEvent renderer_switch_complete;

    /* Internal render resolution relative to the guest's, and the
     * matching scratch buffer for the CPU readback path. A value below 1
     * renders the guest's surfaces smaller than native (downscale). */
    float surface_scale_factor;
    uint8_t *scale_buf;

    /*
     * True when any input to update_shader_uniforms has been written
     * since the last call. Set by pgraph_reg_w, by direct writers of
     * ltctxa / ltctxb / ltc1 / vsh_constants, and by writers of each
     * vertex_attributes[].inline_value. Consumed + cleared by the
     * vk/gl shader-bind path. Initialized to true so the very first
     * bind always runs update_shader_uniforms.
     */
    bool shader_uniform_inputs_dirty;

    const PGRAPHRenderer *renderer;
    union {
        PGRAPHNullState *null_renderer_state;
        PGRAPHGLState *gl_renderer_state;
        PGRAPHVkState *vk_renderer_state;
    };
} PGRAPHState;

void pgraph_init(NV2AState *d);
void pgraph_init_thread(NV2AState *d);
void pgraph_destroy(PGRAPHState *pg);
void pgraph_context_switch(NV2AState *d, unsigned int channel_id);
void pgraph_process_pending(NV2AState *d);
void pgraph_process_pending_reports(NV2AState *d);
void pgraph_pre_savevm_trigger(NV2AState *d);
void pgraph_pre_savevm_wait(NV2AState *d);
void pgraph_pre_shutdown_trigger(NV2AState *d);
void pgraph_pre_shutdown_wait(NV2AState *d);

int pgraph_method(NV2AState *d, unsigned int subchannel, unsigned int method,
                  uint32_t parameter, uint32_t *parameters,
                  size_t num_words_available, size_t max_lookahead_words,
                  bool inc);
uint32_t pgraph_inline_command_class(NV2AState *d, unsigned int subchannel,
                                     unsigned int method);
size_t pgraph_inline_kelvin_method(NV2AState *d, unsigned int subchannel,
                                   unsigned int method, uint32_t parameter,
                                   uint32_t *parameters,
                                   size_t num_words_available,
                                   size_t max_lookahead_words, bool inc);

/* pgraph_kelvin_leaf[method >> 2]: may the threaded pusher run the kelvin
 * method under pfifo.lock (pgraph.c, the leaf rule)? */
enum {
    PGRAPH_LEAF_NO,
    PGRAPH_LEAF_ALWAYS,
    PGRAPH_LEAF_ONE_DRAW_ARRAY,  /* while draw_arrays_length <= 1 */
    PGRAPH_LEAF_SHORT_INLINE,    /* while inline_buffer_length <= the max */
    PGRAPH_LEAF_NO_GC,           /* while the GPU counters are off */
};
#define PGRAPH_LEAF_INLINE_MAX 1024
extern uint8_t pgraph_kelvin_leaf[0x800];
size_t pgraph_leaf_kelvin_method(NV2AState *d, unsigned int subchannel,
                                 unsigned int method, uint32_t parameter,
                                 uint32_t *parameters,
                                 size_t num_words_available,
                                 size_t max_lookahead_words, bool inc);
void pgraph_check_within_begin_end_block(PGRAPHState *pg);

void *pfifo_thread(void *arg);
void pfifo_kick(NV2AState *d);
void pfifo_guest_kick(NV2AState *d);
void pfifo_put_doorbell(NV2AState *d, uint32_t put);
void pfifo_freeze_unread(NV2AState *d, uint32_t old_put, uint32_t new_put);
void pfifo_icount_sync(NV2AState *d);
bool pfifo_in_inline_run(void);

void pgraph_renderer_register(const PGRAPHRenderer *renderer);

/* GPU boost (perf.optimizations), read once at start: lets the renderer
 * take fast paths that keep GPU work in VRAM instead of round-tripping it
 * through the CPU. Off, those paths fall back to the stock behaviour. */
bool pgraph_gpu_boost(void);

// FIXME: Move from here

extern NV2AState *g_nv2a;

// FIXME: Add new function pgraph_is_texture_sampler_active()

static inline uint32_t pgraph_reg_r(PGRAPHState *pg, unsigned int r)
{
    assert(r % 4 == 0);
    return pg->regs_[r];
}

/*
 * Mark every input that feeds update_shader_uniforms dirty. Called by
 * pgraph_reg_w (any reg write), by ltctxa/ltctxb/ltc1/vsh_constants
 * writers, and by inline_value writers. Conservative — over-marking
 * just forces an extra update_shader_uniforms call, never a wrong
 * result.
 */
static inline void pgraph_mark_uniforms_dirty(PGRAPHState *pg)
{
    pg->shader_uniform_inputs_dirty = true;
}

/*
 * The bound surface size feeds the surfaceSize, surfaceScale and clip
 * uniforms and is no register, so a change marks them (a surface switch
 * that wrote no viewport constant kept the old values behind the skip gate).
 */
static inline void pgraph_set_surface_binding_dim(PGRAPHState *pg, int width,
                                                  int height)
{
    if (pg->surface_binding_dim.width != width ||
        pg->surface_binding_dim.height != height) {
        pg->surface_binding_dim.width = width;
        pg->surface_binding_dim.height = height;
        pgraph_mark_uniforms_dirty(pg);
    }
}

static inline void pgraph_reg_w(PGRAPHState *pg, unsigned int r, uint32_t v)
{
    assert(r % 4 == 0);
    if (pg->regs_[r] != v) {
        bitmap_set(pg->regs_dirty, r / sizeof(uint32_t), 1);
        /*
         * Any register write is a potential uniform input change
         * (set_vsh/psh_uniform_values read many regs). Mark the
         * shader uniforms dirty so the next bind re-runs the pull.
         */
        pg->shader_uniform_inputs_dirty = true;
    }
    pg->regs_[r] = v;
}

static inline void pgraph_set_point_size(PGRAPHState *pg, uint32_t parameter)
{
    if (pg->primitive_mode != NV097_SET_BEGIN_END_OP_END) {
        return;
    }

    if (parameter > NV097_SET_POINT_SIZE_V_MAX) {
        return;
    }

    pgraph_reg_w(pg, NV_PGRAPH_POINTSIZE, parameter);
}

void pgraph_clear_dirty_reg_map(PGRAPHState *pg);
void pgraph_reset_unsaved_state(PGRAPHState *pg);
void pgraph_mark_all_state_dirty(PGRAPHState *pg);

static inline bool pgraph_is_reg_dirty(PGRAPHState *pg, unsigned int reg)
{
    return test_bit(reg / sizeof(uint32_t), pg->regs_dirty);
}

static inline bool pgraph_is_texture_stage_active(PGRAPHState *pg, unsigned int stage)
{
    assert(stage < NV2A_MAX_TEXTURES);
    uint32_t mode = (pgraph_reg_r(pg, NV_PGRAPH_SHADERPROG) >> (stage * 5)) & 0x1F;
    return mode != 0 && mode != 4;// && mode != 0x11 && mode != 0x0a && mode != 0x09 && mode != 5;
}

static inline bool pgraph_is_texture_enabled(PGRAPHState *pg, int texture_idx)
{
    uint32_t ctl_0 = pgraph_reg_r(pg, NV_PGRAPH_TEXCTL0_0 + texture_idx*4);
    return // pgraph_is_texture_stage_active(pg, texture_idx) &&
                       GET_MASK(ctl_0, NV_PGRAPH_TEXCTL0_0_ENABLE);
}

static inline bool pgraph_is_texture_format_compressed(PGRAPHState *pg, int color_format)
{
    return color_format == NV097_SET_TEXTURE_FORMAT_COLOR_L_DXT1_A1R5G5B5 ||
           color_format == NV097_SET_TEXTURE_FORMAT_COLOR_L_DXT23_A8R8G8B8 ||
           color_format == NV097_SET_TEXTURE_FORMAT_COLOR_L_DXT45_A8R8G8B8;
}

static inline bool pgraph_color_write_enabled(PGRAPHState *pg)
{
    return pgraph_reg_r(pg, NV_PGRAPH_CONTROL_0) & (
        NV_PGRAPH_CONTROL_0_ALPHA_WRITE_ENABLE
        | NV_PGRAPH_CONTROL_0_RED_WRITE_ENABLE
        | NV_PGRAPH_CONTROL_0_GREEN_WRITE_ENABLE
        | NV_PGRAPH_CONTROL_0_BLUE_WRITE_ENABLE);
}

static inline bool pgraph_zeta_write_enabled(PGRAPHState *pg)
{
    return pgraph_reg_r(pg, NV_PGRAPH_CONTROL_0) & (
        NV_PGRAPH_CONTROL_0_ZWRITEENABLE
        | NV_PGRAPH_CONTROL_0_STENCIL_WRITE_ENABLE);
}

static inline void pgraph_apply_anti_aliasing_factor(PGRAPHState *pg,
                                              unsigned int *width,
                                              unsigned int *height)
{
    switch (pg->surface_shape.anti_aliasing) {
    case NV097_SET_SURFACE_FORMAT_ANTI_ALIASING_CENTER_1:
        break;
    case NV097_SET_SURFACE_FORMAT_ANTI_ALIASING_CENTER_CORNER_2:
        if (width) { *width *= 2; }
        break;
    case NV097_SET_SURFACE_FORMAT_ANTI_ALIASING_SQUARE_OFFSET_4:
        if (width) { *width *= 2; }
        if (height) { *height *= 2; }
        break;
    default:
        assert(!"Invalid aa surface format");
        break;
    }
}

/* Internal resolution scales the Settings UI offers (ui/xui/main-menu.cc):
 * 0.25, 0.5 and 0.75 (downscale) and the integers 1 to the maximum. */
#define NV2A_SURFACE_SCALE_MIN 0.25f
#define NV2A_SURFACE_SCALE_MAX 10.0f

/* The offered scale nearest to scale (ties go down), 1 if not finite. */
float pgraph_valid_surface_scale(float scale);

static inline void pgraph_apply_scaling_factor(PGRAPHState *pg,
                                        unsigned int *width,
                                        unsigned int *height)
{
    /* The factor may be fractional (downscale), so round to the nearest
     * pixel and never collapse a nonzero dimension to zero. */
    float factor = pg->surface_scale_factor;
    if (width && *width) {
        *width = (unsigned int)(*width * factor + 0.5f);
        if (*width < 1) {
            *width = 1;
        }
    }
    if (height && *height) {
        *height = (unsigned int)(*height * factor + 0.5f);
        if (*height < 1) {
            *height = 1;
        }
    }
}

/*
 * Scale a rect by its edges, so rects that share a guest edge share a
 * scaled one, and clip it to max_w x max_h (the scaled render area). A
 * nonzero extent that rounds to nothing inside the area keeps one pixel;
 * one wholly outside it comes back empty.
 */
static inline void pgraph_apply_scaling_factor_rect(PGRAPHState *pg,
                                                    unsigned int max_w,
                                                    unsigned int max_h,
                                                    unsigned int *x,
                                                    unsigned int *y,
                                                    unsigned int *w,
                                                    unsigned int *h)
{
    float factor = pg->surface_scale_factor;
    unsigned int x0 = MIN((unsigned int)(*x * factor + 0.5f), max_w);
    unsigned int x1 = MIN((unsigned int)((*x + *w) * factor + 0.5f), max_w);
    unsigned int y0 = MIN((unsigned int)(*y * factor + 0.5f), max_h);
    unsigned int y1 = MIN((unsigned int)((*y + *h) * factor + 0.5f), max_h);

    if (*w && x1 == x0 && x0 < max_w) {
        x1 = x0 + 1;
    }
    if (*h && y1 == y0 && y0 < max_h) {
        y1 = y0 + 1;
    }
    *x = x0;
    *y = y0;
    *w = x1 - x0;
    *h = y1 - y0;
}

/*
 * A pixel count taken at the internal resolution, at the guest's: exact
 * integer division at an integer scale, rounded and clamped below 1x.
 */
static inline uint32_t pgraph_unscale_pixel_count(PGRAPHState *pg,
                                                  uint32_t count)
{
    float factor = pg->surface_scale_factor;
    if (factor >= 1.0f) {
        unsigned int n = (unsigned int)factor;
        return count / (n * n);
    }
    double v = count / ((double)factor * factor) + 0.5;
    return v < UINT32_MAX ? (uint32_t)v : UINT32_MAX;
}

void pgraph_get_clear_color(PGRAPHState *pg, float rgba[4]);
void pgraph_get_clear_depth_stencil_value(PGRAPHState *pg, float *depth, int *stencil);

/* Vertex */
void pgraph_allocate_inline_buffer_vertices(PGRAPHState *pg, unsigned int attr);
void pgraph_finish_inline_buffer_vertex(PGRAPHState *pg);
void pgraph_reset_inline_buffers(PGRAPHState *pg);
void pgraph_rescan_inline_elements(PGRAPHState *pg);

/* Values in [lo, hi] appended to inline_elements, which held len before. */
static inline void pgraph_note_inline_elements(PGRAPHState *pg, uint32_t len,
                                               uint32_t lo, uint32_t hi)
{
    if (len == 0) {
        pg->inline_elements_min = lo;
        pg->inline_elements_max = hi;
    } else {
        pg->inline_elements_min = MIN(pg->inline_elements_min, lo);
        pg->inline_elements_max = MAX(pg->inline_elements_max, hi);
    }
}
void pgraph_reset_draw_arrays(PGRAPHState *pg);
void pgraph_update_inline_value(PGRAPHState *pg, VertexAttribute *attr,
                                const uint8_t *data);
void pgraph_get_inline_values(PGRAPHState *pg, uint16_t attrs,
                               float values[NV2A_VERTEXSHADER_ATTRIBUTES][4],
                               int *count);
void pgraph_vsh_carryover_reset(PGRAPHState *pg);
void pgraph_vsh_carryover_invalidate_cache(PGRAPHState *pg);
void pgraph_vsh_carryover_update(PGRAPHState *pg);

/* RDI */
uint32_t pgraph_rdi_read(PGRAPHState *pg, unsigned int select,
                         unsigned int address);
void pgraph_rdi_write(PGRAPHState *pg, unsigned int select,
                      unsigned int address, uint32_t val);

static inline void pgraph_argb_pack32_to_rgba_float(uint32_t argb, float *rgba)
{
    rgba[0] = ((argb >> 16) & 0xFF) / 255.0f; /* red */
    rgba[1] = ((argb >> 8) & 0xFF) / 255.0f; /* green */
    rgba[2] = (argb & 0xFF) / 255.0f; /* blue */
    rgba[3] = ((argb >> 24) & 0xFF) / 255.0f; /* alpha */
}

static inline void pgraph_texture_border_color_to_rgba_float(
    unsigned int color_format, uint32_t argb, float *rgba)
{
    switch (color_format) {
    case NV097_SET_TEXTURE_FORMAT_COLOR_SZ_YB_16_YA_16:
    case NV097_SET_TEXTURE_FORMAT_COLOR_LU_IMAGE_YB16YA16: {
        uint32_t ya = argb & 0xFFFF;
        uint32_t yb = argb >> 16;
        rgba[0] = ya / 65535.0f;
        rgba[1] = yb / 65535.0f;
        rgba[2] = 0.0f;
        rgba[3] = 1.0f;
        break;
    }
    default:
        pgraph_argb_pack32_to_rgba_float(argb, rgba);
        break;
    }
}

void pgraph_write_zpass_pixel_cnt_report(NV2AState *d, uint32_t parameter, uint32_t result);
hwaddr pgraph_report_vram_offset(NV2AState *d, uint32_t parameter);
void pgraph_write_zpass_pixel_cnt_report_at(NV2AState *d, hwaddr vram_offset,
                                            uint32_t result);
/* Deterministic mode: have PFIFO deliver pending GPU reports to RAM. */
void pgraph_request_report_delivery(NV2AState *d);
/* ...if one sits in these VRAM bytes, and wait (vCPU-thread RAM reader). */
void pgraph_report_sync_read(NV2AState *d, hwaddr addr, hwaddr len);

#endif
