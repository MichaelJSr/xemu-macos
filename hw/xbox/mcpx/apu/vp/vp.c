/*
 * QEMU MCPX Audio Processing Unit implementation
 *
 * Copyright (c) 2012 espes
 * Copyright (c) 2018-2019 Jannik Vogel
 * Copyright (c) 2019-2025 Matt Borgerson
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

#include "hw/xbox/mcpx/apu/apu_int.h"
#include "system/physmem.h"
#include "hw/xbox/mcpx/apu/xemu-audio-log.h"
#include "adpcm.h"

#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#endif

/*
 * Accelerate.h transitively pulls in CarbonCore/Debugging.h which
 * `#define`s `DPRINTF(x)` as a single-argument macro, colliding with
 * apu_int.h's printf-style variadic `DPRINTF`. Save the APU macro, let
 * Accelerate clobber it, then restore.
 */
#if defined(__APPLE__)
#pragma push_macro("DPRINTF")
#include <Accelerate/Accelerate.h>
#pragma pop_macro("DPRINTF")
#define XEMU_USE_VDSP 1
#else
#define XEMU_USE_VDSP 0
#endif

/* SSE2 mix kernels for Windows/Linux x86_64 builds — parity with the
 * vDSP (macOS) and NEON paths. SSE2 is baseline on x86_64. */
#if !XEMU_USE_VDSP && (defined(__x86_64__) || defined(_M_X64))
#include <emmintrin.h>
#define XEMU_USE_SSE_MIX 1
#else
#define XEMU_USE_SSE_MIX 0
#endif

static inline void float_accumulate(float *dst, const float *src, int count)
{
#if XEMU_USE_VDSP
    /* vDSP_vadd: dst[i] = src1[i] + src2[i]. Use in-place (src2 == dst). */
    vDSP_vadd(src, 1, dst, 1, dst, 1, (vDSP_Length)count);
#elif defined(__aarch64__) && defined(__ARM_NEON)
    int i = 0;
    for (; i + 4 <= count; i += 4) {
        float32x4_t a = vld1q_f32(dst + i);
        float32x4_t b = vld1q_f32(src + i);
        vst1q_f32(dst + i, vaddq_f32(a, b));
    }
    for (; i < count; i++) {
        dst[i] += src[i];
    }
#elif XEMU_USE_SSE_MIX
    int i = 0;
    for (; i + 4 <= count; i += 4) {
        __m128 a = _mm_loadu_ps(dst + i);
        __m128 b = _mm_loadu_ps(src + i);
        _mm_storeu_ps(dst + i, _mm_add_ps(a, b));
    }
    for (; i < count; i++) {
        dst[i] += src[i];
    }
#else
    for (int i = 0; i < count; i++) {
        dst[i] += src[i];
    }
#endif
}

static const struct {
    hwaddr top, current, next;
} voice_list_regs[] = {
    { NV_PAPU_TVL2D, NV_PAPU_CVL2D, NV_PAPU_NVL2D }, // 2D
    { NV_PAPU_TVL3D, NV_PAPU_CVL3D, NV_PAPU_NVL3D }, // 3D
    { NV_PAPU_TVLMP, NV_PAPU_CVLMP, NV_PAPU_NVLMP }, // MP
};

static inline uint16_t ram_ldw(MCPXAPUState *d, hwaddr addr)
{
    if (__builtin_expect(addr + 2 <= d->ram_size, 1)) {
        return lduw_le_p(&d->ram_ptr[addr]);
    }
    if (ram_oob_dropped(d)) {
        return 0;
    }
    return lduw_le_phys(&address_space_memory, addr);
}

static inline uint8_t ram_ldb(MCPXAPUState *d, hwaddr addr)
{
    if (__builtin_expect(addr + 1 <= d->ram_size, 1)) {
        return d->ram_ptr[addr];
    }
    if (ram_oob_dropped(d)) {
        return 0;
    }
    return ldub_phys(&address_space_memory, addr);
}

/*
 * Storing straight into d->ram_ptr skips the address-space dispatch of
 * stl_le_phys()/stb_phys(), but it also skips their
 * invalidate_and_set_dirty(). xemu adds GPU dirty clients on system RAM
 * (DIRTY_MEMORY_NV2A / _NV2A_TEX, include/exec/ramlist.h) and the Xbox
 * is a UMA machine, so an APU write landing in a page the NV2A has
 * cached as a texture or vertex buffer must still flip those bits.
 * Setting them is cheaper than the full address-space dispatch, but it
 * is not free - see the cost note below.
 *
 * The mask is DIRTY_CLIENTS_NOCODE, matching invalidate_and_set_dirty():
 * that helper only sets the CODE bit because it has just invalidated
 * the TBs. Setting CODE here without invalidating would tell
 * notdirty_write() (accel/tcg/cputlb.c) that the page no longer needs
 * TB invalidation on the guest's next store to it, so a page holding
 * translated code could go on executing stale TBs. Leaving it clear
 * keeps that path exactly as it behaves today.
 *
 * The marking is not free and its cost here has never been measured:
 * physical_memory_set_dirty_range() takes an RCU read-side lock, and
 * this tree builds without CONFIG_MEMBARRIER, so smp_mb_placeholder()
 * (include/qemu/sys_membarrier.h) is a real smp_mb() - two full
 * barriers per call - plus up to four contended atomic bitmap ORs
 * (DIRTY_CLIENTS_NOCODE covers VGA, MIGRATION, NV2A, NV2A_TEX), paid
 * by the APU frame thread on every voice-register store.
 *
 * The marking is therefore a per-platform build choice, in the style of
 * the sub-page dirty gate (0aeb1998c3): off on Apple, the platform whose
 * audio path this fork tuned and whose shipped behaviour is the
 * unmarked store, and on elsewhere, where nothing was measured against
 * the skip and the upstream-equivalent semantics are the safer default.
 */
static inline void ram_mark_dirty(MCPXAPUState *d, hwaddr addr, hwaddr size)
{
#ifndef __APPLE__
    physical_memory_set_dirty_range(
        memory_region_get_ram_addr(d->ram) + addr, size,
        DIRTY_CLIENTS_NOCODE);
#else
    /*
     * Except for the migration dirty log while it runs: migration and
     * incremental checkpoint restores copy only the pages it names.
     */
    if (unlikely(global_dirty_tracking)) {
        memory_region_set_client_dirty(d->ram, addr, size,
                                       DIRTY_MEMORY_MIGRATION);
    }
#endif
}

static inline void ram_stl(MCPXAPUState *d, hwaddr addr, uint32_t val)
{
    if (__builtin_expect(addr + 4 <= d->ram_size, 1)) {
        stl_le_p(&d->ram_ptr[addr], val);
        ram_mark_dirty(d, addr, 4);
    } else if (!ram_oob_dropped(d)) {
        stl_le_phys(&address_space_memory, addr, val);
    }
}

static inline void ram_stb(MCPXAPUState *d, hwaddr addr, uint8_t val)
{
    if (__builtin_expect(addr + 1 <= d->ram_size, 1)) {
        d->ram_ptr[addr] = val;
        ram_mark_dirty(d, addr, 1);
    } else if (!ram_oob_dropped(d)) {
        stb_phys(&address_space_memory, addr, val);
    }
}

static void set_notify_status(MCPXAPUState *d, uint32_t v, int notifier,
                              int status)
{
    /*
     * mcpx_apu_read / _write pair these register slots with
     * qatomic_read / _set; match that contract so guest MMIO and the
     * VP thread agree on the current notifier base even on weakly
     * ordered hosts where a guest FENADDR write can otherwise race
     * against an in-progress voice notify.
     */
    hwaddr notify_offset = qatomic_read(&d->regs[NV_PAPU_FENADDR]);
    notify_offset += 16 * (MCPX_HW_NOTIFIER_BASE_OFFSET +
                           v * MCPX_HW_NOTIFIER_COUNT + notifier);
    notify_offset += 15; // Final byte is status, same for all notifiers

    // FIXME: Check notify enable
    // FIXME: Set NV1BA0_NOTIFICATION_STATUS_IN_PROGRESS when appropriate
    ram_stb(d, notify_offset, status);

    // FIXME: Refactor this out of here
    // FIXME: Actually provied current envelope state
    ram_stb(d, notify_offset - 1, 1);

    qatomic_or(&d->regs[NV_PAPU_ISTS],
              NV_PAPU_ISTS_FEVINTSTS | NV_PAPU_ISTS_FENINTSTS);
    d->set_irq = true;
}

static void voice_reset_filters(MCPXAPUState *d, uint16_t v)
{
    assert(v < MCPX_HW_MAX_VOICES);
    memset(&d->vp.filters[v].svf, 0, sizeof(d->vp.filters[v].svf));
    hrtf_filter_clear_history(&d->vp.filters[v].hrtf);
    if (d->vp.filters[v].src.channels) {
        linear_src_reset(&d->vp.filters[v].src,
                         d->vp.filters[v].src.channels);
    }
}

static bool voice_should_mute(uint16_t v)
{
    bool m = (g_dbg_voice_monitor >= 0) && (v != g_dbg_voice_monitor);

    if (m && g_dbg_cache.vp.v[g_dbg_voice_monitor].multipass) {
        uint8_t mp_bin = g_dbg_cache.vp.v[g_dbg_voice_monitor].multipass_bin;
        struct McpxApuDebugVoice *d = &g_dbg_cache.vp.v[v];

        for (int i = 0; i < sizeof(d->bin) / sizeof(d->bin[0]); i++) {
            if (d->bin[i] == mp_bin) {
                m = false;
                break;
            }
        }
    }

    return m || mcpx_apu_debug_is_muted(v);
}

static float clampf(float v, float min, float max)
{
    if (v < min) {
        return min;
    } else if (v > max) {
        return max;
    } else {
        return v;
    }
}

static float g_attenuation_lut[4096];
static float g_pitch_lut[65536];
/*
 * LPF cutoff LUT. Indexed by the raw uint16 bits of the guest fc
 * field (signed interpretation). Collapses the per-voice-per-channel
 * double-precision pow(2, fc/4096) + clamp in voice_process to a
 * single 256 KiB load.
 */
static float g_lpf_fc_lut[65536];
/*
 * Envelope curve LUTs, indexed by normalized position [0, 1023]
 * representing s in [0, 1]. Both curves are smooth and well-behaved
 * over this domain; a 1024-entry table with plain floor-indexing
 * matches perceptual accuracy well below the voice-level 8-bit
 * quantization step.
 *  - g_env_decay_lut[i]   = exp(65536 * (1 - i/1023) * log(0.99988799))
 *                         = pow(0.99988799, 65536 * (1 - i/1023))
 *  - g_env_release_lut[i] = exp(-6.91 * (i / 1023))
 */
#define ENV_LUT_SIZE 1024
static float g_env_decay_lut[ENV_LUT_SIZE];
static float g_env_release_lut[ENV_LUT_SIZE];
static bool g_apu_luts_initialized = false;

static void apu_init_luts(void)
{
    if (g_apu_luts_initialized) return;
    for (int i = 0; i < 4096; i++) {
        g_attenuation_lut[i] = powf(10.0f, i / (64.0f * -20.0f));
    }
    for (int i = 0; i < 65536; i++) {
        int16_t signed_val = (int16_t)i;
        float p = powf(2.0f, signed_val / 4096.0f);
        g_pitch_lut[i] = 1.0f / p;
        if (p < 0.003906f) p = 0.003906f;
        else if (p > 1.0f) p = 1.0f;
        g_lpf_fc_lut[i] = p;
    }
    const float g_decay_base_log = logf(0.99988799f);
    for (int i = 0; i < ENV_LUT_SIZE; i++) {
        float s = (float)i / (float)(ENV_LUT_SIZE - 1);
        /* Decay shape: exp((1-s) * 65536 * log(0.99988799)) */
        g_env_decay_lut[i] = expf((1.0f - s) * 65536.0f * g_decay_base_log);
        /* Release shape: exp(-6.91 * s) */
        g_env_release_lut[i] = expf(-6.91f * s);
    }
    g_apu_luts_initialized = true;
}

/*
 * Lookup helper with saturation and linear interpolation. Most
 * callers feed `s` already clamped to [0, 1], so the early-out
 * branches above were reliably taken on boundary samples and
 * reliably NOT taken in the middle — fine for branch predictors
 * but still a pair of compares + conditional returns. Clamping
 * `scaled` with fminf/fmaxf is branchless (single FMIN/FMAX on
 * AArch64) and produces the same result for in-range inputs while
 * giving lut[0] / lut[N-1] exactly at the boundaries. NaN inputs
 * fall through to idx = 0 after the min (IEEE min/max treat NaN
 * conservatively), matching the "saturate at boundary" spirit of
 * the previous branching form.
 */
static inline float env_lut_lookup(const float *lut, float s)
{
    float scaled = fminf(fmaxf(s, 0.0f), 1.0f) *
                   (float)(ENV_LUT_SIZE - 1);
    int idx = (int)scaled;
    /*
     * `idx` is in [0, ENV_LUT_SIZE - 1] because scaled is clamped
     * to [0, ENV_LUT_SIZE - 1] and truncating a non-negative float
     * cannot round up. Guard `idx + 1` at the top boundary so the
     * interpolation falls back to the last entry without reading
     * out of bounds.
     */
    int next = idx + (idx < ENV_LUT_SIZE - 1);
    float frac = scaled - (float)idx;
    return lut[idx] + frac * (lut[next] - lut[idx]);
}

static float attenuate(uint16_t vol)
{
    vol &= 0xFFF;
    return (vol == 0xFFF) ? 0.0f : g_attenuation_lut[vol];
}

/*
 * The per-voice stack snapshot is indexed by a raw guest handle
 * (NV_PAPU_FECV takes any 32-bit MMIO value and fe_method forwards it
 * to voice_set_mask before any bounds check, and the voice-list walk
 * feeds back a NEXT_VOICE_HANDLE read straight out of guest RAM), but
 * filters[] only has MCPX_HW_MAX_VOICES entries. Bound the index here;
 * the accessors below reject the handle before ever calling this, so
 * the NULL return is defence in depth.
 */
static inline uint32_t *voice_snapshot(MCPXAPUState *d, uint16_t h)
{
    return __builtin_expect(h < MCPX_HW_MAX_VOICES, 1) ?
               d->vp.filters[h].voice_buf : NULL;
}

/*
 * An out-of-range handle must not fall through to the ram_ldl /
 * ram_stl path: those address the voice table at
 * VPVADDR + h * NV_PAVS_SIZE, which for h up to 65535 is up to ~5 MiB
 * past the table, so a table near the top of RAM (or a bogus VPVADDR)
 * puts it past d->ram_size and into the address_space_* fallback.
 * That fallback calls prepare_mmio_access() (system/physmem.c), which
 * takes the BQL when the target turns out to be MMIO - and these
 * accessors run on the APU frame thread with
 * d->lock held, while gp_write()/ep_write() take d->lock with the BQL
 * already held (dsp/gp_ep.c). BQL-after-d->lock is the inverse order:
 * a hang, not a crash. So drop the access (reads return 0, writes are
 * discarded) and say so once per run - unlike DPRINTF this is actually
 * compiled in, and unlike an assert() (which QEMU keeps enabled: no
 * -DNDEBUG anywhere in the release build) it is not a
 * guest-triggerable abort.
 *
 * The same fallback stays reachable for an IN-range handle whose
 * snapshot is NULL if the guest points VPVADDR outside RAM. That is
 * pre-existing (main's ram_ldl/ram_stl already dispatch to
 * address_space_memory past d->ram_size) and is not touched here.
 */
static bool voice_handle_oob(uint16_t h)
{
    if (__builtin_expect(h < MCPX_HW_MAX_VOICES, 1)) {
        return false;
    }
    static bool warned;
    if (!qatomic_xchg(&warned, true)) {
        fprintf(stderr,
                "mcpx apu: voice register access for out-of-range handle %u "
                "(max %d) dropped (reported once per run)\n",
                (unsigned)h, MCPX_HW_MAX_VOICES - 1);
    }
    return true;
}

/* Once-per-run report of a VP method dropped for a guest value that names no slot. */
static void fe_dropped(bool *warned, uint32_t method, const char *what,
                       uint32_t value)
{
    if (!qatomic_xchg(warned, true)) {
        fprintf(stderr,
                "mcpx apu: VP method 0x%x dropped: %s 0x%x out of range "
                "(reported once per run)\n",
                (unsigned)method, what, (unsigned)value);
    }
}

/*
 * The voice a VP method names: VOICE_ON/RELEASE/OFF's handle field, FECV's
 * low 16 bits for VOICE_LOCK (as the FECV setters take it; a release past
 * the table goes to voice_unlock_all), FEAV's value for an inherited
 * VOICE_ON. Raw guest values, the 0xFFFF null handle included. What the
 * hardware does past its 256 voices is unknown: drop
 * the method, as voice_handle_oob drops a register access, rather than
 * reach the asserts in is_voice_locked / voice_lock_locked /
 * voice_reset_filters, ssl[] past its end, or (VOICE_OFF) a notifier up to
 * ~4 MiB past FENADDR. The report says whether the FE was trapped, since
 * methods still run (and overwrite FEDECPARAM) while it is.
 */
static bool fe_voice_oob(MCPXAPUState *d, uint32_t method, uint32_t h)
{
    static bool warned;

    if (__builtin_expect(h < MCPX_HW_MAX_VOICES, 1)) {
        return false;
    }
    if (!qatomic_xchg(&warned, true)) {
        uint32_t fectl = qatomic_read(&d->regs[NV_PAPU_FECTL]);
        fprintf(stderr,
                "mcpx apu: VP method 0x%x dropped: voice handle 0x%x out of "
                "range (FE %s; reported once per run)\n",
                (unsigned)method, (unsigned)h,
                (fectl & NV_PAPU_FECTL_FEMETHMODE) ==
                        NV_PAPU_FECTL_FEMETHMODE_TRAPPED ?
                    "trapped" : "running");
    }
    return true;
}

/* The HRTF entry SET_HRIR/_X write or SET_VOICE_TAR_HRTF reads. */
static bool fe_hrtf_entry_oob(uint32_t method, uint32_t entry)
{
    static bool warned;

    if (__builtin_expect(entry < HRTF_ENTRY_COUNT, 1)) {
        return false;
    }
    fe_dropped(&warned, method, "HRTF entry", entry);
    return true;
}

/* A byte or halfword MMIO write inside a 4-byte-pitch method range. */
static bool fe_misaligned(uint32_t method)
{
    static bool warned;

    if (__builtin_expect(!(method & 3), 1)) {
        return false;
    }
    fe_dropped(&warned, method, "method alignment", method & 3);
    return true;
}

static uint32_t voice_get_mask(MCPXAPUState *d, uint16_t voice_handle,
                               hwaddr offset, uint32_t mask)
{
    if (voice_handle_oob(voice_handle)) {
        return 0;
    }
    uint32_t *buf = voice_snapshot(d, voice_handle);
    if (buf) {
        return (ldl_le_p(&buf[offset / 4]) & mask) >> ctz32(mask);
    }
    /*
     * Guest may relocate the voice table via an MMIO write to
     * NV_PAPU_VPVADDR while the VP thread is running (rare but
     * observed on title transitions). mcpx_apu_read / _write use
     * qatomic_* on this slot; match the contract here so the voice
     * base is consistent across weakly-ordered CPUs.
     */
    hwaddr voice = qatomic_read(&d->regs[NV_PAPU_VPVADDR]) +
                   voice_handle * NV_PAVS_SIZE;
    return (ram_ldl(d, voice + offset) & mask) >> ctz32(mask);
}

