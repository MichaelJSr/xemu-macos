/*
 * QEMU Geforce NV2A implementation
 *
 * Copyright (c) 2012 espes
 * Copyright (c) 2015 Jannik Vogel
 * Copyright (c) 2018-2025 Matt Borgerson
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

#include <math.h>

#include "hw/xbox/nv2a/nv2a_int.h"
#include "exec/icount.h"
#include "hw/xbox/nv2a/nsprof.h"
#include "ui/xemu-notifications.h"
#include "ui/xemu-present.h"
#include "ui/xemu-settings.h"
#include "ui/xemu-events.h"
#include "util.h"
#include "swizzle.h"
#include "gpu_counters.h"
#include "qapi/qapi-commands-xemu.h"
#include "system/runstate.h"
#include "nv2a_vsh_emulator.h"

#define PG_GET_MASK(reg, mask) GET_MASK(pgraph_reg_r(pg, reg), mask)
#define PG_SET_MASK(reg, mask, value)        \
    do {                                     \
        uint32_t rv = pgraph_reg_r(pg, reg); \
        SET_MASK(rv, mask, value);           \
        pgraph_reg_w(pg, reg, rv);           \
    } while (0)


NV2AState *g_nv2a;

uint64_t pgraph_read(void *opaque, hwaddr addr, unsigned int size)
{
    NV2AState *d = (NV2AState *)opaque;
    PGRAPHState *pg = &d->pgraph;

    nv2a_pgraph_lock_ext(d);

    uint64_t r = 0;
    switch (addr) {
    case NV_PGRAPH_INTR:
        /* Atomic: nv2a_update_irq reads this field lock-free (BQL, not
         * pg->lock). See docs/Finished/pgraph-lockless-audit.md §C. */
        r = qatomic_read(&pg->pending_interrupts);
        break;
    case NV_PGRAPH_INTR_EN:
        r = qatomic_read(&pg->enabled_interrupts);
        break;
    case NV_PGRAPH_RDI_DATA: {
        unsigned int select = PG_GET_MASK(NV_PGRAPH_RDI_INDEX,
                                       NV_PGRAPH_RDI_INDEX_SELECT);
        unsigned int address = PG_GET_MASK(NV_PGRAPH_RDI_INDEX,
                                        NV_PGRAPH_RDI_INDEX_ADDRESS);

        r = pgraph_rdi_read(pg, select, address);

        /* FIXME: Overflow into select? */
        assert(address < GET_MASK(NV_PGRAPH_RDI_INDEX_ADDRESS,
                                  NV_PGRAPH_RDI_INDEX_ADDRESS));
        PG_SET_MASK(NV_PGRAPH_RDI_INDEX,
                 NV_PGRAPH_RDI_INDEX_ADDRESS, address + 1);
        break;
    }
    default:
        r = pgraph_reg_r(pg, addr);
        break;
    }

    qemu_mutex_unlock(&pg->lock);

    nv2a_reg_log_read(NV_PGRAPH, addr, size, r);
    return r;
}

void pgraph_write(void *opaque, hwaddr addr, uint64_t val, unsigned int size)
{
    NV2AState *d = (NV2AState *)opaque;
    PGRAPHState *pg = &d->pgraph;

    nv2a_reg_log_write(NV_PGRAPH, addr, size, val);

    nv2a_pfifo_lock_ext(d); // FIXME: Factor out fifo lock here
    nv2a_pgraph_lock_ext(d);

    switch (addr) {
    case NV_PGRAPH_INTR: {
        /* Atomic RMW: the PFIFO thread raises these bits without pg->lock
         * (|= CONTEXT_SWITCH at :204 runs under the BQL after dropping
         * pg->lock) and nv2a_update_irq reads them lock-free. Under BQL-free
         * dispatch qatomic_and_fetch keeps this clear from losing a
         * concurrent raise. See docs/Finished/pgraph-lockless-audit.md §C. */
        uint32_t pending = qatomic_and_fetch(&pg->pending_interrupts, ~val);

        if (!(pending & NV_PGRAPH_INTR_ERROR)) {
            qatomic_set(&pg->waiting_for_nop, false);
        }
        if (!(pending & NV_PGRAPH_INTR_CONTEXT_SWITCH)) {
            qatomic_set(&pg->waiting_for_context_switch, false);
        }
        pfifo_guest_kick(d);
        break;
    }
    case NV_PGRAPH_INTR_EN:
        qatomic_set(&pg->enabled_interrupts, val);
        break;
    case NV_PGRAPH_INCREMENT:
        if (val & NV_PGRAPH_INCREMENT_READ_3D) {
            PG_SET_MASK(NV_PGRAPH_SURFACE,
                     NV_PGRAPH_SURFACE_READ_3D,
                     (PG_GET_MASK(NV_PGRAPH_SURFACE,
                              NV_PGRAPH_SURFACE_READ_3D)+1)
                        % PG_GET_MASK(NV_PGRAPH_SURFACE,
                                   NV_PGRAPH_SURFACE_MODULO_3D) );
            nv2a_profile_increment();
            pfifo_guest_kick(d);
        }
        break;
    case NV_PGRAPH_RDI_DATA: {
        unsigned int select = PG_GET_MASK(NV_PGRAPH_RDI_INDEX,
                                       NV_PGRAPH_RDI_INDEX_SELECT);
        unsigned int address = PG_GET_MASK(NV_PGRAPH_RDI_INDEX,
                                        NV_PGRAPH_RDI_INDEX_ADDRESS);

        pgraph_rdi_write(pg, select, address, val);

        /* FIXME: Overflow into select? */
        assert(address < GET_MASK(NV_PGRAPH_RDI_INDEX_ADDRESS,
                                  NV_PGRAPH_RDI_INDEX_ADDRESS));
        PG_SET_MASK(NV_PGRAPH_RDI_INDEX,
                 NV_PGRAPH_RDI_INDEX_ADDRESS, address + 1);
        break;
    }
    case NV_PGRAPH_CHANNEL_CTX_TRIGGER: {
        hwaddr context_address =
            PG_GET_MASK(NV_PGRAPH_CHANNEL_CTX_POINTER,
                     NV_PGRAPH_CHANNEL_CTX_POINTER_INST) << 4;
        // See https://github.com/XboxDev/nxdk/blob/fc80bac41477b51d0be72dfad02a82157e4cd98c/lib/pbkit/pbkit.c#L1281
        const hwaddr vsh_const_offset = 0x231C;
        const hwaddr vsh_const_size =
            NV2A_VERTEXSHADER_CONSTANTS * 4 * sizeof(uint32_t);

        if (val & NV_PGRAPH_CHANNEL_CTX_TRIGGER_READ_IN) {
#if DEBUG_NV2A
            unsigned pgraph_channel_id =
                PG_GET_MASK(NV_PGRAPH_CTX_USER, NV_PGRAPH_CTX_USER_CHID);
#endif
            NV2A_DPRINTF("PGRAPH: read channel %d context from %" HWADDR_PRIx "\n",
                         pgraph_channel_id, context_address);

            assert(context_address < memory_region_size(&d->ramin));

            uint8_t *context_ptr = d->ramin_ptr + context_address;
            uint32_t context_user = ldl_le_p((uint32_t*)context_ptr);

            NV2A_DPRINTF("    - CTX_USER = 0x%x\n", context_user);

            pgraph_reg_w(pg, NV_PGRAPH_CTX_USER, context_user);

            if (context_user & NV_PGRAPH_CTX_USER_CHANNEL_3D) {
                assert(context_address + vsh_const_offset + vsh_const_size <=
                       memory_region_size(&d->ramin));
                const uint32_t *vsh_const_ptr =
                    (const uint32_t *)(context_ptr + vsh_const_offset);
                for (unsigned int i = 0; i < NV2A_VERTEXSHADER_CONSTANTS; ++i) {
                    for (int j = 3; j >= 0; --j) {
                        uint32_t c = ldl_le_p(vsh_const_ptr++);
                        if (pg->vsh_constants[i][j] != c) {
                            pg->vsh_constants[i][j] = c;
                            pg->vsh_constants_dirty[i] = true;
                            pgraph_mark_uniforms_dirty(pg);
                        }
                    }
                }
            }
        }
        if (val & NV_PGRAPH_CHANNEL_CTX_TRIGGER_WRITE_OUT) {
            assert(context_address < memory_region_size(&d->ramin));

            uint8_t *context_ptr = d->ramin_ptr + context_address;
            uint32_t context_user = pgraph_reg_r(pg, NV_PGRAPH_CTX_USER);
            stl_le_p((uint32_t *)context_ptr, context_user);

            if (context_user & NV_PGRAPH_CTX_USER_CHANNEL_3D) {
                assert(context_address + vsh_const_offset + vsh_const_size <=
                       memory_region_size(&d->ramin));
                uint32_t *vsh_const_ptr =
                    (uint32_t *)(context_ptr + vsh_const_offset);
                for (unsigned int i = 0; i < NV2A_VERTEXSHADER_CONSTANTS; ++i) {
                    for (int j = 3; j >= 0; --j) {
                        stl_le_p(vsh_const_ptr++, pg->vsh_constants[i][j]);
                    }
                }
            }
            memory_region_set_dirty(
                &d->ramin, context_address,
                (context_user & NV_PGRAPH_CTX_USER_CHANNEL_3D)
                    ? vsh_const_offset + vsh_const_size
                    : sizeof(context_user));
        }

        break;
    }
    default:
        pgraph_reg_w(pg, addr, val);
        break;
    }

    // events
    switch (addr) {
    case NV_PGRAPH_FIFO:
        pfifo_guest_kick(d);
        break;
    }

    if (icount_enabled()) {
        /*
         * Deterministic mode: some writes change a stall condition without
         * a kick (NV_PGRAPH_SURFACE, CTX_USER); let PFIFO see them now
         * rather than at the thread's next host-timed wakeup.
         */
        pfifo_guest_kick(d);
    }

    qemu_mutex_unlock(&pg->lock);
    qemu_mutex_unlock(&d->pfifo.lock);

    if (icount_enabled()) {
        pfifo_icount_sync(d);
    }
}

/*
 * Take the BQL from method context, with pg->lock dropped. The vCPU runs
 * methods itself in deterministic null and Vulkan mode (pfifo_icount_sync),
 * maybe under the BQL already; without it, it also drops pfifo.lock, which it
 * holds for the whole inline run, so the BQL is never taken under it.
 * Returns whether the BQL was already held.
 */
static bool pgraph_inline_bql_lock(NV2AState *d)
{
    nv2a_assert_not_fusing(d);
    bool had_bql = bql_locked();
    if (!had_bql) {
        if (d->pfifo.inline_locked) {
            qemu_mutex_unlock(&d->pfifo.lock);
        }
        bql_lock();
    }
    return had_bql;
}

static void pgraph_inline_bql_unlock(NV2AState *d, bool had_bql)
{
    if (!had_bql) {
        bql_unlock();
        if (d->pfifo.inline_locked) {
            qemu_mutex_lock(&d->pfifo.lock);
        }
    }
}

static void pgraph_kelvin_leaf_init(void);

void pgraph_context_switch(NV2AState *d, unsigned int channel_id)
{
    PGRAPHState *pg = &d->pgraph;

    bool channel_valid =
        pgraph_reg_r(pg, NV_PGRAPH_CTX_CONTROL) & NV_PGRAPH_CTX_CONTROL_CHID;
    unsigned pgraph_channel_id =
        PG_GET_MASK(NV_PGRAPH_CTX_USER, NV_PGRAPH_CTX_USER_CHID);

    bool valid = channel_valid && pgraph_channel_id == channel_id;
    if (!valid) {
        PG_SET_MASK(NV_PGRAPH_TRAPPED_ADDR,
                 NV_PGRAPH_TRAPPED_ADDR_CHID, channel_id);

        NV2A_DPRINTF("pgraph switching to ch %d\n", channel_id);

        /* TODO: hardware context switching */
        assert(!PG_GET_MASK(NV_PGRAPH_DEBUG_3,
                            NV_PGRAPH_DEBUG_3_HW_CONTEXT_SWITCH));

        qatomic_set(&pg->waiting_for_context_switch, true);
        qemu_mutex_unlock(&pg->lock);
        bool had_bql = pgraph_inline_bql_lock(d);
        /* Atomic RMW: pg->lock is dropped here, so this raise races the
         * vCPU's lock-free interrupt-clear once PGRAPH dispatch is BQL-free
         * (docs/Finished/pgraph-lockless-audit.md §C). */
        qatomic_or(&pg->pending_interrupts, NV_PGRAPH_INTR_CONTEXT_SWITCH);
        nv2a_update_irq(d);
        pgraph_inline_bql_unlock(d, had_bql);
        qemu_mutex_lock(&pg->lock);
    }
}

static const PGRAPHRenderer *renderers[CONFIG_DISPLAY_RENDERER__COUNT];

void pgraph_renderer_register(const PGRAPHRenderer *renderer)
{
    assert(renderer->type < CONFIG_DISPLAY_RENDERER__COUNT);
    renderers[renderer->type] = renderer;
}

bool pgraph_gpu_boost(void)
{
    /* Read once: the Settings toggle takes effect at the next start, so a
     * path chosen mid-frame can never disagree with itself. */
    static int on = -1;
    if (on < 0) {
        on = g_config.perf.optimizations;
    }
    return on;
}

void pgraph_init(NV2AState *d)
{
    g_nv2a = d;

    PGRAPHState *pg = &d->pgraph;
    qemu_mutex_init(&pg->lock);
    qemu_mutex_init(&pg->renderer_lock);
    qemu_event_init(&pg->sync_complete, false);
    qemu_event_init(&pg->flush_complete, false);
    qemu_event_init(&pg->renderer_switch_complete, false);
    pg->renderer_switch_phase = PGRAPH_RENDERER_SWITCH_PHASE_IDLE;

    pg->frame_time = 0;
    pg->draw_time = 0;
    pg->ctx_switch_subch = -1;
    nv2a_gc_init();

    /* Snap a hand-edited xemu.toml scale before a renderer reads it; the
     * Settings UI's goes through nv2a_set_surface_scale_factor. */
    g_config.display.quality.surface_scale =
        pgraph_valid_surface_scale(g_config.display.quality.surface_scale);

    /* Force the first shader bind after init to populate uniforms. */
    pg->shader_uniform_inputs_dirty = true;


    {
        const float pf_1_l = 0.0f;
        const float pf_1_m = -0.494592f;
        const float pf_1_n = 1.494592f;
        for (int i = 0; i < NV2A_MAX_LIGHTS; i++) {
            *(float *)&pg->ltctxa[NV_IGRAPH_XF_LTCTXA_L0_K + i * 2][0] = pf_1_l;
            *(float *)&pg->ltctxa[NV_IGRAPH_XF_LTCTXA_L0_K + i * 2][1] = pf_1_m;
            *(float *)&pg->ltctxa[NV_IGRAPH_XF_LTCTXA_L0_K + i * 2][2] = pf_1_n;
        }
        pg->specular_params[0] = pf_1_l;
        pg->specular_params[1] = pf_1_m;
        pg->specular_params[2] = pf_1_n;
        pg->specular_params_back[0] = pf_1_l;
        pg->specular_params_back[1] = pf_1_m;
        pg->specular_params_back[2] = pf_1_n;
    }
    PG_SET_MASK(NV_PGRAPH_CONTROL_3, NV_PGRAPH_CONTROL_3_SHADEMODE,
         NV_PGRAPH_CONTROL_3_SHADEMODE_SMOOTH);
    pg->primitive_mode = PRIM_TYPE_INVALID;

    for (int i = 0; i < NV2A_VERTEXSHADER_ATTRIBUTES; i++) {
        VertexAttribute *attribute = &pg->vertex_attributes[i];
        attribute->inline_buffer = (float*)g_malloc(NV2A_MAX_BATCH_LENGTH
                                              * sizeof(float) * 4);
        attribute->inline_buffer_populated = false;
    }

    pgraph_clear_dirty_reg_map(pg);
    pgraph_vsh_carryover_reset(pg);
    pgraph_kelvin_leaf_init();
}

void pgraph_clear_dirty_reg_map(PGRAPHState *pg)
{
    memset(pg->regs_dirty, 0, sizeof(pg->regs_dirty));
}

/*
 * Method state that older savestates lack (nv2a/pgraph-methods), back to
 * power-on values, as a fresh process has it: otherwise a load in a process
 * that had run kept the previous session's vertex array formats and the
 * like, and its first draws drew what a fresh load's do not.
 */
void pgraph_reset_unsaved_state(PGRAPHState *pg)
{
    memset(&pg->beta, 0, sizeof(pg->beta));
    memset(pg->texture_matrix_enable, 0, sizeof(pg->texture_matrix_enable));
    memset(pg->light_infinite_half_vector, 0,
           sizeof(pg->light_infinite_half_vector));
    memset(pg->light_infinite_direction, 0,
           sizeof(pg->light_infinite_direction));
    memset(pg->light_local_position, 0, sizeof(pg->light_local_position));
    memset(pg->light_local_attenuation, 0,
           sizeof(pg->light_local_attenuation));
    memset(pg->specular_params, 0, sizeof(pg->specular_params));
    memset(pg->specular_params_back, 0, sizeof(pg->specular_params_back));
    /* pgraph_init's power-on specular curve (pf_1) */
    pg->specular_params[1] = pg->specular_params_back[1] = -0.494592f;
    pg->specular_params[2] = pg->specular_params_back[2] = 1.494592f;
    memset(pg->point_params, 0, sizeof(pg->point_params));
    for (int i = 0; i < NV2A_VERTEXSHADER_ATTRIBUTES; i++) {
        VertexAttribute *attr = &pg->vertex_attributes[i];
        float *inline_buffer = attr->inline_buffer;
        memset(attr, 0, sizeof(*attr));
        attr->inline_buffer = inline_buffer;
    }
    pg->compressed_attrs = 0;
    pg->uniform_attrs = 0;
    pg->swizzle_attrs = 0;
    pg->draw_arrays_min_start = 0;
    pg->draw_arrays_prevent_connect = false;
    pg->zpass_pixel_count_enable = false;
}

/*
 * A load replaced the registers and constants behind the renderer's back.
 * Its skip gates (shader and pipeline binds, uniform pulls) compare against
 * what the previous session bound, so mark everything changed.
 */
void pgraph_mark_all_state_dirty(PGRAPHState *pg)
{
    /* regs_ is indexed by byte offset, regs_dirty by word. */
    bitmap_fill(pg->regs_dirty, ARRAY_SIZE(pg->regs_) / sizeof(uint32_t));
    pg->program_data_dirty = true;
    pg->shader_uniform_inputs_dirty = true;
    memset(pg->vsh_constants_dirty, 1, sizeof(pg->vsh_constants_dirty));
    memset(pg->ltctxa_dirty, 1, sizeof(pg->ltctxa_dirty));
    memset(pg->ltctxb_dirty, 1, sizeof(pg->ltctxb_dirty));
    memset(pg->ltc1_dirty, 1, sizeof(pg->ltc1_dirty));
    for (int i = 0; i < NV2A_MAX_TEXTURES; i++) {
        pg->texture_dirty[i] = true;
    }
}

static CONFIG_DISPLAY_RENDERER get_default_renderer(void)
{
#ifdef CONFIG_VULKAN
#ifdef __APPLE__
    if (renderers[CONFIG_DISPLAY_RENDERER_VULKAN]) {
        return CONFIG_DISPLAY_RENDERER_VULKAN;
    }
#endif
#endif
#ifdef CONFIG_OPENGL
    if (renderers[CONFIG_DISPLAY_RENDERER_OPENGL]) {
        return CONFIG_DISPLAY_RENDERER_OPENGL;
    }
#endif
#if defined(CONFIG_VULKAN) && !defined(__APPLE__)
    if (renderers[CONFIG_DISPLAY_RENDERER_VULKAN]) {
        return CONFIG_DISPLAY_RENDERER_VULKAN;
    }
#endif
    fprintf(stderr, "Warning: No available renderer\n");
    return CONFIG_DISPLAY_RENDERER_NULL;
}

void nv2a_context_init(void)
{
    if (!renderers[g_config.display.renderer]) {
        g_config.display.renderer = get_default_renderer();
        fprintf(stderr,
                "Warning: Configured renderer unavailable. Switching to %s.\n",
                renderers[g_config.display.renderer]->name);
    }

    // FIXME: We need a mechanism for renderer to initialize new GL contexts
    //        on the main thread at run time. For now, just let them all create
    //        what they need.
    for (int i = 0; i < ARRAY_SIZE(renderers); i++) {
        const PGRAPHRenderer *r = renderers[i];
        if (!r) {
            continue;
        }
        /*
         * Under the Metal presentation backend, inactive renderers
         * never run in this process: live switches away from Vulkan
         * are deferred to the next launch (see pgraph_process_pending
         * and the restart notification in the settings UI), so their
         * hidden GL contexts (3 for the GL renderer) are dead weight.
         */
        if (xemu_present_is_metal() && r->type != g_config.display.renderer) {
            continue;
        }
        if (r->ops.early_context_init) {
            r->ops.early_context_init();
        }
    }
}

static bool attempt_renderer_init(PGRAPHState *pg)
{
    NV2AState *d = container_of(pg, NV2AState, pgraph);

    pg->renderer = renderers[g_config.display.renderer];
    if (!pg->renderer) {
        xemu_queue_error_message("Configured renderer not available");
        return false;
    }

    /*
     * Ensure the first shader bind on the new renderer runs the full
     * update_shader_uniforms path, not the skip-gate. The new
     * renderer has no prior uniform state cached.
     */
    pg->shader_uniform_inputs_dirty = true;

    Error *local_err = NULL;
    if (pg->renderer->ops.init) {
        pg->renderer->ops.init(d, &local_err);
    }
    if (local_err) {
        const char *msg = error_get_pretty(local_err);
        xemu_queue_error_message(msg);
        error_free(local_err);
        local_err = NULL;
        return false;
    }

    return true;
}

static void init_renderer(PGRAPHState *pg)
{
    CONFIG_DISPLAY_RENDERER configured = g_config.display.renderer;

    if (attempt_renderer_init(pg)) {
        return;  // Success
    }

    CONFIG_DISPLAY_RENDERER default_renderer = get_default_renderer();
    if (default_renderer != configured) {
        g_config.display.renderer = default_renderer;
        if (attempt_renderer_init(pg)) {
            g_autofree gchar *msg = g_strdup_printf(
                "Switched to default renderer: %s", pg->renderer->name);
            xemu_queue_notification(msg);
            return;
        }
    }

    /*
     * Last resort: any remaining registered renderer except NULL —
     * a silently black screen is worse than a clear failure. Covers
     * e.g. configured == default == VULKAN with a broken/missing
     * Vulkan loader: fall through to OPENGL instead of exiting.
     *
     * Skipped under the Metal presentation backend: the window type
     * is fixed at creation and the GL renderers' early contexts were
     * deliberately not created, so a live GL fallback could not
     * present — persist the change and relaunch instead (below).
     */
    if (!xemu_present_is_metal()) {
        for (int i = 0; i < CONFIG_DISPLAY_RENDERER__COUNT; i++) {
            if (!renderers[i] || i == CONFIG_DISPLAY_RENDERER_NULL ||
                i == configured || i == default_renderer) {
                continue;
            }
            g_config.display.renderer = i;
            if (attempt_renderer_init(pg)) {
                g_autofree gchar *msg = g_strdup_printf(
                    "Configured renderer unavailable; switched to: %s",
                    pg->renderer->name);
                xemu_queue_notification(msg);
                return;
            }
        }
    }

    /*
     * Nothing initialized. Persist a sane renderer choice for the
     * next launch before exiting: without this, a machine whose
     * Vulkan stack is broken would hard-fail on every start with no
     * recovery path short of hand-editing xemu.toml (most relevant
     * under the macOS Metal presentation backend, where a renderer
     * fallback needs a relaunch to take effect anyway).
     */
    g_config.display.renderer = CONFIG_DISPLAY_RENDERER_OPENGL;
    xemu_settings_save();

    fprintf(stderr,
            "Fatal error: cannot initialize any renderer. "
            "Renderer preference reset to OPENGL for next launch.\n");
    exit(1);
}

void pgraph_init_thread(NV2AState *d)
{
    init_renderer(&d->pgraph);
}

void pgraph_destroy(PGRAPHState *pg)
{
    NV2AState *d = container_of(pg, NV2AState, pgraph);

    pgraph_vsh_carryover_invalidate_cache(pg);

    if (pg->renderer->ops.finalize) {
       pg->renderer->ops.finalize(d);
    }

    qemu_mutex_destroy(&pg->lock);
}

