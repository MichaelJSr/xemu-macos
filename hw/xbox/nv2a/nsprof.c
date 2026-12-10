/*
 * NV2A wall-time profiler (implementation)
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

#include "qemu/osdep.h"
#include "qemu/timer.h"

#include "nsprof.h"

static const char *const counter_names[NSPROF__COUNT] = {
    [NSPROF_SHADER_GEN] = "shader_gen",
    [NSPROF_PIPELINE_GEN] = "pipeline_gen",
    [NSPROF_TEX_UPLOAD] = "tex_upload",
    [NSPROF_TEX_HASH] = "tex_hash",
    [NSPROF_TEX_SNAPSHOT] = "tex_snapshot",
    [NSPROF_GEOM_UPDATE] = "geom_update",
    [NSPROF_FENCE_WAIT] = "fence_wait",
    [NSPROF_AUX_FENCE_WAIT] = "aux_fence",
    [NSPROF_MFX_DRAIN] = "mfx_drain",
    [NSPROF_SURF_DOWNLOAD] = "surf_down",
    [NSPROF_FLIP_IDLE] = "flip_idle",
    [NSPROF_PRESENT_WAIT] = "present_wait",
    [NSPROF_ZETA_SNAPSHOT] = "zeta_snap",
    [NSPROF_DRAWABLE_ACQUIRE] = "drawable_acq",
    [NSPROF_UI_HUD_LOCK] = "ui_hud_lock",
    [NSPROF_UI_PRESENT_PERIOD] = "ui_frame_dt",
    [NSPROF_GLSL_GEN] = "glsl_gen",
    [NSPROF_SPV_LOAD] = "spv_load",
    [NSPROF_SPV_REFLECT] = "spv_reflect",
    [NSPROF_GLSLANG] = "glslang",
    [NSPROF_VK_MODULE] = "vk_module",
    [NSPROF_DRV_PIPELINE] = "drv_pipeline",
    [NSPROF_FLIP_GAP] = "flip_gap",
    [NSPROF_PG_HANDOFF] = "pg_handoff",
    [NSPROF_ASYNC_BUILD] = "async_build",
};

static const char *const event_names[NSPROF_EV__COUNT] = {
    [NSPROF_EV_FINISH_VERTEX_BUFFER_DIRTY] = "finish_vtx_dirty",
    [NSPROF_EV_FINISH_SURFACE_CREATE] = "finish_surf_create",
    [NSPROF_EV_FINISH_SURFACE_DOWN] = "finish_surf_down",
    [NSPROF_EV_FINISH_NEED_BUFFER_SPACE] = "finish_buf_space",
    [NSPROF_EV_FINISH_PRESENTING] = "finish_present",
    [NSPROF_EV_FINISH_FLIP_STALL] = "finish_flip_stall",
    [NSPROF_EV_FINISH_FLUSH] = "finish_flush",
    [NSPROF_EV_FINISH_STALLED] = "finish_stalled",
    [NSPROF_EV_FINISH_REPORTS_FULL] = "finish_reports_full",
    [NSPROF_EV_FINISH_REPORTS_SUBMIT] = "finish_reports_submit",
    [NSPROF_EV_FINISH_QUERIES_FULL] = "finish_queries_full",
    [NSPROF_EV_DRAW] = "draws",
    [NSPROF_EV_SDOWN_ACCESS_R] = "sdown_access_r",
    [NSPROF_EV_SDOWN_ACCESS_W] = "sdown_access_w",
    [NSPROF_EV_SDOWN_VTXRAM] = "sdown_vtxram",
    [NSPROF_EV_SDOWN_TEXBIND] = "sdown_texbind",
    [NSPROF_EV_SDOWN_BLIT] = "sdown_blit",
    [NSPROF_EV_SDOWN_EVICT] = "sdown_evict",
    [NSPROF_EV_SDOWN_INCOMPAT] = "sdown_incompat",
    [NSPROF_EV_SDOWN_FLUSH] = "sdown_flush",
    [NSPROF_EV_SUPLOAD_COLOR] = "supload_color",
    [NSPROF_EV_SUPLOAD_ZETA] = "supload_zeta",
    [NSPROF_EV_TEXBIND_SKIP] = "texbind_skip",
    [NSPROF_EV_TEXBIND_EDGE_HASH] = "texbind_edge_hash",
    [NSPROF_EV_VTX_EXACT_SKIP] = "vtx_exact_skip",
    [NSPROF_EV_VTX_WAIT_SKIP] = "vtx_wait_skip",
    [NSPROF_EV_RENDERPASS] = "renderpass",
    [NSPROF_EV_PIPELINE_BIND] = "pipeline_bind",
    [NSPROF_EV_VK_DRAW_CALL] = "vk_draw_call",
    [NSPROF_EV_VK_FAN_DRAW] = "vk_fan_draw",
    [NSPROF_EV_RENDERPASS_CAUSE_SURFACE] = "rpcause_surface",
    [NSPROF_EV_RENDERPASS_CAUSE_CLEAR] = "rpcause_clear",
    [NSPROF_EV_RENDERPASS_CAUSE_TEXUPLOAD] = "rpcause_texupload",
    [NSPROF_EV_RENDERPASS_CAUSE_OTHER] = "rpcause_other",
    [NSPROF_EV_CLEAR] = "clears",
    [NSPROF_EV_CLEAR_AT_LOAD] = "clear_at_load",
    [NSPROF_EV_PUSH_STEP_PUBLISH] = "push_step_publish",
    [NSPROF_EV_PUSH_RING_DROP] = "push_ring_drop",
    [NSPROF_EV_PUSH_POLICY_SKIP] = "push_policy_skip",
    [NSPROF_EV_INTERP_GATED] = "interp_gated",
    [NSPROF_EV_INTERP_DEGRADED] = "interp_degraded",
    [NSPROF_EV_UI_PRESENT] = "ui_present",
    [NSPROF_EV_PRESENT_DROP] = "present_drop",
    [NSPROF_EV_MFX_SCALER_REBUILD] = "mfx_scaler_rebuild",
    [NSPROF_EV_REP_TRAP] = "rep_trap",
    [NSPROF_EV_REP_GPU_TOUCH] = "rep_gpu_touch",
    [NSPROF_EV_MODULE_MISS] = "module_miss",
    [NSPROF_EV_SHADER_EVICT] = "shader_evict",
    [NSPROF_EV_PG_TRYFAIL] = "pg_tryfail",
    [NSPROF_EV_PG_CAP] = "pg_cap",
    [NSPROF_EV_FUSE_CALL] = "fuse_call",
    [NSPROF_EV_FUSE_YIELD] = "fuse_yield",
    [NSPROF_EV_FUSE_FROZEN] = "fuse_frozen",
    [NSPROF_EV_TEX_SET_WRITE] = "tex_set_write",
    [NSPROF_EV_TEX_SET_REUSE] = "tex_set_reuse",
    [NSPROF_EV_PIPELINE_EVICT] = "pipeline_evict",
    [NSPROF_EV_ASYNC_SUBMIT] = "async_submit",
    [NSPROF_EV_ASYNC_SKIP] = "async_skip",
    [NSPROF_EV_ASYNC_INSTALL] = "async_install",
    [NSPROF_EV_ASYNC_DROP] = "async_drop",
    [NSPROF_EV_ASYNC_FAIL] = "async_fail",
    [NSPROF_EV_ASYNC_FALLBACK] = "async_fallback",
    [NSPROF_EV_ASYNC_WARM] = "async_warm",
    [NSPROF_EV_ASYNC_IDLE] = "async_idle",
    [NSPROF_EV_ASYNC_ZPASS_SYNC] = "async_zpass_sync",
};

static struct {
    int64_t total_ns;
    int64_t max_ns;
    uint64_t events;
} counters[NSPROF__COUNT];

static uint64_t events[NSPROF_EV__COUNT];

static uint64_t flips;
static int64_t interval_start_ns;
static int64_t flip_wait_start_ns = -1;
static int64_t last_flip_ns;
static int64_t interval_ns = 5000000000ll;

/* XEMU_NV2A_NSPROF=1: a summary every 5 s; =<ms>, 100 or more: that often. */
bool nsprof_enabled(void)
{
    static int cached = -1;
    if (cached < 0) {
        const char *env = getenv("XEMU_NV2A_NSPROF");
        cached = (env && env[0] && env[0] != '0') ? 1 : 0;
        if (cached && atoi(env) >= 100) {
            interval_ns = (int64_t)atoi(env) * 1000000;
        }
    }
    return cached == 1;
}