/*
 * Read an entire 32-bit word out of the voice register block. Call
 * sites that extract multiple bit-ranges from the same word can use
 * this once and then bit-extract locally, amortizing the
 * voice_buf / ram_ldl fallback across all fields instead of paying
 * it per mask lookup (voice_get_mask above). Mirrors voice_get_mask's
 * fallback contract including the qatomic_read on VPVADDR.
 */
static inline uint32_t voice_get_word(MCPXAPUState *d, uint16_t voice_handle,
                                      hwaddr offset)
{
    if (voice_handle_oob(voice_handle)) {
        return 0;
    }
    uint32_t *buf = voice_snapshot(d, voice_handle);
    if (buf) {
        return ldl_le_p(&buf[offset / 4]);
    }
    hwaddr voice = qatomic_read(&d->regs[NV_PAPU_VPVADDR]) +
                   voice_handle * NV_PAVS_SIZE;
    return ram_ldl(d, voice + offset);
}

static inline uint32_t extract_field(uint32_t word, uint32_t mask)
{
    return (word & mask) >> ctz32(mask);
}

static void voice_set_mask(MCPXAPUState *d, uint16_t voice_handle,
                           hwaddr offset, uint32_t mask, uint32_t val)
{
    if (voice_handle_oob(voice_handle)) {
        return;
    }
    hwaddr voice = qatomic_read(&d->regs[NV_PAPU_VPVADDR]) +
                   voice_handle * NV_PAVS_SIZE;
    uint32_t *buf = voice_snapshot(d, voice_handle);
    uint32_t old;
    if (buf) {
        old = ldl_le_p(&buf[offset / 4]);
    } else {
        old = ram_ldl(d, voice + offset);
    }
    uint32_t new_val = (old & ~mask) | ((val << ctz32(mask)) & mask);
    if (new_val == old) {
        /*
         * Fast path: no bit changed, so the guest RAM word already
         * holds the target value. Skip both writes (the stack-buf and
         * the guest-RAM). voice_step_envelope and several fe_method
         * paths hit this frequently when tick-count masks land on the
         * same value they already had.
         */
        return;
    }
    if (buf) {
        stl_le_p(&buf[offset / 4], new_val);
    }
    ram_stl(d, voice + offset, new_val);
}

static void voice_off(MCPXAPUState *d, uint16_t v, XemuVoiceWhy why)
{
    xemu_voice_log(d, v, XEMU_VOICE_STOP, why);
    voice_set_mask(d, v, NV_PAVS_VOICE_PAR_STATE,
                   NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE, 0);

    bool stream = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_FMT,
                                 NV_PAVS_VOICE_CFG_FMT_DATA_TYPE);
    int notifier = MCPX_HW_NOTIFIER_SSLA_DONE;
    if (stream) {
        assert(v < MCPX_HW_MAX_VOICES);
        assert(d->vp.ssl[v].ssl_index <= 1);
        notifier += d->vp.ssl[v].ssl_index;
    }
    set_notify_status(d, v, notifier, NV1BA0_NOTIFICATION_STATUS_DONE_SUCCESS);
}

static void voice_lock_locked(MCPXAPUState *d, uint16_t v, bool lock)
{
    assert(v < MCPX_HW_MAX_VOICES);

    uint64_t mask = 1LL << (v % 64);
    /* Stamped when the voice becomes locked: a re-lock doesn't restart it */
    if (lock && !d->det.enabled &&
        !(qatomic_read(&d->vp.voice_locked[v / 64]) & mask)) {
        d->vp.lock_since_ns[v] = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    }
    /*
     * is_voice_locked() reads this word with qatomic_read; match the
     * contract here so any future lock-free reader sees a coherent
     * bitset instead of a plain RMW.
     */
    if (lock) {
        qatomic_or(&d->vp.voice_locked[v / 64], mask);
    } else {
        qatomic_and(&d->vp.voice_locked[v / 64], ~mask);
    }

    /*
     * Only voice_work_dispatch waits for this, and only for an unlock;
     * waking the frame thread otherwise (its pacing wait, or its park in
     * deterministic mode) makes it take d->lock while the guest's next
     * VP method in the same burst needs it.
     */
    if (!lock && d->vp.unlock_waiter) {
        qemu_cond_signal(&d->cond);
    }
}

static bool is_voice_locked(MCPXAPUState *d, uint16_t v)
{
    assert(v < MCPX_HW_MAX_VOICES);
    uint64_t mask = 1LL << (v % 64);
    return (qatomic_read(&d->vp.voice_locked[v / 64]) & mask) != 0;
}

/*
 * VOICE_LOCK(0) while FECV names no voice. Guests lock a voice with
 * SET_CURRENT_VOICE(h), VOICE_LOCK(1) and release it with VOICE_LOCK(0)
 * (DirectSound, every voice update), and xemu keys each lock on FECV as
 * that method finds it. OutRun 2 (Japan) sends a VOICE_LOCK with FECV past
 * the voice table at a stage change: it aborted, and dropped it froze,
 * which fits a lost release (the voice it had locked stays locked, and the
 * frame thread waits for it: voice_work_dispatch). What the hardware does
 * is unknown; a release that names no voice is taken to end the locks the
 * guest holds, all of them.
 */
static void voice_unlock_all(MCPXAPUState *d, uint32_t h)
{
    static bool warned;
    int held = 0;

    for (int i = 0; i < ARRAY_SIZE(d->vp.voice_locked); i++) {
        held += ctpop64(qatomic_xchg(&d->vp.voice_locked[i], 0));
    }
    if (!qatomic_xchg(&warned, true)) {
        fprintf(stderr,
                "mcpx apu: voice unlock with out-of-range handle 0x%x "
                "released all %d voice locks (reported once per run)\n",
                (unsigned)h, held);
    }
    if (held && d->vp.unlock_waiter) {
        qemu_cond_signal(&d->cond);
    }
}

static void set_hrir_coeff_tar(MCPXAPUState *d, int channel, int coeff_idx,
                               int8_t value)
{
    int entry = d->vp.hrtf.current_entry;
    d->vp.hrtf.entries[entry].hrir[channel][coeff_idx] = int8_to_float(value);
}

