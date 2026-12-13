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
#ifndef HW_XBOX_MCPX_VP_H
#define HW_XBOX_MCPX_VP_H

#include "linear_src.h"

#include "qemu/osdep.h"
#include "qemu/thread.h"
#include "hw/hw.h"
#include "hw/pci/pci.h"
#include "hw/xbox/mcpx/apu/apu_regs.h"
#include "svf.h"
#include "hrtf.h"

typedef struct MCPXAPUState MCPXAPUState;

typedef struct MCPXAPUVPSSLData {
    uint32_t base[MCPX_HW_SSLS_PER_VOICE];
    uint8_t count[MCPX_HW_SSLS_PER_VOICE];
    int ssl_index;
    int ssl_seg;
} MCPXAPUVPSSLData;

/* The largest ADPCM block a voice reads: 36 bytes per channel. */
#define ADPCM_MAX_BLOCK_BYTES (36 * 2)

typedef struct MCPXAPUVoiceFilter {
    uint16_t voice;
    uint32_t *voice_buf;
    float resample_buf[NUM_SAMPLES_PER_FRAME * 2];
    /*
     * src.channels is 2 for a stereo voice, 1 for mono, 0 before the
     * voice first resamples; a format change (rare voice-slot reuse)
     * restarts it (voice_resample).
     */
    LinearSrc src;
    /* sv_filter's floats and output for savestates (svf has a pointer) */
    float svf_save[2][8];
    int32_t svf_op_save[2];
    sv_filter svf[2];
    HrtfFilter hrtf;
    /*
     * The ADPCM block this voice decoded last: its bytes as read from
     * guest RAM, and their decode. The resampler takes 32 samples at a
     * time and a block holds 64, so each block used to be decoded twice.
     * The decode is a function of the bytes alone, so voice_get_samples
     * reads the block every time and reuses pcm while the bytes, size and
     * channel count match. Host state, not in savestates.
     */
    struct {
        uint32_t raw[ADPCM_MAX_BLOCK_BYTES / 4];
        /* a mono block of 72 bytes decodes to 137 samples */
        int16_t pcm[1 + (ADPCM_MAX_BLOCK_BYTES - 4) * 2];
        uint8_t size; /* 0: empty */
        uint8_t channels;
    } adpcm;
} MCPXAPUVoiceFilter;

typedef struct VoiceWorkItem {
    int voice;
    int list;
} VoiceWorkItem;

/*
 * One partition of a frame's voices (audio.vp.num_workers of them). The
 * frame runs them one after another on the APU's own thread; a partition
 * fixes which voices are summed together, and so the float result.
 */
typedef struct VoiceWorker {
    float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME];
    /* mixbins outside this mask are +0 (voice_worker_run) */
    uint32_t bins_written;
    float sample_buf[NUM_SAMPLES_PER_FRAME][2];
    VoiceWorkItem queue[MCPX_HW_MAX_VOICES];
    int queue_len;
} VoiceWorker;

typedef struct VoiceWorkDispatch {
    int num_workers;
    VoiceWorker *workers;
    uint64_t workers_pending; /* partitions with voices this frame */
    VoiceWorkItem queue[MCPX_HW_MAX_VOICES];
    int queue_len;
} VoiceWorkDispatch;

/*
 * The PIO FIFO in front of the FE: VP methods the guest writes while the FE
 * is trapped or halted wait here, in order, until it runs again (vp.c,
 * fe_fifo_push / mcpx_apu_vp_fe_resume). PIO_FREE reads 0x80 bytes when it
 * is empty, so the hardware's holds 32 four-byte methods; past those the
 * rest is slack (vp_read).
 */
#define MCPX_FE_FIFO_SLOTS 32
#define MCPX_FE_FIFO_CAP 4096

typedef struct MCPXAPUFEMethod {
    uint32_t method;
    uint32_t argument;
} MCPXAPUFEMethod;