static __thread bool thread_excluded;

void nsprof_exclude_thread(void)
{
    thread_excluded = true;
}

int64_t nsprof_begin(void)
{
    if (!nsprof_enabled() || thread_excluded) {
        return -1;
    }
    return qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
}

void nsprof_end(enum NsprofCounter c, int64_t t0)
{
    if (t0 < 0) {
        return;
    }
    int64_t dt = qemu_clock_get_ns(QEMU_CLOCK_REALTIME) - t0;
    counters[c].total_ns += dt;
    counters[c].events++;
    if (dt > counters[c].max_ns) {
        counters[c].max_ns = dt;
    }
}

void nsprof_add(enum NsprofCounter c, int64_t ns)
{
    if (!nsprof_enabled() || thread_excluded) {
        return;
    }
    counters[c].total_ns += ns;
    counters[c].events++;
    if (ns > counters[c].max_ns) {
        counters[c].max_ns = ns;
    }
}

void nsprof_event(enum NsprofEvent e)
{
    if (!nsprof_enabled() || thread_excluded) {
        return;
    }
    events[e]++;
}

void nsprof_event_n(enum NsprofEvent e, unsigned int n)
{
    if (!nsprof_enabled() || thread_excluded) {
        return;
    }
    events[e] += n;
}

void nsprof_flip_wait_begin(void)
{
    flip_wait_start_ns = nsprof_begin();
}