static void fe_method(MCPXAPUState *d, uint32_t method, uint32_t argument)
{
    unsigned int slot;

    trace_mcpx_apu_method(method, argument);

    //assert((d->regs[NV_PAPU_FECTL] & NV_PAPU_FECTL_FEMETHMODE) == 0);

    /*
     * mcpx_apu_read() reads d->regs[] lock-free via qatomic_read. All
     * stores here must match the atomic contract so torn reads and
     * compiler reorderings never expose partial state to the guest
     * MMIO path.
     */
    qatomic_set(&d->regs[NV_PAPU_FEDECMETH], method);
    qatomic_set(&d->regs[NV_PAPU_FEDECPARAM], argument);
    unsigned int selected_handle, list;
    switch (method) {
    case NV1BA0_PIO_VOICE_LOCK: {
        uint16_t v = qatomic_read(&d->regs[NV_PAPU_FECV]);
        if (v >= MCPX_HW_MAX_VOICES && !(argument & 1)) {
            voice_unlock_all(d, v);
            break;
        }
        if (fe_voice_oob(d, method, v)) {
            break;
        }
        if (!(argument & 1)) {
            /* A release that names the voice: its locks work again */
            d->vp.lock_suspect[v / 64] &= ~(1ULL << (v % 64));
        }
        voice_lock_locked(d, v, argument & 1);
        break;
    }
    case NV1BA0_PIO_SET_ANTECEDENT_VOICE:
        qatomic_set(&d->regs[NV_PAPU_FEAV], argument);
        break;
    case NV1BA0_PIO_VOICE_ON: {
        selected_handle = argument & NV1BA0_PIO_VOICE_ON_HANDLE;
        DPRINTF("VOICE %d ON\n", selected_handle);

        uint32_t feav = qatomic_read(&d->regs[NV_PAPU_FEAV]);
        list = GET_MASK(feav, NV_PAPU_FEAV_LST);
        unsigned int antecedent_voice = GET_MASK(feav, NV_PAPU_FEAV_VALUE);
        if (fe_voice_oob(d, method, selected_handle) ||
            (list == NV1BA0_PIO_SET_ANTECEDENT_VOICE_LIST_INHERIT &&
             fe_voice_oob(d, method, antecedent_voice))) {
            break;
        }

        bool locked = is_voice_locked(d, selected_handle);
        if (!locked) {
            voice_lock_locked(d, selected_handle, true);
        }

        if (list != NV1BA0_PIO_SET_ANTECEDENT_VOICE_LIST_INHERIT) {
            /* voice is added to the top of the selected list */
            unsigned int top_reg = voice_list_regs[list - 1].top;
            voice_set_mask(d, selected_handle, NV_PAVS_VOICE_TAR_PITCH_LINK,
                           NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE,
                           qatomic_read(&d->regs[top_reg]));
            qatomic_set(&d->regs[top_reg], selected_handle);
        } else {
            /* voice is added after the antecedent voice */
            uint32_t next_handle = voice_get_mask(
                d, antecedent_voice, NV_PAVS_VOICE_TAR_PITCH_LINK,
                NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE);
            voice_set_mask(d, selected_handle, NV_PAVS_VOICE_TAR_PITCH_LINK,
                           NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE,
                           next_handle);
            voice_set_mask(d, antecedent_voice, NV_PAVS_VOICE_TAR_PITCH_LINK,
                           NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE,
                           selected_handle);
        }

        // FIXME: Should set CBO here?
        voice_set_mask(d, selected_handle, NV_PAVS_VOICE_PAR_OFFSET,
                       NV_PAVS_VOICE_PAR_OFFSET_CBO, 0);
        d->vp.ssl[selected_handle].ssl_seg = 0; // FIXME: verify this
        d->vp.ssl[selected_handle].ssl_index = 0; // FIXME: verify this

        unsigned int ea_start = GET_MASK(argument, NV1BA0_PIO_VOICE_ON_ENVA);
        voice_set_mask(d, selected_handle, NV_PAVS_VOICE_PAR_STATE,
                       NV_PAVS_VOICE_PAR_STATE_EACUR, ea_start);
        if (ea_start == NV_PAVS_VOICE_PAR_STATE_EFCUR_DELAY) {
            uint16_t delay_time =
                voice_get_mask(d, selected_handle, NV_PAVS_VOICE_CFG_ENV0,
                               NV_PAVS_VOICE_CFG_ENV0_EA_DELAYTIME);
            voice_set_mask(d, selected_handle, NV_PAVS_VOICE_CUR_ECNT,
                           NV_PAVS_VOICE_CUR_ECNT_EACOUNT, delay_time * 16);
        } else if (ea_start == NV_PAVS_VOICE_PAR_STATE_EFCUR_ATTACK) {
            voice_set_mask(d, selected_handle, NV_PAVS_VOICE_CUR_ECNT,
                           NV_PAVS_VOICE_CUR_ECNT_EACOUNT, 0);
        } else if (ea_start == NV_PAVS_VOICE_PAR_STATE_EFCUR_HOLD) {
            uint16_t hold_time =
                voice_get_mask(d, selected_handle, NV_PAVS_VOICE_CFG_ENVA,
                               NV_PAVS_VOICE_CFG_ENVA_EA_HOLDTIME);
            voice_set_mask(d, selected_handle, NV_PAVS_VOICE_CUR_ECNT,
                           NV_PAVS_VOICE_CUR_ECNT_EACOUNT, hold_time * 16);
        }
        // FIXME: Will count be overwritten in other cases too?

        unsigned int ef_start = GET_MASK(argument, NV1BA0_PIO_VOICE_ON_ENVF);
        voice_set_mask(d, selected_handle, NV_PAVS_VOICE_PAR_STATE,
                       NV_PAVS_VOICE_PAR_STATE_EFCUR, ef_start);
        if (ef_start == NV_PAVS_VOICE_PAR_STATE_EFCUR_DELAY) {
            uint16_t delay_time =
                voice_get_mask(d, selected_handle, NV_PAVS_VOICE_CFG_ENV1,
                               NV_PAVS_VOICE_CFG_ENV0_EA_DELAYTIME);
            voice_set_mask(d, selected_handle, NV_PAVS_VOICE_CUR_ECNT,
                           NV_PAVS_VOICE_CUR_ECNT_EFCOUNT, delay_time * 16);
        } else if (ef_start == NV_PAVS_VOICE_PAR_STATE_EFCUR_ATTACK) {
            voice_set_mask(d, selected_handle, NV_PAVS_VOICE_CUR_ECNT,
                           NV_PAVS_VOICE_CUR_ECNT_EFCOUNT, 0);
        } else if (ef_start == NV_PAVS_VOICE_PAR_STATE_EFCUR_HOLD) {
            uint16_t hold_time =
                voice_get_mask(d, selected_handle, NV_PAVS_VOICE_CFG_ENVF,
                               NV_PAVS_VOICE_CFG_ENVA_EA_HOLDTIME);
            voice_set_mask(d, selected_handle, NV_PAVS_VOICE_CUR_ECNT,
                           NV_PAVS_VOICE_CUR_ECNT_EFCOUNT, hold_time * 16);
        }
        // FIXME: Will count be overwritten in other cases too?

        voice_reset_filters(d, selected_handle);
        voice_set_mask(d, selected_handle, NV_PAVS_VOICE_PAR_STATE,
                       NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE, 1);
        xemu_voice_log(d, selected_handle, XEMU_VOICE_START,
                       XEMU_VOICE_WHY_NONE);

        if (!locked) {
            voice_lock_locked(d, selected_handle, false);
        }

        break;
    }
    case NV1BA0_PIO_VOICE_RELEASE: {
        selected_handle = argument & NV1BA0_PIO_VOICE_ON_HANDLE;
        if (fe_voice_oob(d, method, selected_handle)) {
            break;
        }

        // FIXME: What if already in release? Restart envelope?
        // FIXME: Should release count ascend or descend?

        bool locked = is_voice_locked(d, selected_handle);
        if (!locked) {
            voice_lock_locked(d, selected_handle, true);
        }

        uint16_t rr;
        rr = voice_get_mask(d, selected_handle, NV_PAVS_VOICE_TAR_LFO_ENV,
                            NV_PAVS_VOICE_TAR_LFO_ENV_EA_RELEASERATE);
        voice_set_mask(d, selected_handle, NV_PAVS_VOICE_CUR_ECNT,
                       NV_PAVS_VOICE_CUR_ECNT_EACOUNT, rr * 16);
        voice_set_mask(d, selected_handle, NV_PAVS_VOICE_PAR_STATE,
                       NV_PAVS_VOICE_PAR_STATE_EACUR,
                       NV_PAVS_VOICE_PAR_STATE_EFCUR_RELEASE);

        rr = voice_get_mask(d, selected_handle, NV_PAVS_VOICE_CFG_MISC,
                            NV_PAVS_VOICE_CFG_MISC_EF_RELEASERATE);
        voice_set_mask(d, selected_handle, NV_PAVS_VOICE_CUR_ECNT,
                       NV_PAVS_VOICE_CUR_ECNT_EFCOUNT, rr * 16);
        voice_set_mask(d, selected_handle, NV_PAVS_VOICE_PAR_STATE,
                       NV_PAVS_VOICE_PAR_STATE_EFCUR,
                       NV_PAVS_VOICE_PAR_STATE_EFCUR_RELEASE);
        xemu_voice_log(d, selected_handle, XEMU_VOICE_RELEASE,
                       XEMU_VOICE_WHY_NONE);

        if (!locked) {
            voice_lock_locked(d, selected_handle, false);
        }

        break;
    }
    case NV1BA0_PIO_VOICE_OFF: {
        uint16_t v = argument & NV1BA0_PIO_VOICE_OFF_HANDLE;
        if (fe_voice_oob(d, method, v)) {
            break;
        }
        voice_off(d, v, XEMU_VOICE_WHY_GUEST);
        break;
    }
    case NV1BA0_PIO_VOICE_PAUSE:
        voice_set_mask(d, argument & NV1BA0_PIO_VOICE_PAUSE_HANDLE,
                       NV_PAVS_VOICE_PAR_STATE, NV_PAVS_VOICE_PAR_STATE_PAUSED,
                       (argument & NV1BA0_PIO_VOICE_PAUSE_ACTION) != 0);
        xemu_voice_log(d, argument & NV1BA0_PIO_VOICE_PAUSE_HANDLE,
                       (argument & NV1BA0_PIO_VOICE_PAUSE_ACTION) ?
                       XEMU_VOICE_PAUSE : XEMU_VOICE_RESUME,
                       XEMU_VOICE_WHY_NONE);
        break;
    case NV1BA0_PIO_SET_CURRENT_HRTF_ENTRY: {
        int handle = GET_MASK(argument, NV1BA0_PIO_SET_CURRENT_HRTF_ENTRY_HANDLE);
        d->vp.hrtf.current_entry = handle;
        break;
    }
    case NV1BA0_PIO_SET_CURRENT_VOICE:
        qatomic_set(&d->regs[NV_PAPU_FECV], argument);
        break;
    case NV1BA0_PIO_SET_VOICE_CFG_VBIN:
        voice_set_mask(d, qatomic_read(&d->regs[NV_PAPU_FECV]), NV_PAVS_VOICE_CFG_VBIN,
                       0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_CFG_FMT:
        voice_set_mask(d, qatomic_read(&d->regs[NV_PAPU_FECV]), NV_PAVS_VOICE_CFG_FMT,
                       0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_CFG_ENV0:
        voice_set_mask(d, qatomic_read(&d->regs[NV_PAPU_FECV]), NV_PAVS_VOICE_CFG_ENV0,
                       0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_CFG_ENVA:
        voice_set_mask(d, qatomic_read(&d->regs[NV_PAPU_FECV]), NV_PAVS_VOICE_CFG_ENVA,
                       0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_CFG_ENV1:
        voice_set_mask(d, qatomic_read(&d->regs[NV_PAPU_FECV]), NV_PAVS_VOICE_CFG_ENV1,
                       0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_CFG_ENVF:
        voice_set_mask(d, qatomic_read(&d->regs[NV_PAPU_FECV]), NV_PAVS_VOICE_CFG_ENVF,
                       0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_CFG_MISC:
        voice_set_mask(d, qatomic_read(&d->regs[NV_PAPU_FECV]), NV_PAVS_VOICE_CFG_MISC,
                       0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_TAR_HRTF: {
        int handle = GET_MASK(argument, NV1BA0_PIO_SET_VOICE_TAR_HRTF_HANDLE);
        /*
         * FECV holds whatever 32-bit value the guest last wrote via
         * NV1BA0_PIO_SET_CURRENT_VOICE. Read it unsigned: as an int,
         * any value >= 0x80000000 is negative and still passes the
         * `< MCPX_HW_MAX_3D_VOICES` test below, indexing filters[]
         * with a negative subscript. Identical for in-range handles.
         */
        uint32_t current_voice = qatomic_read(&d->regs[NV_PAPU_FECV]);
        voice_set_mask(d, current_voice, NV_PAVS_VOICE_CFG_HRTF_TARGET,
                       NV_PAVS_VOICE_CFG_HRTF_TARGET_HANDLE, handle);
        if (current_voice < MCPX_HW_MAX_3D_VOICES &&
            handle != HRTF_NULL_HANDLE &&
            !fe_hrtf_entry_oob(method, handle)) {
            // FIXME: Xbox software seems to reliably set voice HRTF handles
            // after updating filter parameters, however it may be possible to
            // update parameter targets for an active voice.
            hrtf_filter_set_target_params(&d->vp.filters[current_voice].hrtf,
                                          d->vp.hrtf.entries[handle].hrir,
                                          d->vp.hrtf.entries[handle].itd);
        }
        break;
    }
    case NV1BA0_PIO_SET_VOICE_TAR_VOLA:
        voice_set_mask(d, qatomic_read(&d->regs[NV_PAPU_FECV]), NV_PAVS_VOICE_TAR_VOLA,
                       0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_TAR_VOLB:
        voice_set_mask(d, qatomic_read(&d->regs[NV_PAPU_FECV]), NV_PAVS_VOICE_TAR_VOLB,
                       0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_TAR_VOLC:
        voice_set_mask(d, qatomic_read(&d->regs[NV_PAPU_FECV]), NV_PAVS_VOICE_TAR_VOLC,
                       0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_LFO_ENV:
        voice_set_mask(d, qatomic_read(&d->regs[NV_PAPU_FECV]), NV_PAVS_VOICE_TAR_LFO_ENV,
                       0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_TAR_FCA:
        voice_set_mask(d, qatomic_read(&d->regs[NV_PAPU_FECV]), NV_PAVS_VOICE_TAR_FCA,
                       0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_TAR_FCB:
        voice_set_mask(d, qatomic_read(&d->regs[NV_PAPU_FECV]), NV_PAVS_VOICE_TAR_FCB,
                       0xFFFFFFFF, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_TAR_PITCH:
        voice_set_mask(d, qatomic_read(&d->regs[NV_PAPU_FECV]), NV_PAVS_VOICE_TAR_PITCH_LINK,
                       NV_PAVS_VOICE_TAR_PITCH_LINK_PITCH,
                       (argument & NV1BA0_PIO_SET_VOICE_TAR_PITCH_STEP) >> 16);
        break;
    case NV1BA0_PIO_SET_VOICE_CFG_BUF_BASE:
        voice_set_mask(d, qatomic_read(&d->regs[NV_PAPU_FECV]), NV_PAVS_VOICE_CUR_PSL_START,
                       NV_PAVS_VOICE_CUR_PSL_START_BA, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_CFG_BUF_LBO:
        voice_set_mask(d, qatomic_read(&d->regs[NV_PAPU_FECV]), NV_PAVS_VOICE_CUR_PSH_SAMPLE,
                       NV_PAVS_VOICE_CUR_PSH_SAMPLE_LBO, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_BUF_CBO:
        voice_set_mask(d, qatomic_read(&d->regs[NV_PAPU_FECV]), NV_PAVS_VOICE_PAR_OFFSET,
                       NV_PAVS_VOICE_PAR_OFFSET_CBO, argument);
        break;
    case NV1BA0_PIO_SET_VOICE_CFG_BUF_EBO:
        voice_set_mask(d, qatomic_read(&d->regs[NV_PAPU_FECV]), NV_PAVS_VOICE_PAR_NEXT,
                       NV_PAVS_VOICE_PAR_NEXT_EBO, argument);
        break;
    case NV1BA0_PIO_SET_HRIR ... NV1BA0_PIO_SET_HRIR_X - 1: {
        if (fe_hrtf_entry_oob(method, d->vp.hrtf.current_entry)) {
            break;
        }
        slot = (method - NV1BA0_PIO_SET_HRIR) / 4;
        int8_t left0 = GET_MASK(argument, NV1BA0_PIO_SET_HRIR_LEFT0);
        int8_t right0 = GET_MASK(argument, NV1BA0_PIO_SET_HRIR_RIGHT0);
        int8_t left1 = GET_MASK(argument, NV1BA0_PIO_SET_HRIR_LEFT1);
        int8_t right1 = GET_MASK(argument, NV1BA0_PIO_SET_HRIR_RIGHT1);
        int coeff_idx = slot * 2;
        set_hrir_coeff_tar(d, 0, coeff_idx, left0);
        set_hrir_coeff_tar(d, 1, coeff_idx, right0);
        coeff_idx += 1;
        set_hrir_coeff_tar(d, 0, coeff_idx, left1);
        set_hrir_coeff_tar(d, 1, coeff_idx, right1);
        break;
    }
    case NV1BA0_PIO_SET_HRIR_X: {
        if (fe_hrtf_entry_oob(method, d->vp.hrtf.current_entry)) {
            break;
        }
        int8_t left30 = GET_MASK(argument, NV1BA0_PIO_SET_HRIR_X_LEFT30);
        int8_t right30 = GET_MASK(argument, NV1BA0_PIO_SET_HRIR_X_RIGHT30);
        int16_t itd = GET_MASK(argument, NV1BA0_PIO_SET_HRIR_X_ITD);
        set_hrir_coeff_tar(d, 0, 30, left30);
        set_hrir_coeff_tar(d, 1, 30, right30);
        d->vp.hrtf.entries[d->vp.hrtf.current_entry].itd = s6p9_to_float(itd);
        break;
    }
    case NV1BA0_PIO_SET_CURRENT_INBUF_SGE:
        d->vp.inbuf_sge_handle = argument & NV1BA0_PIO_SET_CURRENT_INBUF_SGE_HANDLE;
        break;
    case NV1BA0_PIO_SET_CURRENT_INBUF_SGE_OFFSET: {
        // FIXME: Is there an upper limit for the SGE table size?
        // FIXME: NV_PAPU_VPSGEADDR is probably bad, as outbuf SGE use the same
        // handle range (or that is also wrong)
        hwaddr sge_address =
            qatomic_read(&d->regs[NV_PAPU_VPSGEADDR]) + d->vp.inbuf_sge_handle * 8;
        ram_stl(d, sge_address,
                argument &
                    NV1BA0_PIO_SET_CURRENT_INBUF_SGE_OFFSET_PARAMETER);
        DPRINTF("Wrote inbuf SGE[0x%X] = 0x%08X\n", d->vp.inbuf_sge_handle,
                argument & NV1BA0_PIO_SET_CURRENT_INBUF_SGE_OFFSET_PARAMETER);
        break;
    }
    CASE_4(NV1BA0_PIO_SET_OUTBUF_BA, 8): // 8 byte pitch, 4 entries
#ifdef DEBUG_MCPX
        slot = (method - NV1BA0_PIO_SET_OUTBUF_BA) / 8;
        //FIXME: Use NV1BA0_PIO_SET_OUTBUF_BA_ADDRESS = 0x007FFF00 ?
        DPRINTF("outbuf_ba[%d]: 0x%08X\n", slot, argument);
#endif
        //assert(false); //FIXME: Enable assert! no idea what this reg does
        break;
    CASE_4(NV1BA0_PIO_SET_OUTBUF_LEN, 8): // 8 byte pitch, 4 entries
#ifdef DEBUG_MCPX
        slot = (method - NV1BA0_PIO_SET_OUTBUF_LEN) / 8;
        //FIXME: Use NV1BA0_PIO_SET_OUTBUF_LEN_VALUE = 0x007FFF00 ?
        DPRINTF("outbuf_len[%d]: 0x%08X\n", slot, argument);
#endif
        //assert(false); //FIXME: Enable assert! no idea what this reg does
        break;
    case NV1BA0_PIO_SET_CURRENT_OUTBUF_SGE:
        d->vp.outbuf_sge_handle =
            argument & NV1BA0_PIO_SET_CURRENT_OUTBUF_SGE_HANDLE;
        break;
    case NV1BA0_PIO_SET_CURRENT_OUTBUF_SGE_OFFSET: {
        // FIXME: Is there an upper limit for the SGE table size?
        // FIXME: NV_PAPU_VPSGEADDR is probably bad, as inbuf SGE use the same
        // handle range (or that is also wrong)
        // NV_PAPU_EPFADDR   EP outbufs
        // NV_PAPU_GPFADDR   GP outbufs
        // But how does it know which outbuf is being written?!
        hwaddr sge_address =
            qatomic_read(&d->regs[NV_PAPU_VPSGEADDR]) + d->vp.outbuf_sge_handle * 8;
        ram_stl(d, sge_address,
                argument &
                    NV1BA0_PIO_SET_CURRENT_OUTBUF_SGE_OFFSET_PARAMETER);
        DPRINTF("Wrote outbuf SGE[0x%X] = 0x%08X\n", d->vp.outbuf_sge_handle,
                argument & NV1BA0_PIO_SET_CURRENT_OUTBUF_SGE_OFFSET_PARAMETER);
        break;
    }
    case NV1BA0_PIO_SET_VOICE_SSL_A: {
        int ssl = 0;
        /*
         * Same as the HRTF case: FECV is a raw guest value, so keep it
         * unsigned and bounds-check it instead of asserting. The
         * assert this replaces read FECV into a signed int, so it
         * passed for any value >= 0x80000000 and ssl[] was then
         * written at a negative index.
         */
        uint32_t current_voice = qatomic_read(&d->regs[NV_PAPU_FECV]);
        if (current_voice >= MCPX_HW_MAX_VOICES) {
            DPRINTF("SSL for out-of-range voice %u ignored\n", current_voice);
            break;
        }
        d->vp.ssl[current_voice].base[ssl] =
            GET_MASK(argument, NV1BA0_PIO_SET_VOICE_SSL_A_BASE);
        d->vp.ssl[current_voice].count[ssl] =
            GET_MASK(argument, NV1BA0_PIO_SET_VOICE_SSL_A_COUNT);
        // d->vp.ssl[current_voice].ssl_index = 0;
        DPRINTF("SSL%c Base = %x, Count = %d\n", 'A' + ssl,
                d->vp.ssl[current_voice].base[ssl],
                d->vp.ssl[current_voice].count[ssl]);
        break;
    }
    // FIXME: Refactor into above
    case NV1BA0_PIO_SET_VOICE_SSL_B: {
        int ssl = 1;
        /*
         * Same as the HRTF case: FECV is a raw guest value, so keep it
         * unsigned and bounds-check it instead of asserting. The
         * assert this replaces read FECV into a signed int, so it
         * passed for any value >= 0x80000000 and ssl[] was then
         * written at a negative index.
         */
        uint32_t current_voice = qatomic_read(&d->regs[NV_PAPU_FECV]);
        if (current_voice >= MCPX_HW_MAX_VOICES) {
            DPRINTF("SSL for out-of-range voice %u ignored\n", current_voice);
            break;
        }
        d->vp.ssl[current_voice].base[ssl] =
            GET_MASK(argument, NV1BA0_PIO_SET_VOICE_SSL_A_BASE);
        d->vp.ssl[current_voice].count[ssl] =
            GET_MASK(argument, NV1BA0_PIO_SET_VOICE_SSL_A_COUNT);
        // d->vp.ssl[current_voice].ssl_index = 0;
        DPRINTF("SSL%c Base = %x, Count = %d\n", 'A' + ssl,
                d->vp.ssl[current_voice].base[ssl],
                d->vp.ssl[current_voice].count[ssl]);
        break;
    }
    case NV1BA0_PIO_SET_CURRENT_SSL: {
        static bool warned;
        if ((argument & 0x3f) ||
            argument >= MCPX_HW_MAX_SSL_PRDS * NV_PSGE_SIZE) {
            /* ssl_base_page keeps its last good value */
            fe_dropped(&warned, method, "SSL base", argument);
            break;
        }
        d->vp.ssl_base_page = argument;
        break;
    }
    case NV1BA0_PIO_SET_SSL_SEGMENT_OFFSET ...
         NV1BA0_PIO_SET_SSL_SEGMENT_LENGTH+8*64-1: {
        // 64 offset/base pairs relative to segment base
        // FIXME: Entries are 64b, assuming they are stored
        // like this <[offset,length],...>
        if (fe_misaligned(method)) {
            break;
        }
        hwaddr addr = qatomic_read(&d->regs[NV_PAPU_VPSSLADDR])
                      + (d->vp.ssl_base_page * 8)
                      + (method - NV1BA0_PIO_SET_SSL_SEGMENT_OFFSET);
        ram_stl(d, addr, argument);
        DPRINTF("  ssl_segment[%x + %x].%s = %x\n",
            d->vp.ssl_base_page,
            (method - NV1BA0_PIO_SET_SSL_SEGMENT_OFFSET)/8,
            method & 4 ? "length" : "offset",
            argument);
        break;
    }
    case NV1BA0_PIO_SET_HRTF_SUBMIXES:
        d->vp.hrtf_submix[0] = (argument >>  0) & 0x1f;
        d->vp.hrtf_submix[1] = (argument >>  8) & 0x1f;
        d->vp.hrtf_submix[2] = (argument >> 16) & 0x1f;
        d->vp.hrtf_submix[3] = (argument >> 24) & 0x1f;
        break;
    case NV1BA0_PIO_SET_HRTF_HEADROOM:
        d->vp.hrtf_headroom = argument & NV1BA0_PIO_SET_HRTF_HEADROOM_AMOUNT;
        break;
    case NV1BA0_PIO_SET_SUBMIX_HEADROOM ...
         NV1BA0_PIO_SET_SUBMIX_HEADROOM+4*(NUM_MIXBINS-1):
        if (fe_misaligned(method)) {
            break;
        }
        slot = (method-NV1BA0_PIO_SET_SUBMIX_HEADROOM)/4;
        d->vp.submix_headroom[slot] =
            argument & NV1BA0_PIO_SET_SUBMIX_HEADROOM_AMOUNT;
        break;
    case SE2FE_IDLE_VOICE: {
        /*
         * Posted by the setup engine's walk (vp_walk), which has checked
         * FETFORCE1 and stops at the voice until the guest lets the FE run
         * again. One atomic store moves FEMETHMODE and FETRAPREASON
         * together, so the lock-free MMIO reader never sees half of it.
         * FETINTSTS is raised here, once per trap: the guest's handler acks
         * ISTS before it un-traps, and an interrupt status derived from
         * FECTL ran it a second time on the stale FEDECMETH/FEDECPARAM.
         */
        uint32_t fectl = qatomic_read(&d->regs[NV_PAPU_FECTL]);
        fectl &= ~(NV_PAPU_FECTL_FEMETHMODE |
                   NV_PAPU_FECTL_FETRAPREASON);
        fectl |= NV_PAPU_FECTL_FEMETHMODE_TRAPPED |
                 NV_PAPU_FECTL_FETRAPREASON_REQUESTED;
        qatomic_set(&d->regs[NV_PAPU_FECTL], fectl);
        qatomic_or(&d->regs[NV_PAPU_ISTS], NV_PAPU_ISTS_FETINTSTS);
        DPRINTF("idle voice %d\n", argument);
        d->set_irq = true;
        d->vp.walk.trapped_since_ns = 0; /* the watchdog times this trap */
        if (d->det.enabled) {
            d->vp.walk.trap_vns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        }
        break;
    }
    default:
        DPRINTF("Unrecognized method: 0x%08x\n", method);
        assert(!"Unrecognized VP method - could be unimplemented or invalid");
        break;
    }
}

/*
 * The FE takes no method while it is trapped or halted: the guest's handler
 * reads the trapping method from FEDECMETH/FEDECPARAM, edits the voice lists
 * and lets it run again (FECTL back to free running), and methods written
 * meanwhile wait in the PIO FIFO, in order. No hardware test shows it; it is
 * what DirectSound's handler needs (it reads the trap after the walk and
 * the guest's own writes could land in between), what NVIDIA's other method
 * engines do on a trap, and what two other emulators settled on. Running
 * them at once, as xemu did, overwrote FEDECMETH/FEDECPARAM before the
 * handler read them (6-11% of Azurik's idle-voice traps): Azurik's
 * DirectSound checks for 0x8000 and only retries, but PGR2's reads
 * VOICE_LOCK(1)'s argument as the voice.
 */
bool mcpx_apu_vp_fe_runs(MCPXAPUState *d)
{
    return !(qatomic_read(&d->regs[NV_PAPU_FECTL]) &
             NV_PAPU_FECTL_FEMETHMODE);
}

/* The VP methods fe_method decodes: vp_write's FE cases */
static bool vp_method_is_fe(uint32_t addr)
{
    switch (addr) {
    case NV1BA0_PIO_SET_ANTECEDENT_VOICE:
    case NV1BA0_PIO_VOICE_LOCK:
    case NV1BA0_PIO_VOICE_ON:
    case NV1BA0_PIO_VOICE_RELEASE:
    case NV1BA0_PIO_VOICE_OFF:
    case NV1BA0_PIO_VOICE_PAUSE:
    case NV1BA0_PIO_SET_CURRENT_HRTF_ENTRY:
    case NV1BA0_PIO_SET_CURRENT_VOICE:
    case NV1BA0_PIO_SET_VOICE_CFG_VBIN:
    case NV1BA0_PIO_SET_VOICE_CFG_FMT:
    case NV1BA0_PIO_SET_VOICE_CFG_ENV0:
    case NV1BA0_PIO_SET_VOICE_CFG_ENVA:
    case NV1BA0_PIO_SET_VOICE_CFG_ENV1:
    case NV1BA0_PIO_SET_VOICE_CFG_ENVF:
    case NV1BA0_PIO_SET_VOICE_CFG_MISC:
    case NV1BA0_PIO_SET_VOICE_TAR_HRTF:
    case NV1BA0_PIO_SET_VOICE_TAR_VOLA:
    case NV1BA0_PIO_SET_VOICE_TAR_VOLB:
    case NV1BA0_PIO_SET_VOICE_TAR_VOLC:
    case NV1BA0_PIO_SET_VOICE_LFO_ENV:
    case NV1BA0_PIO_SET_VOICE_TAR_FCA:
    case NV1BA0_PIO_SET_VOICE_TAR_FCB:
    case NV1BA0_PIO_SET_VOICE_TAR_PITCH:
    case NV1BA0_PIO_SET_VOICE_CFG_BUF_BASE:
    case NV1BA0_PIO_SET_VOICE_CFG_BUF_LBO:
    case NV1BA0_PIO_SET_VOICE_BUF_CBO:
    case NV1BA0_PIO_SET_VOICE_CFG_BUF_EBO:
    case NV1BA0_PIO_SET_HRIR ... NV1BA0_PIO_SET_HRIR_X - 1:
    case NV1BA0_PIO_SET_HRIR_X:
    case NV1BA0_PIO_SET_CURRENT_INBUF_SGE:
    case NV1BA0_PIO_SET_CURRENT_INBUF_SGE_OFFSET:
    CASE_4(NV1BA0_PIO_SET_OUTBUF_BA, 8): // 8 byte pitch, 4 entries
    CASE_4(NV1BA0_PIO_SET_OUTBUF_LEN, 8): // 8 byte pitch, 4 entries
    case NV1BA0_PIO_SET_CURRENT_OUTBUF_SGE:
    case NV1BA0_PIO_SET_CURRENT_OUTBUF_SGE_OFFSET:
    case NV1BA0_PIO_SET_CURRENT_SSL:
    case NV1BA0_PIO_SET_SSL_SEGMENT_OFFSET ...
         NV1BA0_PIO_SET_SSL_SEGMENT_LENGTH+8*64-1:
    case NV1BA0_PIO_SET_VOICE_SSL_A:
    case NV1BA0_PIO_SET_VOICE_SSL_B:
    case NV1BA0_PIO_SET_HRTF_SUBMIXES:
    case NV1BA0_PIO_SET_HRTF_HEADROOM:
    case NV1BA0_PIO_SET_SUBMIX_HEADROOM ...
         NV1BA0_PIO_SET_SUBMIX_HEADROOM+4*(NUM_MIXBINS-1):
        return true;
    default:
        return false;
    }
}

static void fe_fifo_push(MCPXAPUState *d, uint32_t method, uint32_t argument)
{
    uint32_t count = d->vp.fe_fifo.count;

    if (count >= MCPX_FE_FIFO_CAP) {
        /* PIO_FREE read 0: the guest wrote without checking it */
        static bool warned;
        if (!qatomic_xchg(&warned, true)) {
            fprintf(stderr, "mcpx apu: VP method 0x%x dropped: %d methods "
                    "already wait for the FE (FECTL 0x%x; reported once per "
                    "run)\n", (unsigned)method, MCPX_FE_FIFO_CAP,
                    (unsigned)qatomic_read(&d->regs[NV_PAPU_FECTL]));
        }
        return;
    }
    d->vp.fe_fifo.entries[(d->vp.fe_fifo.head + count) % MCPX_FE_FIFO_CAP] =
        (MCPXAPUFEMethod){ method, argument };
    qatomic_set(&d->vp.fe_fifo.count, count + 1);
}

/*
 * Run the methods that waited while the FE was held, until the FIFO is empty
 * or the FE is held again. d->lock held; the guest's FECTL write calls it
 * (mcpx_apu_write), so the methods run before its next instruction.
 */
void mcpx_apu_vp_fe_resume(MCPXAPUState *d)
{
    while (d->vp.fe_fifo.count && mcpx_apu_vp_fe_runs(d)) {
        MCPXAPUFEMethod m = d->vp.fe_fifo.entries[d->vp.fe_fifo.head];
        d->vp.fe_fifo.head = (d->vp.fe_fifo.head + 1) % MCPX_FE_FIFO_CAP;
        qatomic_set(&d->vp.fe_fifo.count, d->vp.fe_fifo.count - 1);
        fe_method(d, m.method, m.argument);
    }
}

/*
 * Realtime backstop for a trap the guest's handler never answers: the FE
 * still trapped 100 ms after the frame thread first saw it so (a handler
 * takes well under a millisecond). FETINTSTS goes up again if it was acked
 * or lost (a save from a build that derived it from FECTL), and the caller
 * raises the IRQ from ISTS, once per 100 ms stretch. d->lock held.
 */
#define FE_TRAP_OVERDUE_NS (100 * SCALE_MS)

bool mcpx_apu_vp_trap_overdue(MCPXAPUState *d, int64_t now_ns)
{
    uint32_t fectl = qatomic_read(&d->regs[NV_PAPU_FECTL]);
    MCPXAPUVPWalk *w = &d->vp.walk;

    if ((fectl & NV_PAPU_FECTL_FEMETHMODE) !=
        NV_PAPU_FECTL_FEMETHMODE_TRAPPED) {
        w->trapped_since_ns = 0;
        return false;
    }
    if (!w->trapped_since_ns) {
        w->trapped_since_ns = now_ns;
        return false;
    }
    if (now_ns - w->trapped_since_ns < FE_TRAP_OVERDUE_NS) {
        return false;
    }
    static bool warned;
    if (!qatomic_xchg(&warned, true)) {
        fprintf(stderr, "mcpx apu: FE trapped for over %d ms (FECTL 0x%x, "
                "ISTS 0x%x, FEDECMETH 0x%x, FEDECPARAM 0x%x); trap interrupt "
                "raised again (reported once per run)\n",
                (int)(FE_TRAP_OVERDUE_NS / SCALE_MS), (unsigned)fectl,
                (unsigned)qatomic_read(&d->regs[NV_PAPU_ISTS]),
                (unsigned)qatomic_read(&d->regs[NV_PAPU_FEDECMETH]),
                (unsigned)qatomic_read(&d->regs[NV_PAPU_FEDECPARAM]));
    }
    qatomic_or(&d->regs[NV_PAPU_ISTS], NV_PAPU_ISTS_FETINTSTS);
    w->trapped_since_ns = now_ns;
    return true;
}

/*
 * The same backstop under icount, on the virtual clock from the trap our
 * walk posted (trap_vns rides in mcpx-apu/walk, so a load goes on as the
 * run past the save did): FETINTSTS clear, the FE still trapped 100 ms
 * later. A handler that acks ISTS after it un-traps could clear the next
 * trap's status. Tick only, BQL and d->lock held.
 */
bool mcpx_apu_vp_trap_overdue_det(MCPXAPUState *d, int64_t now_vns)
{
    MCPXAPUVPWalk *w = &d->vp.walk;

    if (!w->trapped ||
        (qatomic_read(&d->regs[NV_PAPU_FECTL]) & NV_PAPU_FECTL_FEMETHMODE) !=
            NV_PAPU_FECTL_FEMETHMODE_TRAPPED ||
        (qatomic_read(&d->regs[NV_PAPU_ISTS]) & NV_PAPU_ISTS_FETINTSTS) ||
        now_vns - w->trap_vns < FE_TRAP_OVERDUE_NS) {
        return false;
    }
    static bool warned;
    if (!qatomic_xchg(&warned, true)) {
        fprintf(stderr, "mcpx apu: FE trapped for over %d ms of guest time "
                "with no trap interrupt pending; raised again (reported once "
                "per run)\n", (int)(FE_TRAP_OVERDUE_NS / SCALE_MS));
    }
    qatomic_or(&d->regs[NV_PAPU_ISTS], NV_PAPU_ISTS_FETINTSTS);
    w->trap_vns = now_vns;
    return true;
}

static uint64_t vp_read(void *opaque, hwaddr addr, unsigned int size)
{
    MCPXAPUState *d = opaque;

    DPRINTF("mcpx apu VP: read [0x%" HWADDR_PRIx "] (%s)\n", addr,
            get_method_str(addr));

    switch (addr) {
    case NV1BA0_PIO_FREE: {
        /*
         * Free FIFO bytes: 0x80 when empty, so DirectSound's wait for 0x80
         * around a voice start holds until the FE has run every method
         * before it. Past the hardware's 32 it reads 4, the room
         * DirectSound polls for before each method, while fe_fifo has
         * slack: a stretch of writes while the FE is held (its interrupt
         * late, or the guest holding it) queues instead of spinning, and
         * only a full fe_fifo makes the guest wait, never drops a method.
         */
        uint32_t count = qatomic_read(&d->vp.fe_fifo.count);
        return count >= MCPX_FE_FIFO_CAP ? 0 :
               count >= MCPX_FE_FIFO_SLOTS - 1 ? 4 :
               (MCPX_FE_FIFO_SLOTS - count) * 4;
    }
    default:
        break;
    }

    return 0;
}

static void vp_write(void *opaque, hwaddr addr, uint64_t val, unsigned int size)
{
    MCPXAPUState *d = opaque;

    DPRINTF("mcpx apu VP: [0x%" HWADDR_PRIx "] %s = 0x%lx\n", addr,
            get_method_str(addr), val);

    if (vp_method_is_fe(addr)) {
        qemu_mutex_lock(&d->lock);
        if (d->vp.fe_fifo.count || !mcpx_apu_vp_fe_runs(d)) {
            fe_fifo_push(d, addr, val);
        } else {
            fe_method(d, addr, val);
        }
        qemu_mutex_unlock(&d->lock);
        return;
    }

    switch (addr) {
    case NV1BA0_PIO_GET_VOICE_POSITION:
    case NV1BA0_PIO_SET_CONTEXT_DMA_NOTIFY:
    case NV1BA0_PIO_SET_CURRENT_SSL_CONTEXT_DMA: {
        static bool warned;
        if (!qatomic_xchg(&warned, true)) {
            fprintf(stderr, "mcpx apu: unimplemented VP method 0x%x ignored "
                    "(reported once per run)\n", (unsigned)addr);
        }
        break;
    }
    default:
        break;
    }
}

const MemoryRegionOps vp_ops = {
    .read = vp_read,
    .write = vp_write,
};

static hwaddr get_data_ptr(MCPXAPUState *d, hwaddr sge_base,
                           unsigned int max_sge, uint32_t addr)
{
    unsigned int entry = addr / TARGET_PAGE_SIZE;
    assert(entry <= max_sge);
    uint32_t prd_address = ram_ldl(d, sge_base + entry * 4 * 2);
    return prd_address + addr % TARGET_PAGE_SIZE;
}

static float voice_step_envelope(MCPXAPUState *d, uint16_t v, uint32_t reg_0,
                           uint32_t reg_a, uint32_t rr_reg, uint32_t rr_mask,
                           uint32_t lvl_reg, uint32_t lvl_mask,
                           uint32_t count_mask, uint32_t cur_mask)
{
    uint8_t cur = voice_get_mask(d, v, NV_PAVS_VOICE_PAR_STATE, cur_mask);
    switch (cur) {
    case NV_PAVS_VOICE_PAR_STATE_EFCUR_OFF:
        voice_set_mask(d, v, NV_PAVS_VOICE_CUR_ECNT, count_mask, 0);
        voice_set_mask(d, v, lvl_reg, lvl_mask, 0xFF);
        return 1.0f;
    case NV_PAVS_VOICE_PAR_STATE_EFCUR_DELAY: {
        uint16_t count =
            voice_get_mask(d, v, NV_PAVS_VOICE_CUR_ECNT, count_mask);
        voice_set_mask(d, v, lvl_reg, lvl_mask, 0x00); // FIXME: Confirm this?

        if (count == 0) {
            cur++;
            voice_set_mask(d, v, NV_PAVS_VOICE_PAR_STATE, cur_mask, cur);
            count = 0;
        } else {
            count--;
        }
        voice_set_mask(d, v, NV_PAVS_VOICE_CUR_ECNT, count_mask, count);
        return 0.0f;
    }
    case NV_PAVS_VOICE_PAR_STATE_EFCUR_ATTACK: {
        uint16_t count =
            voice_get_mask(d, v, NV_PAVS_VOICE_CUR_ECNT, count_mask);
        uint16_t attack_rate =
            voice_get_mask(d, v, reg_0, NV_PAVS_VOICE_CFG_ENV0_EA_ATTACKRATE);

        float value;
        if (attack_rate == 0) {
            // FIXME: [division by zero]
            //       Got crackling sound in hardware for amplitude env.
            value = 255.0f;
        } else {
            if (count <= (attack_rate * 16)) {
                value = (count * 0xFF) / (attack_rate * 16);
            } else {
                // FIXME: Overflow in hardware
                //       The actual value seems to overflow, but not sure how
                value = 255.0f;
            }
        }
        voice_set_mask(d, v, lvl_reg, lvl_mask, value);
        // FIXME: Comparison could also be the other way around?! Test please.
        if (count == (attack_rate * 16)) {
            cur++;
            voice_set_mask(d, v, NV_PAVS_VOICE_PAR_STATE, cur_mask, cur);
            uint16_t hold_time =
                voice_get_mask(d, v, reg_a, NV_PAVS_VOICE_CFG_ENVA_EA_HOLDTIME);
            count = hold_time * 16; // FIXME: Skip next phase if count is 0?
                                    // [other instances too]
        } else {
            count++;
        }
        voice_set_mask(d, v, NV_PAVS_VOICE_CUR_ECNT, count_mask, count);
        return value / 255.0f;
    }
    case NV_PAVS_VOICE_PAR_STATE_EFCUR_HOLD: {
        uint16_t count =
            voice_get_mask(d, v, NV_PAVS_VOICE_CUR_ECNT, count_mask);
        voice_set_mask(d, v, lvl_reg, lvl_mask, 0xFF);

        if (count == 0) {
            cur++;
            voice_set_mask(d, v, NV_PAVS_VOICE_PAR_STATE, cur_mask, cur);
            uint16_t decay_rate = voice_get_mask(
                d, v, reg_a, NV_PAVS_VOICE_CFG_ENVA_EA_DECAYRATE);
            count = decay_rate * 16;
        } else {
            count--;
        }
        voice_set_mask(d, v, NV_PAVS_VOICE_CUR_ECNT, count_mask, count);
        return 1.0f;
    }
    case NV_PAVS_VOICE_PAR_STATE_EFCUR_DECAY: {
        uint16_t count =
            voice_get_mask(d, v, NV_PAVS_VOICE_CUR_ECNT, count_mask);
        uint16_t decay_rate =
            voice_get_mask(d, v, reg_a, NV_PAVS_VOICE_CFG_ENVA_EA_DECAYRATE);
        uint8_t sustain_level =
            voice_get_mask(d, v, reg_a, NV_PAVS_VOICE_CFG_ENVA_EA_SUSTAINLEVEL);

        // FIXME: Decay should return a value no less than sustain
        float value;
        if (decay_rate == 0) {
            value = 0.0f;
        } else {
            /*
             * Original: expf(((decay_rate*16 - count) * 4096 / decay_rate) *
             *                g_decay_base_log)
             * Equivalent to g_env_decay_lut keyed on s = count/(decay_rate*16)
             * since (decay_rate*16 - count) * 4096 / decay_rate ==
             * 65536 * (1 - count/(decay_rate*16)) for decay_rate > 0.
             */
            float s = (float)count / (float)(decay_rate * 16);
            value = 255.0f * env_lut_lookup(g_env_decay_lut, s);
        }
        if (value <= (sustain_level + 0.2f) || (value > 255.0f)) {
            // FIXME: Should we still update lvl?
            cur++;
            voice_set_mask(d, v, NV_PAVS_VOICE_PAR_STATE, cur_mask, cur);
        } else {
            count--;
            voice_set_mask(d, v, NV_PAVS_VOICE_CUR_ECNT, count_mask, count);
            voice_set_mask(d, v, lvl_reg, lvl_mask, value);
        }
        return value / 255.0f;
    }
    case NV_PAVS_VOICE_PAR_STATE_EFCUR_SUSTAIN: {
        uint8_t sustain_level =
            voice_get_mask(d, v, reg_a, NV_PAVS_VOICE_CFG_ENVA_EA_SUSTAINLEVEL);
        voice_set_mask(
            d, v, NV_PAVS_VOICE_CUR_ECNT, count_mask,
            0x00); // FIXME: is this only set to 0 once or forced to zero?
        voice_set_mask(d, v, lvl_reg, lvl_mask, sustain_level);
        return sustain_level / 255.0f;
    }
    case NV_PAVS_VOICE_PAR_STATE_EFCUR_RELEASE: {
        uint16_t count =
            voice_get_mask(d, v, NV_PAVS_VOICE_CUR_ECNT, count_mask);
        uint16_t release_rate = voice_get_mask(d, v, rr_reg, rr_mask);

        if (release_rate == 0) {
            count = 0;
        }

        float value = 0;
        if (count == 0) {
            voice_set_mask(d, v, NV_PAVS_VOICE_PAR_STATE, cur_mask, ++cur);
        } else {
            // FIXME: Appears to be an exponential but unsure about actual
            // curve; performing standard decay of current level to T60 over the
            // release interval which seems about right.
            // FIXME: Based on sustain level or just decay of current level?
            // FIXME: Update level? A very similar, alternative decay function
            // (probably what the hw actually does): y(t)=2^(-10t), which would
            // permit simpler attenuation more efficiently and update level on
            // each round.
            float pos = clampf(1 - count / (release_rate * 16.0), 0, 1);
            uint8_t lvl = voice_get_mask(d, v, lvl_reg, lvl_mask);
            /* Original: expf(-6.91f * pos) * lvl. */
            value = env_lut_lookup(g_env_release_lut, pos) * lvl;
            count--; // FIXME: Should release count ascend or descend?
            voice_set_mask(d, v, NV_PAVS_VOICE_CUR_ECNT, count_mask, count);
        }

        return value / 255.0f;
    }
    case NV_PAVS_VOICE_PAR_STATE_EFCUR_FORCE_RELEASE:
        if (count_mask == NV_PAVS_VOICE_CUR_ECNT_EACOUNT) {
            voice_off(d, v, XEMU_VOICE_WHY_ENV);
        }
        return 0.0f;
    default: {
        /* EACUR/EFCUR 8..15 (VOICE_ON's bits, or guest RAM): no such state */
        static bool warned;
        if (!qatomic_xchg(&warned, true)) {
            fprintf(stderr, "mcpx apu: voice %u in unknown envelope state "
                    "0x%x; silent (reported once per run)\n", v, cur);
        }
        return 0.0f;
    }
    }
}

/*
 * Decode an ADPCM block the voice just read into filter->adpcm.pcm, unless
 * that already holds the decode of these bytes.
 */
static void voice_adpcm_decode(MCPXAPUVoiceFilter *filter,
                               const uint32_t *block, size_t size,
                               unsigned int channels)
{
    if (filter->adpcm.size == size && filter->adpcm.channels == channels &&
        !memcmp(filter->adpcm.raw, block, size)) {
        return;
    }
    memcpy(filter->adpcm.raw, block, size);
    filter->adpcm.size = size;
    filter->adpcm.channels = channels;
    if (unlikely(adpcm_decode_block(filter->adpcm.pcm, (const uint8_t *)block,
                                    size, channels) <
                 ADPCM_SAMPLES_PER_BLOCK)) {
        /*
         * A malformed or short block leaves samples unwritten, which the
         * old per-call stack buffer read as zeros (-ftrivial-auto-var-init
         * =zero). Decode it over zeros, so that pcm stays a function of
         * the bytes and such a block plays silence, not the tail of this
         * voice's previous block.
         */
        memset(filter->adpcm.pcm, 0, sizeof(filter->adpcm.pcm));
        adpcm_decode_block(filter->adpcm.pcm, (const uint8_t *)block, size,
                           channels);
    }
}

static int voice_get_samples(MCPXAPUState *d, uint32_t v, float samples[][2],
                       int num_samples_requested)
{
    assert(v < MCPX_HW_MAX_VOICES);
    /*
     * This runs inside the resampler callback for every active voice,
     * potentially several times per frame. Nine of the fields live in
     * the single CFG_FMT word — load it once and bit-extract locally
     * instead of paying the voice_get_mask fanout per field (same
     * pattern as the batched reads in voice_process).
     */
    uint32_t cfg_fmt = voice_get_word(d, v, NV_PAVS_VOICE_CFG_FMT);
    bool stereo = extract_field(cfg_fmt, NV_PAVS_VOICE_CFG_FMT_STEREO);
    unsigned int channels = stereo ? 2 : 1;
    unsigned int sample_size =
        extract_field(cfg_fmt, NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE);
    unsigned int container_sizes[4] = { 1, 2, 0, 4 }; /* B8, B16, ADPCM, B32 */
    unsigned int container_size_index =
        extract_field(cfg_fmt, NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE);
    unsigned int container_size = container_sizes[container_size_index];
    bool stream = extract_field(cfg_fmt, NV_PAVS_VOICE_CFG_FMT_DATA_TYPE);
    bool loop = extract_field(cfg_fmt, NV_PAVS_VOICE_CFG_FMT_LOOP);
    unsigned int samples_per_block =
        1 + extract_field(cfg_fmt, NV_PAVS_VOICE_CFG_FMT_SAMPLES_PER_BLOCK);
    bool persist = extract_field(cfg_fmt, NV_PAVS_VOICE_CFG_FMT_PERSIST);
    bool multipass = extract_field(cfg_fmt, NV_PAVS_VOICE_CFG_FMT_MULTIPASS);
    bool linked =
        extract_field(cfg_fmt, NV_PAVS_VOICE_CFG_FMT_LINKED); /* FIXME? */
    bool paused = voice_get_mask(d, v, NV_PAVS_VOICE_PAR_STATE,
                                 NV_PAVS_VOICE_PAR_STATE_PAUSED);
    uint32_t ebo = voice_get_mask(d, v, NV_PAVS_VOICE_PAR_NEXT,
                                  NV_PAVS_VOICE_PAR_NEXT_EBO);
    uint32_t cbo = voice_get_mask(d, v, NV_PAVS_VOICE_PAR_OFFSET,
                                  NV_PAVS_VOICE_PAR_OFFSET_CBO);
    uint32_t lbo = voice_get_mask(d, v, NV_PAVS_VOICE_CUR_PSH_SAMPLE,
                                  NV_PAVS_VOICE_CUR_PSH_SAMPLE_LBO);
    uint32_t ba = voice_get_mask(d, v, NV_PAVS_VOICE_CUR_PSL_START,
                                 NV_PAVS_VOICE_CUR_PSL_START_BA);

    assert(!multipass); // Multipass is handled before this

    int ssl_index = 0;
    int ssl_seg = 0;
    int page = 0;
    int count = 0;
    int seg_len = 0;
    int seg_cs = 0;
    int seg_spb = 0;
    int seg_s = 0;
    hwaddr segment_offset = 0;
    uint32_t segment_length = 0;
    size_t block_size;

    int adpcm_block_index = -1;
    uint32_t adpcm_block[ADPCM_MAX_BLOCK_BYTES / 4];
    MCPXAPUVoiceFilter *filter = &d->vp.filters[v];
    const int16_t *adpcm_decoded = filter->adpcm.pcm;

    // FIXME: Only update if necessary
    struct McpxApuDebugVoice *dbg = &g_dbg.vp.v[v];
    dbg->container_size = container_size_index;
    dbg->sample_size = sample_size;
    dbg->stream = stream;
    dbg->loop = loop;
    dbg->ebo = ebo;
    dbg->cbo = cbo;
    dbg->lbo = lbo;
    dbg->ba = ba;
    dbg->samples_per_block = samples_per_block;
    dbg->persist = persist;
    dbg->multipass = multipass;
    dbg->linked = linked;

    // This is probably cleared when the first sample is played
    // FIXME: How will this behave if CBO > EBO on first play?
    // FIXME: How will this behave if paused?
    voice_set_mask(d, v, NV_PAVS_VOICE_PAR_STATE,
                   NV_PAVS_VOICE_PAR_STATE_NEW_VOICE, 0);

    if (paused) {
        return -1;
    }

    if (stream) {
        if (!persist) {
            // FIXME: Confirm. Unsure if this should wait until end of SSL or
            // terminate immediately. Definitely not before end of envelope.
            int eacur = voice_get_mask(d, v, NV_PAVS_VOICE_PAR_STATE,
                                       NV_PAVS_VOICE_PAR_STATE_EACUR);
            if (eacur < NV_PAVS_VOICE_PAR_STATE_EFCUR_RELEASE) {
                DPRINTF("Voice %d envelope not in release state (%d) and "
                        "persist is not set. Ending stream now!\n",
                        v, eacur);
                voice_off(d, v, XEMU_VOICE_WHY_STREAM);
                return -1;
            }
        }

        DPRINTF("**** STREAMING (%d) ****\n", v);
        /* A stream ignores LOOP (it only reaches the debug view) */

        ssl_index = d->vp.ssl[v].ssl_index;
        ssl_seg = d->vp.ssl[v].ssl_seg;
        page = d->vp.ssl[v].base[ssl_index] + ssl_seg;
        count = d->vp.ssl[v].count[ssl_index];

        // Check to see if the stream has ended
        if (count == 0) {
            DPRINTF("Stream has ended\n");
            voice_set_mask(d, v, NV_PAVS_VOICE_PAR_OFFSET,
                           NV_PAVS_VOICE_PAR_OFFSET_CBO, 0);
            d->vp.ssl[v].ssl_seg = 0;
            if (!persist) {
                d->vp.ssl[v].ssl_index = 0;
                voice_off(d, v, XEMU_VOICE_WHY_END);
            } else {
                set_notify_status(
                    d, v, MCPX_HW_NOTIFIER_SSLA_DONE + d->vp.ssl[v].ssl_index,
                    NV1BA0_NOTIFICATION_STATUS_DONE_SUCCESS);
            }
            return -1;
        }

        hwaddr addr = qatomic_read(&d->regs[NV_PAPU_VPSSLADDR]) + page * 8;
        segment_offset = ram_ldl(d, addr);
        segment_length = ram_ldl(d, addr + 4);
        if (segment_offset == 0) {
            /*
             * An SSL entry the guest hasn't written yet (Top Spin, Advent
             * Rising, upstream #380 and PR #3072): play silence this frame
             * and read it again next frame, instead of aborting.
             */
            static bool warned;
            if (!qatomic_xchg(&warned, true)) {
                fprintf(stderr,
                        "mcpx apu: voice %u SSL page %d not populated "
                        "(offset 0, length 0x%x); voice silent until "
                        "written (reported once per run)\n",
                        v, page, segment_length);
            }
            return -1;
        }
        seg_len = (segment_length >> 0) & 0xffff;
        seg_cs = (segment_length >> 16) & 3;
        seg_spb = (segment_length >> 18) & 0x1f;
        seg_s = (segment_length >> 23) & 1;
        if (segment_length == 0 || seg_len == 0 ||
            seg_cs != container_size_index ||
            (seg_spb + 1) != samples_per_block || seg_s != stereo) {
            /* An SSL entry that disagrees with the voice's format: silence */
            static bool warned_fmt;
            if (!qatomic_xchg(&warned_fmt, true)) {
                fprintf(stderr,
                        "mcpx apu: voice %u SSL page %d (length 0x%x) "
                        "disagrees with the voice format; silent until "
                        "rewritten (reported once per run)\n",
                        v, page, segment_length);
            }
            return -1;
        }
        container_size_index = seg_cs;
        if (seg_cs == NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE_ADPCM) {
            sample_size = NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE_S24;
        }

        ebo = seg_len - 1; // FIXME: Confirm seg_len-1 is last valid sample index

        DPRINTF("Segment: SSL%c[%d]\n", 'A' + ssl_index, ssl_seg);
        DPRINTF("Page: %x\n", page);
        DPRINTF("Count: %d\n", count);
        DPRINTF("Segment offset: 0x%" HWADDR_PRIx "\n", segment_offset);
        DPRINTF("Segment length: %x\n", segment_length);
        DPRINTF("...len = 0x%x\n", seg_len);
        DPRINTF("...cs  = %d (%s)\n", seg_cs, container_size_str[seg_cs]);
        DPRINTF("...spb = %d\n", seg_spb);
        DPRINTF("...s   = %d (%s)\n", seg_s, seg_s ? "stereo" : "mono");
    } else {
        DPRINTF("**** BUFFER (%d) ****\n", v);
    }

    bool adpcm =
        (container_size_index == NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE_ADPCM);

    if (adpcm) {
        block_size = 36;
        DPRINTF("ADPCM:\n");
    } else {
        assert(container_size_index < 4);
        assert(sample_size < 4);
        block_size = container_size;
        DPRINTF("PCM:\n");
        DPRINTF("  Container Size: %s\n",
                container_size_str[container_size_index]);
        DPRINTF("  Sample Size: %s\n", sample_size_str[sample_size]);
    }

    DPRINTF("CBO=%d EBO=%d\n", cbo, ebo);

    block_size *= samples_per_block;

    if (adpcm && block_size > sizeof(adpcm_block)) {
        return -1;
    }

    // FIXME: Restructure this loop
    int sample_count = 0;
    for (; (sample_count < num_samples_requested) && (cbo <= ebo);
         sample_count++, cbo++) {
        if (adpcm) {
            unsigned int block_index = cbo / ADPCM_SAMPLES_PER_BLOCK;
            unsigned int block_position = cbo % ADPCM_SAMPLES_PER_BLOCK;
            if (adpcm_block_index != block_index) {
                uint32_t linear_addr = block_index * block_size;
                if (stream) {
                    /* A partial last block (seg_len not a multiple of 64)
                     * reads whole, bounded by RAM below */
                    hwaddr addr = segment_offset + linear_addr;
                    if (__builtin_expect(addr + block_size <= d->ram_size, 1)) {
                        memcpy(adpcm_block, &d->ram_ptr[addr], block_size);
                    } else {
                        memset(adpcm_block, 0, block_size);
                    }
                } else {
                    linear_addr += ba;
                    for (unsigned int word_index = 0;
                         word_index < (9 * samples_per_block); word_index++) {
                        hwaddr addr = get_data_ptr(d, qatomic_read(&d->regs[NV_PAPU_VPSGEADDR]),
                                                   0xFFFFFFFF, linear_addr);
                        adpcm_block[word_index] = ram_ldl(d, addr);
                        linear_addr += 4;
                    }
                }
                voice_adpcm_decode(filter, adpcm_block, block_size, channels);
                adpcm_block_index = block_index;
            }

            samples[sample_count][0] =
                int16_to_float(adpcm_decoded[block_position * channels]);
            if (stereo) {
                samples[sample_count][1] = int16_to_float(
                    adpcm_decoded[block_position * channels + 1]);
            }
        } else {
            // FIXME: Handle reading accross pages?!

            hwaddr addr;
            if (stream) {
                addr = segment_offset + cbo * block_size;
            } else {
                uint32_t linear_addr = ba + cbo * block_size;
                addr = get_data_ptr(d, qatomic_read(&d->regs[NV_PAPU_VPSGEADDR]),
                                    0xFFFFFFFF, linear_addr);
            }

            if (sample_size == NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE_S16 &&
                stereo) {
                uint32_t pair = ram_ldl(d, addr);
                samples[sample_count][0] = int16_to_float(pair & 0xffff);
                samples[sample_count][1] = int16_to_float((pair >> 16) & 0xffff);
                addr += 4;
            } else {
                for (unsigned int channel = 0; channel < channels; channel++) {
                    uint32_t ival;
                    float fval;
                    switch (sample_size) {
                    case NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE_U8:
                        ival = ram_ldb(d, addr);
                        fval = uint8_to_float(ival & 0xff);
                        break;
                    case NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE_S16:
                        ival = ram_ldw(d, addr);
                        fval = int16_to_float(ival & 0xffff);
                        break;
                    case NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE_S24:
                        ival = ram_ldl(d, addr);
                        fval = int24_to_float(ival);
                        break;
                    case NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE_S32:
                        ival = ram_ldl(d, addr);
                        fval = int32_to_float(ival);
                        break;
                    default:
                        assert(!"Invalid sample size for NV_PAYS_VOICE_CFG_FMT");
                        break;
                    }
                    samples[sample_count][channel] = fval;
                    addr += container_size;
                }
            }
        }

        if (!stereo) {
            samples[sample_count][1] = samples[sample_count][0];
        }
    }

    if (cbo >= ebo) {
        if (stream) {
            d->vp.ssl[v].ssl_seg += 1;
            cbo = 0;
            if (d->vp.ssl[v].ssl_seg < d->vp.ssl[v].count[ssl_index]) {
                DPRINTF("SSL%c[%d]\n", 'A' + ssl_index, d->vp.ssl[v].ssl_seg);
            } else {
                int next_index = (ssl_index + 1) % 2;
                DPRINTF("SSL%c\n", 'A' + next_index);
                d->vp.ssl[v].ssl_index = next_index;
                d->vp.ssl[v].ssl_seg = 0;
                set_notify_status(d, v, MCPX_HW_NOTIFIER_SSLA_DONE + ssl_index,
                                  NV1BA0_NOTIFICATION_STATUS_DONE_SUCCESS);
            }
        } else {
            if (loop) {
                cbo = lbo;
            } else {
                cbo = ebo;
                voice_off(d, v, XEMU_VOICE_WHY_END);
                DPRINTF("end of buffer!\n");
            }
        }
    }

    voice_set_mask(d, v, NV_PAVS_VOICE_PAR_OFFSET,
                   NV_PAVS_VOICE_PAR_OFFSET_CBO, cbo);
    return sample_count;
}

static long voice_resample_callback(void *cb_data, float **data)
{
    MCPXAPUVoiceFilter *filter = cb_data;
    uint16_t v = filter->voice;
    assert(v < MCPX_HW_MAX_VOICES);
    MCPXAPUState *d = container_of(filter, MCPXAPUState, vp.filters[v]);

    int sample_count = 0;
    while (sample_count < NUM_SAMPLES_PER_FRAME) {
        int active = voice_get_mask(d, v, NV_PAVS_VOICE_PAR_STATE,
                                    NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE);
        if (!active) {
            break;
        }
        int count = voice_get_samples(
            d, v, (float(*)[2]) & filter->resample_buf[2 * sample_count],
            NUM_SAMPLES_PER_FRAME - sample_count);
        if (count < 0) {
            break;
        }
        sample_count += count;
    }

    if (sample_count < NUM_SAMPLES_PER_FRAME) {
        /* Starvation causes SRC hang on repeated calls. Provide silence. */
        memset(&filter->resample_buf[2*sample_count], 0,
            2*(NUM_SAMPLES_PER_FRAME-sample_count)*sizeof(float));
        sample_count = NUM_SAMPLES_PER_FRAME;
    }

    if (filter->src.channels == 1) {
        /*
         * voice_get_samples writes 2-channel interleaved even for
         * mono voices (stereo bit off → the inner loop writes [0],
         * then the end-of-iteration duplicates [0] into [1]).
         * Compact in place so the resampler operates on 1-channel
         * frames and skips half the linear-interp arithmetic.
         * Starting at i == 1 avoids the self-assign for index 0.
         */
        for (int i = 1; i < sample_count; i++) {
            filter->resample_buf[i] = filter->resample_buf[2 * i];
        }
    }

    *data = filter->resample_buf;
    return sample_count;
}

/* The resampler, compiled for each channel count. */
static __attribute__((noinline)) long
voice_src_read(MCPXAPUVoiceFilter *filter, double ratio, long frames,
               float *out)
{
    if (filter->src.channels == 2) {
        return linear_src_callback_read(&filter->src, voice_resample_callback,
                                        filter, ratio, frames, out, 2);
    }
    return linear_src_callback_read(&filter->src, voice_resample_callback,
                                    filter, ratio, frames, out, 1);
}

static int voice_resample(MCPXAPUState *d, uint16_t v, float samples[][2],
                          int requested_num, float rate)
{
    assert(v < MCPX_HW_MAX_VOICES);
    MCPXAPUVoiceFilter *filter = &d->vp.filters[v];

    /*
     * NOTE: An earlier "rate == 1.0 fast path" that skipped the resampler
     * entirely was reverted. It produced audible artifacts / hangs on
     * voice drain (voice_resample_callback pads with silence on
     * starvation so the resampler always returns NUM_SAMPLES_PER_FRAME;
     * the fast path returned early instead, and voice_process's outer
     * loop can deadlock retrying on a voice that's draining to completion
     * during scene transitions). Keep the full resampler path even
     * for rate ≈ 1.0; linear mode passes through unchanged samples
     * cheaply, and the callback overhead is negligible at 48 kHz.
     */

    bool stereo = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_FMT,
                                 NV_PAVS_VOICE_CFG_FMT_STEREO);

    /*
     * The channel count is fixed while a voice plays; a voice-slot format
     * change (e.g. guest reconfigures a previously-stereo slot as mono)
     * restarts the resampler, as a new libsamplerate state used to.
     */
    if (filter->src.channels != (stereo ? 2 : 1)) {
        filter->voice = v;
        linear_src_reset(&filter->src, stereo ? 2 : 1);
    }

    if (stereo) {
        int count = voice_src_read(filter, rate, requested_num,
                                   (float *)samples);
        if (count == -1) {
            DPRINTF("resample error\n");
        }
        if (count != requested_num) {
            DPRINTF("resample returned fewer than expected: %d\n", count);
            if (count == 0) {
                return -1;
            }
        }
        return count;
    }

    /*
     * Mono path: the resampler writes 1 float per frame into mono_out.
     * Broadcast each sample into both columns of samples[][2] so all
     * downstream stereo-in-2-channel consumers (SVF, HRTF, mixbin
     * accumulation) see the same interleaved layout as before.
     * mono_out is sized NUM_SAMPLES_PER_FRAME — the outer
     * voice_process loop never asks for more per call.
     */
    assert(requested_num <= NUM_SAMPLES_PER_FRAME);
    float mono_out[NUM_SAMPLES_PER_FRAME];
    int count = voice_src_read(filter, rate, requested_num, mono_out);
    if (count == -1) {
        DPRINTF("resample error\n");
    }
    if (count != requested_num) {
        DPRINTF("resample returned fewer than expected: %d\n", count);
        if (count == 0) {
            return -1;
        }
    }
    for (int i = 0; i < count; i++) {
        samples[i][0] = mono_out[i];
        samples[i][1] = mono_out[i];
    }
    return count;
}

static int peek_ahead_multipass_bin(MCPXAPUState *d, uint16_t v,
                                    uint16_t *dst_voice)
{
    bool first = true;
    int max_iter = MCPX_HW_MAX_VOICES;

    while (v != 0xFFFF && max_iter-- > 0) {
        bool multipass = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_FMT,
                                        NV_PAVS_VOICE_CFG_FMT_MULTIPASS);
        if (multipass) {
            if (first) {
                break;
            }

            *dst_voice = v;
            int mp_bin = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_FMT,
                                        NV_PAVS_VOICE_CFG_FMT_MULTIPASS_BIN);
            return mp_bin;
        }

        v = voice_get_mask(d, v, NV_PAVS_VOICE_TAR_PITCH_LINK,
                           NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE);
        first = false;
    }

    *dst_voice = 0xFFFF;
    return -1;
}

static void dump_multipass_unused_debug_info(MCPXAPUState *d, uint16_t v)
{
    unsigned int sample_size = voice_get_mask(
        d, v, NV_PAVS_VOICE_CFG_FMT, NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE);
    unsigned int container_size_index = voice_get_mask(
        d, v, NV_PAVS_VOICE_CFG_FMT, NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE);
    bool stream = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_FMT,
                                 NV_PAVS_VOICE_CFG_FMT_DATA_TYPE);
    bool loop =
        voice_get_mask(d, v, NV_PAVS_VOICE_CFG_FMT, NV_PAVS_VOICE_CFG_FMT_LOOP);
    uint32_t ebo = voice_get_mask(d, v, NV_PAVS_VOICE_PAR_NEXT,
                                  NV_PAVS_VOICE_PAR_NEXT_EBO);
    uint32_t cbo = voice_get_mask(d, v, NV_PAVS_VOICE_PAR_OFFSET,
                                  NV_PAVS_VOICE_PAR_OFFSET_CBO);
    uint32_t lbo = voice_get_mask(d, v, NV_PAVS_VOICE_CUR_PSH_SAMPLE,
                                  NV_PAVS_VOICE_CUR_PSH_SAMPLE_LBO);
    uint32_t ba = voice_get_mask(d, v, NV_PAVS_VOICE_CUR_PSL_START,
                                 NV_PAVS_VOICE_CUR_PSL_START_BA);
    bool persist = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_FMT,
                                  NV_PAVS_VOICE_CFG_FMT_PERSIST);
    bool linked = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_FMT,
                                 NV_PAVS_VOICE_CFG_FMT_LINKED);

    struct McpxApuDebugVoice *dbg = &g_dbg.vp.v[v];
    dbg->container_size = container_size_index;
    dbg->sample_size = sample_size;
    dbg->stream = stream;
    dbg->loop = loop;
    dbg->ebo = ebo;
    dbg->cbo = cbo;
    dbg->lbo = lbo;
    dbg->ba = ba;
    dbg->samples_per_block = 0; // Value overloaded with multipass bin
    dbg->persist = persist;
    dbg->linked = linked;
}

static void get_multipass_samples(MCPXAPUState *d,
                                  float mixbins[][NUM_SAMPLES_PER_FRAME],
                                  uint16_t v, float samples[][2])
{
    struct McpxApuDebugVoice *dbg = &g_dbg.vp.v[v];

    // DirectSound sets bin to 31, but hardware would allow other bins
    int mp_bin = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_FMT,
                                NV_PAVS_VOICE_CFG_FMT_MULTIPASS_BIN);
    dbg->multipass_bin = mp_bin;

    for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
        samples[i][0] = mixbins[mp_bin][i];
        samples[i][1] = mixbins[mp_bin][i];
    }

    // DirectSound sets clear mix to true
    bool clear_mix = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_FMT,
                                    NV_PAVS_VOICE_CFG_FMT_CLEAR_MIX);
    if (clear_mix) {
        memset(&mixbins[mp_bin][0], 0, sizeof(mixbins[0]));
    }

    // Dump irrelevant data for audio debug UI to avoid showing stale info
    dump_multipass_unused_debug_info(d, v);
}

static void voice_process(MCPXAPUState *d,
                          float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME],
                          uint32_t *bins_written,
                          float sample_buf[NUM_SAMPLES_PER_FRAME][2],
                          uint16_t v, int voice_list)
{
    assert(v < MCPX_HW_MAX_VOICES);

    hwaddr voice_addr = qatomic_read(&d->regs[NV_PAPU_VPVADDR]) +
                        v * NV_PAVS_SIZE;
    uint32_t voice_buf[NV_PAVS_SIZE / 4];
    bool in_ram = __builtin_expect(voice_addr + NV_PAVS_SIZE <= d->ram_size,
                                   1);

    /*
     * Peek PAUSED and STEREO from guest RAM before the 128-byte
     * memcpy. When the voice is paused, the rest of voice_process
     * short-circuits to cleanup without ever consuming voice_buf —
     * the memcpy + filters[v].voice_buf assignment are pure waste.
     * In the common in-RAM case load the two words directly off the
     * already-computed voice_addr instead of paying voice_get_mask's
     * VPVADDR reload + address recompute twice. The fallback keeps
     * voice_get_mask semantics (filters[v].voice_buf is guaranteed
     * NULL on entry because the cleanup label reset it last call).
     */
    bool stereo, paused, voice_on;
    if (in_ram) {
        uint32_t fmt = ldl_le_p(&d->ram_ptr[voice_addr +
                                            NV_PAVS_VOICE_CFG_FMT]);
        uint32_t state = ldl_le_p(&d->ram_ptr[voice_addr +
                                              NV_PAVS_VOICE_PAR_STATE]);
        stereo = extract_field(fmt, NV_PAVS_VOICE_CFG_FMT_STEREO);
        paused = extract_field(state, NV_PAVS_VOICE_PAR_STATE_PAUSED);
        voice_on = extract_field(state, NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE);
    } else {
        stereo = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_FMT,
                                NV_PAVS_VOICE_CFG_FMT_STEREO);
        uint32_t state = voice_get_word(d, v, NV_PAVS_VOICE_PAR_STATE);
        paused = extract_field(state, NV_PAVS_VOICE_PAR_STATE_PAUSED);
        voice_on = extract_field(state, NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE);
    }
    /*
     * The walk queued it active, but the guest may have turned it off
     * since: a walk stopped at an idle voice lets the guest's handler and
     * the methods that waited for the FE run before the frame is mixed, as
     * does the wait for a voice lock (voice_work_dispatch).
     */
    if (!voice_on) {
        d->vp.filters[v].voice_buf = NULL;
        return;
    }
    unsigned int channels = stereo ? 2 : 1;

    struct McpxApuDebugVoice *dbg = &g_dbg.vp.v[v];
    dbg->active = true;
    dbg->stereo = stereo;
    dbg->paused = paused;

    if (paused) {
        /*
         * filters[v].voice_buf was never set, so no cleanup needed.
         * Mirror what the cleanup label would do out of paranoia — it
         * is already NULL on entry but re-asserting keeps the
         * invariant obvious to any future reader.
         */
        d->vp.filters[v].voice_buf = NULL;
        return;
    }

    if (in_ram) {
        memcpy(voice_buf, &d->ram_ptr[voice_addr], NV_PAVS_SIZE);
        d->vp.filters[v].voice_buf = voice_buf;
    }

    float ef_value = voice_step_envelope(
        d, v, NV_PAVS_VOICE_CFG_ENV1, NV_PAVS_VOICE_CFG_ENVF,
        NV_PAVS_VOICE_CFG_MISC, NV_PAVS_VOICE_CFG_MISC_EF_RELEASERATE,
        NV_PAVS_VOICE_PAR_NEXT, NV_PAVS_VOICE_PAR_NEXT_EFLVL,
        NV_PAVS_VOICE_CUR_ECNT_EFCOUNT, NV_PAVS_VOICE_PAR_STATE_EFCUR);
    assert(ef_value >= 0.0f);
    assert(ef_value <= 1.0f);
    int16_t p = voice_get_mask(d, v, NV_PAVS_VOICE_TAR_PITCH_LINK,
                               NV_PAVS_VOICE_TAR_PITCH_LINK_PITCH);
    int8_t ps = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_ENV0,
                               NV_PAVS_VOICE_CFG_ENV0_EF_PITCHSCALE);
    int pitch_idx = (int)(p + ps * 32 * ef_value);
    float rate = g_pitch_lut[(uint16_t)pitch_idx];
    dbg->rate = rate;

    float ea_value = voice_step_envelope(
        d, v, NV_PAVS_VOICE_CFG_ENV0, NV_PAVS_VOICE_CFG_ENVA,
        NV_PAVS_VOICE_TAR_LFO_ENV, NV_PAVS_VOICE_TAR_LFO_ENV_EA_RELEASERATE,
        NV_PAVS_VOICE_PAR_OFFSET, NV_PAVS_VOICE_PAR_OFFSET_EALVL,
        NV_PAVS_VOICE_CUR_ECNT_EACOUNT, NV_PAVS_VOICE_PAR_STATE_EACUR);
    assert(ea_value >= 0.0f);
    assert(ea_value <= 1.0f);

    float samples[NUM_SAMPLES_PER_FRAME][2] = { 0 };

    bool multipass = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_FMT,
                                    NV_PAVS_VOICE_CFG_FMT_MULTIPASS);
    dbg->multipass = multipass;

    if (multipass) {
        get_multipass_samples(d, mixbins, v, samples);
    } else {
        for (int sample_count = 0; sample_count < NUM_SAMPLES_PER_FRAME;) {
            int active = voice_get_mask(d, v, NV_PAVS_VOICE_PAR_STATE,
                                        NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE);
            if (!active) {
                goto cleanup;
            }
            int count =
                voice_resample(d, v, &samples[sample_count],
                               NUM_SAMPLES_PER_FRAME - sample_count, rate);
            if (count < 0) {
                goto cleanup;
            }
            sample_count += count;
        }
    }

    int active = voice_get_mask(d, v, NV_PAVS_VOICE_PAR_STATE,
                                NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE);
    if (!active) {
        goto cleanup;
    }

    /*
     * Fold 14 voice_get_mask calls (4 VBIN + 2 VBIN + 2 FMT + 6 VOL +
     * 6 fragment reads) into 4 full-word reads (VBIN, FMT, VOLA,
     * VOLB, VOLC) plus bit extracts. Each extract_field call is
     * constant-mask so ctz32 folds at compile time; the remaining
     * runtime cost is a single `and+lsr` per field. The three VOL
     * words would otherwise be touched 10× between them through
     * voice_get_mask's voice_buf / ram_ldl fallback chain.
     *
     * 3D voices (v < MCPX_HW_MAX_3D_VOICES) still overwrite bin[0..3]
     * from hrtf_submix; we skip the VBIN read entirely on that path
     * since V0BIN..V5BIN go unused (V4BIN/V5BIN too — the HRTF
     * submix defines all 4 bins for that voice class per the
     * existing comment that motivated the original split).
     */
    uint32_t fmt_word = voice_get_word(d, v, NV_PAVS_VOICE_CFG_FMT);

    int bin[8];
    if (v < MCPX_HW_MAX_3D_VOICES) {
        bin[0] = d->vp.hrtf_submix[0];
        bin[1] = d->vp.hrtf_submix[1];
        bin[2] = d->vp.hrtf_submix[2];
        bin[3] = d->vp.hrtf_submix[3];
        uint32_t vbin_word = voice_get_word(d, v, NV_PAVS_VOICE_CFG_VBIN);
        bin[4] = extract_field(vbin_word, NV_PAVS_VOICE_CFG_VBIN_V4BIN);
        bin[5] = extract_field(vbin_word, NV_PAVS_VOICE_CFG_VBIN_V5BIN);
    } else {
        uint32_t vbin_word = voice_get_word(d, v, NV_PAVS_VOICE_CFG_VBIN);
        bin[0] = extract_field(vbin_word, NV_PAVS_VOICE_CFG_VBIN_V0BIN);
        bin[1] = extract_field(vbin_word, NV_PAVS_VOICE_CFG_VBIN_V1BIN);
        bin[2] = extract_field(vbin_word, NV_PAVS_VOICE_CFG_VBIN_V2BIN);
        bin[3] = extract_field(vbin_word, NV_PAVS_VOICE_CFG_VBIN_V3BIN);
        bin[4] = extract_field(vbin_word, NV_PAVS_VOICE_CFG_VBIN_V4BIN);
        bin[5] = extract_field(vbin_word, NV_PAVS_VOICE_CFG_VBIN_V5BIN);
    }
    bin[6] = extract_field(fmt_word, NV_PAVS_VOICE_CFG_FMT_V6BIN);
    bin[7] = extract_field(fmt_word, NV_PAVS_VOICE_CFG_FMT_V7BIN);

    uint32_t vola_word = voice_get_word(d, v, NV_PAVS_VOICE_TAR_VOLA);
    uint32_t volb_word = voice_get_word(d, v, NV_PAVS_VOICE_TAR_VOLB);
    uint32_t volc_word = voice_get_word(d, v, NV_PAVS_VOICE_TAR_VOLC);

    uint16_t vol[8];
    vol[0] = extract_field(vola_word, NV_PAVS_VOICE_TAR_VOLA_VOLUME0);
    vol[1] = extract_field(vola_word, NV_PAVS_VOICE_TAR_VOLA_VOLUME1);
    vol[2] = extract_field(volb_word, NV_PAVS_VOICE_TAR_VOLB_VOLUME2);
    vol[3] = extract_field(volb_word, NV_PAVS_VOICE_TAR_VOLB_VOLUME3);
    vol[4] = extract_field(volc_word, NV_PAVS_VOICE_TAR_VOLC_VOLUME4);
    vol[5] = extract_field(volc_word, NV_PAVS_VOICE_TAR_VOLC_VOLUME5);

    vol[6] = (extract_field(volc_word,
                            NV_PAVS_VOICE_TAR_VOLC_VOLUME6_B11_8) << 8) |
             (extract_field(volb_word,
                            NV_PAVS_VOICE_TAR_VOLB_VOLUME6_B7_4) << 4) |
              extract_field(vola_word,
                            NV_PAVS_VOICE_TAR_VOLA_VOLUME6_B3_0);
    vol[7] = (extract_field(volc_word,
                            NV_PAVS_VOICE_TAR_VOLC_VOLUME7_B11_8) << 8) |
             (extract_field(volb_word,
                            NV_PAVS_VOICE_TAR_VOLB_VOLUME7_B7_4) << 4) |
              extract_field(vola_word,
                            NV_PAVS_VOICE_TAR_VOLA_VOLUME7_B3_0);

    // FIXME: If phase negations means to flip the signal upside down
    //        we should modify volume of bin6 and bin7 here.

    for (int i = 0; i < 8; i++) {
        dbg->bin[i] = bin[i];
        dbg->vol[i] = vol[i];
    }

    if (voice_should_mute(v)) {
        goto cleanup;
    }

    int fmode = voice_get_mask(d, v, NV_PAVS_VOICE_CFG_MISC,
                               NV_PAVS_VOICE_CFG_MISC_FMODE);

    // FIXME: Move to function
    bool lpf = false;
    if (v < MCPX_HW_MAX_3D_VOICES) {
        /* 1:DLS2+I3DL2 2:ParaEQ+I3DL2 3:I3DL2 */
        lpf = (fmode == 1);
    } else {
        /* 0:Bypass 1:DLS2 2:ParaEQ 3(Mono):DLS2+ParaEQ 3(Stereo):Bypass */
        lpf = stereo ? (fmode == 1) : (fmode & 1);
    }
    if (lpf) {
        /*
         * Mono voices carry identical data in both channels
         * (voice_get_samples mirrors ch0 into ch1), and both channels
         * use the same FC register, so running the SVF twice computes
         * the same output twice. Filter ch0 only and mirror the
         * result — halves the SVF cost on the common mono-voice case.
         */
        int lpf_channels = stereo ? 2 : 1;
        for (int ch = 0; ch < lpf_channels; ch++) {
            // FIXME: Cutoff modulation via NV_PAVS_VOICE_CFG_ENV1_EF_FCSCALE
            int16_t fc = voice_get_mask(
                d, v, NV_PAVS_VOICE_TAR_FCA + ch * 4,
                NV_PAVS_VOICE_TAR_FCA_FC0);
            /*
             * Cutoff was: clampf(pow(2, fc/4096.0), 0.003906f, 1.0f).
             * Precomputed into g_lpf_fc_lut[65536] by apu_init_luts.
             * Load replaces a double-precision pow + clamp per voice
             * per channel per LPF-active frame.
             */
            float fc_f = g_lpf_fc_lut[(uint16_t)fc];
            uint16_t q = voice_get_mask(
                d, v, NV_PAVS_VOICE_TAR_FCA + ch * 4,
                NV_PAVS_VOICE_TAR_FCA_FC1);
            float q_f = clampf(q / (1.0 * 0x8000), 0.079407f, 1.0f);
            sv_filter *filter = &d->vp.filters[v].svf[ch];
            setup_svf(filter, fc_f, q_f, F_LP);
            for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
                samples[i][ch] = run_svf(filter, samples[i][ch]);
                samples[i][ch] = fminf(fmaxf(samples[i][ch], -1.0f), 1.0f);
            }
        }
        if (!stereo) {
            /* Keep the mono ch0 == ch1 invariant for HRTF/monitor. */
            for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
                samples[i][1] = samples[i][0];
            }
        }
    }

    if (v < MCPX_HW_MAX_3D_VOICES && g_config.audio.hrtf) {
        uint16_t hrtf_handle =
            voice_get_mask(d, v, NV_PAVS_VOICE_CFG_HRTF_TARGET,
                           NV_PAVS_VOICE_CFG_HRTF_TARGET_HANDLE);
        if (hrtf_handle != HRTF_NULL_HANDLE) {
            hrtf_filter_process(&d->vp.filters[v].hrtf, samples, samples);
        }
    }

    // FIXME: ParaEQ

    for (int b = 0; b < 8; b++) {
        float g = ea_value;
        float hr;
        if ((v < MCPX_HW_MAX_3D_VOICES) && (b < 4)) {
            // FIXME: Not sure if submix/voice headroom factor in for HRTF
            hr = 1 << d->vp.hrtf_headroom;
        } else {
            hr = 1 << d->vp.submix_headroom[bin[b]];
        }
        g *= attenuate(vol[b])/hr;
        /*
         * A silent send (most of them) adds only zeros, and a mixbin,
         * which starts at +0 and only accumulates, is never -0, so skipping
         * it leaves the mixbin exactly as adding would.
         */
        if (g == 0.0f) {
            continue;
        }
        *bins_written |= 1u << bin[b];
#if XEMU_USE_VDSP && defined(__aarch64__)
        /*
         * dst[i] = samples[i][ch] * g + dst[i], fused: what vDSP_vsma
         * computes on Apple Silicon (checked bit for bit), without a
         * library call per send.
         */
        {
            float *restrict dst = mixbins[bin[b]];
            const int ch = b % channels;
            for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
                dst[i] = fmaf(samples[i][ch], g, dst[i]);
            }
        }
#elif XEMU_USE_VDSP
        /*
         * vDSP_vsma: dst[i*ds] = src[i*ss] * scalar + dst[i*ds].
         * samples is [NUM_SAMPLES_PER_FRAME][2] interleaved stereo, so
         * stride is 2 to pick out one channel. mixbins is linear, stride 1.
         */
        vDSP_vsma(&samples[0][b % channels], 2, &g,
                  mixbins[bin[b]], 1, mixbins[bin[b]], 1,
                  NUM_SAMPLES_PER_FRAME);
#elif XEMU_USE_SSE_MIX
        /*
         * SSE2 equivalent of the Apple mix above: de-interleave
         * one channel out of the stereo sample pairs with SHUFPS,
         * multiply-accumulate into the mixbin. NUM_SAMPLES_PER_FRAME
         * (32) is a multiple of 4, so no scalar tail.
         */
        {
            const __m128 vg = _mm_set1_ps(g);
            const int ch = b % channels;
            float *dst = mixbins[bin[b]];
            for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i += 4) {
                __m128 s01 = _mm_loadu_ps(&samples[i][0]);     /* L0 R0 L1 R1 */
                __m128 s23 = _mm_loadu_ps(&samples[i + 2][0]); /* L2 R2 L3 R3 */
                __m128 chv = ch == 0
                    ? _mm_shuffle_ps(s01, s23, _MM_SHUFFLE(2, 0, 2, 0))
                    : _mm_shuffle_ps(s01, s23, _MM_SHUFFLE(3, 1, 3, 1));
                __m128 acc = _mm_loadu_ps(dst + i);
                acc = _mm_add_ps(acc, _mm_mul_ps(chv, vg));
                _mm_storeu_ps(dst + i, acc);
            }
        }