/*
 * The setup engine's walk over the voice lists, which stops at an idle
 * voice until the guest's handler lets the FE run again (vp.c, vp_walk).
 */
typedef struct MCPXAPUVPWalk {
    bool active;        /* a frame's walk is under way */
    bool ready;         /* walked; the voices wait for dispatch (icount) */
    bool trapped;       /* stopped at `voice` with SE2FE_IDLE_VOICE posted */
    int32_t list;       /* the list being walked, 0-2 */
    int32_t steps;      /* voices visited in that list */
    uint32_t voice;     /* where it stopped (0xFFFF: not stopped) */
    uint32_t nvl;       /* the NVL it set there (the voice's link) */
    uint64_t visited[4]; /* voices this frame's walk has been at */
    /* Realtime: host ns the FE was first seen trapped, 0 none (host state) */
    int64_t trapped_since_ns;
    /* Deterministic mode: virtual ns of the trap or its last re-raise */
    int64_t trap_vns;
} MCPXAPUVPWalk;

typedef struct {
    MemoryRegion mmio;
    VoiceWorkDispatch voice_work_dispatch;
    MCPXAPUVoiceFilter filters[MCPX_HW_MAX_VOICES];

    // FIXME: Where are these stored?
    int ssl_base_page;
    MCPXAPUVPSSLData ssl[MCPX_HW_MAX_VOICES];
    uint8_t hrtf_headroom;
    uint8_t hrtf_submix[4];
    uint8_t submix_headroom[NUM_MIXBINS];
    float sample_buf[NUM_SAMPLES_PER_FRAME][2];
    uint64_t voice_locked[4];
    /* voice_work_dispatch waits for an unlock (d->lock; host state) */
    bool unlock_waiter;
    /* Realtime: host ns each voice became locked, 0 unknown (host state) */
    int64_t lock_since_ns[MCPX_HW_MAX_VOICES];
    /* Realtime: voices whose release went missing (host state) */
    uint64_t lock_suspect[4];

    MCPXAPUVPWalk walk;
    struct {
        MCPXAPUFEMethod entries[MCPX_FE_FIFO_CAP];
        uint32_t head;
        uint32_t count; /* written under d->lock, read lock-free (PIO_FREE) */
    } fe_fifo;

    struct {
        int current_entry;
        // FIXME: Stored in RAM
        struct {
            float hrir[2][HRTF_NUM_TAPS];
            float itd;
        } entries[HRTF_ENTRY_COUNT];
    } hrtf;

    uint32_t inbuf_sge_handle; //FIXME: Where is this stored?
    uint32_t outbuf_sge_handle; //FIXME: Where is this stored?
} MCPXAPUVPState;

extern const MemoryRegionOps vp_ops;

void mcpx_apu_vp_init(MCPXAPUState *d);
void mcpx_apu_vp_finalize(MCPXAPUState *d);
bool mcpx_apu_vp_walk(MCPXAPUState *d);
bool mcpx_apu_vp_frame_mid(MCPXAPUState *d);
bool mcpx_apu_vp_dispatch_would_block(MCPXAPUState *d);
void mcpx_apu_vp_frame(MCPXAPUState *d, float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME]);
void mcpx_apu_vp_reset(MCPXAPUState *d);
bool mcpx_apu_vp_frame_would_block(MCPXAPUState *d);
bool mcpx_apu_vp_fe_runs(MCPXAPUState *d);
void mcpx_apu_vp_fe_resume(MCPXAPUState *d);
bool mcpx_apu_vp_trap_overdue(MCPXAPUState *d, int64_t now_ns);
bool mcpx_apu_vp_trap_overdue_det(MCPXAPUState *d, int64_t now_vns);
extern const VMStateDescription vmstate_vp_voice_history;
extern const VMStateDescription vmstate_vp_fe_fifo;
extern const VMStateDescription vmstate_vp_walk;
void mcpx_apu_vp_history_pre_save(MCPXAPUState *d);
void mcpx_apu_vp_history_post_load(MCPXAPUState *d);

#endif