int nv2a_get_framebuffer_surface(void)
{
    NV2AState *d = g_nv2a;
    PGRAPHState *pg = &d->pgraph;
    int s = 0;

    assert(!pg->framebuffer_in_use);
    while (true) {
        qatomic_set_mb(&pg->framebuffer_in_use, true);
        if (qatomic_read(&pg->renderer_switch_phase) ==
            PGRAPH_RENDERER_SWITCH_PHASE_IDLE) {
            break;
        }
        nv2a_release_framebuffer_surface();
        qemu_event_wait(&pg->renderer_switch_complete);
    }

    qemu_mutex_lock(&pg->renderer_lock);
    if (pg->renderer->ops.get_framebuffer_surface) {
        s = pg->renderer->ops.get_framebuffer_surface(d);
    }
    qemu_mutex_unlock(&pg->renderer_lock);

    if (!s) {
        nv2a_release_framebuffer_surface();
    }

    return s;
}

bool nv2a_get_present_frame(NV2APresentFrame *frame)
{
    NV2AState *d = g_nv2a;
    PGRAPHState *pg = &d->pgraph;
    bool ok = false;

    memset(frame, 0, sizeof(*frame));

    qemu_mutex_lock(&pg->renderer_lock);
    assert(!pg->framebuffer_in_use);
    pg->framebuffer_in_use = true;
    if (pg->renderer->ops.get_present_frame) {
        ok = pg->renderer->ops.get_present_frame(d, frame);
    }
    qemu_mutex_unlock(&pg->renderer_lock);

    return ok;
}

bool nv2a_get_present_frame_pushed(NV2APresentFrame *frame)
{
    NV2AState *d = g_nv2a;
    PGRAPHState *pg = &d->pgraph;
    bool ok = false;

    memset(frame, 0, sizeof(*frame));

    if (!pg->renderer->ops.get_present_frame_pushed) {
        return false;
    }

    qemu_mutex_lock(&pg->renderer_lock);
    assert(!pg->framebuffer_in_use);
    pg->framebuffer_in_use = true;
    ok = pg->renderer->ops.get_present_frame_pushed(d, frame);
    if (!ok) {
        /* Nothing consumed — release the handshake so the caller can
         * fall back to the pull path (which takes it again). */
        pg->framebuffer_in_use = false;
    }
    qemu_mutex_unlock(&pg->renderer_lock);

    return ok;
}

static int64_t push_publish_last_ns;

void nv2a_note_push_publish(void)
{
    qatomic_set(&push_publish_last_ns,
                qemu_clock_get_ns(QEMU_CLOCK_REALTIME));
}

/*
 * A pull waits for the PFIFO thread's loop top, so hitches and slow frames
 * stay on the ring: pull only while the PVIDEO overlay is on (the enabled
 * test of get_pvideo_state in vk/display.c; the vCPU writes those
 * registers under the BQL, and a stale read costs a frame at most). Never
 * while paused (the overlay can't change, and a savevm holds pfifo.lock)
 * or under icount (a pull while running renders nothing new, see
 * keep_flip_frames, and one while paused would split the command buffer
 * at a host-timed point).
 */
bool nv2a_push_present_stale(void)
{
    NV2AState *d = g_nv2a;
    int64_t last = qatomic_read(&push_publish_last_ns);

    if (last == 0 || icount_enabled() || !runstate_is_running() ||
        qemu_clock_get_ns(QEMU_CLOCK_REALTIME) - last <= 100 * SCALE_MS) {
        return false;
    }
    return (qatomic_read(&d->pvideo.regs[NV_PVIDEO_BUFFER]) &
            NV_PVIDEO_BUFFER_0_USE) &&
           qatomic_read(&d->pvideo.regs[NV_PVIDEO_SIZE_IN]) != 0xFFFFFFFF;
}

bool nv2a_get_present_frame_peek(NV2APresentFrame *frame)
{
    NV2AState *d = g_nv2a;
    PGRAPHState *pg = &d->pgraph;
    bool ok = false;

    memset(frame, 0, sizeof(*frame));

    if (!pg->renderer->ops.get_present_frame_peek) {
        return false;
    }

    qemu_mutex_lock(&pg->renderer_lock);
    assert(!pg->framebuffer_in_use);
    pg->framebuffer_in_use = true;
    ok = pg->renderer->ops.get_present_frame_peek(d, frame);
    if (!ok) {
        pg->framebuffer_in_use = false;
    }
    qemu_mutex_unlock(&pg->renderer_lock);

    return ok;
}

void nv2a_release_framebuffer_surface(void)
{
    NV2AState *d = g_nv2a;
    PGRAPHState *pg = &d->pgraph;

    qatomic_set_mb(&pg->framebuffer_in_use, false);
    if (qatomic_read(&pg->renderer_switch_phase) ==
        PGRAPH_RENDERER_SWITCH_PHASE_REQUESTED) {
        nv2a_pfifo_lock_ext(d);
        pfifo_kick(d);
        qemu_mutex_unlock(&d->pfifo.lock);
    }
}

float pgraph_valid_surface_scale(float scale)
{
    static const float below_1[] = { 0.25f, 0.5f, 0.75f, 1.0f };

    if (!isfinite(scale)) {
        return 1.0f;
    }
    if (scale >= NV2A_SURFACE_SCALE_MAX) {
        return NV2A_SURFACE_SCALE_MAX;
    }
    if (scale >= 1.0f) {
        float n = floorf(scale);
        return scale - n > 0.5f ? n + 1.0f : n;
    }
    float best = below_1[0];
    for (int i = 1; i < ARRAY_SIZE(below_1); i++) {
        if (fabsf(below_1[i] - scale) < fabsf(best - scale)) {
            best = below_1[i];
        }
    }
    return best;
}

void nv2a_set_surface_scale_factor(float scale)
{
    NV2AState *d = g_nv2a;

    scale = pgraph_valid_surface_scale(scale);

    bql_unlock();
    qemu_mutex_lock(&d->pgraph.renderer_lock);
    if (d->pgraph.renderer->ops.set_surface_scale_factor) {
        d->pgraph.renderer->ops.set_surface_scale_factor(d, scale);
    }
    qemu_mutex_unlock(&d->pgraph.renderer_lock);
    bql_lock();
}

float nv2a_get_surface_scale_factor(void)
{
    NV2AState *d = g_nv2a;
    float s = 1.0f;

    bql_unlock();
    qemu_mutex_lock(&d->pgraph.renderer_lock);
    if (d->pgraph.renderer->ops.get_surface_scale_factor) {
        s = d->pgraph.renderer->ops.get_surface_scale_factor(d);
    }
    qemu_mutex_unlock(&d->pgraph.renderer_lock);
    bql_lock();

    return s;
}

#define METHOD_ADDR(gclass, name) \
    gclass ## _ ## name