#else
        for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
            mixbins[bin[b]][i] += g*samples[i][b % channels];
        }
#endif
    }

    if (d->monitor.point == MCPX_APU_DEBUG_MON_VP) {
        /* For VP mon, simply mix all voices together here, selecting the
         * maximal volume used for any given mixbin as the overall volume for
         * this voice.
         *
         * If the current voice belongs to a multipass sub-voice group we must
         * skip it here to avoid mixing it in twice because the sub-voices are
         * mixed into the multipass bin and that sub-mix will be mixed in here
         * later when the destination (i.e. second pass) voice is processed.
         * TODO: Are the 2D, 3D and MP voice lists merely a DirectSound
         *       convention? Perhaps hardware doesn't care if e.g. a multipass
         *       voice is in the 2D or 3D list. On the other hand, MON_VP is
         *       not how the hardware works anyway so not much point worrying
         *       about precise emulation here. DirectSound compatibility is
         *       enough.
         */
        int mp_bin = -1;
        uint16_t mp_dst_voice = 0xFFFF;
        if (voice_list == NV1BA0_PIO_SET_ANTECEDENT_VOICE_LIST_MP_TOP - 1) {
            mp_bin = peek_ahead_multipass_bin(d, v, &mp_dst_voice);
        }
        dbg->multipass_dst_voice = mp_dst_voice;

        bool debug_isolation =
            g_dbg_voice_monitor >= 0 && g_dbg_voice_monitor == v;
        float g = 0.0f;
        for (int b = 0; b < 8; b++) {
            if (bin[b] == mp_bin && !debug_isolation) {
                continue;
            }
            float hr = 1 << d->vp.submix_headroom[bin[b]];
            g = fmax(g, attenuate(vol[b]) / hr);
        }
        g *= ea_value;
        for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
            sample_buf[i][0] += g*samples[i][0];
            sample_buf[i][1] += g*samples[i][1];
        }
    }