void nsprof_flip_wait_end(void)
{
    if (flip_wait_start_ns >= 0) {
        nsprof_end(NSPROF_FLIP_IDLE, flip_wait_start_ns);
        flip_wait_start_ns = -1;
    }
}

void nsprof_flip_tick(void)
{
    if (!nsprof_enabled()) {
        return;
    }

    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    if (!interval_start_ns) {
        interval_start_ns = now;
    }
    if (last_flip_ns) {
        nsprof_add(NSPROF_FLIP_GAP, now - last_flip_ns);
    }
    last_flip_ns = now;
    flips++;

    if (now - interval_start_ns < interval_ns) {
        return;
    }

    double secs = (double)(now - interval_start_ns) / 1e9;
    /*
     * One write per report: stderr is unbuffered, and mingw's printf
     * (__USE_MINGW_ANSI_STDIO) writes a stream one character at a time.
     */
    g_autoptr(GString) out = g_string_sized_new(4096);
    g_string_append_printf(out, "nsprof: %.1fs interval, %llu flips (%.1f/s)\n",
                           secs, (unsigned long long)flips,
                           (double)flips / secs);
    for (int i = 0; i < NSPROF__COUNT; i++) {
        if (!counters[i].events) {
            continue;
        }
        g_string_append_printf(out,
                "nsprof:   %-12s ev=%-7llu total=%7.2fms "
                "per_flip=%7.1fus max=%7.1fus\n",
                counter_names[i], (unsigned long long)counters[i].events,
                (double)counters[i].total_ns / 1e6,
                (double)counters[i].total_ns / 1e3 / (double)flips,
                (double)counters[i].max_ns / 1e3);
        counters[i].total_ns = 0;
        counters[i].max_ns = 0;
        counters[i].events = 0;
    }
    for (int i = 0; i < NSPROF_EV__COUNT; i++) {
        if (!events[i]) {
            continue;
        }
        g_string_append_printf(out, "nsprof:   %-19s ev=%-8llu per_flip=%7.1f\n",
                event_names[i], (unsigned long long)events[i],
                (double)events[i] / (double)flips);
        events[i] = 0;
    }
    fwrite(out->str, 1, out->len, stderr);
    flips = 0;
    interval_start_ns = now;
}