#define METHOD_ADDR_TO_INDEX(x) ((x)>>2)
#define METHOD_NAME_STR(gclass, name) \
    tostring(gclass ## _ ## name)
#define METHOD_FUNC_NAME(gclass, name) \
    pgraph_ ## gclass ## _ ## name ## _handler
#define METHOD_HANDLER_ARG_DECL \
    NV2AState *d, PGRAPHState *pg, \
    unsigned int subchannel, unsigned int method, \
    uint32_t parameter, uint32_t *parameters, \
    size_t num_words_available, size_t *num_words_consumed, bool inc
#define METHOD_HANDLER_ARGS \
    d, pg, subchannel, method, parameter, parameters, \
    num_words_available, num_words_consumed, inc
#define DEF_METHOD_PROTO(gclass, name) \
    static void METHOD_FUNC_NAME(gclass, name)(METHOD_HANDLER_ARG_DECL)

#define DEF_METHOD(gclass, name) \
    DEF_METHOD_PROTO(gclass, name);
#define DEF_METHOD_RANGE(gclass, name, range) \
    DEF_METHOD_PROTO(gclass, name);
#define DEF_METHOD_CASE_4_OFFSET(gclass, name, offset, stride) /* Drop */
#define DEF_METHOD_CASE_4(gclass, name, stride) \
    DEF_METHOD_PROTO(gclass, name);
#include "methods.h.inc"
#undef DEF_METHOD
#undef DEF_METHOD_RANGE
#undef DEF_METHOD_CASE_4_OFFSET
#undef DEF_METHOD_CASE_4

typedef void (*MethodFunc)(METHOD_HANDLER_ARG_DECL);
static const struct {
    uint32_t base;
    const char *name;
    MethodFunc handler;
} pgraph_kelvin_methods[0x800] = {
#define DEF_METHOD(gclass, name)                        \
    [METHOD_ADDR_TO_INDEX(METHOD_ADDR(gclass, name))] = \
    { \
        METHOD_ADDR(gclass, name), \
        METHOD_NAME_STR(gclass, name), \
        METHOD_FUNC_NAME(gclass, name), \
    },
#define DEF_METHOD_RANGE(gclass, name, range) \
    [METHOD_ADDR_TO_INDEX(METHOD_ADDR(gclass, name)) \
     ... METHOD_ADDR_TO_INDEX(METHOD_ADDR(gclass, name) + 4*range - 1)] = \
    { \
        METHOD_ADDR(gclass, name), \
        METHOD_NAME_STR(gclass, name), \
        METHOD_FUNC_NAME(gclass, name), \
    },
#define DEF_METHOD_CASE_4_OFFSET(gclass, name, offset, stride) \
    [METHOD_ADDR_TO_INDEX(METHOD_ADDR(gclass, name) + offset)] = \
    { \
        METHOD_ADDR(gclass, name), \
        METHOD_NAME_STR(gclass, name), \
        METHOD_FUNC_NAME(gclass, name), \
    }, \
    [METHOD_ADDR_TO_INDEX(METHOD_ADDR(gclass, name) + offset + stride)] = \
    { \
        METHOD_ADDR(gclass, name), \
        METHOD_NAME_STR(gclass, name), \
        METHOD_FUNC_NAME(gclass, name), \
    }, \
    [METHOD_ADDR_TO_INDEX(METHOD_ADDR(gclass, name) + offset + stride * 2)] = \
    { \
        METHOD_ADDR(gclass, name), \
        METHOD_NAME_STR(gclass, name), \
        METHOD_FUNC_NAME(gclass, name), \
    }, \
    [METHOD_ADDR_TO_INDEX(METHOD_ADDR(gclass, name) + offset + stride * 3)] = \
    { \
        METHOD_ADDR(gclass, name), \
        METHOD_NAME_STR(gclass, name), \
        METHOD_FUNC_NAME(gclass, name), \
    },
#define DEF_METHOD_CASE_4(gclass, name, stride) \
    DEF_METHOD_CASE_4_OFFSET(gclass, name, 0, stride)
#include "methods.h.inc"
#undef DEF_METHOD
#undef DEF_METHOD_RANGE
#undef DEF_METHOD_CASE_4_OFFSET
#undef DEF_METHOD_CASE_4
};

#define METHOD_RANGE_END_NAME(gclass, name) \
    pgraph_ ## gclass ## _ ## name ## __END
#define DEF_METHOD(gclass, name) \
    static const size_t METHOD_RANGE_END_NAME(gclass, name) = \
        METHOD_ADDR(gclass, name) + 4;
#define DEF_METHOD_RANGE(gclass, name, range) \
    static const size_t METHOD_RANGE_END_NAME(gclass, name) = \
        METHOD_ADDR(gclass, name) + 4*range;
#define DEF_METHOD_CASE_4_OFFSET(gclass, name, offset, stride) /* drop */
#define DEF_METHOD_CASE_4(gclass, name, stride) \
    static const size_t METHOD_RANGE_END_NAME(gclass, name) = \
        METHOD_ADDR(gclass, name) + 4*stride;
#include "methods.h.inc"
#undef DEF_METHOD
#undef DEF_METHOD_RANGE
#undef DEF_METHOD_CASE_4_OFFSET
#undef DEF_METHOD_CASE_4

/*
 * Leaf kelvin methods, which the threaded pusher runs back to back holding
 * pfifo.lock as well as pgraph.lock (pfifo.c, pfifo_threaded_command). A
 * leaf handler, with everything it calls, touches only PGRAPH state, the
 * vertex and inline buffers, and RAMIN and guest RAM by pointer: it takes
 * no lock (the BQL included), event or cond, calls no renderer op, never
 * kicks PFIFO, writes no pfifo register or waiting_for_* flag, and never
 * waits. A BQL taker there deadlocks against the vCPU, which takes
 * pfifo.lock under the BQL; a renderer finish would hold the vCPU's PFIFO
 * accesses for its whole wait. Matched by handler pointer, so a handler
 * that is new or renamed after an upstream merge runs per word until
 * scripts/nv2a-leaf-audit.py has checked it and it is listed here.
 */
#define LEAF(name) METHOD_FUNC_NAME(NV097, name),
static const MethodFunc pgraph_leaf_always[] = {
    LEAF(FLIP_INCREMENT_WRITE) LEAF(INLINE_ARRAY) LEAF(SET_ALPHA_FUNC)
    LEAF(SET_ALPHA_REF) LEAF(SET_ALPHA_TEST_ENABLE)
    LEAF(SET_ANTI_ALIASING_CONTROL) LEAF(SET_BACK_LIGHT_AMBIENT_COLOR)
    LEAF(SET_BACK_MATERIAL_ALPHA) LEAF(SET_BACK_MATERIAL_EMISSION)
    LEAF(SET_BACK_POLYGON_MODE) LEAF(SET_BACK_SCENE_AMBIENT_COLOR)
    LEAF(SET_BLEND_COLOR) LEAF(SET_BLEND_ENABLE)
    LEAF(SET_BLEND_EQUATION) LEAF(SET_BLEND_FUNC_DFACTOR)
    LEAF(SET_BLEND_FUNC_SFACTOR) LEAF(SET_CLEAR_RECT_HORIZONTAL)
    LEAF(SET_CLEAR_RECT_VERTICAL) LEAF(SET_CLIP_MAX) LEAF(SET_CLIP_MIN)
    LEAF(SET_COLOR_CLEAR_VALUE) LEAF(SET_COLOR_KEY_COLOR) LEAF(SET_COLOR_MASK)
    LEAF(SET_COLOR_MATERIAL) LEAF(SET_COMBINER_ALPHA_ICW)
    LEAF(SET_COMBINER_ALPHA_OCW) LEAF(SET_COMBINER_COLOR_ICW)
    LEAF(SET_COMBINER_COLOR_OCW) LEAF(SET_COMBINER_CONTROL)
    LEAF(SET_COMBINER_FACTOR0) LEAF(SET_COMBINER_FACTOR1)
    LEAF(SET_COMBINER_SPECULAR_FOG_CW0) LEAF(SET_COMBINER_SPECULAR_FOG_CW1)
    LEAF(SET_COMPOSITE_MATRIX) LEAF(SET_CULL_FACE) LEAF(SET_CULL_FACE_ENABLE)
    LEAF(SET_DEPTH_FUNC) LEAF(SET_DEPTH_MASK) LEAF(SET_DEPTH_TEST_ENABLE)
    LEAF(SET_DITHER_ENABLE) LEAF(SET_DOT_RGBMAPPING) LEAF(SET_EYE_DIRECTION)
    LEAF(SET_EYE_POSITION) LEAF(SET_EYE_VECTOR) LEAF(SET_FLIP_MODULO)
    LEAF(SET_FLIP_READ) LEAF(SET_FLIP_WRITE) LEAF(SET_FOG_COLOR)
    LEAF(SET_FOG_ENABLE) LEAF(SET_FOG_GEN_MODE) LEAF(SET_FOG_MODE)
    LEAF(SET_FOG_PARAMS) LEAF(SET_FOG_PLANE) LEAF(SET_FRONT_FACE)
    LEAF(SET_FRONT_POLYGON_MODE) LEAF(SET_INVERSE_MODEL_VIEW_MATRIX)
    LEAF(SET_LIGHTING_ENABLE) LEAF(SET_LIGHT_AMBIENT_COLOR)
    LEAF(SET_LIGHT_CONTROL) LEAF(SET_LIGHT_ENABLE_MASK)
    LEAF(SET_LIGHT_TWO_SIDE_ENABLE)
    LEAF(SET_LINE_SMOOTH_ENABLE) LEAF(SET_LOGIC_OP) LEAF(SET_LOGIC_OP_ENABLE)
    LEAF(SET_MATERIAL_ALPHA) LEAF(SET_MATERIAL_EMISSION)
    LEAF(SET_MODEL_VIEW_MATRIX) LEAF(SET_NORMALIZATION_ENABLE)
    LEAF(SET_POINT_PARAMS) LEAF(SET_POINT_PARAMS_ENABLE) LEAF(SET_POINT_SIZE)
    LEAF(SET_POINT_SMOOTH_ENABLE) LEAF(SET_POLYGON_OFFSET_BIAS)
    LEAF(SET_POLYGON_OFFSET_SCALE_FACTOR) LEAF(SET_POLY_OFFSET_FILL_ENABLE)
    LEAF(SET_POLY_OFFSET_LINE_ENABLE) LEAF(SET_POLY_OFFSET_POINT_ENABLE)
    LEAF(SET_POLY_SMOOTH_ENABLE) LEAF(SET_PROJECTION_MATRIX)
    LEAF(SET_PROVOKING_VERTEX) LEAF(SET_SCENE_AMBIENT_COLOR)
    LEAF(SET_SEMAPHORE_OFFSET) LEAF(SET_SHADER_CLIP_PLANE_MODE)
    LEAF(SET_SHADER_OTHER_STAGE_INPUT) LEAF(SET_SHADER_STAGE_PROGRAM)
    LEAF(SET_SHADE_MODE) LEAF(SET_SHADOW_DEPTH_FUNC)
    LEAF(SET_SHADOW_ZSLOPE_THRESHOLD) LEAF(SET_SKIN_MODE)
    LEAF(SET_SPECULAR_ENABLE) LEAF(SET_SPECULAR_FOG_FACTOR)
    LEAF(SET_SPECULAR_PARAMS) LEAF(SET_SPECULAR_PARAMS_BACK)
    LEAF(SET_STENCIL_FUNC) LEAF(SET_STENCIL_FUNC_MASK)
    LEAF(SET_STENCIL_FUNC_REF) LEAF(SET_STENCIL_MASK) LEAF(SET_STENCIL_OP_FAIL)
    LEAF(SET_STENCIL_OP_ZFAIL) LEAF(SET_STENCIL_OP_ZPASS)
    LEAF(SET_STENCIL_TEST_ENABLE) LEAF(SET_TEXGEN_PLANE_S) LEAF(SET_TEXGEN_Q)
    LEAF(SET_TEXGEN_R) LEAF(SET_TEXGEN_S) LEAF(SET_TEXGEN_T)
    LEAF(SET_TEXGEN_VIEW_MODEL) LEAF(SET_TEXTURE_ADDRESS)
    LEAF(SET_TEXTURE_BORDER_COLOR) LEAF(SET_TEXTURE_CONTROL0)
    LEAF(SET_TEXTURE_CONTROL1) LEAF(SET_TEXTURE_FILTER)
    LEAF(SET_TEXTURE_FORMAT) LEAF(SET_TEXTURE_IMAGE_RECT)
    LEAF(SET_TEXTURE_MATRIX) LEAF(SET_TEXTURE_MATRIX_ENABLE)
    LEAF(SET_TEXTURE_OFFSET) LEAF(SET_TEXTURE_PALETTE)
    LEAF(SET_TEXTURE_SET_BUMP_ENV_MAT) LEAF(SET_TEXTURE_SET_BUMP_ENV_OFFSET)
    LEAF(SET_TEXTURE_SET_BUMP_ENV_SCALE) LEAF(SET_TRANSFORM_CONSTANT)
    LEAF(SET_TRANSFORM_CONSTANT_LOAD) LEAF(SET_TRANSFORM_DATA)
    LEAF(SET_TRANSFORM_EXECUTION_MODE) LEAF(SET_TRANSFORM_PROGRAM)
    LEAF(SET_TRANSFORM_PROGRAM_CXT_WRITE_EN) LEAF(SET_TRANSFORM_PROGRAM_LOAD)
    LEAF(SET_TRANSFORM_PROGRAM_START) LEAF(SET_VERTEX_DATA_ARRAY_FORMAT)
    LEAF(SET_VERTEX_DATA_ARRAY_OFFSET) LEAF(SET_VIEWPORT_OFFSET)
    LEAF(SET_VIEWPORT_SCALE) LEAF(SET_WINDOW_CLIP_HORIZONTAL)
    LEAF(SET_WINDOW_CLIP_TYPE) LEAF(SET_WINDOW_CLIP_VERTICAL)
    LEAF(SET_ZMIN_MAX_CONTROL) LEAF(SET_ZPASS_PIXEL_COUNT_ENABLE)
    LEAF(SET_ZSTENCIL_CLEAR_VALUE)
};
/* pgraph_allocate_inline_buffer_vertices backfills every buffered vertex */
static const MethodFunc pgraph_leaf_short_inline[] = {
    LEAF(SET_DIFFUSE_COLOR3F) LEAF(SET_DIFFUSE_COLOR4F)
    LEAF(SET_DIFFUSE_COLOR4UB) LEAF(SET_FOG_COORD) LEAF(SET_NORMAL3F)
    LEAF(SET_NORMAL3S) LEAF(SET_SPECULAR_COLOR3F) LEAF(SET_SPECULAR_COLOR4F)
    LEAF(SET_SPECULAR_COLOR4UB) LEAF(SET_TEXCOORD0_2F) LEAF(SET_TEXCOORD0_2S)
    LEAF(SET_TEXCOORD0_4F) LEAF(SET_TEXCOORD0_4S) LEAF(SET_TEXCOORD1_2F)
    LEAF(SET_TEXCOORD1_2S) LEAF(SET_TEXCOORD1_4F) LEAF(SET_TEXCOORD1_4S)
    LEAF(SET_TEXCOORD2_2F) LEAF(SET_TEXCOORD2_2S) LEAF(SET_TEXCOORD2_4F)
    LEAF(SET_TEXCOORD2_4S) LEAF(SET_TEXCOORD3_2F) LEAF(SET_TEXCOORD3_2S)
    LEAF(SET_TEXCOORD3_4F) LEAF(SET_TEXCOORD3_4S) LEAF(SET_VERTEX3F)
    LEAF(SET_VERTEX4F) LEAF(SET_VERTEX_DATA2F_M) LEAF(SET_VERTEX_DATA2S)
    LEAF(SET_VERTEX_DATA4F_M) LEAF(SET_VERTEX_DATA4S_M)
    LEAF(SET_VERTEX_DATA4UB) LEAF(SET_WEIGHT1F) LEAF(SET_WEIGHT2F)
    LEAF(SET_WEIGHT3F) LEAF(SET_WEIGHT4F)
};
#undef LEAF

uint8_t pgraph_kelvin_leaf[ARRAY_SIZE(pgraph_kelvin_methods)];

static void pgraph_kelvin_leaf_init(void)
{
    for (size_t i = 0; i < ARRAY_SIZE(pgraph_kelvin_methods); i++) {
        MethodFunc h = pgraph_kelvin_methods[i].handler;
        uint8_t kind = h ? PGRAPH_LEAF_NO : PGRAPH_LEAF_ALWAYS;
        for (size_t j = 0; h && j < ARRAY_SIZE(pgraph_leaf_always); j++) {
            if (h == pgraph_leaf_always[j]) {
                kind = PGRAPH_LEAF_ALWAYS;
            }
        }
        for (size_t j = 0; h && j < ARRAY_SIZE(pgraph_leaf_short_inline); j++) {
            if (h == pgraph_leaf_short_inline[j]) {
                kind = PGRAPH_LEAF_SHORT_INLINE;
            }
        }
        /* pgraph_expand_draw_arrays draws what earlier squashes queued */
        if (h == METHOD_FUNC_NAME(NV097, ARRAY_ELEMENT16) ||
            h == METHOD_FUNC_NAME(NV097, ARRAY_ELEMENT32)) {
            kind = PGRAPH_LEAF_ONE_DRAW_ARRAY;
        }
        /* The squash's nv2a_gc_end hashes the bound textures */
        if (h == METHOD_FUNC_NAME(NV097, DRAW_ARRAYS)) {
            kind = PGRAPH_LEAF_NO_GC;
        }
        pgraph_kelvin_leaf[i] = kind;
    }
}

static void pgraph_method_log(unsigned int subchannel,
                              unsigned int graphics_class,
                              unsigned int method, uint32_t parameter)
{
    const char *method_name = "?";
    static unsigned int last = 0;
    static unsigned int count = 0;

    /* Runs for every method word: free when the build traces nothing. */
    if (!trace_event_get_state_backends(TRACE_NV2A_PGRAPH_METHOD) &&
        !trace_event_get_state_backends(TRACE_NV2A_PGRAPH_METHOD_ABBREV)) {
        return;
    }

    if (last == NV097_ARRAY_ELEMENT16 && method != last) {
        method_name = "NV097_ARRAY_ELEMENT16";
        trace_nv2a_pgraph_method_abbrev(subchannel, graphics_class, last,
                                        method_name, count);
    }

    if (method != NV097_ARRAY_ELEMENT16) {
        uint32_t base = method;
        switch (graphics_class) {
        case NV_KELVIN_PRIMITIVE: {
            int idx = METHOD_ADDR_TO_INDEX(method);
            if (idx < ARRAY_SIZE(pgraph_kelvin_methods) &&
                pgraph_kelvin_methods[idx].handler) {
                method_name = pgraph_kelvin_methods[idx].name;
                base = pgraph_kelvin_methods[idx].base;
            }
            break;
        }
        default:
            break;
        }

        uint32_t offset = method - base;
        trace_nv2a_pgraph_method(subchannel, graphics_class, method,
                                 method_name, offset, parameter);
    }

    if (method == last) {
        count++;
    } else {
        count = 0;
    }
    last = method;
}

static void pgraph_method_inc(MethodFunc handler, uint32_t end,
                              METHOD_HANDLER_ARG_DECL)
{
    if (!inc) {
        handler(METHOD_HANDLER_ARGS);
        return;
    }
    size_t count = MIN(num_words_available, (end - method) / 4);
    for (size_t i = 0; i < count; i++) {
        parameter = ldl_le_p(parameters + i);
        if (i) {
            pgraph_method_log(subchannel, NV_KELVIN_PRIMITIVE, method,
                              parameter);
        }
        handler(METHOD_HANDLER_ARGS);
        method += 4;
    }
    *num_words_consumed = count;
}

static void pgraph_method_non_inc(MethodFunc handler, METHOD_HANDLER_ARG_DECL)
{
    if (inc) {
        handler(METHOD_HANDLER_ARGS);
        return;
    }

    for (size_t i = 0; i < num_words_available; i++) {
        parameter = ldl_le_p(parameters + i);
        if (i) {
            pgraph_method_log(subchannel, NV_KELVIN_PRIMITIVE, method,
                              parameter);
        }
        handler(METHOD_HANDLER_ARGS);
    }
    *num_words_consumed = num_words_available;
}

#define METHOD_FUNC_NAME_INT(gclass, name) METHOD_FUNC_NAME(gclass, name##_int)
#define DEF_METHOD_INT(gclass, name) DEF_METHOD(gclass, name##_int)
#define DEF_METHOD(gclass, name) DEF_METHOD_PROTO(gclass, name)

#define DEF_METHOD_INC(gclass, name)                           \
    DEF_METHOD_INT(gclass, name);                              \
    DEF_METHOD(gclass, name)                                   \
    {                                                          \
        pgraph_method_inc(METHOD_FUNC_NAME_INT(gclass, name),  \
                          METHOD_RANGE_END_NAME(gclass, name), \
                          METHOD_HANDLER_ARGS);                \
    }                                                          \
    DEF_METHOD_INT(gclass, name)

#define DEF_METHOD_NON_INC(gclass, name)                          \
    DEF_METHOD_INT(gclass, name);                                 \
    DEF_METHOD(gclass, name)                                      \
    {                                                             \
        pgraph_method_non_inc(METHOD_FUNC_NAME_INT(gclass, name), \
                              METHOD_HANDLER_ARGS);               \
    }                                                             \
    DEF_METHOD_INT(gclass, name)

/*
 * The per-method preamble: the CTX_CACHE -> CTX_SWITCH copy for the
 * subchannel, then the graphics class it selects.
 */
static inline QEMU_ALWAYS_INLINE uint32_t
pgraph_method_class(NV2AState *d, unsigned int subchannel, unsigned int method,
                    uint32_t parameter)
{
    PGRAPHState *pg = &d->pgraph;

    bool channel_valid =
        PG_GET_MASK(NV_PGRAPH_CTX_CONTROL, NV_PGRAPH_CTX_CONTROL_CHID);
    assert(channel_valid);

    assert(subchannel < 8);

    if (method == NV_SET_OBJECT) {
        assert(parameter < memory_region_size(&d->ramin));
        uint8_t *obj_ptr = d->ramin_ptr + parameter;

        uint32_t ctx_1 = ldl_le_p((uint32_t*)obj_ptr);
        uint32_t ctx_2 = ldl_le_p((uint32_t*)(obj_ptr+4));
        uint32_t ctx_3 = ldl_le_p((uint32_t*)(obj_ptr+8));
        uint32_t ctx_4 = ldl_le_p((uint32_t*)(obj_ptr+12));
        uint32_t ctx_5 = parameter;

        pgraph_reg_w(pg, NV_PGRAPH_CTX_CACHE1 + subchannel * 4, ctx_1);
        pgraph_reg_w(pg, NV_PGRAPH_CTX_CACHE2 + subchannel * 4, ctx_2);
        pgraph_reg_w(pg, NV_PGRAPH_CTX_CACHE3 + subchannel * 4, ctx_3);
        pgraph_reg_w(pg, NV_PGRAPH_CTX_CACHE4 + subchannel * 4, ctx_4);
        pgraph_reg_w(pg, NV_PGRAPH_CTX_CACHE5 + subchannel * 4, ctx_5);
    }

    /*
     * The inline pusher skips a copy that would change nothing: the same
     * subchannel's CACHE values, already in SWITCH (pg->ctx_switch_subch).
     */
    if (method == NV_SET_OBJECT || (int)subchannel != pg->ctx_switch_subch) {
        // is this right?
        pgraph_reg_w(pg, NV_PGRAPH_CTX_SWITCH1,
                     pgraph_reg_r(pg, NV_PGRAPH_CTX_CACHE1 + subchannel * 4));
        pgraph_reg_w(pg, NV_PGRAPH_CTX_SWITCH2,
                     pgraph_reg_r(pg, NV_PGRAPH_CTX_CACHE2 + subchannel * 4));
        pgraph_reg_w(pg, NV_PGRAPH_CTX_SWITCH3,
                     pgraph_reg_r(pg, NV_PGRAPH_CTX_CACHE3 + subchannel * 4));
        pgraph_reg_w(pg, NV_PGRAPH_CTX_SWITCH4,
                     pgraph_reg_r(pg, NV_PGRAPH_CTX_CACHE4 + subchannel * 4));
        pgraph_reg_w(pg, NV_PGRAPH_CTX_SWITCH5,
                     pgraph_reg_r(pg, NV_PGRAPH_CTX_CACHE5 + subchannel * 4));
        pg->ctx_switch_subch = d->pfifo.inline_locked ? (int)subchannel : -1;
    }

    uint32_t graphics_class = PG_GET_MASK(NV_PGRAPH_CTX_SWITCH1,
                                       NV_PGRAPH_CTX_SWITCH1_GRCLASS);

    if (subchannel != 0) {
        // catches context switching issues on xbox d3d
        assert(graphics_class != 0x97);
    }

    return graphics_class;
}

/*
 * One kelvin handler call for the word at parameters[0]: a batch of words
 * for DEF_METHOD_INC/_NON_INC handlers, plus the BEGIN,DRAW_ARRAYS,END
 * squash. Returns the words consumed.
 */
static inline QEMU_ALWAYS_INLINE size_t
pgraph_kelvin_method(NV2AState *d, unsigned int subchannel,
                     unsigned int method, uint32_t parameter,
                     uint32_t *parameters, size_t num_words_available,
                     size_t max_lookahead_words, bool inc)
{
    PGRAPHState *pg = &d->pgraph;
    MethodFunc handler =
        pgraph_kelvin_methods[METHOD_ADDR_TO_INDEX(method)].handler;
    if (handler == NULL) {
        trace_nv2a_pgraph_method_unhandled(subchannel, NV_KELVIN_PRIMITIVE,
                                           method, parameter);
        return 1;
    }
    size_t num_words_consumed = 1;
    handler(d, pg, subchannel, method, parameter, parameters,
            num_words_available, &num_words_consumed, inc);

    /* Squash repeated BEGIN,DRAW_ARRAYS,END */
    #define LAM(i, mthd) ((parameters[i*2+1] & 0x31fff) == (mthd))
    #define LAP(i, prm) (parameters[i*2+2] == (prm))
    #define LAMP(i, mthd, prm) (LAM(i, mthd) && LAP(i, prm))

    if (method == NV097_DRAW_ARRAYS && (max_lookahead_words >= 7) &&
        pg->inline_elements_length == 0 &&
        pg->draw_arrays_length <
            (ARRAY_SIZE(pg->draw_arrays_start) - 1) &&
        LAMP(0, NV097_SET_BEGIN_END, NV097_SET_BEGIN_END_OP_END) &&
        LAMP(1, NV097_SET_BEGIN_END, pg->primitive_mode) &&
        LAM(2, NV097_DRAW_ARRAYS)) {
        num_words_consumed += 4;
        pg->draw_arrays_prevent_connect = true;
        if (unlikely(pg->gc_on)) {
            /* The squashed END and BEGIN: a pair ends, the next begins. */
            nv2a_gc_end(pg);
            nv2a_gc_begin(pg);
        }
    }

    #undef LAM
    #undef LAP
    #undef LAMP

    return num_words_consumed;
}

/*
 * The deterministic inline pusher's fused command loop (pfifo.c), once per
 * command: the preamble pgraph_method runs per word. The subchannel stays
 * the same for the whole command, and only NV_SET_OBJECT (method 0, which
 * the loop leaves to pgraph_method) writes CTX_CACHE/CTX_SWITCH.
 */
#ifdef __clang__
QEMU_ALWAYS_INLINE
#endif
uint32_t pgraph_inline_command_class(NV2AState *d, unsigned int subchannel,
                                     unsigned int method)
{
    return pgraph_method_class(d, subchannel, method, 0);
}

/* ... and per handler call: pgraph_method's kelvin case. */
#ifdef __clang__
QEMU_ALWAYS_INLINE
#endif
size_t pgraph_inline_kelvin_method(NV2AState *d, unsigned int subchannel,
                                   unsigned int method, uint32_t parameter,
                                   uint32_t *parameters,
                                   size_t num_words_available,
                                   size_t max_lookahead_words, bool inc)
{
    pgraph_method_log(subchannel, NV_KELVIN_PRIMITIVE, method, parameter);
    return pgraph_kelvin_method(d, subchannel, method, parameter, parameters,
                                num_words_available, max_lookahead_words,
                                inc);
}

/* ... for the threaded pusher's leaf run: 0 when the call is no leaf. */
size_t pgraph_leaf_kelvin_method(NV2AState *d, unsigned int subchannel,
                                 unsigned int method, uint32_t parameter,
                                 uint32_t *parameters,
                                 size_t num_words_available,
                                 size_t max_lookahead_words, bool inc)
{
    PGRAPHState *pg = &d->pgraph;

    switch (pgraph_kelvin_leaf[METHOD_ADDR_TO_INDEX(method)]) {
    case PGRAPH_LEAF_ALWAYS:
        break;
    case PGRAPH_LEAF_ONE_DRAW_ARRAY:
        if (pg->draw_arrays_length > 1) {
            return 0;
        }
        break;
    case PGRAPH_LEAF_SHORT_INLINE:
        if (pg->inline_buffer_length > PGRAPH_LEAF_INLINE_MAX) {
            return 0;
        }
        break;
    case PGRAPH_LEAF_NO_GC:
        if (pg->gc_on) {
            return 0;
        }
        break;
    default:
        return 0;
    }
    return pgraph_inline_kelvin_method(d, subchannel, method, parameter,
                                       parameters, num_words_available,
                                       max_lookahead_words, inc);
}

/*
 * The pusher's per-method call (pfifo.c): inline it there under clang LTO.
 * Only the PGO profile used to, so a stale one brought the call back.
 */
#ifdef __clang__
QEMU_ALWAYS_INLINE
#endif
int pgraph_method(NV2AState *d, unsigned int subchannel,
                   unsigned int method, uint32_t parameter,
                   uint32_t *parameters, size_t num_words_available,
                   size_t max_lookahead_words, bool inc)
{
    int num_processed = 1;

    PGRAPHState *pg = &d->pgraph;

    ContextSurfaces2DState *context_surfaces_2d = &pg->context_surfaces_2d;
    ImageBlitState *image_blit = &pg->image_blit;
    BetaState *beta = &pg->beta;

    uint32_t graphics_class =
        pgraph_method_class(d, subchannel, method, parameter);

    pgraph_method_log(subchannel, graphics_class, method, parameter);

    /* ugly switch for now */
    switch (graphics_class) {
    case NV_BETA: {
        switch (method) {
        case NV012_SET_OBJECT:
            beta->object_instance = parameter;
            break;
        case NV012_SET_BETA:
            if (parameter & 0x80000000) {
                beta->beta = 0;
            } else {
                // The parameter is a signed fixed-point number with a sign bit
                // and 31 fractional bits. Note that negative values are clamped
                // to 0, and only 8 fractional bits are actually implemented in
                // hardware.
                beta->beta = parameter & 0x7f800000;
            }
            break;
        default:
            goto unhandled;
        }
        break;
    }
    case NV_CONTEXT_PATTERN: {
        switch (method) {
        case NV044_SET_MONOCHROME_COLOR0:
            pgraph_reg_w(pg, NV_PGRAPH_PATT_COLOR0, parameter);
            break;
        default:
            goto unhandled;
        }
        break;
    }
    case NV_CONTEXT_SURFACES_2D: {
        switch (method) {
        case NV062_SET_OBJECT:
            context_surfaces_2d->object_instance = parameter;
            break;
        case NV062_SET_CONTEXT_DMA_IMAGE_SOURCE:
            context_surfaces_2d->dma_image_source = parameter;
            break;
        case NV062_SET_CONTEXT_DMA_IMAGE_DESTIN:
            context_surfaces_2d->dma_image_dest = parameter;
            break;
        case NV062_SET_COLOR_FORMAT:
            context_surfaces_2d->color_format = parameter;
            break;
        case NV062_SET_PITCH:
            context_surfaces_2d->source_pitch = parameter & 0xFFFF;
            context_surfaces_2d->dest_pitch = parameter >> 16;
            break;
        case NV062_SET_OFFSET_SOURCE:
            context_surfaces_2d->source_offset =
                parameter & nv2a_dma_addr_mask(d);
            break;
        case NV062_SET_OFFSET_DESTIN:
            context_surfaces_2d->dest_offset =
                parameter & nv2a_dma_addr_mask(d);
            break;
        default:
            goto unhandled;
        }
        break;
    }
    case NV_IMAGE_BLIT: {
        switch (method) {
        case NV09F_SET_OBJECT:
            image_blit->object_instance = parameter;
            break;
        case NV09F_SET_CONTEXT_SURFACES:
            image_blit->context_surfaces = parameter;
            break;
        case NV09F_SET_OPERATION:
            image_blit->operation = parameter;
            break;
        case NV09F_CONTROL_POINT_IN:
            image_blit->in_x = parameter & 0xFFFF;
            image_blit->in_y = parameter >> 16;
            break;
        case NV09F_CONTROL_POINT_OUT:
            image_blit->out_x = parameter & 0xFFFF;
            image_blit->out_y = parameter >> 16;
            break;
        case NV09F_SIZE:
            image_blit->width = parameter & 0xFFFF;
            image_blit->height = parameter >> 16;

            if (image_blit->width && image_blit->height) {
                if (unlikely(pg->gc_on)) {
                    nv2a_gc_blit(pg);
                }
                d->pgraph.renderer->ops.image_blit(d);
            }
            break;
        default:
            goto unhandled;
        }
        break;
    }
    case NV_KELVIN_PRIMITIVE:
        num_processed = pgraph_kelvin_method(d, subchannel, method, parameter,
                                             parameters, num_words_available,
                                             max_lookahead_words, inc);
        break;
    default:
        goto unhandled;
    }

    return num_processed;

unhandled:
    trace_nv2a_pgraph_method_unhandled(subchannel, graphics_class,
                                           method, parameter);
    return num_processed;
}

DEF_METHOD(NV097, SET_OBJECT)
{
    pg->kelvin.object_instance = parameter;
}

DEF_METHOD(NV097, NO_OPERATION)
{
    /* The bios uses nop as a software method call -
     * it seems to expect a notify interrupt if the parameter isn't 0.
     * According to a nouveau guy it should still be a nop regardless
     * of the parameter. It's possible a debug register enables this,
     * but nothing obvious sticks out. Weird.
     */
    if (parameter == 0) {
        return;
    }

    unsigned channel_id =
        PG_GET_MASK(NV_PGRAPH_CTX_USER, NV_PGRAPH_CTX_USER_CHID);

    assert(!(qatomic_read(&pg->pending_interrupts) & NV_PGRAPH_INTR_ERROR));

    PG_SET_MASK(NV_PGRAPH_TRAPPED_ADDR, NV_PGRAPH_TRAPPED_ADDR_CHID,
             channel_id);
    PG_SET_MASK(NV_PGRAPH_TRAPPED_ADDR, NV_PGRAPH_TRAPPED_ADDR_SUBCH,
             subchannel);
    PG_SET_MASK(NV_PGRAPH_TRAPPED_ADDR, NV_PGRAPH_TRAPPED_ADDR_MTHD,
             method);
    pgraph_reg_w(pg, NV_PGRAPH_TRAPPED_DATA_LOW, parameter);
    pgraph_reg_w(pg, NV_PGRAPH_NSOURCE,
                 NV_PGRAPH_NSOURCE_NOTIFICATION); /* TODO: check this */
    /* Atomic RMW: nv2a_update_irq reads this field lock-free. */
    qatomic_or(&pg->pending_interrupts, NV_PGRAPH_INTR_ERROR);
    qatomic_set(&pg->waiting_for_nop, true);

    qemu_mutex_unlock(&pg->lock);
    bool had_bql = pgraph_inline_bql_lock(d);
    nv2a_update_irq(d);
    pgraph_inline_bql_unlock(d, had_bql);
    qemu_mutex_lock(&pg->lock);
}

DEF_METHOD(NV097, WAIT_FOR_IDLE)
{
    d->pgraph.renderer->ops.surface_update(d, false, true, true);
}

DEF_METHOD(NV097, SET_FLIP_READ)
{
    PG_SET_MASK(NV_PGRAPH_SURFACE, NV_PGRAPH_SURFACE_READ_3D,
             parameter);
}

DEF_METHOD(NV097, SET_FLIP_WRITE)
{
    PG_SET_MASK(NV_PGRAPH_SURFACE, NV_PGRAPH_SURFACE_WRITE_3D,
             parameter);
}

DEF_METHOD(NV097, SET_FLIP_MODULO)
{
    PG_SET_MASK(NV_PGRAPH_SURFACE, NV_PGRAPH_SURFACE_MODULO_3D,
             parameter);
}

DEF_METHOD(NV097, FLIP_INCREMENT_WRITE)
{
    uint32_t old =
        PG_GET_MASK(NV_PGRAPH_SURFACE, NV_PGRAPH_SURFACE_WRITE_3D);

    PG_SET_MASK(NV_PGRAPH_SURFACE,
             NV_PGRAPH_SURFACE_WRITE_3D,
             (PG_GET_MASK(NV_PGRAPH_SURFACE,
                      NV_PGRAPH_SURFACE_WRITE_3D)+1)
                % PG_GET_MASK(NV_PGRAPH_SURFACE,
                           NV_PGRAPH_SURFACE_MODULO_3D) );

    uint32_t new =
        PG_GET_MASK(NV_PGRAPH_SURFACE, NV_PGRAPH_SURFACE_WRITE_3D);

    trace_nv2a_pgraph_flip_increment_write(old, new);
    pg->frame_time++;
}

DEF_METHOD(NV097, FLIP_STALL)
{
    if (unlikely(pg->gc_on)) {
        nv2a_gc_flip(pg);
    }
    trace_nv2a_pgraph_flip_stall();
    d->pgraph.renderer->ops.surface_update(d, false, true, true);
    d->pgraph.renderer->ops.flip_stall(d);
    xemu_events_frame_end();   /* dates pictures (query-xemu-display) */
    nv2a_profile_flip_stall();
    nsprof_flip_wait_begin();
    /* Release: the DMA_PUT doorbell reads WRITE_3D after this. */
    qatomic_store_release(&pg->waiting_for_flip, true);
}

// TODO: these should be loading the dma objects from ramin here?

DEF_METHOD(NV097, SET_CONTEXT_DMA_NOTIFIES)
{
    pg->dma_notifies = parameter;
}

DEF_METHOD(NV097, SET_CONTEXT_DMA_A)
{
    pg->dma_a = parameter;
}

DEF_METHOD(NV097, SET_CONTEXT_DMA_B)
{
    pg->dma_b = parameter;
}

DEF_METHOD(NV097, SET_CONTEXT_DMA_STATE)
{
    pg->dma_state = parameter;
}

DEF_METHOD(NV097, SET_CONTEXT_DMA_COLOR)
{
    /* try to get any straggling draws in before the surface's changed :/ */
    d->pgraph.renderer->ops.surface_update(d, false, true, true);

    pg->dma_color = parameter;
    pg->surface_color.buffer_dirty = true;
}

DEF_METHOD(NV097, SET_CONTEXT_DMA_ZETA)
{
    pg->dma_zeta = parameter;
    pg->surface_zeta.buffer_dirty = true;
}

DEF_METHOD(NV097, SET_CONTEXT_DMA_VERTEX_A)
{
    pg->dma_vertex_a = parameter;
}

DEF_METHOD(NV097, SET_CONTEXT_DMA_VERTEX_B)
{
    pg->dma_vertex_b = parameter;
}

DEF_METHOD(NV097, SET_CONTEXT_DMA_SEMAPHORE)
{
    pg->dma_semaphore = parameter;
}

DEF_METHOD(NV097, SET_CONTEXT_DMA_REPORT)
{
    /*
     * Not upstream's flush_pending_reports: Vulkan reports carry the address
     * they had at GET_REPORT, so a late one still lands in the right place,
     * and the GL and null renderers deliver theirs in this call.
     */
    d->pgraph.renderer->ops.process_pending_reports(d);

    pg->dma_report = parameter;
}

DEF_METHOD(NV097, SET_SURFACE_CLIP_HORIZONTAL)
{
    d->pgraph.renderer->ops.surface_update(d, false, true, true);

    pg->surface_shape.clip_x =
        GET_MASK(parameter, NV097_SET_SURFACE_CLIP_HORIZONTAL_X);
    pg->surface_shape.clip_width =
        GET_MASK(parameter, NV097_SET_SURFACE_CLIP_HORIZONTAL_WIDTH);
}

DEF_METHOD(NV097, SET_SURFACE_CLIP_VERTICAL)
{
    d->pgraph.renderer->ops.surface_update(d, false, true, true);

    pg->surface_shape.clip_y =
        GET_MASK(parameter, NV097_SET_SURFACE_CLIP_VERTICAL_Y);
    pg->surface_shape.clip_height =
        GET_MASK(parameter, NV097_SET_SURFACE_CLIP_VERTICAL_HEIGHT);
}

DEF_METHOD(NV097, SET_SURFACE_FORMAT)
{
    d->pgraph.renderer->ops.surface_update(d, false, true, true);

    pg->surface_shape.color_format =
        GET_MASK(parameter, NV097_SET_SURFACE_FORMAT_COLOR);
    pg->surface_shape.zeta_format =
        GET_MASK(parameter, NV097_SET_SURFACE_FORMAT_ZETA);
    unsigned int anti_aliasing =
        GET_MASK(parameter, NV097_SET_SURFACE_FORMAT_ANTI_ALIASING);
    if (anti_aliasing != pg->surface_shape.anti_aliasing) {
        /* feeds the clip region and surface scale uniforms */
        pgraph_mark_uniforms_dirty(pg);
    }
    pg->surface_shape.anti_aliasing = anti_aliasing;
    pg->surface_shape.log_width =
        GET_MASK(parameter, NV097_SET_SURFACE_FORMAT_WIDTH);
    pg->surface_shape.log_height =
        GET_MASK(parameter, NV097_SET_SURFACE_FORMAT_HEIGHT);

    int surface_type = GET_MASK(parameter, NV097_SET_SURFACE_FORMAT_TYPE);
    if (surface_type != pg->surface_type) {
        pg->surface_type = surface_type;
        pg->surface_color.buffer_dirty = true;
        pg->surface_zeta.buffer_dirty = true;
    }
}

DEF_METHOD(NV097, SET_SURFACE_PITCH)
{
    d->pgraph.renderer->ops.surface_update(d, false, true, true);
    unsigned int color_pitch = GET_MASK(parameter, NV097_SET_SURFACE_PITCH_COLOR);
    unsigned int zeta_pitch  = GET_MASK(parameter, NV097_SET_SURFACE_PITCH_ZETA);

    pg->surface_color.buffer_dirty |= (pg->surface_color.pitch != color_pitch);
    pg->surface_color.pitch = color_pitch;

    pg->surface_zeta.buffer_dirty |= (pg->surface_zeta.pitch != zeta_pitch);
    pg->surface_zeta.pitch = zeta_pitch;
}

DEF_METHOD(NV097, SET_SURFACE_COLOR_OFFSET)
{
    d->pgraph.renderer->ops.surface_update(d, false, true, true);
    hwaddr offset = parameter & 0x0FFFFFFF;
    pg->surface_color.buffer_dirty |= (pg->surface_color.offset != offset);
    pg->surface_color.offset = offset;
}

DEF_METHOD(NV097, SET_SURFACE_ZETA_OFFSET)
{
    d->pgraph.renderer->ops.surface_update(d, false, true, true);
    hwaddr offset = parameter & 0x0FFFFFFF;
    pg->surface_zeta.buffer_dirty |= (pg->surface_zeta.offset != offset);
    pg->surface_zeta.offset = offset;
}

DEF_METHOD_INC(NV097, SET_COMBINER_ALPHA_ICW)
{
    int slot = (method - NV097_SET_COMBINER_ALPHA_ICW) / 4;
    pgraph_reg_w(pg, NV_PGRAPH_COMBINEALPHAI0 + slot * 4, parameter);
}

DEF_METHOD(NV097, SET_COMBINER_SPECULAR_FOG_CW0)
{
    pgraph_reg_w(pg, NV_PGRAPH_COMBINESPECFOG0, parameter);
}

DEF_METHOD(NV097, SET_COMBINER_SPECULAR_FOG_CW1)
{
    pgraph_reg_w(pg, NV_PGRAPH_COMBINESPECFOG1, parameter);
}

DEF_METHOD(NV097, SET_TEXTURE_ADDRESS)
{
    int slot = (method - NV097_SET_TEXTURE_ADDRESS) / 64;
    unsigned int reg = NV_PGRAPH_TEXADDRESS0 + slot * 4;
    /* The sampler (wrap modes, border emulation) is built at a rebind. */
    if (pgraph_reg_r(pg, reg) != parameter) {
        pg->texture_dirty[slot] = true;
    }
    pgraph_reg_w(pg, reg, parameter);
}

DEF_METHOD(NV097, SET_CONTROL0)
{
    d->pgraph.renderer->ops.surface_update(d, false, true, true);

    bool stencil_write_enable =
        parameter & NV097_SET_CONTROL0_STENCIL_WRITE_ENABLE;
    PG_SET_MASK(NV_PGRAPH_CONTROL_0,
             NV_PGRAPH_CONTROL_0_STENCIL_WRITE_ENABLE,
             stencil_write_enable);

    uint32_t z_format = GET_MASK(parameter, NV097_SET_CONTROL0_Z_FORMAT);
    PG_SET_MASK(NV_PGRAPH_SETUPRASTER,
             NV_PGRAPH_SETUPRASTER_Z_FORMAT, z_format);

    bool z_perspective =
        parameter & NV097_SET_CONTROL0_Z_PERSPECTIVE_ENABLE;
    PG_SET_MASK(NV_PGRAPH_CONTROL_0,
             NV_PGRAPH_CONTROL_0_Z_PERSPECTIVE_ENABLE,
             z_perspective);
}

DEF_METHOD(NV097, SET_LIGHT_CONTROL)
{
    PG_SET_MASK(NV_PGRAPH_CSV0_C, NV_PGRAPH_CSV0_C_SEPARATE_SPECULAR,
             (parameter & NV097_SET_LIGHT_CONTROL_SEPARATE_SPECULAR) != 0);

    PG_SET_MASK(NV_PGRAPH_CSV0_C, NV_PGRAPH_CSV0_C_LOCALEYE,
             (parameter & NV097_SET_LIGHT_CONTROL_LOCALEYE) != 0);

    PG_SET_MASK(NV_PGRAPH_CSV0_C, NV_PGRAPH_CSV0_C_ALPHA_FROM_MATERIAL_SPECULAR,
             (parameter & NV097_SET_LIGHT_CONTROL_ALPHA_FROM_MATERIAL_SPECULAR) != 0);
}

DEF_METHOD(NV097, SET_COLOR_MATERIAL)
{
    PG_SET_MASK(NV_PGRAPH_CSV0_C, NV_PGRAPH_CSV0_C_EMISSION,
             (parameter >> 0) & 3);
    PG_SET_MASK(NV_PGRAPH_CSV0_C, NV_PGRAPH_CSV0_C_AMBIENT,
             (parameter >> 2) & 3);
    PG_SET_MASK(NV_PGRAPH_CSV0_C, NV_PGRAPH_CSV0_C_DIFFUSE,
             (parameter >> 4) & 3);
    PG_SET_MASK(NV_PGRAPH_CSV0_C, NV_PGRAPH_CSV0_C_SPECULAR,
             (parameter >> 6) & 3);
    PG_SET_MASK(NV_PGRAPH_CSV0_C, NV_PGRAPH_CSV0_C_BACK_EMISSION,
                (parameter >> 8) & 3);
    PG_SET_MASK(NV_PGRAPH_CSV0_C, NV_PGRAPH_CSV0_C_BACK_AMBIENT,
                (parameter >> 10) & 3);
    PG_SET_MASK(NV_PGRAPH_CSV0_C, NV_PGRAPH_CSV0_C_BACK_DIFFUSE,
                (parameter >> 12) & 3);
    PG_SET_MASK(NV_PGRAPH_CSV0_C, NV_PGRAPH_CSV0_C_BACK_SPECULAR,
                (parameter >> 14) & 3);
}

DEF_METHOD(NV097, SET_FOG_MODE)
{
    /* FIXME: There is also NV_PGRAPH_CSV0_D_FOG_MODE */
    unsigned int mode;
    switch (parameter) {
    case NV097_SET_FOG_MODE_V_LINEAR:
        mode = NV_PGRAPH_CONTROL_3_FOG_MODE_LINEAR; break;
    case NV097_SET_FOG_MODE_V_EXP:
        mode = NV_PGRAPH_CONTROL_3_FOG_MODE_EXP; break;
    case NV097_SET_FOG_MODE_V_EXP2:
        mode = NV_PGRAPH_CONTROL_3_FOG_MODE_EXP2; break;
    case NV097_SET_FOG_MODE_V_EXP_ABS:
        mode = NV_PGRAPH_CONTROL_3_FOG_MODE_EXP_ABS; break;
    case NV097_SET_FOG_MODE_V_EXP2_ABS:
        mode = NV_PGRAPH_CONTROL_3_FOG_MODE_EXP2_ABS; break;
    case NV097_SET_FOG_MODE_V_LINEAR_ABS:
        mode = NV_PGRAPH_CONTROL_3_FOG_MODE_LINEAR_ABS; break;
    default:
        assert(!"Invalid or unimplemented fog mode");
        break;
    }
    PG_SET_MASK(NV_PGRAPH_CONTROL_3, NV_PGRAPH_CONTROL_3_FOG_MODE,
             mode);
}

DEF_METHOD(NV097, SET_FOG_GEN_MODE)
{
    unsigned int mode;
    switch (parameter) {
    case NV097_SET_FOG_GEN_MODE_V_SPEC_ALPHA:
        mode = NV_PGRAPH_CSV0_D_FOGGENMODE_SPEC_ALPHA; break;
    case NV097_SET_FOG_GEN_MODE_V_RADIAL:
        mode = NV_PGRAPH_CSV0_D_FOGGENMODE_RADIAL; break;
    case NV097_SET_FOG_GEN_MODE_V_PLANAR:
        mode = NV_PGRAPH_CSV0_D_FOGGENMODE_PLANAR; break;
    case NV097_SET_FOG_GEN_MODE_V_ABS_PLANAR:
        mode = NV_PGRAPH_CSV0_D_FOGGENMODE_ABS_PLANAR; break;
    case NV097_SET_FOG_GEN_MODE_V_FOG_X:
        mode = NV_PGRAPH_CSV0_D_FOGGENMODE_FOG_X; break;
    default:
        assert(!"Invalid fog gen mode");
        break;
    }
    PG_SET_MASK(NV_PGRAPH_CSV0_D, NV_PGRAPH_CSV0_D_FOGGENMODE, mode);
}

DEF_METHOD(NV097, SET_FOG_ENABLE)
{
    /*
      FIXME: There is also:
        PG_SET_MASK(NV_PGRAPH_CSV0_D, NV_PGRAPH_CSV0_D_FOGENABLE,
             parameter);
    */
    PG_SET_MASK(NV_PGRAPH_CONTROL_3, NV_PGRAPH_CONTROL_3_FOGENABLE,
         parameter);
}

DEF_METHOD(NV097, SET_FOG_COLOR)
{
    /* PGRAPH channels are ARGB, parameter channels are ABGR */
    uint8_t red = GET_MASK(parameter, NV097_SET_FOG_COLOR_RED);
    uint8_t green = GET_MASK(parameter, NV097_SET_FOG_COLOR_GREEN);
    uint8_t blue = GET_MASK(parameter, NV097_SET_FOG_COLOR_BLUE);
    uint8_t alpha = GET_MASK(parameter, NV097_SET_FOG_COLOR_ALPHA);
    PG_SET_MASK(NV_PGRAPH_FOGCOLOR, NV_PGRAPH_FOGCOLOR_RED, red);
    PG_SET_MASK(NV_PGRAPH_FOGCOLOR, NV_PGRAPH_FOGCOLOR_GREEN, green);
    PG_SET_MASK(NV_PGRAPH_FOGCOLOR, NV_PGRAPH_FOGCOLOR_BLUE, blue);
    PG_SET_MASK(NV_PGRAPH_FOGCOLOR, NV_PGRAPH_FOGCOLOR_ALPHA, alpha);
}

DEF_METHOD(NV097, SET_WINDOW_CLIP_TYPE)
{
    PG_SET_MASK(NV_PGRAPH_SETUPRASTER,
             NV_PGRAPH_SETUPRASTER_WINDOWCLIPTYPE, parameter);
}

DEF_METHOD_INC(NV097, SET_WINDOW_CLIP_HORIZONTAL)
{
    int slot = (method - NV097_SET_WINDOW_CLIP_HORIZONTAL) / 4;
    for (; slot < 8; ++slot) {
        pgraph_reg_w(pg, NV_PGRAPH_WINDOWCLIPX0 + slot * 4, parameter);
    }
}

DEF_METHOD_INC(NV097, SET_WINDOW_CLIP_VERTICAL)
{
    int slot = (method - NV097_SET_WINDOW_CLIP_VERTICAL) / 4;
    for (; slot < 8; ++slot) {
        pgraph_reg_w(pg, NV_PGRAPH_WINDOWCLIPY0 + slot * 4, parameter);
    }
}

DEF_METHOD(NV097, SET_ALPHA_TEST_ENABLE)
{
    PG_SET_MASK(NV_PGRAPH_CONTROL_0,
             NV_PGRAPH_CONTROL_0_ALPHATESTENABLE, parameter);
}

DEF_METHOD(NV097, SET_BLEND_ENABLE)
{
    PG_SET_MASK(NV_PGRAPH_BLEND, NV_PGRAPH_BLEND_EN, parameter);
}

DEF_METHOD(NV097, SET_CULL_FACE_ENABLE)
{
    PG_SET_MASK(NV_PGRAPH_SETUPRASTER,
             NV_PGRAPH_SETUPRASTER_CULLENABLE,
             parameter);
}

DEF_METHOD(NV097, SET_DEPTH_TEST_ENABLE)
{
    PG_SET_MASK(NV_PGRAPH_CONTROL_0, NV_PGRAPH_CONTROL_0_ZENABLE,
             parameter);
}

DEF_METHOD(NV097, SET_DITHER_ENABLE)
{
    PG_SET_MASK(NV_PGRAPH_CONTROL_0,
             NV_PGRAPH_CONTROL_0_DITHERENABLE, parameter);
}

DEF_METHOD(NV097, SET_LIGHTING_ENABLE)
{
    PG_SET_MASK(NV_PGRAPH_CSV0_C, NV_PGRAPH_CSV0_C_LIGHTING,
             parameter);
}

DEF_METHOD(NV097, SET_POINT_PARAMS_ENABLE)
{
    PG_SET_MASK(NV_PGRAPH_CSV0_D, NV_PGRAPH_CSV0_D_POINTPARAMSENABLE,
             parameter);
    PG_SET_MASK(NV_PGRAPH_CONTROL_3,
             NV_PGRAPH_CONTROL_3_POINTPARAMSENABLE, parameter);
}

DEF_METHOD(NV097, SET_POINT_SMOOTH_ENABLE)
{
    PG_SET_MASK(NV_PGRAPH_SETUPRASTER,
             NV_PGRAPH_SETUPRASTER_POINTSMOOTHENABLE, parameter);
}

DEF_METHOD(NV097, SET_LINE_SMOOTH_ENABLE)
{
    PG_SET_MASK(NV_PGRAPH_SETUPRASTER,
             NV_PGRAPH_SETUPRASTER_LINESMOOTHENABLE, parameter);
}

DEF_METHOD(NV097, SET_POLY_SMOOTH_ENABLE)
{
    PG_SET_MASK(NV_PGRAPH_SETUPRASTER,
             NV_PGRAPH_SETUPRASTER_POLYSMOOTHENABLE, parameter);
}

DEF_METHOD(NV097, SET_SKIN_MODE)
{
    PG_SET_MASK(NV_PGRAPH_CSV0_D, NV_PGRAPH_CSV0_D_SKIN,
             parameter);
}

DEF_METHOD(NV097, SET_STENCIL_TEST_ENABLE)
{
    PG_SET_MASK(NV_PGRAPH_CONTROL_1,
             NV_PGRAPH_CONTROL_1_STENCIL_TEST_ENABLE, parameter);
}

DEF_METHOD(NV097, SET_POLY_OFFSET_POINT_ENABLE)
{
    PG_SET_MASK(NV_PGRAPH_SETUPRASTER,
             NV_PGRAPH_SETUPRASTER_POFFSETPOINTENABLE, parameter);
}

DEF_METHOD(NV097, SET_POLY_OFFSET_LINE_ENABLE)
{
    PG_SET_MASK(NV_PGRAPH_SETUPRASTER,
             NV_PGRAPH_SETUPRASTER_POFFSETLINEENABLE, parameter);
}

DEF_METHOD(NV097, SET_POLY_OFFSET_FILL_ENABLE)
{
    PG_SET_MASK(NV_PGRAPH_SETUPRASTER,
             NV_PGRAPH_SETUPRASTER_POFFSETFILLENABLE, parameter);
}

DEF_METHOD(NV097, SET_ALPHA_FUNC)
{
    PG_SET_MASK(NV_PGRAPH_CONTROL_0,
             NV_PGRAPH_CONTROL_0_ALPHAFUNC, parameter & 0xF);
}

DEF_METHOD(NV097, SET_ALPHA_REF)
{
    PG_SET_MASK(NV_PGRAPH_CONTROL_0,
             NV_PGRAPH_CONTROL_0_ALPHAREF, parameter);
}

DEF_METHOD(NV097, SET_BLEND_FUNC_SFACTOR)
{
    unsigned int factor;
    switch (parameter) {
    case NV097_SET_BLEND_FUNC_SFACTOR_V_ZERO:
        factor = NV_PGRAPH_BLEND_SFACTOR_ZERO; break;
    case NV097_SET_BLEND_FUNC_SFACTOR_V_ONE:
        factor = NV_PGRAPH_BLEND_SFACTOR_ONE; break;
    case NV097_SET_BLEND_FUNC_SFACTOR_V_SRC_COLOR:
        factor = NV_PGRAPH_BLEND_SFACTOR_SRC_COLOR; break;
    case NV097_SET_BLEND_FUNC_SFACTOR_V_ONE_MINUS_SRC_COLOR:
        factor = NV_PGRAPH_BLEND_SFACTOR_ONE_MINUS_SRC_COLOR; break;
    case NV097_SET_BLEND_FUNC_SFACTOR_V_SRC_ALPHA:
        factor = NV_PGRAPH_BLEND_SFACTOR_SRC_ALPHA; break;
    case NV097_SET_BLEND_FUNC_SFACTOR_V_ONE_MINUS_SRC_ALPHA:
        factor = NV_PGRAPH_BLEND_SFACTOR_ONE_MINUS_SRC_ALPHA; break;
    case NV097_SET_BLEND_FUNC_SFACTOR_V_DST_ALPHA:
        factor = NV_PGRAPH_BLEND_SFACTOR_DST_ALPHA; break;
    case NV097_SET_BLEND_FUNC_SFACTOR_V_ONE_MINUS_DST_ALPHA:
        factor = NV_PGRAPH_BLEND_SFACTOR_ONE_MINUS_DST_ALPHA; break;
    case NV097_SET_BLEND_FUNC_SFACTOR_V_DST_COLOR:
        factor = NV_PGRAPH_BLEND_SFACTOR_DST_COLOR; break;
    case NV097_SET_BLEND_FUNC_SFACTOR_V_ONE_MINUS_DST_COLOR:
        factor = NV_PGRAPH_BLEND_SFACTOR_ONE_MINUS_DST_COLOR; break;
    case NV097_SET_BLEND_FUNC_SFACTOR_V_SRC_ALPHA_SATURATE:
        factor = NV_PGRAPH_BLEND_SFACTOR_SRC_ALPHA_SATURATE; break;
    case NV097_SET_BLEND_FUNC_SFACTOR_V_CONSTANT_COLOR:
        factor = NV_PGRAPH_BLEND_SFACTOR_CONSTANT_COLOR; break;
    case NV097_SET_BLEND_FUNC_SFACTOR_V_ONE_MINUS_CONSTANT_COLOR:
        factor = NV_PGRAPH_BLEND_SFACTOR_ONE_MINUS_CONSTANT_COLOR; break;
    case NV097_SET_BLEND_FUNC_SFACTOR_V_CONSTANT_ALPHA:
        factor = NV_PGRAPH_BLEND_SFACTOR_CONSTANT_ALPHA; break;
    case NV097_SET_BLEND_FUNC_SFACTOR_V_ONE_MINUS_CONSTANT_ALPHA:
        factor = NV_PGRAPH_BLEND_SFACTOR_ONE_MINUS_CONSTANT_ALPHA; break;
    default:
        NV2A_DPRINTF("Unknown blend source factor: 0x%08x\n", parameter);
        return; /* discard */
    }
    PG_SET_MASK(NV_PGRAPH_BLEND, NV_PGRAPH_BLEND_SFACTOR, factor);
}

DEF_METHOD(NV097, SET_BLEND_FUNC_DFACTOR)
{
    unsigned int factor;
    switch (parameter) {
    case NV097_SET_BLEND_FUNC_DFACTOR_V_ZERO:
        factor = NV_PGRAPH_BLEND_DFACTOR_ZERO; break;
    case NV097_SET_BLEND_FUNC_DFACTOR_V_ONE:
        factor = NV_PGRAPH_BLEND_DFACTOR_ONE; break;
    case NV097_SET_BLEND_FUNC_DFACTOR_V_SRC_COLOR:
        factor = NV_PGRAPH_BLEND_DFACTOR_SRC_COLOR; break;
    case NV097_SET_BLEND_FUNC_DFACTOR_V_ONE_MINUS_SRC_COLOR:
        factor = NV_PGRAPH_BLEND_DFACTOR_ONE_MINUS_SRC_COLOR; break;
    case NV097_SET_BLEND_FUNC_DFACTOR_V_SRC_ALPHA:
        factor = NV_PGRAPH_BLEND_DFACTOR_SRC_ALPHA; break;
    case NV097_SET_BLEND_FUNC_DFACTOR_V_ONE_MINUS_SRC_ALPHA:
        factor = NV_PGRAPH_BLEND_DFACTOR_ONE_MINUS_SRC_ALPHA; break;
    case NV097_SET_BLEND_FUNC_DFACTOR_V_DST_ALPHA:
        factor = NV_PGRAPH_BLEND_DFACTOR_DST_ALPHA; break;
    case NV097_SET_BLEND_FUNC_DFACTOR_V_ONE_MINUS_DST_ALPHA:
        factor = NV_PGRAPH_BLEND_DFACTOR_ONE_MINUS_DST_ALPHA; break;
    case NV097_SET_BLEND_FUNC_DFACTOR_V_DST_COLOR:
        factor = NV_PGRAPH_BLEND_DFACTOR_DST_COLOR; break;
    case NV097_SET_BLEND_FUNC_DFACTOR_V_ONE_MINUS_DST_COLOR:
        factor = NV_PGRAPH_BLEND_DFACTOR_ONE_MINUS_DST_COLOR; break;
    case NV097_SET_BLEND_FUNC_DFACTOR_V_SRC_ALPHA_SATURATE:
        factor = NV_PGRAPH_BLEND_DFACTOR_SRC_ALPHA_SATURATE; break;
    case NV097_SET_BLEND_FUNC_DFACTOR_V_CONSTANT_COLOR:
        factor = NV_PGRAPH_BLEND_DFACTOR_CONSTANT_COLOR; break;
    case NV097_SET_BLEND_FUNC_DFACTOR_V_ONE_MINUS_CONSTANT_COLOR:
        factor = NV_PGRAPH_BLEND_DFACTOR_ONE_MINUS_CONSTANT_COLOR; break;
    case NV097_SET_BLEND_FUNC_DFACTOR_V_CONSTANT_ALPHA:
        factor = NV_PGRAPH_BLEND_DFACTOR_CONSTANT_ALPHA; break;
    case NV097_SET_BLEND_FUNC_DFACTOR_V_ONE_MINUS_CONSTANT_ALPHA:
        factor = NV_PGRAPH_BLEND_DFACTOR_ONE_MINUS_CONSTANT_ALPHA; break;
    default:
        NV2A_DPRINTF("Unknown blend destination factor: 0x%08x\n", parameter);
        return; /* discard */
    }
    PG_SET_MASK(NV_PGRAPH_BLEND, NV_PGRAPH_BLEND_DFACTOR, factor);
}

DEF_METHOD(NV097, SET_BLEND_COLOR)
{
    pgraph_reg_w(pg, NV_PGRAPH_BLENDCOLOR, parameter);
}

DEF_METHOD(NV097, SET_BLEND_EQUATION)
{
    unsigned int equation;
    switch (parameter) {
    case NV097_SET_BLEND_EQUATION_V_FUNC_SUBTRACT:
        equation = 0; break;
    case NV097_SET_BLEND_EQUATION_V_FUNC_REVERSE_SUBTRACT:
        equation = 1; break;
    case NV097_SET_BLEND_EQUATION_V_FUNC_ADD:
        equation = 2; break;
    case NV097_SET_BLEND_EQUATION_V_MIN:
        equation = 3; break;
    case NV097_SET_BLEND_EQUATION_V_MAX:
        equation = 4; break;
    case NV097_SET_BLEND_EQUATION_V_FUNC_REVERSE_SUBTRACT_SIGNED:
        equation = 5; break;
    case NV097_SET_BLEND_EQUATION_V_FUNC_ADD_SIGNED:
        equation = 6; break;
    default:
        NV2A_DPRINTF("Unknown blend equation: 0x%08x\n", parameter);
        return; /* discard */
    }
    PG_SET_MASK(NV_PGRAPH_BLEND, NV_PGRAPH_BLEND_EQN, equation);
}

DEF_METHOD(NV097, SET_DEPTH_FUNC)
{
    if (parameter >= 0x200 && parameter <= 0x207) {
        PG_SET_MASK(NV_PGRAPH_CONTROL_0, NV_PGRAPH_CONTROL_0_ZFUNC,
                    parameter & 0xF);
    }
}

DEF_METHOD(NV097, SET_COLOR_MASK)
{
    pg->surface_color.write_enabled_cache |= pgraph_color_write_enabled(pg);

    bool alpha = parameter & NV097_SET_COLOR_MASK_ALPHA_WRITE_ENABLE;
    bool red = parameter & NV097_SET_COLOR_MASK_RED_WRITE_ENABLE;
    bool green = parameter & NV097_SET_COLOR_MASK_GREEN_WRITE_ENABLE;
    bool blue = parameter & NV097_SET_COLOR_MASK_BLUE_WRITE_ENABLE;
    PG_SET_MASK(NV_PGRAPH_CONTROL_0,
             NV_PGRAPH_CONTROL_0_ALPHA_WRITE_ENABLE, alpha);
    PG_SET_MASK(NV_PGRAPH_CONTROL_0,
             NV_PGRAPH_CONTROL_0_RED_WRITE_ENABLE, red);
    PG_SET_MASK(NV_PGRAPH_CONTROL_0,
             NV_PGRAPH_CONTROL_0_GREEN_WRITE_ENABLE, green);
    PG_SET_MASK(NV_PGRAPH_CONTROL_0,
             NV_PGRAPH_CONTROL_0_BLUE_WRITE_ENABLE, blue);
}

DEF_METHOD(NV097, SET_DEPTH_MASK)
{
    pg->surface_zeta.write_enabled_cache |= pgraph_zeta_write_enabled(pg);

    PG_SET_MASK(NV_PGRAPH_CONTROL_0,
             NV_PGRAPH_CONTROL_0_ZWRITEENABLE, parameter);
}

DEF_METHOD(NV097, SET_STENCIL_MASK)
{
    PG_SET_MASK(NV_PGRAPH_CONTROL_1,
             NV_PGRAPH_CONTROL_1_STENCIL_MASK_WRITE, parameter);
}

DEF_METHOD(NV097, SET_STENCIL_FUNC)
{
    PG_SET_MASK(NV_PGRAPH_CONTROL_1,
             NV_PGRAPH_CONTROL_1_STENCIL_FUNC, parameter & 0xF);
}

DEF_METHOD(NV097, SET_STENCIL_FUNC_REF)
{
    PG_SET_MASK(NV_PGRAPH_CONTROL_1,
             NV_PGRAPH_CONTROL_1_STENCIL_REF, parameter);
}

DEF_METHOD(NV097, SET_STENCIL_FUNC_MASK)
{
    PG_SET_MASK(NV_PGRAPH_CONTROL_1,
             NV_PGRAPH_CONTROL_1_STENCIL_MASK_READ, parameter);
}

static unsigned int kelvin_map_stencil_op(uint32_t parameter)
{
    unsigned int op;
    switch (parameter) {
    case NV097_SET_STENCIL_OP_V_KEEP:
        op = NV_PGRAPH_CONTROL_2_STENCIL_OP_V_KEEP; break;
    case NV097_SET_STENCIL_OP_V_ZERO:
        op = NV_PGRAPH_CONTROL_2_STENCIL_OP_V_ZERO; break;
    case NV097_SET_STENCIL_OP_V_REPLACE:
        op = NV_PGRAPH_CONTROL_2_STENCIL_OP_V_REPLACE; break;
    case NV097_SET_STENCIL_OP_V_INCRSAT:
        op = NV_PGRAPH_CONTROL_2_STENCIL_OP_V_INCRSAT; break;
    case NV097_SET_STENCIL_OP_V_DECRSAT:
        op = NV_PGRAPH_CONTROL_2_STENCIL_OP_V_DECRSAT; break;
    case NV097_SET_STENCIL_OP_V_INVERT:
        op = NV_PGRAPH_CONTROL_2_STENCIL_OP_V_INVERT; break;
    case NV097_SET_STENCIL_OP_V_INCR:
        op = NV_PGRAPH_CONTROL_2_STENCIL_OP_V_INCR; break;
    case NV097_SET_STENCIL_OP_V_DECR:
        op = NV_PGRAPH_CONTROL_2_STENCIL_OP_V_DECR; break;
    default:
        assert(!"Invalid kelvin map stencil operation");
        break;
    }
    return op;
}

DEF_METHOD(NV097, SET_STENCIL_OP_FAIL)
{
    PG_SET_MASK(NV_PGRAPH_CONTROL_2,
             NV_PGRAPH_CONTROL_2_STENCIL_OP_FAIL,
             kelvin_map_stencil_op(parameter));
}

DEF_METHOD(NV097, SET_STENCIL_OP_ZFAIL)
{
    PG_SET_MASK(NV_PGRAPH_CONTROL_2,
             NV_PGRAPH_CONTROL_2_STENCIL_OP_ZFAIL,
             kelvin_map_stencil_op(parameter));
}

DEF_METHOD(NV097, SET_STENCIL_OP_ZPASS)
{
    PG_SET_MASK(NV_PGRAPH_CONTROL_2,
             NV_PGRAPH_CONTROL_2_STENCIL_OP_ZPASS,
             kelvin_map_stencil_op(parameter));
}

DEF_METHOD(NV097, SET_SHADE_MODE)
{
    switch (parameter) {
    case NV097_SET_SHADE_MODE_V_FLAT:
        PG_SET_MASK(NV_PGRAPH_CONTROL_3, NV_PGRAPH_CONTROL_3_SHADEMODE,
                 NV_PGRAPH_CONTROL_3_SHADEMODE_FLAT);
        break;
    case NV097_SET_SHADE_MODE_V_SMOOTH:
        PG_SET_MASK(NV_PGRAPH_CONTROL_3, NV_PGRAPH_CONTROL_3_SHADEMODE,
                 NV_PGRAPH_CONTROL_3_SHADEMODE_SMOOTH);
        break;
    default:
        /* Discard */
        break;
    }
}

DEF_METHOD(NV097, SET_PROVOKING_VERTEX)
{
    assert((parameter & ~1) == 0);
    PG_SET_MASK(NV_PGRAPH_CONTROL_3, NV_PGRAPH_CONTROL_3_PROVOKING_VERTEX,
             parameter);
}

DEF_METHOD(NV097, SET_POLYGON_OFFSET_SCALE_FACTOR)
{
    pgraph_reg_w(pg, NV_PGRAPH_ZOFFSETFACTOR, parameter);
}

DEF_METHOD(NV097, SET_POLYGON_OFFSET_BIAS)
{
    pgraph_reg_w(pg, NV_PGRAPH_ZOFFSETBIAS, parameter);
}

static unsigned int kelvin_map_polygon_mode(uint32_t parameter)
{
    unsigned int mode;
    switch (parameter) {
    case NV097_SET_FRONT_POLYGON_MODE_V_POINT:
        mode = NV_PGRAPH_SETUPRASTER_FRONTFACEMODE_POINT; break;
    case NV097_SET_FRONT_POLYGON_MODE_V_LINE:
        mode = NV_PGRAPH_SETUPRASTER_FRONTFACEMODE_LINE; break;
    case NV097_SET_FRONT_POLYGON_MODE_V_FILL:
        mode = NV_PGRAPH_SETUPRASTER_FRONTFACEMODE_FILL; break;
    default:
        assert(!"Invalid kelvin map polygon mode");
        break;
    }
    return mode;
}

DEF_METHOD(NV097, SET_FRONT_POLYGON_MODE)
{
    PG_SET_MASK(NV_PGRAPH_SETUPRASTER,
             NV_PGRAPH_SETUPRASTER_FRONTFACEMODE,
             kelvin_map_polygon_mode(parameter));
}

DEF_METHOD(NV097, SET_BACK_POLYGON_MODE)
{
    PG_SET_MASK(NV_PGRAPH_SETUPRASTER,
             NV_PGRAPH_SETUPRASTER_BACKFACEMODE,
             kelvin_map_polygon_mode(parameter));
}

DEF_METHOD(NV097, SET_CLIP_MIN)
{
    pgraph_reg_w(pg, NV_PGRAPH_ZCLIPMIN, parameter);
}

DEF_METHOD(NV097, SET_CLIP_MAX)
{
    pgraph_reg_w(pg, NV_PGRAPH_ZCLIPMAX, parameter);
}

DEF_METHOD(NV097, SET_CULL_FACE)
{
    unsigned int face;
    switch (parameter) {
    case NV097_SET_CULL_FACE_V_FRONT:
        face = NV_PGRAPH_SETUPRASTER_CULLCTRL_FRONT; break;
    case NV097_SET_CULL_FACE_V_BACK:
        face = NV_PGRAPH_SETUPRASTER_CULLCTRL_BACK; break;
    case NV097_SET_CULL_FACE_V_FRONT_AND_BACK:
        face = NV_PGRAPH_SETUPRASTER_CULLCTRL_FRONT_AND_BACK; break;
    default:
        assert(!"Invalid cull face parameter");
        break;
    }
    PG_SET_MASK(NV_PGRAPH_SETUPRASTER, NV_PGRAPH_SETUPRASTER_CULLCTRL, face);
}

DEF_METHOD(NV097, SET_FRONT_FACE)
{
    bool ccw;
    switch (parameter) {
    case NV097_SET_FRONT_FACE_V_CW:
        ccw = false; break;
    case NV097_SET_FRONT_FACE_V_CCW:
        ccw = true; break;
    default:
        NV2A_DPRINTF("Unknown front face: 0x%08x\n", parameter);
        return; /* discard */
    }
    PG_SET_MASK(NV_PGRAPH_SETUPRASTER, NV_PGRAPH_SETUPRASTER_FRONTFACE,
                ccw ? 1 : 0);
}

DEF_METHOD(NV097, SET_NORMALIZATION_ENABLE)
{
    PG_SET_MASK(NV_PGRAPH_CSV0_C, NV_PGRAPH_CSV0_C_NORMALIZATION_ENABLE,
                parameter);
}

DEF_METHOD_INC(NV097, SET_MATERIAL_EMISSION)
{
    int slot = (method - NV097_SET_MATERIAL_EMISSION) / 4;
    // FIXME: Verify NV_IGRAPH_XF_LTCTXA_CM_COL is correct
    pg->ltctxa[NV_IGRAPH_XF_LTCTXA_CM_COL][slot] = parameter;
    pg->ltctxa_dirty[NV_IGRAPH_XF_LTCTXA_CM_COL] = true;
    pgraph_mark_uniforms_dirty(pg);
}

DEF_METHOD(NV097, SET_MATERIAL_ALPHA)
{
    pg->ltctxa[NV_IGRAPH_XF_LTCTXA_CM_COL][3] = parameter;
    pg->ltctxa_dirty[NV_IGRAPH_XF_LTCTXA_CM_COL] = true;
    pgraph_mark_uniforms_dirty(pg);
}

DEF_METHOD(NV097, SET_SPECULAR_ENABLE)
{
    PG_SET_MASK(NV_PGRAPH_CSV0_C, NV_PGRAPH_CSV0_C_SPECULAR_ENABLE, parameter);
}

DEF_METHOD(NV097, SET_LIGHT_ENABLE_MASK)
{
    PG_SET_MASK(NV_PGRAPH_CSV0_D, NV_PGRAPH_CSV0_D_LIGHTS, parameter);
}

DEF_METHOD(NV097, SET_LIGHT_TWO_SIDE_ENABLE)
{
    PG_SET_MASK(NV_PGRAPH_CSV0_C, NV_PGRAPH_CSV0_C_LIGHT_TWO_SIDE_ENABLE,
                parameter);
    PG_SET_MASK(NV_PGRAPH_SETUPRASTER,
                NV_PGRAPH_SETUPRASTER_LIGHT_TWO_SIDE_ENABLE, parameter);
}

static unsigned int kelvin_map_texgen(uint32_t parameter, unsigned int channel)
{
    assert(channel < 4);
    unsigned int texgen;
    switch (parameter) {
    case NV097_SET_TEXGEN_S_DISABLE:
        texgen = NV_PGRAPH_CSV1_A_T0_S_DISABLE; break;
    case NV097_SET_TEXGEN_S_EYE_LINEAR:
        texgen = NV_PGRAPH_CSV1_A_T0_S_EYE_LINEAR; break;
    case NV097_SET_TEXGEN_S_OBJECT_LINEAR:
        texgen = NV_PGRAPH_CSV1_A_T0_S_OBJECT_LINEAR; break;
    case NV097_SET_TEXGEN_S_SPHERE_MAP:
        assert(channel < 2);
        texgen = NV_PGRAPH_CSV1_A_T0_S_SPHERE_MAP; break;
    case NV097_SET_TEXGEN_S_REFLECTION_MAP:
        assert(channel < 3);
        texgen = NV_PGRAPH_CSV1_A_T0_S_REFLECTION_MAP; break;
    case NV097_SET_TEXGEN_S_NORMAL_MAP:
        assert(channel < 3);
        texgen = NV_PGRAPH_CSV1_A_T0_S_NORMAL_MAP; break;
    default:
        assert(!"Invalid kelvin map texgen parameter");
        break;
    }
    return texgen;
}

DEF_METHOD(NV097, SET_TEXGEN_S)
{
    int slot = (method - NV097_SET_TEXGEN_S) / 16;
    unsigned int reg = (slot < 2) ? NV_PGRAPH_CSV1_A
                                  : NV_PGRAPH_CSV1_B;
    unsigned int mask = (slot % 2) ? NV_PGRAPH_CSV1_A_T1_S
                                   : NV_PGRAPH_CSV1_A_T0_S;
    PG_SET_MASK(reg, mask, kelvin_map_texgen(parameter, 0));
}

DEF_METHOD(NV097, SET_TEXGEN_T)
{
    int slot = (method - NV097_SET_TEXGEN_T) / 16;
    unsigned int reg = (slot < 2) ? NV_PGRAPH_CSV1_A
                                  : NV_PGRAPH_CSV1_B;
    unsigned int mask = (slot % 2) ? NV_PGRAPH_CSV1_A_T1_T
                                   : NV_PGRAPH_CSV1_A_T0_T;
    PG_SET_MASK(reg, mask, kelvin_map_texgen(parameter, 1));
}

DEF_METHOD(NV097, SET_TEXGEN_R)
{
    int slot = (method - NV097_SET_TEXGEN_R) / 16;
    unsigned int reg = (slot < 2) ? NV_PGRAPH_CSV1_A
                                  : NV_PGRAPH_CSV1_B;
    unsigned int mask = (slot % 2) ? NV_PGRAPH_CSV1_A_T1_R
                                   : NV_PGRAPH_CSV1_A_T0_R;
    PG_SET_MASK(reg, mask, kelvin_map_texgen(parameter, 2));
}

DEF_METHOD(NV097, SET_TEXGEN_Q)
{
    int slot = (method - NV097_SET_TEXGEN_Q) / 16;
    unsigned int reg = (slot < 2) ? NV_PGRAPH_CSV1_A
                                  : NV_PGRAPH_CSV1_B;
    unsigned int mask = (slot % 2) ? NV_PGRAPH_CSV1_A_T1_Q
                                   : NV_PGRAPH_CSV1_A_T0_Q;
    PG_SET_MASK(reg, mask, kelvin_map_texgen(parameter, 3));
}

DEF_METHOD_INC(NV097, SET_TEXTURE_MATRIX_ENABLE)
{
    int slot = (method - NV097_SET_TEXTURE_MATRIX_ENABLE) / 4;
    pg->texture_matrix_enable[slot] = parameter;
}

DEF_METHOD(NV097, SET_POINT_SIZE)
{
    pgraph_set_point_size(pg, parameter);
}

DEF_METHOD_INC(NV097, SET_PROJECTION_MATRIX)
{
    int slot = (method - NV097_SET_PROJECTION_MATRIX) / 4;
    // pg->projection_matrix[slot] = *(float*)&parameter;
    unsigned int row = NV_IGRAPH_XF_XFCTX_PMAT0 + slot/4;
    pg->vsh_constants[row][slot%4] = parameter;
    pg->vsh_constants_dirty[row] = true;
    pgraph_mark_uniforms_dirty(pg);
}

DEF_METHOD_INC(NV097, SET_MODEL_VIEW_MATRIX)
{
    int slot = (method - NV097_SET_MODEL_VIEW_MATRIX) / 4;
    unsigned int matnum = slot / 16;
    unsigned int entry = slot % 16;
    unsigned int row = NV_IGRAPH_XF_XFCTX_MMAT0 + matnum*8 + entry/4;
    pg->vsh_constants[row][entry % 4] = parameter;
    pg->vsh_constants_dirty[row] = true;
    pgraph_mark_uniforms_dirty(pg);
}

DEF_METHOD_INC(NV097, SET_INVERSE_MODEL_VIEW_MATRIX)
{
    int slot = (method - NV097_SET_INVERSE_MODEL_VIEW_MATRIX) / 4;
    unsigned int matnum = slot / 16;
    unsigned int entry = slot % 16;
    unsigned int row = NV_IGRAPH_XF_XFCTX_IMMAT0 + matnum*8 + entry/4;
    pg->vsh_constants[row][entry % 4] = parameter;
    pg->vsh_constants_dirty[row] = true;
    pgraph_mark_uniforms_dirty(pg);
}

DEF_METHOD_INC(NV097, SET_COMPOSITE_MATRIX)
{
    int slot = (method - NV097_SET_COMPOSITE_MATRIX) / 4;
    unsigned int row = NV_IGRAPH_XF_XFCTX_CMAT0 + slot/4;
    pg->vsh_constants[row][slot%4] = parameter;
    pg->vsh_constants_dirty[row] = true;
    pgraph_mark_uniforms_dirty(pg);
}

DEF_METHOD_INC(NV097, SET_TEXTURE_MATRIX)
{
    int slot = (method - NV097_SET_TEXTURE_MATRIX) / 4;
    unsigned int tex = slot / 16;
    unsigned int entry = slot % 16;
    unsigned int row = NV_IGRAPH_XF_XFCTX_T0MAT + tex*8 + entry/4;
    pg->vsh_constants[row][entry%4] = parameter;
    pg->vsh_constants_dirty[row] = true;
    pgraph_mark_uniforms_dirty(pg);
}

DEF_METHOD_INC(NV097, SET_FOG_PARAMS)
{
    int slot = (method - NV097_SET_FOG_PARAMS) / 4;
    if (slot < 2) {
        pgraph_reg_w(pg, NV_PGRAPH_FOGPARAM0 + slot*4, parameter);
    } else {
        /* FIXME: No idea where slot = 2 is */
    }

    pg->ltctxa[NV_IGRAPH_XF_LTCTXA_FOG_K][slot] = parameter;
    pg->ltctxa_dirty[NV_IGRAPH_XF_LTCTXA_FOG_K] = true;
    pgraph_mark_uniforms_dirty(pg);
}

/* Handles NV097_SET_TEXGEN_PLANE_S,T,R,Q */
DEF_METHOD_INC(NV097, SET_TEXGEN_PLANE_S)
{
    int slot = (method - NV097_SET_TEXGEN_PLANE_S) / 4;
    unsigned int tex = slot / 16;
    unsigned int entry = slot % 16;
    unsigned int row = NV_IGRAPH_XF_XFCTX_TG0MAT + tex*8 + entry/4;
    pg->vsh_constants[row][entry%4] = parameter;
    pg->vsh_constants_dirty[row] = true;
    pgraph_mark_uniforms_dirty(pg);
}

DEF_METHOD(NV097, SET_TEXGEN_VIEW_MODEL)
{
    PG_SET_MASK(NV_PGRAPH_CSV0_D, NV_PGRAPH_CSV0_D_TEXGEN_REF,
             parameter);
}

DEF_METHOD_INC(NV097, SET_FOG_PLANE)
{
    int slot = (method - NV097_SET_FOG_PLANE) / 4;
    pg->vsh_constants[NV_IGRAPH_XF_XFCTX_FOG][slot] = parameter;
    pg->vsh_constants_dirty[NV_IGRAPH_XF_XFCTX_FOG] = true;
    pgraph_mark_uniforms_dirty(pg);
}

DEF_METHOD_INC(NV097, SET_SPECULAR_PARAMS)
{
    int slot = (method - NV097_SET_SPECULAR_PARAMS) / 4;
    pg->specular_params[slot] = *(float *)&parameter;
    pgraph_mark_uniforms_dirty(pg);
}

DEF_METHOD_INC(NV097, SET_SCENE_AMBIENT_COLOR)
{
    int slot = (method - NV097_SET_SCENE_AMBIENT_COLOR) / 4;
    // ??
    pg->ltctxa[NV_IGRAPH_XF_LTCTXA_FR_AMB][slot] = parameter;
    pg->ltctxa_dirty[NV_IGRAPH_XF_LTCTXA_FR_AMB] = true;
    pgraph_mark_uniforms_dirty(pg);
}

DEF_METHOD_INC(NV097, SET_BACK_SCENE_AMBIENT_COLOR)
{
    int slot = (method - NV097_SET_BACK_SCENE_AMBIENT_COLOR) / 4;
    pg->ltctxa[NV_IGRAPH_XF_LTCTXA_BR_AMB][slot] = parameter;
    pg->ltctxa_dirty[NV_IGRAPH_XF_LTCTXA_BR_AMB] = true;
    pgraph_mark_uniforms_dirty(pg);
}

DEF_METHOD(NV097, SET_BACK_MATERIAL_ALPHA)
{
    pg->ltctxa[NV_IGRAPH_XF_LTCTXA_BCM_COL][3] = parameter;
    pg->ltctxa_dirty[NV_IGRAPH_XF_LTCTXA_BCM_COL] = true;
    pgraph_mark_uniforms_dirty(pg);
}

DEF_METHOD_INC(NV097, SET_BACK_MATERIAL_EMISSION)
{
    int slot = (method - NV097_SET_BACK_MATERIAL_EMISSION) / 4;
    pg->ltctxa[NV_IGRAPH_XF_LTCTXA_BCM_COL][slot] = parameter;
    pg->ltctxa_dirty[NV_IGRAPH_XF_LTCTXA_BCM_COL] = true;
    pgraph_mark_uniforms_dirty(pg);
}

DEF_METHOD_INC(NV097, SET_VIEWPORT_OFFSET)
{
    int slot = (method - NV097_SET_VIEWPORT_OFFSET) / 4;
    pg->vsh_constants[NV_IGRAPH_XF_XFCTX_VPOFF][slot] = parameter;
    pg->vsh_constants_dirty[NV_IGRAPH_XF_XFCTX_VPOFF] = true;
    pgraph_mark_uniforms_dirty(pg);
}

DEF_METHOD_INC(NV097, SET_POINT_PARAMS)
{
    int slot = (method - NV097_SET_POINT_PARAMS) / 4;
    pg->point_params[slot] = *(float *)&parameter; /* FIXME: Where? */
    pgraph_mark_uniforms_dirty(pg);   /* the pointParams uniform */
}

DEF_METHOD_INC(NV097, SET_EYE_POSITION)
{
    int slot = (method - NV097_SET_EYE_POSITION) / 4;
    pg->vsh_constants[NV_IGRAPH_XF_XFCTX_EYEP][slot] = parameter;
    pg->vsh_constants_dirty[NV_IGRAPH_XF_XFCTX_EYEP] = true;
    pgraph_mark_uniforms_dirty(pg);
}

DEF_METHOD_INC(NV097, SET_COMBINER_FACTOR0)
{
    int slot = (method - NV097_SET_COMBINER_FACTOR0) / 4;
    pgraph_reg_w(pg, NV_PGRAPH_COMBINEFACTOR0 + slot*4, parameter);
}

DEF_METHOD_INC(NV097, SET_COMBINER_FACTOR1)
{
    int slot = (method - NV097_SET_COMBINER_FACTOR1) / 4;
    pgraph_reg_w(pg, NV_PGRAPH_COMBINEFACTOR1 + slot*4, parameter);
}

DEF_METHOD_INC(NV097, SET_COMBINER_ALPHA_OCW)
{
    int slot = (method - NV097_SET_COMBINER_ALPHA_OCW) / 4;
    pgraph_reg_w(pg, NV_PGRAPH_COMBINEALPHAO0 + slot*4, parameter);
}

DEF_METHOD_INC(NV097, SET_COMBINER_COLOR_ICW)
{
    int slot = (method - NV097_SET_COMBINER_COLOR_ICW) / 4;
    pgraph_reg_w(pg, NV_PGRAPH_COMBINECOLORI0 + slot*4, parameter);
}

DEF_METHOD_INC(NV097, SET_COLOR_KEY_COLOR)
{
    int slot = (method - NV097_SET_COLOR_KEY_COLOR) / 4;
    pgraph_reg_w(pg, NV_PGRAPH_COLORKEYCOLOR0 + slot * 4, parameter);
}

DEF_METHOD_INC(NV097, SET_VIEWPORT_SCALE)
{
    int slot = (method - NV097_SET_VIEWPORT_SCALE) / 4;
    pg->vsh_constants[NV_IGRAPH_XF_XFCTX_VPSCL][slot] = parameter;
    pg->vsh_constants_dirty[NV_IGRAPH_XF_XFCTX_VPSCL] = true;
    pgraph_mark_uniforms_dirty(pg);
}

DEF_METHOD_INC(NV097, SET_TRANSFORM_PROGRAM)
{
    int slot = (method - NV097_SET_TRANSFORM_PROGRAM) / 4;

    int program_load = PG_GET_MASK(NV_PGRAPH_CHEOPS_OFFSET,
                                NV_PGRAPH_CHEOPS_OFFSET_PROG_LD_PTR);

    assert(program_load < NV2A_MAX_TRANSFORM_PROGRAM_LENGTH);
    pg->program_data[program_load][slot%4] = parameter;
    pg->program_data_dirty = true;
    pg->vsh_carry_cache_dirty = true;

    if (slot % 4 == 3) {
        PG_SET_MASK(NV_PGRAPH_CHEOPS_OFFSET,
                 NV_PGRAPH_CHEOPS_OFFSET_PROG_LD_PTR, program_load+1);
    }
}

/* One constant word: CONST_LD_PTR's row, element slot % 4 */
static inline void set_transform_constant_word(PGRAPHState *pg, int slot,
                                               uint32_t parameter)
{
    int const_load = PG_GET_MASK(NV_PGRAPH_CHEOPS_OFFSET,
                                 NV_PGRAPH_CHEOPS_OFFSET_CONST_LD_PTR);

    assert(const_load < NV2A_VERTEXSHADER_CONSTANTS);
    if (parameter != pg->vsh_constants[const_load][slot % 4]) {
        pg->vsh_constants_dirty[const_load] = true;
        pgraph_mark_uniforms_dirty(pg);
    }
    pg->vsh_constants[const_load][slot % 4] = parameter;

    if (slot % 4 == 3) {
        PG_SET_MASK(NV_PGRAPH_CHEOPS_OFFSET,
                    NV_PGRAPH_CHEOPS_OFFSET_CONST_LD_PTR, const_load + 1);
    }
}

/*
 * Constant uploads come 32 words a command, and skinning rewrites most
 * rows every draw: a large model's ~14K words a flip went one at a time
 * with a compare and branch each. Whole rows (4 aligned words) compare and
 * store as one, with the word path's CONST_LD_PTR advance and dirty marks
 * per row; unaligned heads and tails take the word path.
 */
DEF_METHOD(NV097, SET_TRANSFORM_CONSTANT)
{
    if (!inc) {
        set_transform_constant_word(
            pg, (method - NV097_SET_TRANSFORM_CONSTANT) / 4, parameter);
        return;
    }
    size_t count = MIN(num_words_available,
                       (METHOD_RANGE_END_NAME(NV097, SET_TRANSFORM_CONSTANT) -
                        method) / 4);
    size_t i = 0;
    while (i < count) {
        int slot = (method - NV097_SET_TRANSFORM_CONSTANT) / 4;
        if (slot % 4 || count - i < 4) {
            uint32_t word = ldl_le_p(parameters + i);
            if (i) {
                pgraph_method_log(subchannel, NV_KELVIN_PRIMITIVE, method, word);
            }
            set_transform_constant_word(pg, slot, word);
            i++;
            method += 4;
            continue;
        }
        int const_load = PG_GET_MASK(NV_PGRAPH_CHEOPS_OFFSET,
                                     NV_PGRAPH_CHEOPS_OFFSET_CONST_LD_PTR);
        assert(const_load < NV2A_VERTEXSHADER_CONSTANTS);
        uint32_t v[4];
        for (int k = 0; k < 4; k++) {
            v[k] = ldl_le_p(parameters + i + k);
            if (i + k) {
                pgraph_method_log(subchannel, NV_KELVIN_PRIMITIVE,
                                  method + 4 * k, v[k]);
            }
        }
        uint32_t *row = pg->vsh_constants[const_load];
        if ((v[0] ^ row[0]) | (v[1] ^ row[1]) | (v[2] ^ row[2]) |
            (v[3] ^ row[3])) {
            pg->vsh_constants_dirty[const_load] = true;
            pgraph_mark_uniforms_dirty(pg);
            memcpy(row, v, sizeof(v));
        }
        PG_SET_MASK(NV_PGRAPH_CHEOPS_OFFSET,
                    NV_PGRAPH_CHEOPS_OFFSET_CONST_LD_PTR, const_load + 1);
        i += 4;
        method += 16;
    }
    *num_words_consumed = count;
}

DEF_METHOD_INC(NV097, SET_VERTEX3F)
{
    int slot = (method - NV097_SET_VERTEX3F) / 4;
    VertexAttribute *attribute =
        &pg->vertex_attributes[NV2A_VERTEX_ATTR_POSITION];
    pgraph_allocate_inline_buffer_vertices(pg, NV2A_VERTEX_ATTR_POSITION);
    attribute->inline_value[slot] = *(float*)&parameter;
    attribute->inline_value[3] = 1.0f;
    if (slot == 2) {
        pgraph_finish_inline_buffer_vertex(pg);
    }
}

/* Handles NV097_SET_BACK_LIGHT_* */
DEF_METHOD_INC(NV097, SET_BACK_LIGHT_AMBIENT_COLOR)
{
    int slot = (method - NV097_SET_BACK_LIGHT_AMBIENT_COLOR) / 4;
    unsigned int part = NV097_SET_BACK_LIGHT_AMBIENT_COLOR / 4 + slot % 16;
    slot /= 16; /* [Light index] */
    assert(slot < 8);
    switch(part * 4) {
    case NV097_SET_BACK_LIGHT_AMBIENT_COLOR ...
            NV097_SET_BACK_LIGHT_AMBIENT_COLOR + 8:
        part -= NV097_SET_BACK_LIGHT_AMBIENT_COLOR / 4;
        pg->ltctxb[NV_IGRAPH_XF_LTCTXB_L0_BAMB + slot*6][part] = parameter;
        pg->ltctxb_dirty[NV_IGRAPH_XF_LTCTXB_L0_BAMB + slot*6] = true;
        pgraph_mark_uniforms_dirty(pg);
        break;
    case NV097_SET_BACK_LIGHT_DIFFUSE_COLOR ...
            NV097_SET_BACK_LIGHT_DIFFUSE_COLOR + 8:
        part -= NV097_SET_BACK_LIGHT_DIFFUSE_COLOR / 4;
        pg->ltctxb[NV_IGRAPH_XF_LTCTXB_L0_BDIF + slot*6][part] = parameter;
        pg->ltctxb_dirty[NV_IGRAPH_XF_LTCTXB_L0_BDIF + slot*6] = true;
        pgraph_mark_uniforms_dirty(pg);
        break;
    case NV097_SET_BACK_LIGHT_SPECULAR_COLOR ...
            NV097_SET_BACK_LIGHT_SPECULAR_COLOR + 8:
        part -= NV097_SET_BACK_LIGHT_SPECULAR_COLOR / 4;
        pg->ltctxb[NV_IGRAPH_XF_LTCTXB_L0_BSPC + slot*6][part] = parameter;
        pg->ltctxb_dirty[NV_IGRAPH_XF_LTCTXB_L0_BSPC + slot*6] = true;
        pgraph_mark_uniforms_dirty(pg);
        break;
    default:
        assert(!"Invalid back light type");
        break;
    }
}

/* Handles all the light source props except for NV097_SET_BACK_LIGHT_* */
DEF_METHOD_INC(NV097, SET_LIGHT_AMBIENT_COLOR)
{
    int slot = (method - NV097_SET_LIGHT_AMBIENT_COLOR) / 4;
    unsigned int part = NV097_SET_LIGHT_AMBIENT_COLOR / 4 + slot % 32;
    slot /= 32; /* [Light index] */
    assert(slot < 8);
    switch(part * 4) {
    case NV097_SET_LIGHT_AMBIENT_COLOR ...
            NV097_SET_LIGHT_AMBIENT_COLOR + 8:
        part -= NV097_SET_LIGHT_AMBIENT_COLOR / 4;
        pg->ltctxb[NV_IGRAPH_XF_LTCTXB_L0_AMB + slot*6][part] = parameter;
        pg->ltctxb_dirty[NV_IGRAPH_XF_LTCTXB_L0_AMB + slot*6] = true;
        pgraph_mark_uniforms_dirty(pg);
        break;
    case NV097_SET_LIGHT_DIFFUSE_COLOR ...
           NV097_SET_LIGHT_DIFFUSE_COLOR + 8:
        part -= NV097_SET_LIGHT_DIFFUSE_COLOR / 4;
        pg->ltctxb[NV_IGRAPH_XF_LTCTXB_L0_DIF + slot*6][part] = parameter;
        pg->ltctxb_dirty[NV_IGRAPH_XF_LTCTXB_L0_DIF + slot*6] = true;
        pgraph_mark_uniforms_dirty(pg);
        break;
    case NV097_SET_LIGHT_SPECULAR_COLOR ...
            NV097_SET_LIGHT_SPECULAR_COLOR + 8:
        part -= NV097_SET_LIGHT_SPECULAR_COLOR / 4;
        pg->ltctxb[NV_IGRAPH_XF_LTCTXB_L0_SPC + slot*6][part] = parameter;
        pg->ltctxb_dirty[NV_IGRAPH_XF_LTCTXB_L0_SPC + slot*6] = true;
        pgraph_mark_uniforms_dirty(pg);
        break;
    case NV097_SET_LIGHT_LOCAL_RANGE:
        pg->ltc1[NV_IGRAPH_XF_LTC1_r0 + slot][0] = parameter;
        pg->ltc1_dirty[NV_IGRAPH_XF_LTC1_r0 + slot] = true;
        pgraph_mark_uniforms_dirty(pg);
        break;
    case NV097_SET_LIGHT_INFINITE_HALF_VECTOR ...
            NV097_SET_LIGHT_INFINITE_HALF_VECTOR + 8:
        part -= NV097_SET_LIGHT_INFINITE_HALF_VECTOR / 4;
        pg->light_infinite_half_vector[slot][part] = *(float*)&parameter;
        pgraph_mark_uniforms_dirty(pg);
        break;
    case NV097_SET_LIGHT_INFINITE_DIRECTION ...
            NV097_SET_LIGHT_INFINITE_DIRECTION + 8:
        part -= NV097_SET_LIGHT_INFINITE_DIRECTION / 4;
        pg->light_infinite_direction[slot][part] = *(float*)&parameter;
        pgraph_mark_uniforms_dirty(pg);
        break;
    case NV097_SET_LIGHT_SPOT_FALLOFF ...
            NV097_SET_LIGHT_SPOT_FALLOFF + 8:
        part -= NV097_SET_LIGHT_SPOT_FALLOFF / 4;
        pg->ltctxa[NV_IGRAPH_XF_LTCTXA_L0_K + slot*2][part] = parameter;
        pg->ltctxa_dirty[NV_IGRAPH_XF_LTCTXA_L0_K + slot*2] = true;
        pgraph_mark_uniforms_dirty(pg);
        break;
    case NV097_SET_LIGHT_SPOT_DIRECTION ...
            NV097_SET_LIGHT_SPOT_DIRECTION + 12:
        part -= NV097_SET_LIGHT_SPOT_DIRECTION / 4;
        pg->ltctxa[NV_IGRAPH_XF_LTCTXA_L0_SPT + slot*2][part] = parameter;
        pg->ltctxa_dirty[NV_IGRAPH_XF_LTCTXA_L0_SPT + slot*2] = true;
        pgraph_mark_uniforms_dirty(pg);
        break;
    case NV097_SET_LIGHT_LOCAL_POSITION ...
            NV097_SET_LIGHT_LOCAL_POSITION + 8:
        part -= NV097_SET_LIGHT_LOCAL_POSITION / 4;
        pg->light_local_position[slot][part] = *(float*)&parameter;
        pgraph_mark_uniforms_dirty(pg);
        break;
    case NV097_SET_LIGHT_LOCAL_ATTENUATION ...
            NV097_SET_LIGHT_LOCAL_ATTENUATION + 8:
        part -= NV097_SET_LIGHT_LOCAL_ATTENUATION / 4;
        pg->light_local_attenuation[slot][part] = *(float*)&parameter;
        pgraph_mark_uniforms_dirty(pg);
        break;
    default:
        assert(!"Invalid light source prop or unhandled back light prop");
        break;
    }
}

DEF_METHOD_INC(NV097, SET_VERTEX4F)
{
    int slot = (method - NV097_SET_VERTEX4F) / 4;
    VertexAttribute *attribute =
        &pg->vertex_attributes[NV2A_VERTEX_ATTR_POSITION];
    pgraph_allocate_inline_buffer_vertices(pg, NV2A_VERTEX_ATTR_POSITION);
    attribute->inline_value[slot] = *(float*)&parameter;
    if (slot == 3) {
        pgraph_finish_inline_buffer_vertex(pg);
    }
}

DEF_METHOD(NV097, SET_FOG_COORD)
{
    VertexAttribute *attribute = &pg->vertex_attributes[NV2A_VERTEX_ATTR_FOG];
    pgraph_allocate_inline_buffer_vertices(pg, NV2A_VERTEX_ATTR_FOG);
    attribute->inline_value[0] = *(float*)&parameter;
    attribute->inline_value[1] = attribute->inline_value[0];
    attribute->inline_value[2] = attribute->inline_value[0];
    attribute->inline_value[3] = attribute->inline_value[0];
}

DEF_METHOD(NV097, SET_WEIGHT1F)
{
    VertexAttribute *attribute = &pg->vertex_attributes[NV2A_VERTEX_ATTR_WEIGHT];
    pgraph_allocate_inline_buffer_vertices(pg, NV2A_VERTEX_ATTR_WEIGHT);
    attribute->inline_value[0] = *(float*)&parameter;
    attribute->inline_value[1] = 0.f;
    attribute->inline_value[2] = 0.f;
    attribute->inline_value[3] = 1.f;
}

DEF_METHOD_INC(NV097, SET_NORMAL3S)
{
    int slot = (method - NV097_SET_NORMAL3S) / 4;
    unsigned int part = slot % 2;
    VertexAttribute *attribute =
        &pg->vertex_attributes[NV2A_VERTEX_ATTR_NORMAL];
    pgraph_allocate_inline_buffer_vertices(pg, NV2A_VERTEX_ATTR_NORMAL);
    int16_t val = parameter & 0xFFFF;
    attribute->inline_value[part * 2 + 0] = MAX(-1.0f, (float)val / 32767.0f);
    val = parameter >> 16;
    attribute->inline_value[part * 2 + 1] = MAX(-1.0f, (float)val / 32767.0f);
}

#define SET_VERTEX_ATTRIBUTE_4S(command, attr_index)                     \
    do {                                                                   \
        int slot = (method - (command)) / 4;                               \
        unsigned int part = slot % 2;                                      \
        VertexAttribute *attribute = &pg->vertex_attributes[(attr_index)]; \
        pgraph_allocate_inline_buffer_vertices(pg, (attr_index));          \
        attribute->inline_value[part * 2 + 0] =                            \
            (float)(int16_t)(parameter & 0xFFFF);                          \
        attribute->inline_value[part * 2 + 1] =                            \
            (float)(int16_t)(parameter >> 16);                             \
    } while (0)

DEF_METHOD_INC(NV097, SET_TEXCOORD0_4S)
{
    SET_VERTEX_ATTRIBUTE_4S(NV097_SET_TEXCOORD0_4S, NV2A_VERTEX_ATTR_TEXTURE0);
}

DEF_METHOD_INC(NV097, SET_TEXCOORD1_4S)
{
    SET_VERTEX_ATTRIBUTE_4S(NV097_SET_TEXCOORD1_4S, NV2A_VERTEX_ATTR_TEXTURE1);
}

DEF_METHOD_INC(NV097, SET_TEXCOORD2_4S)
{
    SET_VERTEX_ATTRIBUTE_4S(NV097_SET_TEXCOORD2_4S, NV2A_VERTEX_ATTR_TEXTURE2);
}

DEF_METHOD_INC(NV097, SET_TEXCOORD3_4S)
{
    SET_VERTEX_ATTRIBUTE_4S(NV097_SET_TEXCOORD3_4S, NV2A_VERTEX_ATTR_TEXTURE3);
}

#undef SET_VERTEX_ATTRIBUTE_4S

#define SET_VERTEX_ATRIBUTE_TEX_2S(attr_index)                             \
    do {                                                                   \
        VertexAttribute *attribute = &pg->vertex_attributes[(attr_index)]; \
        pgraph_allocate_inline_buffer_vertices(pg, (attr_index));          \
        attribute->inline_value[0] = (float)(int16_t)(parameter & 0xFFFF); \
        attribute->inline_value[1] = (float)(int16_t)(parameter >> 16);    \
        attribute->inline_value[2] = 0.0f;                                 \
        attribute->inline_value[3] = 1.0f;                                 \
    } while (0)

DEF_METHOD_INC(NV097, SET_TEXCOORD0_2S)
{
    SET_VERTEX_ATRIBUTE_TEX_2S(NV2A_VERTEX_ATTR_TEXTURE0);
}

DEF_METHOD_INC(NV097, SET_TEXCOORD1_2S)
{
    SET_VERTEX_ATRIBUTE_TEX_2S(NV2A_VERTEX_ATTR_TEXTURE1);
}

DEF_METHOD_INC(NV097, SET_TEXCOORD2_2S)
{
    SET_VERTEX_ATRIBUTE_TEX_2S(NV2A_VERTEX_ATTR_TEXTURE2);
}

DEF_METHOD_INC(NV097, SET_TEXCOORD3_2S)
{
    SET_VERTEX_ATRIBUTE_TEX_2S(NV2A_VERTEX_ATTR_TEXTURE3);
}

#undef SET_VERTEX_ATRIBUTE_TEX_2S

#define SET_VERTEX_COLOR_3F(command, attr_index)                           \
    do {                                                                   \
        int slot = (method - (command)) / 4;                               \
        VertexAttribute *attribute = &pg->vertex_attributes[(attr_index)]; \
        pgraph_allocate_inline_buffer_vertices(pg, (attr_index));          \
        attribute->inline_value[slot] = *(float*)&parameter;               \
        attribute->inline_value[3] = 1.0f;                                 \
    } while (0)

DEF_METHOD_INC(NV097, SET_DIFFUSE_COLOR3F)
{
    SET_VERTEX_COLOR_3F(NV097_SET_DIFFUSE_COLOR3F, NV2A_VERTEX_ATTR_DIFFUSE);
}

DEF_METHOD_INC(NV097, SET_SPECULAR_COLOR3F)
{
    SET_VERTEX_COLOR_3F(NV097_SET_SPECULAR_COLOR3F, NV2A_VERTEX_ATTR_SPECULAR);
}

#undef SET_VERTEX_COLOR_3F

#define SET_VERTEX_ATTRIBUTE_F(command, attr_index)                        \
    do {                                                                   \
        int slot = (method - (command)) / 4;                               \
        VertexAttribute *attribute = &pg->vertex_attributes[(attr_index)]; \
        pgraph_allocate_inline_buffer_vertices(pg, (attr_index));          \
        attribute->inline_value[slot] = *(float*)&parameter;               \
    } while (0)

DEF_METHOD_INC(NV097, SET_NORMAL3F)
{
    SET_VERTEX_ATTRIBUTE_F(NV097_SET_NORMAL3F, NV2A_VERTEX_ATTR_NORMAL);
}

DEF_METHOD_INC(NV097, SET_DIFFUSE_COLOR4F)
{
    SET_VERTEX_ATTRIBUTE_F(NV097_SET_DIFFUSE_COLOR4F, NV2A_VERTEX_ATTR_DIFFUSE);
}

DEF_METHOD_INC(NV097, SET_SPECULAR_COLOR4F)
{
    SET_VERTEX_ATTRIBUTE_F(NV097_SET_SPECULAR_COLOR4F,
                           NV2A_VERTEX_ATTR_SPECULAR);
}

DEF_METHOD_INC(NV097, SET_TEXCOORD0_4F)
{
    SET_VERTEX_ATTRIBUTE_F(NV097_SET_TEXCOORD0_4F, NV2A_VERTEX_ATTR_TEXTURE0);
}

DEF_METHOD_INC(NV097, SET_TEXCOORD1_4F)
{
    SET_VERTEX_ATTRIBUTE_F(NV097_SET_TEXCOORD1_4F, NV2A_VERTEX_ATTR_TEXTURE1);
}

DEF_METHOD_INC(NV097, SET_TEXCOORD2_4F)
{
    SET_VERTEX_ATTRIBUTE_F(NV097_SET_TEXCOORD2_4F, NV2A_VERTEX_ATTR_TEXTURE2);
}

DEF_METHOD_INC(NV097, SET_TEXCOORD3_4F)
{
    SET_VERTEX_ATTRIBUTE_F(NV097_SET_TEXCOORD3_4F, NV2A_VERTEX_ATTR_TEXTURE3);
}

DEF_METHOD_INC(NV097, SET_WEIGHT4F)
{
    SET_VERTEX_ATTRIBUTE_F(NV097_SET_WEIGHT4F, NV2A_VERTEX_ATTR_WEIGHT);
}

#undef SET_VERTEX_ATTRIBUTE_F

DEF_METHOD_INC(NV097, SET_WEIGHT2F)
{
    int slot = (method - NV097_SET_WEIGHT2F) / 4;
    VertexAttribute *attribute =
        &pg->vertex_attributes[NV2A_VERTEX_ATTR_WEIGHT];
    pgraph_allocate_inline_buffer_vertices(pg, NV2A_VERTEX_ATTR_WEIGHT);
    attribute->inline_value[slot] = *(float*)&parameter;
    attribute->inline_value[2] = 0.0f;
    attribute->inline_value[3] = 1.0f;
}

DEF_METHOD_INC(NV097, SET_WEIGHT3F)
{
    int slot = (method - NV097_SET_WEIGHT3F) / 4;
    VertexAttribute *attribute =
        &pg->vertex_attributes[NV2A_VERTEX_ATTR_WEIGHT];
    pgraph_allocate_inline_buffer_vertices(pg, NV2A_VERTEX_ATTR_WEIGHT);
    attribute->inline_value[slot] = *(float*)&parameter;
    attribute->inline_value[3] = 1.0f;
}

#define SET_VERTEX_ATRIBUTE_TEX_2F(command, attr_index)                    \
    do {                                                                   \
        int slot = (method - (command)) / 4;                               \
        VertexAttribute *attribute = &pg->vertex_attributes[(attr_index)]; \
        pgraph_allocate_inline_buffer_vertices(pg, (attr_index));          \
        attribute->inline_value[slot] = *(float*)&parameter;               \
        attribute->inline_value[2] = 0.0f;                                 \
        attribute->inline_value[3] = 1.0f;                                 \
    } while (0)

DEF_METHOD_INC(NV097, SET_TEXCOORD0_2F)
{
    SET_VERTEX_ATRIBUTE_TEX_2F(NV097_SET_TEXCOORD0_2F,
                               NV2A_VERTEX_ATTR_TEXTURE0);
}

DEF_METHOD_INC(NV097, SET_TEXCOORD1_2F)
{
    SET_VERTEX_ATRIBUTE_TEX_2F(NV097_SET_TEXCOORD1_2F,
                               NV2A_VERTEX_ATTR_TEXTURE1);
}

DEF_METHOD_INC(NV097, SET_TEXCOORD2_2F)
{
    SET_VERTEX_ATRIBUTE_TEX_2F(NV097_SET_TEXCOORD2_2F,
                               NV2A_VERTEX_ATTR_TEXTURE2);
}

DEF_METHOD_INC(NV097, SET_TEXCOORD3_2F)
{
    SET_VERTEX_ATRIBUTE_TEX_2F(NV097_SET_TEXCOORD3_2F,
                               NV2A_VERTEX_ATTR_TEXTURE3);
}

#undef SET_VERTEX_ATRIBUTE_TEX_2F

#define SET_VERTEX_ATTRIBUTE_4UB(command, attr_index)                       \
    do {                                                                   \
        VertexAttribute *attribute = &pg->vertex_attributes[(attr_index)]; \
        pgraph_allocate_inline_buffer_vertices(pg, (attr_index));          \
        attribute->inline_value[0] = (parameter & 0xFF) / 255.0f;          \
        attribute->inline_value[1] = ((parameter >> 8) & 0xFF) / 255.0f;   \
        attribute->inline_value[2] = ((parameter >> 16) & 0xFF) / 255.0f;  \
        attribute->inline_value[3] = ((parameter >> 24) & 0xFF) / 255.0f;  \
    } while (0)

DEF_METHOD_INC(NV097, SET_DIFFUSE_COLOR4UB)
{
    SET_VERTEX_ATTRIBUTE_4UB(NV097_SET_DIFFUSE_COLOR4UB,
                             NV2A_VERTEX_ATTR_DIFFUSE);
}

DEF_METHOD_INC(NV097, SET_SPECULAR_COLOR4UB)
{
    SET_VERTEX_ATTRIBUTE_4UB(NV097_SET_SPECULAR_COLOR4UB,
                             NV2A_VERTEX_ATTR_SPECULAR);
}

#undef SET_VERTEX_ATTRIBUTE_4UB

DEF_METHOD_INC(NV097, SET_VERTEX_DATA_ARRAY_FORMAT)
{
    int slot = (method - NV097_SET_VERTEX_DATA_ARRAY_FORMAT) / 4;
    VertexAttribute *attr = &pg->vertex_attributes[slot];
    attr->format = GET_MASK(parameter, NV097_SET_VERTEX_DATA_ARRAY_FORMAT_TYPE);
    attr->count = GET_MASK(parameter, NV097_SET_VERTEX_DATA_ARRAY_FORMAT_SIZE);
    attr->stride = GET_MASK(parameter,
                            NV097_SET_VERTEX_DATA_ARRAY_FORMAT_STRIDE);

    NV2A_DPRINTF("vertex data array format=%d, count=%d, stride=%d\n",
                 attr->format, attr->count, attr->stride);

    switch (attr->format) {
    case NV097_SET_VERTEX_DATA_ARRAY_FORMAT_TYPE_UB_D3D:
        attr->size = 1;
        assert(attr->count == 4);
        break;
    case NV097_SET_VERTEX_DATA_ARRAY_FORMAT_TYPE_UB_OGL:
        attr->size = 1;
        break;
    case NV097_SET_VERTEX_DATA_ARRAY_FORMAT_TYPE_S1:
        attr->size = 2;
        break;
    case NV097_SET_VERTEX_DATA_ARRAY_FORMAT_TYPE_F:
        attr->size = 4;
        break;
    case NV097_SET_VERTEX_DATA_ARRAY_FORMAT_TYPE_S32K:
        attr->size = 2;
        break;
    case NV097_SET_VERTEX_DATA_ARRAY_FORMAT_TYPE_CMP:
        /* 3 signed, normalized components packed in 32-bits. (11,11,10) */
        attr->size = 4;
        assert(attr->count == 1);
        break;
    default:
        fprintf(stderr, "Unknown vertex type: 0x%x\n", attr->format);
        assert(!"Unknown vertex type");
        break;
    }

    if (attr->format == NV097_SET_VERTEX_DATA_ARRAY_FORMAT_TYPE_CMP) {
        pg->compressed_attrs |= (1 << slot);
    } else {
        pg->compressed_attrs &= ~(1 << slot);
    }
}

DEF_METHOD_INC(NV097, SET_VERTEX_DATA_ARRAY_OFFSET)
{
    int slot = (method - NV097_SET_VERTEX_DATA_ARRAY_OFFSET) / 4;

    pg->vertex_attributes[slot].dma_select = parameter & 0x80000000;
    pg->vertex_attributes[slot].offset = parameter & 0x7fffffff;
}

DEF_METHOD(NV097, SET_LOGIC_OP_ENABLE)
{
    PG_SET_MASK(NV_PGRAPH_BLEND, NV_PGRAPH_BLEND_LOGICOP_ENABLE,
             parameter);
}

DEF_METHOD(NV097, SET_LOGIC_OP)
{
    PG_SET_MASK(NV_PGRAPH_BLEND, NV_PGRAPH_BLEND_LOGICOP,
             parameter & 0xF);
}

DEF_METHOD(NV097, CLEAR_REPORT_VALUE)
{
    d->pgraph.renderer->ops.clear_report_value(d);
}

DEF_METHOD(NV097, SET_ZPASS_PIXEL_COUNT_ENABLE)
{
    pg->zpass_pixel_count_enable = parameter;
}

DEF_METHOD(NV097, GET_REPORT)
{
    uint8_t type = GET_MASK(parameter, NV097_GET_REPORT_TYPE);
    assert(type == NV097_GET_REPORT_TYPE_ZPASS_PIXEL_CNT);

    if (unlikely(pg->gc_on)) {
        nv2a_gc_report(pg, pgraph_report_vram_offset(d, parameter));
    }
    d->pgraph.renderer->ops.get_report(d, parameter);
}

DEF_METHOD_INC(NV097, SET_EYE_DIRECTION)
{
    int slot = (method - NV097_SET_EYE_DIRECTION) / 4;
    pg->ltctxa[NV_IGRAPH_XF_LTCTXA_EYED][slot] = parameter;
    pg->ltctxa_dirty[NV_IGRAPH_XF_LTCTXA_EYED] = true;
    pgraph_mark_uniforms_dirty(pg);
}

DEF_METHOD(NV097, SET_BEGIN_END)
{
    if (parameter == NV097_SET_BEGIN_END_OP_END) {
        if (pg->primitive_mode == PRIM_TYPE_INVALID) {
            NV2A_DPRINTF("End without Begin!\n");
            pgraph_reset_inline_buffers(pg);
            return;
        }
        nv2a_profile_inc_counter(NV2A_PROF_BEGIN_ENDS);
        if (unlikely(pg->gc_on)) {
            nv2a_gc_end(pg);
        }
        d->pgraph.renderer->ops.draw_end(d);
        pgraph_reset_inline_buffers(pg);
        pg->primitive_mode = PRIM_TYPE_INVALID;
    } else {
        if (pg->primitive_mode != PRIM_TYPE_INVALID) {
            NV2A_DPRINTF("Begin without End!\n");
            return;
        }
        assert(parameter <= NV097_SET_BEGIN_END_OP_POLYGON);
        if (unlikely(pg->gc_on)) {
            nv2a_gc_begin(pg);
        }
        pg->primitive_mode = parameter;
        pgraph_reset_inline_buffers(pg);
        d->pgraph.renderer->ops.draw_begin(d);
    }
}

DEF_METHOD(NV097, SET_TEXTURE_OFFSET)
{
    int slot = (method - NV097_SET_TEXTURE_OFFSET) / 64;
    pgraph_reg_w(pg, NV_PGRAPH_TEXOFFSET0 + slot * 4, parameter);
    pg->texture_dirty[slot] = true;
}

DEF_METHOD(NV097, SET_TEXTURE_FORMAT)
{
    int slot = (method - NV097_SET_TEXTURE_FORMAT) / 64;

    bool dma_select =
        GET_MASK(parameter, NV097_SET_TEXTURE_FORMAT_CONTEXT_DMA) == 2;
    bool cubemap =
        GET_MASK(parameter, NV097_SET_TEXTURE_FORMAT_CUBEMAP_ENABLE);
    unsigned int border_source =
        GET_MASK(parameter, NV097_SET_TEXTURE_FORMAT_BORDER_SOURCE);
    unsigned int dimensionality =
        GET_MASK(parameter, NV097_SET_TEXTURE_FORMAT_DIMENSIONALITY);
    unsigned int color_format =
        GET_MASK(parameter, NV097_SET_TEXTURE_FORMAT_COLOR);
    unsigned int levels =
        GET_MASK(parameter, NV097_SET_TEXTURE_FORMAT_MIPMAP_LEVELS);
    unsigned int log_width =
        GET_MASK(parameter, NV097_SET_TEXTURE_FORMAT_BASE_SIZE_U);
    unsigned int log_height =
        GET_MASK(parameter, NV097_SET_TEXTURE_FORMAT_BASE_SIZE_V);
    unsigned int log_depth =
        GET_MASK(parameter, NV097_SET_TEXTURE_FORMAT_BASE_SIZE_P);

    unsigned int reg = NV_PGRAPH_TEXFMT0 + slot * 4;
    PG_SET_MASK(reg, NV_PGRAPH_TEXFMT0_CONTEXT_DMA, dma_select);
    PG_SET_MASK(reg, NV_PGRAPH_TEXFMT0_CUBEMAPENABLE, cubemap);
    PG_SET_MASK(reg, NV_PGRAPH_TEXFMT0_BORDER_SOURCE, border_source);
    PG_SET_MASK(reg, NV_PGRAPH_TEXFMT0_DIMENSIONALITY, dimensionality);
    PG_SET_MASK(reg, NV_PGRAPH_TEXFMT0_COLOR, color_format);
    PG_SET_MASK(reg, NV_PGRAPH_TEXFMT0_MIPMAP_LEVELS, levels);
    PG_SET_MASK(reg, NV_PGRAPH_TEXFMT0_BASE_SIZE_U, log_width);
    PG_SET_MASK(reg, NV_PGRAPH_TEXFMT0_BASE_SIZE_V, log_height);
    PG_SET_MASK(reg, NV_PGRAPH_TEXFMT0_BASE_SIZE_P, log_depth);

    pg->texture_dirty[slot] = true;
}

DEF_METHOD(NV097, SET_TEXTURE_CONTROL0)
{
    int slot = (method - NV097_SET_TEXTURE_CONTROL0) / 64;
    pgraph_reg_w(pg, NV_PGRAPH_TEXCTL0_0 + slot*4, parameter);
    pg->texture_dirty[slot] = true;
}

DEF_METHOD(NV097, SET_TEXTURE_CONTROL1)
{
    int slot = (method - NV097_SET_TEXTURE_CONTROL1) / 64;
    pgraph_reg_w(pg, NV_PGRAPH_TEXCTL1_0 + slot*4, parameter);
    pg->texture_dirty[slot] = true;
}

DEF_METHOD(NV097, SET_TEXTURE_FILTER)
{
    int slot = (method - NV097_SET_TEXTURE_FILTER) / 64;
    pgraph_reg_w(pg, NV_PGRAPH_TEXFILTER0 + slot * 4, parameter);
    pg->texture_dirty[slot] = true;
}

DEF_METHOD(NV097, SET_TEXTURE_IMAGE_RECT)
{
    int slot = (method - NV097_SET_TEXTURE_IMAGE_RECT) / 64;
    pgraph_reg_w(pg, NV_PGRAPH_TEXIMAGERECT0 + slot * 4, parameter);
    pg->texture_dirty[slot] = true;
}

DEF_METHOD(NV097, SET_TEXTURE_PALETTE)
{
    int slot = (method - NV097_SET_TEXTURE_PALETTE) / 64;

    bool dma_select =
        GET_MASK(parameter, NV097_SET_TEXTURE_PALETTE_CONTEXT_DMA) == 1;
    unsigned int length =
        GET_MASK(parameter, NV097_SET_TEXTURE_PALETTE_LENGTH);
    unsigned int offset =
        GET_MASK(parameter, NV097_SET_TEXTURE_PALETTE_OFFSET);

    unsigned int reg = NV_PGRAPH_TEXPALETTE0 + slot * 4;
    PG_SET_MASK(reg, NV_PGRAPH_TEXPALETTE0_CONTEXT_DMA, dma_select);
    PG_SET_MASK(reg, NV_PGRAPH_TEXPALETTE0_LENGTH, length);
    PG_SET_MASK(reg, NV_PGRAPH_TEXPALETTE0_OFFSET, offset);

    pg->texture_dirty[slot] = true;
}

DEF_METHOD(NV097, SET_TEXTURE_BORDER_COLOR)
{
    int slot = (method - NV097_SET_TEXTURE_BORDER_COLOR) / 64;
    unsigned int reg = NV_PGRAPH_BORDERCOLOR0 + slot * 4;
    /* The sampler's border (custom, or whether the shader emulates it) is
     * chosen at a rebind; the colour itself is a uniform. */
    if (pgraph_reg_r(pg, reg) != parameter) {
        pg->texture_dirty[slot] = true;
    }
    pgraph_reg_w(pg, reg, parameter);
}

DEF_METHOD(NV097, SET_TEXTURE_SET_BUMP_ENV_MAT)
{
    int slot = (method - NV097_SET_TEXTURE_SET_BUMP_ENV_MAT) / 4;
    if (slot < 16) {
        /* discard */
        return;
    }

    slot -= 16;
    const int swizzle[4] = { NV_PGRAPH_BUMPMAT00, NV_PGRAPH_BUMPMAT01,
                             NV_PGRAPH_BUMPMAT11, NV_PGRAPH_BUMPMAT10 };
    pgraph_reg_w(pg, swizzle[slot % 4] + slot / 4, parameter);
}

DEF_METHOD(NV097, SET_TEXTURE_SET_BUMP_ENV_SCALE)
{
    int slot = (method - NV097_SET_TEXTURE_SET_BUMP_ENV_SCALE) / 64;
    if (slot == 0) {
        /* discard */
        return;
    }

    slot--;
    pgraph_reg_w(pg, NV_PGRAPH_BUMPSCALE1 + slot * 4, parameter);
}

DEF_METHOD(NV097, SET_TEXTURE_SET_BUMP_ENV_OFFSET)
{
    int slot = (method - NV097_SET_TEXTURE_SET_BUMP_ENV_OFFSET) / 64;
    if (slot == 0) {
        /* discard */
        return;
    }

    slot--;
    pgraph_reg_w(pg, NV_PGRAPH_BUMPOFFSET1 + slot * 4, parameter);
}

static void pgraph_expand_draw_arrays(NV2AState *d)
{
    PGRAPHState *pg = &d->pgraph;
    uint32_t start = pg->draw_arrays_start[pg->draw_arrays_length - 1];
    uint32_t count = pg->draw_arrays_count[pg->draw_arrays_length - 1];

    /* Render any previously squashed DRAW_ARRAYS calls. This case would be
     * triggered if a set of BEGIN+DA+END triplets is followed by the
     * BEGIN+DA+ARRAY_ELEMENT+... chain that caused this expansion. */
    if (pg->draw_arrays_length > 1) {
        d->pgraph.renderer->ops.flush_draw(d);
        pgraph_reset_inline_buffers(pg);
    }
    assert((pg->inline_elements_length + count) < NV2A_MAX_BATCH_LENGTH);
    if (count) {
        pgraph_note_inline_elements(pg, pg->inline_elements_length, start,
                                    start + count - 1);
    }
    for (unsigned int i = 0; i < count; i++) {
        pg->inline_elements[pg->inline_elements_length++] = start + i;
    }

    pgraph_reset_draw_arrays(pg);
}

void pgraph_check_within_begin_end_block(PGRAPHState *pg)
{
    if (pg->primitive_mode == PRIM_TYPE_INVALID) {
        NV2A_DPRINTF("Vertex data being sent outside of begin/end block!\n");
    }
}

/*
 * A command's index pairs in one call: pgraph_method_non_inc ran the body
 * per word, which re-read draw_arrays_length and stored
 * inline_elements_length between the two index stores (a uint32 store
 * may alias it). Nothing below sets draw_arrays_length, so one expansion
 * up front is the per-word test's, and the bound covers the whole run.
 * An inc command's one word is `parameter`, the value the threaded pusher
 * read before its frozen-ring check (pfifo_frozen_lookup), as the
 * per-word path used; a non-inc run reads parameters[0..n), as it did.
 * Per-word work added here (logging) loops over all n words; the GPU
 * counters take the run in one call.
 */
DEF_METHOD(NV097, ARRAY_ELEMENT16)
{
    size_t n = inc ? 1 : num_words_available;
    if (n == 0) {
        *num_words_consumed = 0;
        return;
    }

    pgraph_check_within_begin_end_block(pg);
    if (unlikely(pg->gc_on)) {
        if (inc) {
            nv2a_gc_array_element(pg, parameter, true);
        } else {
            nv2a_gc_array_element16_run(pg, (const uint8_t *)parameters, n);
        }
    }
    if (pg->draw_arrays_length) {
        pgraph_expand_draw_arrays(d);
    }

    uint32_t len = pg->inline_elements_length;
    assert(len + 2 * n <= NV2A_MAX_BATCH_LENGTH);
    uint32_t *restrict dst = &pg->inline_elements[len];
    uint16_t lo, hi;
    if (inc) {
        dst[0] = parameter & 0xFFFF;
        dst[1] = parameter >> 16;
        lo = MIN(dst[0], dst[1]);
        hi = MAX(dst[0], dst[1]);
    } else {
        for (size_t i = 1; i < n; i++) {
            pgraph_method_log(subchannel, NV_KELVIN_PRIMITIVE, method,
                              ldl_le_p(parameters + i));
        }
        /* The range folds into the widening loop (vectorized) */
        const uint8_t *restrict src = (const uint8_t *)parameters;
        lo = UINT16_MAX;
        hi = 0;
        for (size_t j = 0; j < 2 * n; j++) {
            uint16_t v = lduw_le_p(src + 2 * j);
            dst[j] = v;
            lo = MIN(lo, v);
            hi = MAX(hi, v);
        }
    }
    pgraph_note_inline_elements(pg, len, lo, hi);
    pg->inline_elements_length = len + 2 * n;
    *num_words_consumed = n;
}

DEF_METHOD_NON_INC(NV097, ARRAY_ELEMENT32)
{
    pgraph_check_within_begin_end_block(pg);
    if (unlikely(pg->gc_on)) {
        nv2a_gc_array_element(pg, parameter, false);
    }

    if (pg->draw_arrays_length) {
        pgraph_expand_draw_arrays(d);
    }

    assert(pg->inline_elements_length < NV2A_MAX_BATCH_LENGTH);
    pgraph_note_inline_elements(pg, pg->inline_elements_length, parameter,
                                parameter);
    pg->inline_elements[pg->inline_elements_length++] = parameter;
}

DEF_METHOD(NV097, DRAW_ARRAYS)
{
    pgraph_check_within_begin_end_block(pg);

    int32_t start = GET_MASK(parameter, NV097_DRAW_ARRAYS_START_INDEX);
    int32_t count = GET_MASK(parameter, NV097_DRAW_ARRAYS_COUNT) + 1;

    if (unlikely(pg->gc_on)) {
        nv2a_gc_draw_arrays(pg, start, count);
    }

    if (pg->inline_elements_length) {
        /* FIXME: HW throws an exception if the start index is > 0xFFFF. This
         * would prevent this assert from firing for any reasonable choice of
         * NV2A_MAX_BATCH_LENGTH (which must be larger to accommodate
         * NV097_INLINE_ARRAY anyway)
         */
        assert((pg->inline_elements_length + count) < NV2A_MAX_BATCH_LENGTH);
        assert(!pg->draw_arrays_prevent_connect);

        pgraph_note_inline_elements(pg, pg->inline_elements_length, start,
                                    start + count - 1);
        for (unsigned int i = 0; i < count; i++) {
            pg->inline_elements[pg->inline_elements_length++] = start + i;
        }
        return;
    }

    pg->draw_arrays_min_start = MIN(pg->draw_arrays_min_start, start);
    pg->draw_arrays_max_count = MAX(pg->draw_arrays_max_count, start + count);

    assert(pg->draw_arrays_length < ARRAY_SIZE(pg->draw_arrays_start));

    /* Attempt to connect contiguous primitives */
    if (!pg->draw_arrays_prevent_connect && pg->draw_arrays_length > 0) {
        unsigned int last_start =
            pg->draw_arrays_start[pg->draw_arrays_length - 1];
        int32_t *last_count =
            &pg->draw_arrays_count[pg->draw_arrays_length - 1];
        if (start == (last_start + *last_count)) {
            *last_count += count;
            return;
        }
    }

    pg->draw_arrays_start[pg->draw_arrays_length] = start;
    pg->draw_arrays_count[pg->draw_arrays_length] = count;
    pg->draw_arrays_length++;
    pg->draw_arrays_prevent_connect = false;
}

DEF_METHOD_NON_INC(NV097, INLINE_ARRAY)
{
    pgraph_check_within_begin_end_block(pg);
    if (unlikely(pg->gc_on)) {
        nv2a_gc_inline_array_word(pg);
    }
    assert(pg->inline_array_length < NV2A_MAX_BATCH_LENGTH);
    pg->inline_array[pg->inline_array_length++] = parameter;
}

DEF_METHOD_INC(NV097, SET_EYE_VECTOR)
{
    int slot = (method - NV097_SET_EYE_VECTOR) / 4;
    pgraph_reg_w(pg, NV_PGRAPH_EYEVEC0 + slot * 4, parameter);
}

DEF_METHOD_INC(NV097, SET_VERTEX_DATA2F_M)
{
    int slot = (method - NV097_SET_VERTEX_DATA2F_M) / 4;
    unsigned int part = slot % 2;
    slot /= 2;
    VertexAttribute *attribute = &pg->vertex_attributes[slot];
    pgraph_allocate_inline_buffer_vertices(pg, slot);
    attribute->inline_value[part] = *(float*)&parameter;
    /* FIXME: Should these really be set to 0.0 and 1.0 ? Conditions? */
    attribute->inline_value[2] = 0.0;
    attribute->inline_value[3] = 1.0;
    if ((slot == 0) && (part == 1)) {
        pgraph_finish_inline_buffer_vertex(pg);
    }
}

DEF_METHOD_INC(NV097, SET_VERTEX_DATA4F_M)
{
    int slot = (method - NV097_SET_VERTEX_DATA4F_M) / 4;
    unsigned int part = slot % 4;
    slot /= 4;
    VertexAttribute *attribute = &pg->vertex_attributes[slot];
    pgraph_allocate_inline_buffer_vertices(pg, slot);
    attribute->inline_value[part] = *(float*)&parameter;
    if ((slot == 0) && (part == 3)) {
        pgraph_finish_inline_buffer_vertex(pg);
    }
}

DEF_METHOD_INC(NV097, SET_VERTEX_DATA2S)
{
    int slot = (method - NV097_SET_VERTEX_DATA2S) / 4;
    VertexAttribute *attribute = &pg->vertex_attributes[slot];
    pgraph_allocate_inline_buffer_vertices(pg, slot);
    attribute->inline_value[0] = (float)(int16_t)(parameter & 0xFFFF);
    attribute->inline_value[1] = (float)(int16_t)(parameter >> 16);
    attribute->inline_value[2] = 0.0;
    attribute->inline_value[3] = 1.0;
    if (slot == 0) {
        pgraph_finish_inline_buffer_vertex(pg);
    }
}

DEF_METHOD_INC(NV097, SET_VERTEX_DATA4UB)
{
    int slot = (method - NV097_SET_VERTEX_DATA4UB) / 4;
    VertexAttribute *attribute = &pg->vertex_attributes[slot];
    pgraph_allocate_inline_buffer_vertices(pg, slot);
    attribute->inline_value[0] = (parameter & 0xFF) / 255.0;
    attribute->inline_value[1] = ((parameter >> 8) & 0xFF) / 255.0;
    attribute->inline_value[2] = ((parameter >> 16) & 0xFF) / 255.0;
    attribute->inline_value[3] = ((parameter >> 24) & 0xFF) / 255.0;
    if (slot == 0) {
        pgraph_finish_inline_buffer_vertex(pg);
    }
}

DEF_METHOD_INC(NV097, SET_VERTEX_DATA4S_M)
{
    int slot = (method - NV097_SET_VERTEX_DATA4S_M) / 4;
    unsigned int part = slot % 2;
    slot /= 2;
    VertexAttribute *attribute = &pg->vertex_attributes[slot];
    pgraph_allocate_inline_buffer_vertices(pg, slot);

    attribute->inline_value[part * 2 + 0] = (float)(int16_t)(parameter & 0xFFFF);
    attribute->inline_value[part * 2 + 1] = (float)(int16_t)(parameter >> 16);
    if ((slot == 0) && (part == 1)) {
        pgraph_finish_inline_buffer_vertex(pg);
    }
}

DEF_METHOD(NV097, SET_SEMAPHORE_OFFSET)
{
    pgraph_reg_w(pg, NV_PGRAPH_SEMAPHOREOFFSET, parameter);
}

DEF_METHOD(NV097, BACK_END_WRITE_SEMAPHORE_RELEASE)
{
    d->pgraph.renderer->ops.surface_update(d, false, true, true);

    /*
     * Vulkan has no flush: Azurik releases a semaphore after each visibility
     * test, and a finish + drain here made 23-26 GPU syncs a flip (31 fps
     * instead of 60).
     * Its reports ride the next submission (process_pending_reports).
     */
    if (d->pgraph.renderer->ops.flush_pending_reports) {
        d->pgraph.renderer->ops.flush_pending_reports(d);
    }

    //qemu_mutex_unlock(&d->pgraph.lock);
    //bql_lock();

    uint32_t semaphore_offset = pgraph_reg_r(pg, NV_PGRAPH_SEMAPHOREOFFSET);

    hwaddr semaphore_dma_len;
    uint8_t *semaphore_data = (uint8_t*)nv_dma_map(d, pg->dma_semaphore,
                                                   &semaphore_dma_len);
    assert(semaphore_offset < semaphore_dma_len);
    semaphore_data += semaphore_offset;

    if (d->pgraph.renderer->ops.report_guard) {
        d->pgraph.renderer->ops.report_guard(
            d, semaphore_data - d->vram_ptr, 4);
    }
    stl_le_p((uint32_t*)semaphore_data, parameter);
    if (unlikely(pg->gc_on)) {
        nv2a_gc_semaphore(pg, semaphore_data - d->vram_ptr);
    }
    if (unlikely(global_dirty_tracking)) {
        memory_region_set_client_dirty(d->vram, semaphore_data - d->vram_ptr,
                                       4, DIRTY_MEMORY_MIGRATION);
    }

    //qemu_mutex_lock(&d->pgraph.lock);
    //bql_unlock();
}

DEF_METHOD(NV097, SET_ZMIN_MAX_CONTROL)
{
    switch (GET_MASK(parameter, NV097_SET_ZMIN_MAX_CONTROL_ZCLAMP_EN)) {
    case NV097_SET_ZMIN_MAX_CONTROL_ZCLAMP_EN_CULL:
        PG_SET_MASK(NV_PGRAPH_ZCOMPRESSOCCLUDE,
                 NV_PGRAPH_ZCOMPRESSOCCLUDE_ZCLAMP_EN,
                 NV_PGRAPH_ZCOMPRESSOCCLUDE_ZCLAMP_EN_CULL);
        break;
    case NV097_SET_ZMIN_MAX_CONTROL_ZCLAMP_EN_CLAMP:
        PG_SET_MASK(NV_PGRAPH_ZCOMPRESSOCCLUDE,
                 NV_PGRAPH_ZCOMPRESSOCCLUDE_ZCLAMP_EN,
                 NV_PGRAPH_ZCOMPRESSOCCLUDE_ZCLAMP_EN_CLAMP);
        break;
    default:
        /* FIXME: Should raise NV_PGRAPH_NSOURCE_DATA_ERROR_PENDING */
        assert(!"Invalid zclamp value");
        break;
    }
}

DEF_METHOD(NV097, SET_ANTI_ALIASING_CONTROL)
{
    PG_SET_MASK(NV_PGRAPH_ANTIALIASING, NV_PGRAPH_ANTIALIASING_ENABLE,
             GET_MASK(parameter, NV097_SET_ANTI_ALIASING_CONTROL_ENABLE));
    // FIXME: Handle the remaining bits (observed values 0xFFFF0000, 0xFFFF0001)
}

DEF_METHOD(NV097, SET_ZSTENCIL_CLEAR_VALUE)
{
    pgraph_reg_w(pg, NV_PGRAPH_ZSTENCILCLEARVALUE, parameter);
}

DEF_METHOD(NV097, SET_COLOR_CLEAR_VALUE)
{
    pgraph_reg_w(pg, NV_PGRAPH_COLORCLEARVALUE, parameter);
}

DEF_METHOD(NV097, CLEAR_SURFACE)
{
    if (unlikely(pg->gc_on)) {
        nv2a_gc_clear(pg, parameter);
    }
    d->pgraph.renderer->ops.clear_surface(d, parameter);
}

DEF_METHOD(NV097, SET_CLEAR_RECT_HORIZONTAL)
{
    pgraph_reg_w(pg, NV_PGRAPH_CLEARRECTX, parameter);
}

DEF_METHOD(NV097, SET_CLEAR_RECT_VERTICAL)
{
    pgraph_reg_w(pg, NV_PGRAPH_CLEARRECTY, parameter);
}

DEF_METHOD_INC(NV097, SET_SPECULAR_FOG_FACTOR)
{
    int slot = (method - NV097_SET_SPECULAR_FOG_FACTOR) / 4;
    pgraph_reg_w(pg, NV_PGRAPH_SPECFOGFACTOR0 + slot*4, parameter);
}

DEF_METHOD_INC(NV097, SET_SPECULAR_PARAMS_BACK)
{
    int slot = (method - NV097_SET_SPECULAR_PARAMS_BACK) / 4;
    pg->specular_params_back[slot] = *(float *)&parameter;
    pgraph_mark_uniforms_dirty(pg);
}

DEF_METHOD(NV097, SET_SHADER_CLIP_PLANE_MODE)
{
    pgraph_reg_w(pg, NV_PGRAPH_SHADERCLIPMODE, parameter);
}

DEF_METHOD_INC(NV097, SET_COMBINER_COLOR_OCW)
{
    int slot = (method - NV097_SET_COMBINER_COLOR_OCW) / 4;
    pgraph_reg_w(pg, NV_PGRAPH_COMBINECOLORO0 + slot*4, parameter);
}

DEF_METHOD(NV097, SET_COMBINER_CONTROL)
{
    pgraph_reg_w(pg, NV_PGRAPH_COMBINECTL, parameter);
}

DEF_METHOD(NV097, SET_SHADOW_ZSLOPE_THRESHOLD)
{
    pgraph_reg_w(pg, NV_PGRAPH_SHADOWZSLOPETHRESHOLD, parameter);
    assert(parameter == 0x7F800000); /* FIXME: Unimplemented */
}

DEF_METHOD(NV097, SET_SHADOW_DEPTH_FUNC)
{
    PG_SET_MASK(NV_PGRAPH_SHADOWCTL, NV_PGRAPH_SHADOWCTL_SHADOW_ZFUNC,
             parameter);
}

DEF_METHOD(NV097, SET_SHADER_STAGE_PROGRAM)
{
    pgraph_reg_w(pg, NV_PGRAPH_SHADERPROG, parameter);
}

DEF_METHOD(NV097, SET_DOT_RGBMAPPING)
{
    PG_SET_MASK(NV_PGRAPH_SHADERCTL, 0xFFF,
             GET_MASK(parameter, 0xFFF));
}

DEF_METHOD(NV097, SET_SHADER_OTHER_STAGE_INPUT)
{
    PG_SET_MASK(NV_PGRAPH_SHADERCTL, 0xFFFF000,
             GET_MASK(parameter, 0xFFFF000));
}

DEF_METHOD_INC(NV097, SET_TRANSFORM_DATA)
{
    int slot = (method - NV097_SET_TRANSFORM_DATA) / 4;
    pg->vertex_state_shader_v0[slot] = parameter;
}

DEF_METHOD(NV097, LAUNCH_TRANSFORM_PROGRAM)
{
    unsigned int program_start = parameter;
    assert(program_start < NV2A_MAX_TRANSFORM_PROGRAM_LENGTH);
    Nv2aVshProgram program;
    Nv2aVshParseResult result = nv2a_vsh_parse_program(
            &program,
            pg->program_data[program_start],
            NV2A_MAX_TRANSFORM_PROGRAM_LENGTH - program_start);
    assert(result == NV2AVPR_SUCCESS);

    Nv2aVshCPUXVSSExecutionState state_linkage;
    Nv2aVshExecutionState state = nv2a_vsh_emu_initialize_xss_execution_state(
            &state_linkage, (float*)pg->vsh_constants);
    memcpy(state_linkage.input_regs, pg->vertex_state_shader_v0, sizeof(pg->vertex_state_shader_v0));

    nv2a_vsh_emu_execute_track_context_writes(&state, &program, pg->vsh_constants_dirty);

    nv2a_vsh_program_destroy(&program);
}

DEF_METHOD(NV097, SET_TRANSFORM_EXECUTION_MODE)
{
    PG_SET_MASK(NV_PGRAPH_CSV0_D, NV_PGRAPH_CSV0_D_MODE,
             GET_MASK(parameter,
                      NV097_SET_TRANSFORM_EXECUTION_MODE_MODE));
    PG_SET_MASK(NV_PGRAPH_CSV0_D, NV_PGRAPH_CSV0_D_RANGE_MODE,
             GET_MASK(parameter,
                      NV097_SET_TRANSFORM_EXECUTION_MODE_RANGE_MODE));
}

DEF_METHOD(NV097, SET_TRANSFORM_PROGRAM_CXT_WRITE_EN)
{
    /*
     * No-op: the previous field (enable_vertex_program_write) was
     * write-only. Kept as an acknowledging stub so the method
     * dispatcher doesn't report the method as unhandled.
     */
    (void)pg;
    (void)parameter;
}

DEF_METHOD(NV097, SET_TRANSFORM_PROGRAM_LOAD)
{
    assert(parameter < NV2A_MAX_TRANSFORM_PROGRAM_LENGTH);
    PG_SET_MASK(NV_PGRAPH_CHEOPS_OFFSET,
             NV_PGRAPH_CHEOPS_OFFSET_PROG_LD_PTR, parameter);
}

DEF_METHOD(NV097, SET_TRANSFORM_PROGRAM_START)
{
    assert(parameter < NV2A_MAX_TRANSFORM_PROGRAM_LENGTH);
    PG_SET_MASK(NV_PGRAPH_CSV0_C,
             NV_PGRAPH_CSV0_C_CHEOPS_PROGRAM_START, parameter);
}

DEF_METHOD(NV097, SET_TRANSFORM_CONSTANT_LOAD)
{
    assert(parameter < NV2A_VERTEXSHADER_CONSTANTS);
    PG_SET_MASK(NV_PGRAPH_CHEOPS_OFFSET,
             NV_PGRAPH_CHEOPS_OFFSET_CONST_LD_PTR, parameter);
}

void pgraph_get_clear_color(PGRAPHState *pg, float rgba[4])
{
    uint32_t clear_color = pgraph_reg_r(pg, NV_PGRAPH_COLORCLEARVALUE);

    float *r = &rgba[0], *g = &rgba[1], *b = &rgba[2], *a = &rgba[3];

    /* Handle RGB */
    switch(pg->surface_shape.color_format) {
    case NV097_SET_SURFACE_FORMAT_COLOR_LE_X1R5G5B5_Z1R5G5B5:
    case NV097_SET_SURFACE_FORMAT_COLOR_LE_X1R5G5B5_O1R5G5B5:
        *r = ((clear_color >> 10) & 0x1F) / 31.0f;
        *g = ((clear_color >> 5) & 0x1F) / 31.0f;
        *b = (clear_color & 0x1F) / 31.0f;
        break;
    case NV097_SET_SURFACE_FORMAT_COLOR_LE_R5G6B5:
        *r = ((clear_color >> 11) & 0x1F) / 31.0f;
        *g = ((clear_color >> 5) & 0x3F) / 63.0f;
        *b = (clear_color & 0x1F) / 31.0f;
        break;
    case NV097_SET_SURFACE_FORMAT_COLOR_LE_X8R8G8B8_Z8R8G8B8:
    case NV097_SET_SURFACE_FORMAT_COLOR_LE_X8R8G8B8_O8R8G8B8:
    case NV097_SET_SURFACE_FORMAT_COLOR_LE_X1A7R8G8B8_Z1A7R8G8B8:
    case NV097_SET_SURFACE_FORMAT_COLOR_LE_X1A7R8G8B8_O1A7R8G8B8:
    case NV097_SET_SURFACE_FORMAT_COLOR_LE_A8R8G8B8:
        *r = ((clear_color >> 16) & 0xFF) / 255.0f;
        *g = ((clear_color >> 8) & 0xFF) / 255.0f;
        *b = (clear_color & 0xFF) / 255.0f;
        break;
    case NV097_SET_SURFACE_FORMAT_COLOR_LE_B8:
    case NV097_SET_SURFACE_FORMAT_COLOR_LE_G8B8:
        /* Xbox D3D doesn't support clearing those */
    default:
        *r = 1.0f;
        *g = 0.0f;
        *b = 1.0f;
        fprintf(stderr, "CLEAR_SURFACE for color_format 0x%x unsupported",
                pg->surface_shape.color_format);
        assert(!"CLEAR_SURFACE not supported for selected surface format");
        break;
    }

    /* Handle alpha */
    switch(pg->surface_shape.color_format) {
    /* FIXME: CLEAR_SURFACE seems to work like memset, so maybe we
     *        also have to clear non-alpha bits with alpha value?
     *        As GL doesn't own those pixels we'd have to do this on
     *        our own in xbox memory.
     */
    case NV097_SET_SURFACE_FORMAT_COLOR_LE_X1R5G5B5_Z1R5G5B5:
    case NV097_SET_SURFACE_FORMAT_COLOR_LE_X8R8G8B8_Z8R8G8B8:
        *a = 0.f;
        break;
    case NV097_SET_SURFACE_FORMAT_COLOR_LE_X1A7R8G8B8_Z1A7R8G8B8:
        *a = ((clear_color >> 24) & 0x7F) / 255.0f;
        break;
    case NV097_SET_SURFACE_FORMAT_COLOR_LE_X1A7R8G8B8_O1A7R8G8B8:
        *a = (0x80 | ((clear_color >> 24) & 0x7F)) / 255.0f;
        break;
    case NV097_SET_SURFACE_FORMAT_COLOR_LE_A8R8G8B8:
        *a = ((clear_color >> 24) & 0xFF) / 255.0f;
        break;
    default:
        *a = 1.0f;
        break;
    }
}

void pgraph_get_clear_depth_stencil_value(PGRAPHState *pg, float *depth,
                                          int *stencil)
{
    uint32_t clear_zstencil =
        pgraph_reg_r(pg, NV_PGRAPH_ZSTENCILCLEARVALUE);
    *stencil = 0;
    *depth = 1.0;

    switch (pg->surface_shape.zeta_format) {
    case NV097_SET_SURFACE_FORMAT_ZETA_Z16: {
        uint16_t z = clear_zstencil & 0xFFFF;
        /* FIXME: Remove bit for stencil clear? */
        if (pg->surface_shape.z_format) {
            *depth = convert_f16_to_float(z) / f16_max;
        } else {
            *depth = z / (float)0xFFFF;
        }
        break;
    }
    case NV097_SET_SURFACE_FORMAT_ZETA_Z24S8: {
        *stencil = clear_zstencil & 0xFF;
        uint32_t z = clear_zstencil >> 8;
        if (pg->surface_shape.z_format) {
            *depth = convert_f24_to_float(z) / f24_max;
        } else {
            *depth = z / (float)0xFFFFFF;
        }
        break;
    }
    default:
        fprintf(stderr, "Unknown zeta surface format: 0x%x\n",
                pg->surface_shape.zeta_format);
        assert(!"Unknown zeta surface format");
        break;
    }
}

/* The VRAM offset of the report slot a GET_REPORT parameter names. */
hwaddr pgraph_report_vram_offset(NV2AState *d, uint32_t parameter)
{
    PGRAPHState *pg = &d->pgraph;
    hwaddr report_dma_len;
    uint8_t *report_data =
        (uint8_t *)nv_dma_map(d, pg->dma_report, &report_dma_len);
    hwaddr offset = GET_MASK(parameter, NV097_GET_REPORT_OFFSET);

    assert(offset < report_dma_len);
    return report_data + offset - d->vram_ptr;
}

void pgraph_write_zpass_pixel_cnt_report_at(NV2AState *d, hwaddr vram_offset,
                                            uint32_t result)
{
    uint64_t timestamp = 0x0011223344556677; /* FIXME: Update timestamp?! */
    uint32_t done = 0; // FIXME: Check
    uint8_t *report_data = d->vram_ptr + vram_offset;

    stq_le_p((uint64_t *)&report_data[0], timestamp);
    stl_le_p((uint32_t *)&report_data[8], result);
    stl_le_p((uint32_t *)&report_data[12], done);
    if (unlikely(qatomic_read(&d->pgraph.gc_on))) {
        nv2a_gc_occlusion(&d->pgraph, result);
    }
    if (unlikely(global_dirty_tracking)) {
        memory_region_set_client_dirty(d->vram, vram_offset, 16,
                                       DIRTY_MEMORY_MIGRATION);
    }

    NV2A_DPRINTF("Report result %d @%" HWADDR_PRIx, result, vram_offset);
}

void pgraph_write_zpass_pixel_cnt_report(NV2AState *d, uint32_t parameter,
                                         uint32_t result)
{
    pgraph_write_zpass_pixel_cnt_report_at(
        d, pgraph_report_vram_offset(d, parameter), result);
}

static void do_wait_for_renderer_switch(CPUState *cpu, run_on_cpu_data data)
{
    NV2AState *d = (NV2AState *)data.host_ptr;

    nv2a_pfifo_lock_ext(d);
    qatomic_set(&d->pgraph.renderer_switch_phase,
                PGRAPH_RENDERER_SWITCH_PHASE_CPU_WAITING);
    pfifo_kick(d);
    qemu_mutex_unlock(&d->pfifo.lock);
    qemu_event_wait(&d->pgraph.renderer_switch_complete);
}

void pgraph_process_pending(NV2AState *d)
{
    PGRAPHState *pg = &d->pgraph;
    pg->renderer->ops.process_pending(d);

    /*
     * Under the Metal presentation backend a non-Vulkan renderer can't
     * present (the window has no GL surface) and its GL contexts were
     * never created (nv2a_context_init). Defer the switch to the next
     * launch — the settings UI already tells the user to restart. Always
     * under icount: the null and Vulkan pushers then run inline on the
     * vCPU (pfifo.c), a choice made once at startup.
     */
    bool switch_deferred_to_restart =
        icount_enabled() ||
        (xemu_present_is_metal() &&
         g_config.display.renderer != CONFIG_DISPLAY_RENDERER_VULKAN);

    if (!switch_deferred_to_restart &&
        g_config.display.renderer != pg->renderer->type &&
        pg->renderer_switch_phase == PGRAPH_RENDERER_SWITCH_PHASE_IDLE) {
        qemu_event_reset(&pg->renderer_switch_complete);
        qatomic_set_mb(&pg->renderer_switch_phase,
                       PGRAPH_RENDERER_SWITCH_PHASE_REQUESTED);
    }

    if (pg->renderer_switch_phase == PGRAPH_RENDERER_SWITCH_PHASE_REQUESTED &&
        !qatomic_read(&pg->framebuffer_in_use)) {
        qatomic_set(&pg->renderer_switch_phase,
                    PGRAPH_RENDERER_SWITCH_PHASE_STARTED);
        async_safe_run_on_cpu(qemu_get_cpu(0), do_wait_for_renderer_switch,
                              RUN_ON_CPU_HOST_PTR(d));
    }

    if (pg->renderer_switch_phase == PGRAPH_RENDERER_SWITCH_PHASE_CPU_WAITING) {
        qemu_mutex_lock(&d->pgraph.renderer_lock);
        qemu_mutex_unlock(&d->pfifo.lock);
        qemu_mutex_lock(&d->pgraph.lock);

        if (pg->renderer) {
            qemu_event_reset(&pg->flush_complete);
            /*
             * flush_pending is read lock-free by the renderer process_pending
             * handlers ({vk,gl}/renderer.c). Every other writer uses
             * qatomic_set; a plain store here is reorderable past the
             * subsequent process_pending() call on ARM64's weak memory
             * model. Match the contract.
             */
            qatomic_set(&pg->flush_pending, true);

            /*
             * Drop pgraph.lock BEFORE acquiring pfifo.lock. The rest of
             * the codebase follows a strict pfifo.lock -> pgraph.lock
             * order (see pfifo.c:145,204,237 and null/renderer.c:43-44).
             * Acquiring pfifo.lock while still holding pgraph.lock here
             * gives a classic AB-BA deadlock window against any vCPU
             * thread in pgraph_write (which enters as
             * pfifo.lock -> pgraph.lock).
             *
             * Between the unlock and re-lock, no other pgraph state
             * we depend on for the renderer-switch handoff can change:
             * - renderer_switch_phase can't advance (we hold
             *   renderer_lock, which gates that transition),
             * - flush_pending was stored via qatomic above,
             * - pg->renderer can only be swapped under renderer_lock.
             */
            qemu_mutex_unlock(&d->pgraph.lock);
            qemu_mutex_lock(&d->pfifo.lock);

            pg->renderer->ops.process_pending(d);

            qemu_mutex_unlock(&d->pfifo.lock);
            qemu_mutex_lock(&d->pgraph.lock);

            if (pg->renderer->ops.finalize) {
                pg->renderer->ops.finalize(d);
            }
        }

        init_renderer(pg);

        qemu_mutex_unlock(&d->pgraph.renderer_lock);
        qemu_mutex_unlock(&d->pgraph.lock);
        qemu_mutex_lock(&d->pfifo.lock);

        qatomic_set(&pg->renderer_switch_phase,
                    PGRAPH_RENDERER_SWITCH_PHASE_IDLE);
        qemu_event_set(&pg->renderer_switch_complete);
    }
}

void pgraph_process_pending_reports(NV2AState *d)
{
    PGRAPHState *pg = &d->pgraph;
    pg->renderer->ops.process_pending_reports(d);
}

void pgraph_request_report_delivery(NV2AState *d)
{
    PGRAPHState *pg = &d->pgraph;
    if (pg->renderer->ops.request_report_delivery) {
        pg->renderer->ops.request_report_delivery(d);
    }
}

void pgraph_report_sync_read(NV2AState *d, hwaddr addr, hwaddr len)
{
    PGRAPHState *pg = &d->pgraph;
    if (pg->renderer->ops.report_sync_read) {
        pg->renderer->ops.report_sync_read(d, addr, len);
    }
}

/*
 * XEMU_RENDER_NULL_RAM=request (vk/renderer.c): xemu-render-next lets the
 * renderer draw (from the next flip) until the VM's run after the next one
 * starts, and with flips runs the VM until that many frames are drawn and
 * on screen. Main loop, BQL held.
 */
static void render_next_vm_state(void *opaque, bool running, RunState state)
{
    PGRAPHState *pg = opaque;

    if (!running) {
        return;
    }
    if (pg->render_armed_runs > 0) {
        pg->render_armed_runs--;
    } else {
        qatomic_set(&pg->render_skip, true);
    }
}

/* xemu-run's vblank stops (ui/xemu.c), here the drawn-frames stop. */
void xemu_frame_advance_set_vblank_stop(bool (*fn)(void));
/* The advance's run-state checks (ui/xemu.c). */
bool xemu_frame_advance_check(int64_t frames, XemuTraceRegionList *trace,
                              bool has_trace_every, int64_t trace_every,
                              Error **errp);

static unsigned int render_next_start, render_next_flips;
static int render_next_after;

/*
 * At each vblank of the run, before the guest sees it: once the frames are
 * drawn, the guest's handler for the next vblank puts the last on screen
 * (Azurik writes the CRTC start there), so stop at the one after.
 */
static bool render_next_vblank_stop(void)
{
    unsigned int drawn =
        qatomic_read(&g_nv2a->pgraph.render_drawn_flips) - render_next_start;
    return drawn >= render_next_flips && ++render_next_after >= 2;
}

XemuFrameInfo *coroutine_fn qmp_xemu_render_next(bool has_flips, int64_t flips,
                                                 bool has_frames,
                                                 int64_t frames, Error **errp)
{
    static bool handler;
    NV2AState *d = g_nv2a;
    PGRAPHState *pg = d ? &d->pgraph : NULL;

    if (!pg || !pg->render_on_request) {
        error_setg(errp, "xemu-render-next needs XEMU_RENDER_NULL_RAM=request "
                   "and the Vulkan renderer");
        return NULL;
    }
    flips = has_flips ? flips : 0;
    frames = has_frames ? frames : 120;
    if (flips < 0 || frames < 1) {
        error_setg(errp, "flips must not be negative, frames must be positive");
        return NULL;
    }
    /*
     * Refused before anything is armed: a request the VM can't run (a
     * failed load left in restore-vm, shutdown, an error state) leaves the
     * draws as they were, also without flips, which only arm the next run.
     */
    if (!xemu_frame_advance_check(frames, NULL, false, 0, errp)) {
        return NULL;
    }
    if (!handler) {
        qemu_add_vm_change_state_handler(render_next_vm_state, pg);
        handler = true;
    }
    const int old_armed_runs = pg->render_armed_runs;
    const bool old_skip = qatomic_read(&pg->render_skip);
    pg->render_armed_runs = runstate_is_running() ? 0 : 1;
    qatomic_set(&pg->render_skip, false);
    render_next_start = qatomic_read(&pg->render_drawn_flips);
    if (!flips) {
        XemuFrameInfo *info = qmp_query_xemu_frame(errp);
        info->has_render_flips = true;
        info->render_flips = 0;
        return info;
    }

    render_next_flips = flips;
    render_next_after = 0;
    xemu_frame_advance_set_vblank_stop(render_next_vblank_stop);
    XemuFrameInfo *info = qmp_xemu_frame_advance(true, frames, false, NULL,
                                                 false, 0, false, false,
                                                 false, false, false, 0,
                                                 errp);
    xemu_frame_advance_set_vblank_stop(NULL);
    if (!info) {
        /* Refused, nothing ran: put the draws back as they were. */
        pg->render_armed_runs = old_armed_runs;
        qatomic_set(&pg->render_skip, old_skip);
        return NULL;
    }
    info->has_render_flips = true;
    info->render_flips =
        qatomic_read(&pg->render_drawn_flips) - render_next_start;
    return info;
}

void pgraph_pre_savevm_trigger(NV2AState *d)
{
    PGRAPHState *pg = &d->pgraph;
    pg->renderer->ops.pre_savevm_trigger(d);
}

void pgraph_pre_savevm_wait(NV2AState *d)
{
    PGRAPHState *pg = &d->pgraph;
    pg->renderer->ops.pre_savevm_wait(d);
}

void pgraph_pre_shutdown_trigger(NV2AState *d)
{
    PGRAPHState *pg = &d->pgraph;
    pg->renderer->ops.pre_shutdown_trigger(d);
}

void pgraph_pre_shutdown_wait(NV2AState *d)
{
    PGRAPHState *pg = &d->pgraph;
    pg->renderer->ops.pre_shutdown_wait(d);
}