cleanup:
    d->vp.filters[v].voice_buf = NULL;
}

static void get_voice_bin_src_dst(MCPXAPUState *d, int v,
                                  uint32_t *src, uint32_t *dst, uint32_t *clr)
{
    uint32_t src_v = 0;
    uint32_t dst_v = 0;
    uint32_t clr_v = 0;

    /*
     * All fields used here live in two voice registers; load each
     * word once and bit-extract locally instead of up to 10
     * voice_get_mask round trips per queued voice per frame (same
     * batched pattern as voice_process).
     */
    uint32_t cfg_fmt = voice_get_word(d, v, NV_PAVS_VOICE_CFG_FMT);

    bool multipass = extract_field(cfg_fmt, NV_PAVS_VOICE_CFG_FMT_MULTIPASS);
    if (multipass) {
        int mp_bin = extract_field(cfg_fmt,
                                   NV_PAVS_VOICE_CFG_FMT_MULTIPASS_BIN);
        bool clear_mix = extract_field(cfg_fmt,
                                       NV_PAVS_VOICE_CFG_FMT_CLEAR_MIX);
        src_v |= (1 << mp_bin);
        if (clear_mix) {
            clr_v |= (1 << mp_bin);
        }
    }

    int bin[8];
    uint32_t cfg_vbin = voice_get_word(d, v, NV_PAVS_VOICE_CFG_VBIN);
    if (v < MCPX_HW_MAX_3D_VOICES) {
        bin[0] = d->vp.hrtf_submix[0];
        bin[1] = d->vp.hrtf_submix[1];
        bin[2] = d->vp.hrtf_submix[2];
        bin[3] = d->vp.hrtf_submix[3];
    } else {
        bin[0] = extract_field(cfg_vbin, NV_PAVS_VOICE_CFG_VBIN_V0BIN);
        bin[1] = extract_field(cfg_vbin, NV_PAVS_VOICE_CFG_VBIN_V1BIN);
        bin[2] = extract_field(cfg_vbin, NV_PAVS_VOICE_CFG_VBIN_V2BIN);
        bin[3] = extract_field(cfg_vbin, NV_PAVS_VOICE_CFG_VBIN_V3BIN);
    }
    bin[4] = extract_field(cfg_vbin, NV_PAVS_VOICE_CFG_VBIN_V4BIN);
    bin[5] = extract_field(cfg_vbin, NV_PAVS_VOICE_CFG_VBIN_V5BIN);
    bin[6] = extract_field(cfg_fmt, NV_PAVS_VOICE_CFG_FMT_V6BIN);
    bin[7] = extract_field(cfg_fmt, NV_PAVS_VOICE_CFG_FMT_V7BIN);

    for (int i = 0; i < 8; i++) {
        dst_v |= 1 << bin[i];
    }

    if (src) {
        *src = src_v;
    }
    if (dst) {
        *dst = dst_v;
    }
    if (clr) {
        *clr = clr_v;
    }
}

/*
 * One partition's share of a frame: its queue, summed in order. Only the
 * mix loop in voice_process stores non-zero values into mixbins, and it
 * records the bin in bins_written, so clearing last frame's bins leaves
 * all of them +0.
 */
static void __attribute__((noinline))
voice_worker_run(MCPXAPUState *d, VoiceWorker *w)
{
    for (uint32_t m = w->bins_written; m; m &= m - 1) {
        memset(w->mixbins[ctz32(m)], 0, sizeof(w->mixbins[0]));
    }
    w->bins_written = 0;
    if (d->monitor.point == MCPX_APU_DEBUG_MON_VP) {
        memset(w->sample_buf, 0, sizeof(w->sample_buf));
    }
    for (int i = 0; i < w->queue_len; i++) {
        voice_process(d, w->mixbins, &w->bins_written, w->sample_buf,
                      w->queue[i].voice, w->queue[i].list);
    }
}

static void voice_work_enqueue(MCPXAPUState *d, int v, int list)
{
    VoiceWorkDispatch *vwd = &d->vp.voice_work_dispatch;

    if (__builtin_expect(vwd->queue_len >= ARRAY_SIZE(vwd->queue), 0)) {
        static bool warned;
        if (!qatomic_xchg(&warned, true)) {
            fprintf(stderr, "mcpx apu: more than %d active voices in one "
                    "frame (a voice list loops or lists share a voice); the "
                    "rest skipped (reported once per run)\n",
                    MCPX_HW_MAX_VOICES);
        }
        return;
    }
    vwd->queue[vwd->queue_len++] = (VoiceWorkItem){
        .voice = v,
        .list = list,
    };
}

static void voice_work_schedule(MCPXAPUState *d)
{
    VoiceWorkDispatch *vwd = &d->vp.voice_work_dispatch;
    int next_worker_to_schedule = 0;
    bool group = false;
    uint32_t dirty = 0;

    for (int i = 0; i < vwd->queue_len; i++) {
        uint32_t src, dst, clr;
        get_voice_bin_src_dst(d, vwd->queue[i].voice, &src, &dst, &clr);

        // TODO: To simplify submix scheduling, we make a few assumptions based
        // on Xbox software observations. However, the configurability of
        // multipass sources suggests the hardware may not be so strict. We'll
        // defer making this more robust for now.
        //
        // We currently assume that:
        //
        // - MP bin is constant
        // - MP voice always clears MP bin
        // - MP source voices are ordered consecutively in voice lists
        //
        // A guest that breaks them gets misgrouped multipass audio, not an
        // abort: only the partition grouping below depends on them.
        if ((src && src != MULTIPASS_BIN_MASK) ||
            (src && clr != MULTIPASS_BIN_MASK) ||
            (!src && !(dst & MULTIPASS_BIN_MASK) &&
             (dirty & MULTIPASS_BIN_MASK))) {
            static bool warned;
            if (!qatomic_xchg(&warned, true)) {
                fprintf(stderr, "mcpx apu: multipass voice layout this "
                        "emulation doesn't group (voice %d: src 0x%x dst 0x%x "
                        "clr 0x%x; reported once per run)\n",
                        vwd->queue[i].voice, src, dst, clr);
            }
        }

        if ((dst & MULTIPASS_BIN_MASK) & ~dirty) {
            group = true;
        }

        // Assign voice to a partition
        VoiceWorker *worker = &vwd->workers[next_worker_to_schedule];
        worker->queue[worker->queue_len++] = vwd->queue[i];
        vwd->workers_pending |= 1 << next_worker_to_schedule;

        dirty = (dirty & ~clr) | dst;
        if (clr & MULTIPASS_BIN_MASK) {
            group = false;
        }

        if (!group) {
            next_worker_to_schedule =
                (next_worker_to_schedule + 1) % vwd->num_workers;
        }
    }
}

static bool any_queued_voice_locked(MCPXAPUState *d)
{
    VoiceWorkDispatch *vwd = &d->vp.voice_work_dispatch;

    for (int i = 0; i < vwd->queue_len; i++) {
        if (is_voice_locked(d, vwd->queue[i].voice)) {
            return true;
        }
    }

    return false;
}

/*
 * How long one voice may stay locked before a realtime frame stops waiting
 * for it. A guest holds a lock across a few MMIO writes, so a voice locked
 * this long has most likely lost its release (one that named another
 * voice: locks are keyed on FECV), and waiting on stops the APU, and with
 * it any game that waits for audio, for good. Timed per voice from when it
 * became locked, so a burst of lock/update/release sequences never trips
 * it, and the time the VM spends paused doesn't count (the stamps are
 * cleared at every resume). A voice released this way is suspect until
 * the guest releases it by name, and its next locks get the short wait: a
 * guest that loses every release of a voice would otherwise stall each
 * frame that meets one of its locks for the full wait.
 */
#define VOICE_UNLOCK_WAIT_NS (100 * SCALE_MS)
#define VOICE_SUSPECT_WAIT_NS (2 * SCALE_MS)

/* Release the queued voices locked too long; true while any stays locked. */
static bool release_stale_voice_locks(MCPXAPUState *d)
{
    VoiceWorkDispatch *vwd = &d->vp.voice_work_dispatch;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    bool waiting = false;
    static bool warned;

    for (int i = 0; i < vwd->queue_len; i++) {
        uint16_t v = vwd->queue[i].voice;
        if (!is_voice_locked(d, v)) {
            continue;
        }
        if (!d->vp.lock_since_ns[v]) {
            /* Locked before a load or a pause: time it from now */
            d->vp.lock_since_ns[v] = now;
        }
        uint64_t bit = 1ULL << (v % 64);
        bool suspect = d->vp.lock_suspect[v / 64] & bit;
        if (now - d->vp.lock_since_ns[v] <
            (suspect ? VOICE_SUSPECT_WAIT_NS : VOICE_UNLOCK_WAIT_NS)) {
            waiting = true;
            continue;
        }
        if (!qatomic_xchg(&warned, true)) {
            fprintf(stderr,
                    "mcpx apu: voice %u locked for over %d ms; released "
                    "(reported once per run)\n",
                    v, (int)(VOICE_UNLOCK_WAIT_NS / SCALE_MS));
        }
        voice_lock_locked(d, v, false);
        d->vp.lock_suspect[v / 64] |= bit;
    }
    return waiting;
}

/*
 * Sum the partitions that ran, in partition order, into the frame's
 * mixbins, which arrive zeroed (se_frame): a fixed float order. A bin a
 * partition never wrote is +0, and adding +0 changes nothing: a mixbin
 * starts at +0 and only accumulates, so it is never -0 (voice_process
 * skips silent sends on the same grounds).
 */
static void voice_work_combine(MCPXAPUState *d,
                               float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME],
                               uint64_t ran)
{
    VoiceWorkDispatch *vwd = &d->vp.voice_work_dispatch;

    for (int w = 0; w < vwd->num_workers; w++) {
        if (!(ran & (1ULL << w))) {
            continue;
        }
        VoiceWorker *worker = &vwd->workers[w];
        for (uint32_t m = worker->bins_written; m; m &= m - 1) {
            int b = ctz32(m);
            float_accumulate(mixbins[b], worker->mixbins[b],
                             NUM_SAMPLES_PER_FRAME);
        }
        if (d->monitor.point == MCPX_APU_DEBUG_MON_VP) {
            float_accumulate((float *)d->vp.sample_buf,
                             (float *)worker->sample_buf,
                             NUM_SAMPLES_PER_FRAME * 2);
        }
    }
}

static void
voice_work_dispatch(MCPXAPUState *d,
                    float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME])
{
    VoiceWorkDispatch *vwd = &d->vp.voice_work_dispatch;

    /* Times for the Audio debug window, only while it reads them */
    bool timed = g_dbg_snapshot;
    int64_t start_time = timed ? qemu_clock_get_us(QEMU_CLOCK_REALTIME) : 0;

    while (true) {
        if (qatomic_read(&d->pause_requested)) {
            vwd->queue_len = 0;
            return;
        }

        /*
         * Deterministic mode runs frames with the vCPU parked, so a voice
         * the guest has locked cannot be unlocked here; the tick checks
         * first (mcpx_apu_vp_frame_would_block) and retries later instead.
         */
        if (d->det.enabled || !any_queued_voice_locked(d) ||
            !release_stale_voice_locks(d)) {
            break;
        }

        d->vp.unlock_waiter = true;
        qemu_cond_timedwait(&d->cond, &d->lock, 1);
        d->vp.unlock_waiter = false;
    }

    /*
     * Each partition's share runs here, in partition order, then
     * voice_work_combine sums them in that order: the float result
     * depends on the partition count alone, not on threads or the host.
     * Voice worker threads used to run the partitions, but a frame's
     * voices are tens of microseconds of work, less than their wake-ups
     * and hand-off cost while the frame thread waited for them holding
     * d->lock, which vp_write takes on the vCPU.
     */
    if (vwd->queue_len) {
        voice_work_schedule(d);
        uint64_t ran = vwd->workers_pending;
        int64_t t = start_time;
        /* ram_oob_dropped: the tick holds the BQL; drop, don't take it */
        d->det.voices_inline = d->det.enabled;
        for (int w = 0; w < vwd->num_workers; w++) {
            VoiceWorker *worker = &vwd->workers[w];
            g_dbg.vp.workers[w].num_voices = worker->queue_len;
            if (ran & (1ULL << w)) {
                voice_worker_run(d, worker);
                worker->queue_len = 0;
            }
            if (timed) {
                int64_t t1 = qemu_clock_get_us(QEMU_CLOCK_REALTIME);
                g_dbg.vp.workers[w].time_us = t1 - t;
                t = t1;
            }
        }
        d->det.voices_inline = false;
        vwd->workers_pending = 0;
        vwd->queue_len = 0;
        voice_work_combine(d, mixbins, ran);
    }

    if (timed) {
        int64_t end_time = qemu_clock_get_us(QEMU_CLOCK_REALTIME);
        g_dbg.vp.total_worker_time_us = end_time - start_time;
    }
}

static void voice_work_init(MCPXAPUState *d)
{
    VoiceWorkDispatch *vwd = &d->vp.voice_work_dispatch;

    /*
     * Which voices one partition sums together changes the float result,
     * so the default count is fixed, never taken from the host: the same
     * 4 in both modes, so a realtime frame mixes exactly as the
     * deterministic one does.
     */
    int num_workers = g_config.audio.vp.num_workers ?: 4;
    vwd->num_workers = MAX(1, MIN(num_workers, MAX_VOICE_WORKERS));
    vwd->workers = g_malloc0_n(vwd->num_workers, sizeof(VoiceWorker));
    vwd->workers_pending = 0;
    vwd->queue_len = 0;

    g_dbg.vp.num_workers = vwd->num_workers;
}

static void voice_work_finalize(MCPXAPUState *d)
{
    VoiceWorkDispatch *vwd = &d->vp.voice_work_dispatch;

    g_free(vwd->workers);
    vwd->workers = NULL;
}

/*
 * Deterministic mode: would the next frame queue an active voice the guest
 * has locked? The same walk as vp_walk, read-only. Realtime frames wait for
 * the unlock (voice_work_dispatch); the deterministic tick cannot, because
 * the guest is parked while it runs, so it retries later.
 */
bool mcpx_apu_vp_frame_would_block(MCPXAPUState *d)
{
    if (!(qatomic_read(&d->vp.voice_locked[0]) |
          qatomic_read(&d->vp.voice_locked[1]) |
          qatomic_read(&d->vp.voice_locked[2]) |
          qatomic_read(&d->vp.voice_locked[3]))) {
        return false;
    }

    for (int list = 0; list < 3; list++) {
        uint32_t v = qatomic_read(&d->regs[voice_list_regs[list].top]) &
                     0xFFFF;
        for (int i = 0; v < MCPX_HW_MAX_VOICES && i < MCPX_HW_MAX_VOICES;
             i++) {
            if (voice_get_mask(d, v, NV_PAVS_VOICE_PAR_STATE,
                               NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE) &&
                is_voice_locked(d, v)) {
                return true;
            }
            uint32_t next =
                voice_get_mask(d, v, NV_PAVS_VOICE_TAR_PITCH_LINK,
                               NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE);
            if (next == v) {
                break;
            }
            v = next;
        }
    }
    return false;
}

/* A frame's walk is under way or its voices wait for dispatch. */
bool mcpx_apu_vp_frame_mid(MCPXAPUState *d)
{
    return d->vp.walk.active || d->vp.walk.ready;
}

/*
 * Deterministic mode: a walked frame (mcpx_apu_vp_walk returned true) whose
 * queue holds a voice the guest has locked. A frame that resumed after an
 * idle-voice trap can meet one the read-only check before the frame
 * (mcpx_apu_vp_frame_would_block) did not; the tick retries the dispatch
 * later instead of mixing a voice mid-update. Realtime dispatch waits.
 */
bool mcpx_apu_vp_dispatch_would_block(MCPXAPUState *d)
{
    d->vp.walk.ready = any_queued_voice_locked(d);
    return d->vp.walk.ready;
}

static void walk_report(bool *warned, const char *fmt, int list, unsigned v)
{
    if (!qatomic_xchg(warned, true)) {
        fprintf(stderr, "mcpx apu: voice list %d: ", list);
        fprintf(stderr, fmt, v);
        fprintf(stderr, " (reported once per run)\n");
    }
}

/*
 * The setup engine's walk over the 2D, 3D and multipass voice lists, which
 * queues each active voice for this frame and stops at an idle one: the FE
 * traps on SE2FE_IDLE_VOICE (FEDECPARAM the voice, CVL the voice and NVL the
 * one after it), and the guest's handler unlinks the voice or leaves it
 * listed, then lets the FE run again. The walk goes on from CVL if the
 * handler moved it off the voice (DirectSound points it at the next voice,
 * or 0xFFFF, when it removes the voice's buffer), else from NVL. Returns
 * true once every list is walked, false while it is stopped; frames are
 * gated while the FE is trapped or halted (apu_frames_gated), and the next
 * call resumes.
 *
 * xemu used to trap on every idle voice without stopping, so each frame
 * reported only the last one: DirectSound leaves some idle voices listed (a
 * stream's PERSIST voices, a buffer's voices but its last, any while a
 * voice update holds its busy count), and one of those at the end of the
 * walk starved every other idle voice. Stop, Play and Flush spin until the
 * handler takes their voice off its list: OutRun 2 (Japan) froze at a stage
 * change, issue #5. The handler's CVL/NVL edits never ran either: it saw
 * the finished walk's 0xFFFF.
 */
bool mcpx_apu_vp_walk(MCPXAPUState *d)
{
    static bool warned_oob, warned_long, warned_self, warned_notrap,
                warned_loop;
    MCPXAPUVPWalk *w = &d->vp.walk;

    if (w->ready) {
        return true;
    }
    if (!w->active) {
        int64_t trapped_since_ns = w->trapped_since_ns;
        memset(w, 0, sizeof(*w));
        w->trapped_since_ns = trapped_since_ns;
        w->active = true;
        w->voice = 0xFFFF;
        /*
         * Guest MMIO reads these registers lock-free (mcpx_apu_read uses
         * qatomic_read): store them with qatomic_set.
         */
        qatomic_set(&d->regs[voice_list_regs[0].current],
                    qatomic_read(&d->regs[voice_list_regs[0].top]));
    } else if (w->voice != 0xFFFF) {
        hwaddr current = voice_list_regs[w->list].current;
        uint32_t cur = w->voice;
        uint32_t cvl = qatomic_read(&d->regs[current]) & 0xFFFF;
        if (!w->trapped && cvl != w->voice) {
            cur = cvl; /* the guest moved the walk while it held the FE */
        } else if (w->trapped) {
            cur = cvl != w->voice ? cvl :
                  qatomic_read(&d->regs[voice_list_regs[w->list].next]) &
                      0xFFFF;
            /*
             * DirectSound sets NVL = TVL when it removes the buffer after
             * the voice and nothing follows it: the end of the list, not a
             * second pass over it. Only a guest write means that: an NVL
             * left as the walk set it is the voice's link, which is TVL
             * itself when a handler took the voice off the head of its list
             * without moving CVL (Azurik's moves it; one working from a
             * CVL it read before the trap would not).
             */
            if (cvl == w->voice && cur != w->nvl &&
                cur == (qatomic_read(&d->regs[voice_list_regs[w->list].top]) &
                        0xFFFF)) {
                cur = 0xFFFF;
            }
        }
        /* Else not trapped: the FE was held at the voice; look at it again */
        qatomic_set(&d->regs[current], cur);
        w->voice = 0xFFFF;
        w->trapped = false;
    }

    for (; w->list < 3; w->list++, w->steps = 0) {
        hwaddr current = voice_list_regs[w->list].current;
        hwaddr next = voice_list_regs[w->list].next;

        /* CVL starts at TVL: list 0 above, the others as the walk gets there */
        for (;;) {
            uint32_t v = qatomic_read(&d->regs[current]) & 0xFFFF;
            if (v == 0xFFFF) {
                break;
            }
            if (w->steps >= MCPX_HW_MAX_VOICES) {
                walk_report(&warned_long, "more than 256 voices from handle "
                            "%u (a loop?); stopping the walk", w->list, v);
                break;
            }
            /*
             * The handle comes out of guest RAM (NEXT_VOICE_HANDLE) or a
             * guest register write and is only known to be 16 bits wide;
             * the rest of the list hangs off it, so the list ends here.
             */
            if (v >= MCPX_HW_MAX_VOICES) {
                walk_report(&warned_oob, "out-of-range handle %u; stopping "
                            "the walk", w->list, v);
                break;
            }
            uint32_t link =
                voice_get_mask(d, v, NV_PAVS_VOICE_TAR_PITCH_LINK,
                               NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE);
            qatomic_set(&d->regs[next], link);
            /*
             * A voice the walk already met this frame is passed over, never
             * mixed or trapped twice: a buffer the guest retired and played
             * again within the frame, or the guest's handler pointing the
             * walk back up the list. A loop ends at the step bound.
             */
            uint64_t bit = 1ULL << (v % 64);
            if (w->visited[v / 64] & bit) {
                walk_report(&warned_loop, "voice %u met twice in one frame; "
                            "passed over", w->list, v);
                w->steps++;
                if (link == v) {
                    break;
                }
                qatomic_set(&d->regs[current], link);
                continue;
            }
            w->visited[v / 64] |= bit;
            bool active = voice_get_mask(d, v, NV_PAVS_VOICE_PAR_STATE,
                                         NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE);
            /*
             * DirectSound links a voice it took off a list to itself, so one
             * the walk can still reach is stale: it ends the list (after
             * being mixed once, if active, rather than up to the step bound),
             * and an idle one is not handed back to the handler, which knows
             * it no longer and would leave it there for good.
             */
            if (link == v) {
                walk_report(&warned_self, "voice %u links to itself; "
                            "stopping the walk", w->list, v);
                if (active) {
                    voice_work_enqueue(d, v, w->list);
                }
                w->steps++;
                break;
            }
            if (!active) {
                if (qatomic_read(&d->regs[NV_PAPU_FETFORCE1]) &
                    NV_PAPU_FETFORCE1_SE2FE_IDLE_VOICE) {
                    w->voice = v;
                    w->nvl = link;
                    w->trapped = mcpx_apu_vp_fe_runs(d);
                    if (w->trapped) {
                        w->steps++;
                        fe_method(d, SE2FE_IDLE_VOICE, v);
                    } else {
                        /* A held FE takes no method: meet it again later */
                        w->visited[v / 64] &= ~bit;
                    }
                    return false;
                }
                walk_report(&warned_notrap, "idle voice %u with "
                            "NV_PAPU_FETFORCE1_SE2FE_IDLE_VOICE clear; not "
                            "trapped", w->list, v);
            } else {
                voice_work_enqueue(d, v, w->list);
            }
            w->steps++;
            qatomic_set(&d->regs[current], link);
        }
        if (w->list < 2) {
            qatomic_set(&d->regs[voice_list_regs[w->list + 1].current],
                        qatomic_read(&d->regs[voice_list_regs[w->list + 1].top]));
        }
    }
    w->active = false;
    return true;
}

/* Mix the walked frame's voices into the MIXBINs (mcpx_apu_vp_walk first). */
void mcpx_apu_vp_frame(MCPXAPUState *d, float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME])
{
    d->vp.walk.ready = false;
    memset(d->vp.sample_buf, 0, sizeof(d->vp.sample_buf));
    voice_work_dispatch(d, mixbins);

    if (d->monitor.point == MCPX_APU_DEBUG_MON_VP) {
        /* Mix all voices together to hear any audible voice */
        int16_t isamp[NUM_SAMPLES_PER_FRAME * 2];
        float_to_s16_array((float *)d->vp.sample_buf, isamp,
                           NUM_SAMPLES_PER_FRAME * 2);
        int off = (d->ep_frame_div % 8) * NUM_SAMPLES_PER_FRAME;
        for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
            d->monitor.frame_buf[off + i][0] += isamp[2*i];
            d->monitor.frame_buf[off + i][1] += isamp[2*i+1];
        }

        memset(d->vp.sample_buf, 0, sizeof(d->vp.sample_buf));
        memset(mixbins, 0, sizeof(float[32][32]));
    }
}

void mcpx_apu_vp_init(MCPXAPUState *d)
{
    apu_init_luts();
    voice_work_init(d);
}

void mcpx_apu_vp_finalize(MCPXAPUState *d)
{
    voice_work_finalize(d);
}

/*
 * Deterministic-mode savestates (apu.c, mcpx-apu/history): what a voice
 * carries from frame to frame besides guest RAM, so that a load continues
 * exactly where a run past the save goes on.
 */
const VMStateDescription vmstate_vp_voice_history = {
    .name = "mcpx-apu/voice-history",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_INT32(src.channels, MCPXAPUVoiceFilter),
        VMSTATE_BOOL(src.dirty, MCPXAPUVoiceFilter),
        VMSTATE_BUFFER_UNSAFE(src.last_value, MCPXAPUVoiceFilter, 0,
                              sizeof(float) * 2),
        VMSTATE_BUFFER_UNSAFE(src.last_ratio, MCPXAPUVoiceFilter, 0,
                              sizeof(double)),
        VMSTATE_BUFFER_UNSAFE(src.last_position, MCPXAPUVoiceFilter, 0,
                              sizeof(double)),
        VMSTATE_INT64(src.saved_frames, MCPXAPUVoiceFilter),
        VMSTATE_INT32(src.saved_offset, MCPXAPUVoiceFilter),
        VMSTATE_BUFFER_UNSAFE(resample_buf, MCPXAPUVoiceFilter, 0,
                              sizeof(float) * NUM_SAMPLES_PER_FRAME * 2),
        VMSTATE_BUFFER_UNSAFE(svf_save, MCPXAPUVoiceFilter, 0,
                              sizeof(float) * 2 * 8),
        VMSTATE_INT32_ARRAY(svf_op_save, MCPXAPUVoiceFilter, 2),
        VMSTATE_INT32(hrtf.buf_pos, MCPXAPUVoiceFilter),
        VMSTATE_BUFFER_UNSAFE(hrtf.ch, MCPXAPUVoiceFilter, 0,
                              sizeof(((HrtfFilter *)0)->ch)),
        VMSTATE_BUFFER_UNSAFE(hrtf.itd_cur, MCPXAPUVoiceFilter, 0,
                              sizeof(float)),
        VMSTATE_BUFFER_UNSAFE(hrtf.itd_tar, MCPXAPUVoiceFilter, 0,
                              sizeof(float)),
        VMSTATE_END_OF_LIST()
    },
};

/*
 * Methods waiting for a held FE (mcpx-apu/fe-fifo, both modes): a save
 * made while the guest's handler had the FE trapped or halted. The
 * subsection goes out only then, so other saves keep their format.
 */
static bool vp_fe_fifo_needed(void *opaque)
{
    MCPXAPUState *d = opaque;
    return d->vp.fe_fifo.count != 0;
}

static int vp_fe_fifo_post_load(void *opaque, int version_id)
{
    MCPXAPUState *d = opaque;
    if (d->vp.fe_fifo.head >= MCPX_FE_FIFO_CAP ||
        d->vp.fe_fifo.count > MCPX_FE_FIFO_CAP) {
        return -EINVAL;
    }
    for (uint32_t i = 0; i < d->vp.fe_fifo.count; i++) {
        uint32_t k = (d->vp.fe_fifo.head + i) % MCPX_FE_FIFO_CAP;
        if (!vp_method_is_fe(d->vp.fe_fifo.entries[k].method)) {
            return -EINVAL;
        }
    }
    /* Methods wait only while the FE is held: a FECTL write drains them */
    if (d->vp.fe_fifo.count && mcpx_apu_vp_fe_runs(d)) {
        return -EINVAL;
    }
    return 0;
}

static const VMStateDescription vmstate_vp_fe_method = {
    .name = "mcpx-apu/fe-method",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(method, MCPXAPUFEMethod),
        VMSTATE_UINT32(argument, MCPXAPUFEMethod),
        VMSTATE_END_OF_LIST()
    },
};

const VMStateDescription vmstate_vp_fe_fifo = {
    .name = "mcpx-apu/fe-fifo",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = vp_fe_fifo_needed,
    .post_load = vp_fe_fifo_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(vp.fe_fifo.head, MCPXAPUState),
        VMSTATE_UINT32(vp.fe_fifo.count, MCPXAPUState),
        VMSTATE_STRUCT_ARRAY(vp.fe_fifo.entries, MCPXAPUState,
                             MCPX_FE_FIFO_CAP, 1, vmstate_vp_fe_method,
                             MCPXAPUFEMethod),
        VMSTATE_END_OF_LIST()
    },
};

/*
 * A frame stopped mid-walk at an idle voice, or walked but not yet mixed
 * (mcpx-apu/walk, deterministic mode only): the tick resumes it, so a load
 * must too. Normal-mode saves leave it out, so older and upstream builds
 * still read them: the load's frames stay gated until the guest's handler
 * lets the FE run, and a fresh walk then follows its list edits (an idle
 * voice it left listed traps again; the unmixed frame is lost).
 */
static bool vp_walk_needed(void *opaque)
{
    MCPXAPUState *d = opaque;
    return d->det.enabled && mcpx_apu_vp_frame_mid(d);
}

static int vp_walk_post_load(void *opaque, int version_id)
{
    MCPXAPUState *d = opaque;
    VoiceWorkDispatch *vwd = &d->vp.voice_work_dispatch;

    if (d->vp.walk.list < 0 || d->vp.walk.list > 3 ||
        (d->vp.walk.voice != 0xFFFF &&
         (d->vp.walk.list > 2 || d->vp.walk.voice >= MCPX_HW_MAX_VOICES)) ||
        d->vp.walk.steps < 0 || d->vp.walk.steps > MCPX_HW_MAX_VOICES ||
        vwd->queue_len < 0 || vwd->queue_len > MCPX_HW_MAX_VOICES ||
        vwd->queue_len > ctpop64(d->vp.walk.visited[0]) +
                         ctpop64(d->vp.walk.visited[1]) +
                         ctpop64(d->vp.walk.visited[2]) +
                         ctpop64(d->vp.walk.visited[3])) {
        return -EINVAL;
    }
    for (int i = 0; i < vwd->queue_len; i++) {
        if (vwd->queue[i].voice < 0 ||
            vwd->queue[i].voice >= MCPX_HW_MAX_VOICES ||
            vwd->queue[i].list < 0 || vwd->queue[i].list > 2) {
            return -EINVAL;
        }
    }
    return 0;
}

static const VMStateDescription vmstate_vp_work_item = {
    .name = "mcpx-apu/work-item",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_INT32(voice, VoiceWorkItem),
        VMSTATE_INT32(list, VoiceWorkItem),
        VMSTATE_END_OF_LIST()
    },
};

const VMStateDescription vmstate_vp_walk = {
    .name = "mcpx-apu/walk",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = vp_walk_needed,
    .post_load = vp_walk_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(vp.walk.active, MCPXAPUState),
        VMSTATE_BOOL(vp.walk.ready, MCPXAPUState),
        VMSTATE_BOOL(vp.walk.trapped, MCPXAPUState),
        VMSTATE_INT32(vp.walk.list, MCPXAPUState),
        VMSTATE_INT32(vp.walk.steps, MCPXAPUState),
        VMSTATE_UINT32(vp.walk.voice, MCPXAPUState),
        VMSTATE_UINT32(vp.walk.nvl, MCPXAPUState),
        VMSTATE_UINT64_ARRAY(vp.walk.visited, MCPXAPUState, 4),
        VMSTATE_INT64(vp.walk.trap_vns, MCPXAPUState),
        VMSTATE_INT32(vp.voice_work_dispatch.queue_len, MCPXAPUState),
        VMSTATE_STRUCT_ARRAY(vp.voice_work_dispatch.queue, MCPXAPUState,
                             MCPX_HW_MAX_VOICES, 1, vmstate_vp_work_item,
                             VoiceWorkItem),
        VMSTATE_END_OF_LIST()
    },
};

static float *svf_output(sv_filter *sv, int op)
{
    switch (op) {
    case 1: return &sv->l;
    case 2: return &sv->h;
    case 3: return &sv->b;
    case 4: return &sv->n;
    case 5: return &sv->p;
    default: return NULL;
    }
}

void mcpx_apu_vp_history_pre_save(MCPXAPUState *d)
{
    for (int v = 0; v < MCPX_HW_MAX_VOICES; v++) {
        MCPXAPUVoiceFilter *f = &d->vp.filters[v];

        f->src.saved_offset = f->src.saved_data ?
            (int32_t)(f->src.saved_data - f->resample_buf) : -1;
        for (int ch = 0; ch < 2; ch++) {
            sv_filter *sv = &f->svf[ch];
            float vals[8] = { sv->f, sv->q, sv->qnrm, sv->h,
                              sv->b, sv->l, sv->p, sv->n };
            memcpy(f->svf_save[ch], vals, sizeof(vals));
            f->svf_op_save[ch] = 0;
            for (int op = 1; op <= 5; op++) {
                if (sv->op == svf_output(sv, op)) {
                    f->svf_op_save[ch] = op;
                }
            }
        }
    }
}

void mcpx_apu_vp_history_post_load(MCPXAPUState *d)
{
    for (int v = 0; v < MCPX_HW_MAX_VOICES; v++) {
        MCPXAPUVoiceFilter *f = &d->vp.filters[v];
        int off = f->src.saved_offset;

        f->voice = v;
        f->src.saved_data = off >= 0 &&
            off <= (int)ARRAY_SIZE(f->resample_buf) ?
            f->resample_buf + off : NULL;
        for (int ch = 0; ch < 2; ch++) {
            sv_filter *sv = &f->svf[ch];
            const float *x = f->svf_save[ch];
            sv->f = x[0]; sv->q = x[1]; sv->qnrm = x[2]; sv->h = x[3];
            sv->b = x[4]; sv->l = x[5]; sv->p = x[6]; sv->n = x[7];
            sv->op = svf_output(sv, f->svf_op_save[ch]);
        }
    }
}

void mcpx_apu_vp_reset(MCPXAPUState *d)
{
    d->vp.ssl_base_page = 0;
    d->vp.hrtf_headroom = 0;
    memset(d->vp.ssl, 0, sizeof(d->vp.ssl));
    memset(d->vp.hrtf_submix, 0, sizeof(d->vp.hrtf_submix));
    memset(d->vp.submix_headroom, 0, sizeof(d->vp.submix_headroom));
    memset(d->vp.voice_locked, 0, sizeof(d->vp.voice_locked));
    memset(d->vp.lock_since_ns, 0, sizeof(d->vp.lock_since_ns));
    memset(d->vp.lock_suspect, 0, sizeof(d->vp.lock_suspect));
    memset(&d->vp.walk, 0, sizeof(d->vp.walk));
    d->vp.walk.voice = 0xFFFF;
    d->vp.voice_work_dispatch.queue_len = 0;
    d->vp.fe_fifo.head = 0;
    qatomic_set(&d->vp.fe_fifo.count, 0);
    for (int v = 0; v < ARRAY_SIZE(d->vp.filters); v++) {
        hrtf_filter_init(&d->vp.filters[v].hrtf);
    }

    if (d->det.enabled) {
        /*
         * Deterministic mode: nothing below is in the savestate, so a load
         * must not inherit it from whatever ran before; start as a fresh
         * process does.
         */
        for (int v = 0; v < ARRAY_SIZE(d->vp.filters); v++) {
            MCPXAPUVoiceFilter *f = &d->vp.filters[v];
            linear_src_reset(&f->src, 0);
            memset(f->resample_buf, 0, sizeof(f->resample_buf));
            memset(f->svf, 0, sizeof(f->svf));
            memset(&f->adpcm, 0, sizeof(f->adpcm));
        }
        memset(&d->vp.hrtf, 0, sizeof(d->vp.hrtf));
    }
}
