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

#include "apu_int.h"
#include "hw/xbox/host_fp.h"
#include "system/runstate.h"
#include "qemu/xemu-hostprof.h"
#if defined(__APPLE__)
#include <pthread.h>
#endif

MCPXAPUState *g_state; // Used via debug handlers

/* Deterministic mode's tick period and retry delay (mcpx_apu_det_tick) */
#define APU_DET_PERIOD_NS_NUM 16000000 /* 256 / 48000 s = 16e6 / 3 ns */
#define APU_DET_PERIOD_NS_DEN 3
#define APU_DET_RETRY_NS 20000

/*
 * The PCI line follows ISTS & IEN. FETINTSTS is set by the idle-voice trap
 * itself (fe_method), once: deriving it from FECTL raised it again after the
 * guest's ack while the FE was still trapped, and for a halted FE (the mask
 * tested 0xE0, which HALTED's 0x80 matches).
 */
static void update_irq(MCPXAPUState *d)
{
    uint32_t ien = qatomic_read(&d->regs[NV_PAPU_IEN]);
    uint32_t ists = qatomic_read(&d->regs[NV_PAPU_ISTS]);
    if ((ien & NV_PAPU_ISTS_GINTSTS) &&
        ((ists & ~NV_PAPU_ISTS_GINTSTS) & ien)) {
        qatomic_or(&d->regs[NV_PAPU_ISTS], NV_PAPU_ISTS_GINTSTS);
        pci_irq_assert(PCI_DEVICE(d));
    } else {
        qatomic_and(&d->regs[NV_PAPU_ISTS], ~NV_PAPU_ISTS_GINTSTS);
        pci_irq_deassert(PCI_DEVICE(d));
    }
}

static uint64_t mcpx_apu_read(void *opaque, hwaddr addr, unsigned int size)
{
    MCPXAPUState *d = opaque;

    uint64_t r = 0;
    switch (addr) {
    case NV_PAPU_XGSCNT:
        r = (uint64_t)d->ep_frame_div * NUM_SAMPLES_PER_FRAME;
        break;
    default:
        if (addr < 0x20000) {
            r = qatomic_read(&d->regs[addr]);
        }
        break;
    }

    trace_mcpx_apu_reg_read(addr, size, r);
    return r;
}

static void mcpx_apu_write(void *opaque, hwaddr addr, uint64_t val,
                           unsigned int size)
{
    MCPXAPUState *d = opaque;

    trace_mcpx_apu_reg_write(addr, size, val);

    switch (addr) {
    case NV_PAPU_ISTS:
        /* the bits of the interrupts to clear are written */
        qatomic_and(&d->regs[NV_PAPU_ISTS], ~val);
        update_irq(d);
        qemu_cond_broadcast(&d->cond);
        break;
    case NV_PAPU_IEN:
        qatomic_set(&d->regs[addr], val);
        update_irq(d);
        break;
    case NV_PAPU_FECTL:
        /*
         * BQL then d->lock, as gp_write: methods that waited while the FE
         * was held run now, before the guest's next instruction, and a walk
         * stopped at an idle voice goes on: the frame thread wakes, and a
         * deterministic tick comes early rather than a period later (one
         * period per idle voice slowed the APU's clock).
         */
        qemu_mutex_lock(&d->lock);
        qatomic_set(&d->regs[addr], val);
        d->vp.walk.trapped_since_ns = 0;
        mcpx_apu_vp_fe_resume(d);
        if (d->det.enabled && mcpx_apu_vp_fe_runs(d) &&
            mcpx_apu_vp_frame_mid(d)) {
            timer_mod_anticipate_ns(d->det.timer,
                                    qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                                        APU_DET_RETRY_NS);
        }
        qemu_mutex_unlock(&d->lock);
        qemu_cond_broadcast(&d->cond);
        break;
    case NV_PAPU_TVL2D:
    case NV_PAPU_CVL2D:
    case NV_PAPU_NVL2D:
    case NV_PAPU_TVL3D:
    case NV_PAPU_CVL3D:
    case NV_PAPU_NVL3D:
    case NV_PAPU_TVLMP:
    case NV_PAPU_CVLMP:
    case NV_PAPU_NVLMP:
        /* The walk reads and moves them under d->lock (mcpx_apu_vp_walk) */
        qemu_mutex_lock(&d->lock);
        qatomic_set(&d->regs[addr], val);
        qemu_mutex_unlock(&d->lock);
        break;
    case NV_PAPU_SECTL:
        qatomic_set(&d->regs[addr], val);
        qemu_cond_broadcast(&d->cond);
        break;
    case NV_PAPU_FEMEMDATA:
        /* 'magic write'
         * This value is expected to be written to FEMEMADDR on completion of
         * something to do with notifies. Just do it now :/
         *
         * Atomically load FEMEMADDR: the APU frame thread / VP processing
         * can also write this register via fe_method, so a non-atomic load
         * could tear on weakly-ordered hosts.
         */
        stl_le_phys(&address_space_memory,
                    qatomic_read(&d->regs[NV_PAPU_FEMEMADDR]), val);
        qatomic_set(&d->regs[addr], val);
        break;
    default:
        if (addr < 0x20000) {
            qatomic_set(&d->regs[addr], val);
        }
        break;
    }
}

static const MemoryRegionOps mcpx_apu_mmio_ops = {
    .read = mcpx_apu_read,
    .write = mcpx_apu_write,
};

static void throttle_update_debug(MCPXAPUState *d, int64_t now_us)
{
    if (d->throttle.deviation.last_us > 0) {
        int64_t dev = (now_us - d->throttle.deviation.last_us) - EP_FRAME_US;
        if (d->throttle.deviation.count == 0) {
            d->throttle.deviation.min_us = d->throttle.deviation.max_us = dev;
        } else {
            d->throttle.deviation.min_us = MIN(dev, d->throttle.deviation.min_us);
            d->throttle.deviation.max_us = MAX(dev, d->throttle.deviation.max_us);
        }
        d->throttle.deviation.sum_us += dev;
        d->throttle.deviation.count++;
    }
    d->throttle.deviation.last_us = now_us;
}

static void throttle_publish_debug(MCPXAPUState *d)
{
    int pacing_sum = d->throttle.pacing.backoff + d->throttle.pacing.ok +
                     d->throttle.pacing.speedup;
    if (d->throttle.deviation.count == 0 || pacing_sum == 0) {
        return;
    }
    g_dbg.throttle.pacing.backoff = (float)d->throttle.pacing.backoff / pacing_sum;
    g_dbg.throttle.pacing.ok = (float)d->throttle.pacing.ok / pacing_sum;
    g_dbg.throttle.pacing.speedup = (float)d->throttle.pacing.speedup / pacing_sum;
    g_dbg.throttle.deviation.min_us = d->throttle.deviation.min_us;
    g_dbg.throttle.deviation.avg_us = d->throttle.deviation.sum_us / d->throttle.deviation.count;
    g_dbg.throttle.deviation.max_us = d->throttle.deviation.max_us;
    if (d->throttle.queued_bytes_count > 0) {
        g_dbg.throttle.latency.min_ms = d->throttle.queued_bytes_min / (float)MONITOR_BYTES_PER_MS;
        g_dbg.throttle.latency.avg_ms = d->throttle.queued_bytes_sum /
            (d->throttle.queued_bytes_count * (float)MONITOR_BYTES_PER_MS);
        g_dbg.throttle.latency.max_ms = d->throttle.queued_bytes_max / (float)MONITOR_BYTES_PER_MS;
        g_dbg.throttle.latency.low_ms = d->monitor.queued_bytes_low / (float)MONITOR_BYTES_PER_MS;
        g_dbg.throttle.latency.high_ms = d->monitor.queued_bytes_high / (float)MONITOR_BYTES_PER_MS;
    }
    d->throttle.pacing.backoff = d->throttle.pacing.ok = d->throttle.pacing.speedup = 0;
    d->throttle.deviation.min_us = d->throttle.deviation.max_us = d->throttle.deviation.sum_us = 0;
    d->throttle.deviation.count = 0;
    d->throttle.queued_bytes_min = d->throttle.queued_bytes_max = 0;
    d->throttle.queued_bytes_sum = 0;
    d->throttle.queued_bytes_count = 0;
}

static void throttle_record_queue(MCPXAPUState *d, int queued_bytes)
{
    if (d->throttle.queued_bytes_count == 0) {
        d->throttle.queued_bytes_min = d->throttle.queued_bytes_max = queued_bytes;
    } else {
        d->throttle.queued_bytes_min = MIN(queued_bytes, d->throttle.queued_bytes_min);
        d->throttle.queued_bytes_max = MAX(queued_bytes, d->throttle.queued_bytes_max);
    }
    d->throttle.queued_bytes_sum += queued_bytes;
    d->throttle.queued_bytes_count++;
    if (queued_bytes >= d->monitor.queued_bytes_high) {
        d->throttle.pacing.backoff++;
    } else if (queued_bytes <= d->monitor.queued_bytes_low) {
        d->throttle.pacing.speedup++;
    } else {
        d->throttle.pacing.ok++;
    }
}

static void throttle(MCPXAPUState *d)
{
    if (d->ep_frame_div % 8) {
        return;
    }

    int64_t start_us = qemu_clock_get_us(QEMU_CLOCK_REALTIME);
    throttle_update_debug(d, start_us);
    int queued_bytes = -1;

    if (d->monitor.stream) {
        queued_bytes = SDL_GetAudioStreamQueued(d->monitor.stream);
        if (queued_bytes >= 0) {
            throttle_record_queue(d, queued_bytes);
        }
        while (!qatomic_read(&d->pause_requested) &&
               queued_bytes >= d->monitor.queued_bytes_high) {
            qemu_cond_timedwait(&d->cond, &d->lock, EP_FRAME_US / 1000);
            if (qatomic_read(&d->pause_requested)) {
                break;
            }
            queued_bytes = SDL_GetAudioStreamQueued(d->monitor.stream);
        }
    }

    if (queued_bytes < 0 || queued_bytes > d->monitor.queued_bytes_low) {
        int64_t now_us = qemu_clock_get_us(QEMU_CLOCK_REALTIME);
        if (d->next_frame_time_us == 0 ||
            now_us - d->next_frame_time_us > EP_FRAME_US) {
            d->next_frame_time_us = now_us;
        }
        while (!qatomic_read(&d->pause_requested)) {
            now_us = qemu_clock_get_us(QEMU_CLOCK_REALTIME);
            int64_t remaining_ms = (d->next_frame_time_us - now_us) / 1000;
            if (remaining_ms > 0) {
                qemu_cond_timedwait(&d->cond, &d->lock, remaining_ms);
            } else {
                break;
            }
        }
        d->next_frame_time_us += EP_FRAME_US;

        /* Avoid drift toward watermark */
        if (queued_bytes >= 0) {
            int mid = (d->monitor.queued_bytes_low +
                       d->monitor.queued_bytes_high) / 2;
            d->next_frame_time_us += (queued_bytes > mid) - (queued_bytes < mid);
        }
    }
}

/*
 * Run a frame, or what is left of one: true once it is done. False while
 * its voice-list walk is stopped at an idle voice (the FE trapped or held:
 * frames are gated until the guest lets it run) or, in deterministic mode,
 * while a walked frame's voice is locked by the guest; the next call goes on
 * from there.
 */
static bool se_frame(MCPXAPUState *d)
{
    bool fresh = !mcpx_apu_vp_frame_mid(d);

    if (fresh) {
        mcpx_apu_update_dsp_preference(d);
        mcpx_debug_begin_frame();
        g_dbg.gp_realtime = d->gp.realtime;
        g_dbg.ep_realtime = d->ep.realtime;
    }

    /* XEMU_APU_PROF=1: per-second APU-thread utilization to
     * stderr (same numbers as the debug UI). Handy for A/B of
     * the DSP engines without attaching the UI. */
    static int apu_prof = -1;
    if (apu_prof < 0) {
        const char *v = getenv("XEMU_APU_PROF");
        apu_prof = (v && v[0] && v[0] != '0') ? 1 : 0;
    }
    /*
     * Deterministic mode runs frames in bursts on the vCPU thread, where
     * the utilization means nothing: skip its clock reads unless
     * XEMU_APU_PROF asks for it.
     */
    bool timed = !d->det.enabled || apu_prof;
    int64_t start_us = 0;
    if (timed) {
        start_us = qemu_clock_get_us(QEMU_CLOCK_REALTIME);
    }
    int64_t elapsed_us = start_us - d->frame_count_time_us;
    if (fresh && timed && elapsed_us >= 1000000) {
        /* A rudimentary calculation to determine approximately how taxed the APU
         * thread is, by measuring how much time we spend building frames.
         * =1: thread is not sleeping and likely falling behind realtime
         * <1: thread is able to complete work on time
         */
        g_dbg.utilization = (double)d->frame_work_acc_us / (double)elapsed_us;
        g_dbg.frames_processed = (int)(d->frame_count * 1000000.0 / elapsed_us + 0.5);
        throttle_publish_debug(d);

        if (apu_prof) {
            fprintf(stderr, "apu: utilization %5.1f%% (%d frames/s)\n",
                    g_dbg.utilization * 100.0, g_dbg.frames_processed);
        }

        d->frame_count_time_us = start_us;
        d->frame_count = 0;
        d->frame_work_acc_us = 0;
    }
    if (fresh) {
        d->frame_count++;
    }

    bool done = mcpx_apu_vp_walk(d) &&
                !(d->det.enabled && mcpx_apu_vp_dispatch_would_block(d));
    if (done) {
        /* Buffer for all mixbins for this frame */
        float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME] = { 0 };

        mcpx_apu_vp_frame(d, mixbins);
        mcpx_apu_dsp_frame(d, mixbins);
        mcpx_apu_monitor_frame(d);

        d->ep_frame_div++;
    }
    if (timed) {
        d->frame_work_acc_us += qemu_clock_get_us(QEMU_CLOCK_REALTIME) -
                                start_us;
    }

    if (done) {
        mcpx_debug_end_frame();
    }
    return done;
}

/* Frames stop while the guest has the APU off, trapped or halted. */
static bool apu_frames_gated(MCPXAPUState *d)
{
    int xcntmode = GET_MASK(qatomic_read(&d->regs[NV_PAPU_SECTL]),
                            NV_PAPU_SECTL_XCNTMODE);
    uint32_t fectl = qatomic_read(&d->regs[NV_PAPU_FECTL]);
    return xcntmode == NV_PAPU_SECTL_XCNTMODE_OFF ||
           (fectl & NV_PAPU_FECTL_FEMETHMODE_TRAPPED) ||
           (fectl & NV_PAPU_FECTL_FEMETHMODE_HALTED);
}

/*
 * Deterministic mode (icount): the APU's work and interrupts must land at
 * fixed guest instruction counts, so frames run here, from a
 * QEMU_CLOCK_VIRTUAL timer, with the BQL held and the vCPU parked, instead
 * of on the frame thread paced by host time. One tick per EP period (8
 * frames, 256 samples at 48 kHz) on a fixed grid of virtual time, running
 * the period's frames back to back as the frame thread does. If a frame
 * would wait on a voice the guest has locked, the tick retries shortly
 * (in virtual time) so the guest can unlock it.
 */

static int64_t apu_det_next(int64_t now)
{
    uint64_t k = muldiv64(now, APU_DET_PERIOD_NS_DEN,
                          APU_DET_PERIOD_NS_NUM) + 1;
    return DIV_ROUND_UP(k * APU_DET_PERIOD_NS_NUM, APU_DET_PERIOD_NS_DEN);
}

static void mcpx_apu_det_tick(void *opaque)
{
    XEMU_HOSTPROF_SCOPE(xemu_hostprof_apu_end);
    MCPXAPUState *d = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    int64_t next = apu_det_next(now);

    assert(bql_locked());
    /*
     * TCG leaves the guest's x87 rounding mode in the host FPCR and
     * re-programs it lazily, so mix and resample with the default FP
     * rounding the frame thread has, and give TCG its FPCR back.
     */
    XboxHostFp guest_fp;
    xbox_host_fp_enter(&guest_fp);

    qemu_mutex_lock(&d->lock);
    d->det.in_burst = true;
    while (d->det.in_burst) {
        bool gated = apu_frames_gated(d);
        if (gated && mcpx_apu_vp_trap_overdue_det(d, now)) {
            d->set_irq = true;
        }
        if (qatomic_xchg(&d->set_irq, false)) {
            update_irq(d);
        }
        if (gated) {
            d->det.in_burst = false;
            break;
        }
        if (!mcpx_apu_vp_frame_mid(d) && mcpx_apu_vp_frame_would_block(d)) {
            next = now + APU_DET_RETRY_NS;
            break;
        }
        if (!se_frame(d)) {
            if (apu_frames_gated(d)) {
                continue; /* stopped at an idle voice: its trap ends the burst */
            }
            next = now + APU_DET_RETRY_NS; /* a queued voice is locked */
            break;
        }
        if (d->ep_frame_div % 8 == 0) {
            d->det.in_burst = false;
        }
    }
    if (qatomic_xchg(&d->set_irq, false)) {
        update_irq(d);
    }
    qemu_mutex_unlock(&d->lock);
    xbox_host_fp_leave(&guest_fp);

    timer_mod_ns(d->det.timer, next);
}

static void *mcpx_apu_frame_thread(void *arg)
{
    MCPXAPUState *d = MCPX_APU_DEVICE(arg);

    /*
     * This thread enters RCU read-side critical sections indirectly:
     * scatter_gather_rw() marks guest RAM dirty after its memcpy, the
     * VP's ram_st* helpers do the same, and the address_space_*
     * fallbacks take the RCU lock too. Register so those readers are
     * visible to synchronize_rcu() instead of being invisible to it.
     */
    rcu_register_thread();

#if defined(__APPLE__)
    /*
     * The vCPU waits on this thread: a VP method write blocks on d->lock,
     * which the thread holds across each frame, and the interrupt it raises
     * goes through the BQL. At the default class, under host load, it ran at
     * a third of the vCPU's priority and partly on efficiency cores, so the
     * vCPU waited for it to be scheduled again.
     */
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#elif defined(_WIN32)
    {
        const char *e = getenv("XEMU_VCPU_QOS"); /* with the vCPU */
        if (!(e && e[0] == '0')) {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
        }
    }
#endif

    /* throttle() paced the frame that comes next (it may wait a pass) */
    bool paced = false;

    qemu_mutex_lock(&d->lock);
    while (!qatomic_read(&d->exiting)) {
        /* Deterministic mode: frames run in mcpx_apu_det_tick. */
        if (qatomic_read(&d->pause_requested) || d->det.enabled) {
            d->is_idle = true;
            qemu_cond_signal(&d->idle_cond);
            qemu_cond_wait(&d->cond, &d->lock);
            d->is_idle = false;
            continue;
        }

        if (apu_frames_gated(d) &&
            mcpx_apu_vp_trap_overdue(d,
                                     qemu_clock_get_ns(QEMU_CLOCK_REALTIME))) {
            d->set_irq = true;
        }

        /*
         * Taken before update_irq: a set_irq raised while this thread
         * waits for the BQL (a VOICE_OFF notifier from vp_write) is not
         * lost to a clear after it.
         */
        if (qatomic_xchg(&d->set_irq, false)) {
            qemu_mutex_unlock(&d->lock);
            bql_lock();
            update_irq(d);
            bql_unlock();
            qemu_mutex_lock(&d->lock);
        }

        if (apu_frames_gated(d)) {
            qemu_cond_timedwait(&d->cond, &d->lock, 5);
            continue;
        }

        /* Pace whole frames: one stopped at an idle voice goes on at once */
        if (!mcpx_apu_vp_frame_mid(d) && !paced) {
            throttle(d);
            paced = true;
            /*
             * Its waits drop d->lock: start no frame into a pause, or into
             * an FE the guest has just trapped or halted.
             */
            if (qatomic_read(&d->pause_requested) || apu_frames_gated(d)) {
                continue;
            }
        }
        se_frame(d);
        paced = false;
    }
    qemu_mutex_unlock(&d->lock);

    rcu_unregister_thread();
    return NULL;
}

static void mcpx_apu_wait_for_idle(MCPXAPUState *d)
{
    /*
     * The frame thread's waits (throttle, voice_work_dispatch) read
     * pause_requested atomically; use qatomic_set here so the store is
     * visible without relying on a lock-release hazard.
     */
    qatomic_set(&d->pause_requested, true);
    qemu_cond_signal(&d->cond);
    while (!d->is_idle) {
        qemu_cond_wait(&d->idle_cond, &d->lock);
    }
}

static void mcpx_apu_resume(MCPXAPUState *d)
{
    /*
     * A lock held across the pause is timed afresh (voice_work_dispatch),
     * as is a trap (mcpx_apu_vp_trap_overdue)
     */
    memset(d->vp.lock_since_ns, 0, sizeof(d->vp.lock_since_ns));
    d->vp.walk.trapped_since_ns = 0;
    qatomic_set(&d->pause_requested, false);
    qemu_cond_signal(&d->cond);
}

static void mcpx_apu_reset_locked(MCPXAPUState *d)
{
    memset(d->regs, 0, sizeof(d->regs));

    mcpx_apu_vp_reset(d);

    // FIXME: Reset DSP state
    dsp_invalidate_opcache(d->gp.dsp);
    dsp_invalidate_opcache(d->ep.dsp);
    d->set_irq = false;
}

static void mcpx_apu_reset_hold(Object *obj, ResetType type)
{
    MCPXAPUState *d = MCPX_APU_DEVICE(obj);

    bql_unlock();
    qemu_mutex_lock(&d->lock);
    mcpx_apu_wait_for_idle(d);
    mcpx_apu_reset_locked(d);
    /*
     * Only resume the frame thread if the VM is running. Snapshot
     * load (both -loadvm at boot and the in-app path) resets the
     * machine while stopped and then restores device state; an
     * unconditional resume here let the frame thread observe
     * SECTL/GPRST as vmstate wrote them and execute the DSP on a
     * half-restored core (assert in read_memory_p: PC outside
     * PRAM). When stopped, the RUNNING vm-state transition performs
     * dsp_sync_from_vm and then resumes.
     */
    if (runstate_is_running()) {
        mcpx_apu_resume(d);
    }
    qemu_mutex_unlock(&d->lock);
    bql_lock();
}

// Note: This is handled as a VM state change and not as a `pre_save` callback
// because we want to quiesce the APU before any VM state is saved/restored to
// avoid corruption.
static void mcpx_apu_vm_state_change(void *opaque, bool running, RunState state)
{
    MCPXAPUState *d = opaque;

    if (!running) {
        bql_unlock();
        qemu_mutex_lock(&d->lock);
        mcpx_apu_wait_for_idle(d);
        if (d->gp.dsp) {
            dsp_sync_to_vm(d->gp.dsp);
        }
        if (d->ep.dsp) {
            dsp_sync_to_vm(d->ep.dsp);
        }
        qemu_mutex_unlock(&d->lock);
        bql_lock();
    } else {
        qemu_mutex_lock(&d->lock);
        /*
         * Deterministic mode: only a load hands the DSPs new state. The JIT
         * engine's round trip is not an identity (it re-widens M/N, wakes
         * the core and flushes its cache), so a plain pause skips it.
         */
        bool sync = !d->det.enabled || d->det.loaded;
        if (sync && d->gp.dsp) {
            dsp_sync_from_vm(d->gp.dsp);
        }
        if (sync && d->ep.dsp) {
            dsp_sync_from_vm(d->ep.dsp);
        }
        d->det.loaded = false;
        mcpx_apu_resume(d);
        qemu_mutex_unlock(&d->lock);
        if (d->det.enabled &&
            (d->det.rearm || !timer_pending(d->det.timer))) {
            /*
             * A load may have moved the virtual clock: restart on the grid.
             * A plain pause leaves the schedule alone (the clock stood
             * still), so where a run is paused cannot change its result.
             */
            d->det.rearm = false;
            d->det.in_burst = false;
            timer_mod_ns(d->det.timer,
                         apu_det_next(qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL)));
        }
    }
}

static int mcpx_apu_pre_load(void *opaque)
{
    MCPXAPUState *d = opaque;
    qemu_mutex_lock(&d->lock);
    mcpx_apu_reset_locked(d);
    /* The stop before the load saved the old session's WAIT/STOP state */
    if (d->gp.dsp) {
        d->gp.dsp->save_power_state = 0;
    }
    if (d->ep.dsp) {
        d->ep.dsp->save_power_state = 0;
    }
    if (d->det.enabled) {
        /*
         * Not in the savestate: XGSCNT and the EP phase, and the DSP
         * JIT throttle history of both cores. Start from where a fresh
         * process does.
         */
        d->ep_frame_div = 0;
        dsp_reset_jit_throttle(d->gp.dsp);
        dsp_reset_jit_throttle(d->ep.dsp);
        d->det.rearm = true;
        d->det.loaded = true;
    }
    qemu_mutex_unlock(&d->lock);
    return 0;
}

/*
 * The IRQ line follows ISTS at the next frame-thread pass or tick: a
 * normal-mode save leaves set_irq out, and one made between a trap and that
 * pass would load with the trap's FETINTSTS never raised. A save from a
 * build that derived FETINTSTS from FECTL can hold the FE trapped with the
 * status already acked (no walk of ours stopped there): it is raised again,
 * so the guest's handler gets the trap from FEDECMETH/FEDECPARAM. A
 * normal-mode save cut inside the handler, between its ack and its un-trap,
 * looks the same and loads into a second pass over that trap (DirectSound
 * passes over a voice it has already taken off its list).
 */
static int mcpx_apu_post_load(void *opaque, int version_id)
{
    MCPXAPUState *d = opaque;

    if ((qatomic_read(&d->regs[NV_PAPU_FECTL]) & NV_PAPU_FECTL_FEMETHMODE) ==
            NV_PAPU_FECTL_FEMETHMODE_TRAPPED &&
        !mcpx_apu_vp_frame_mid(d) &&
        !(qatomic_read(&d->regs[NV_PAPU_ISTS]) & NV_PAPU_ISTS_FETINTSTS)) {
        qatomic_or(&d->regs[NV_PAPU_ISTS], NV_PAPU_ISTS_FETINTSTS);
    }
    d->set_irq = true;
    return 0;
}

static void mcpx_apu_realize(PCIDevice *dev, Error **errp)
{
    MCPXAPUState *d = MCPX_APU_DEVICE(dev);

    dev->config[PCI_INTERRUPT_PIN] = 0x01;

    memory_region_init_io(&d->mmio, OBJECT(dev), &mcpx_apu_mmio_ops, d,
                          "mcpx-apu-mmio", 0x80000);

    memory_region_init_io(&d->vp.mmio, OBJECT(dev), &vp_ops, d,
                          "mcpx-apu-vp", 0x10000);
    memory_region_add_subregion(&d->mmio, 0x20000, &d->vp.mmio);
    /*
     * BQL-independent by audit (third region after PFB/USER;
     * XEMU_MMIO_PROF measured ~940k ops/70 s here): vp_read reads only
     * the FE FIFO's count, atomically; vp_write runs entirely under
     * d->lock, and IRQ raising is already deferred — fe_method only sets
     * d->set_irq under d->lock, and the APU thread takes the BQL itself
     * before update_irq (se_frame). The main/gp/ep regions keep the BQL
     * (direct update_irq calls).
     */
    memory_region_enable_lockless_io(&d->vp.mmio);

    memory_region_init_io(&d->gp.mmio, OBJECT(dev), &gp_ops, d,
                          "mcpx-apu-gp", 0x10000);
    memory_region_add_subregion(&d->mmio, 0x30000, &d->gp.mmio);

    memory_region_init_io(&d->ep.mmio, OBJECT(dev), &ep_ops, d,
                          "mcpx-apu-ep", 0x10000);
    memory_region_add_subregion(&d->mmio, 0x50000, &d->ep.mmio);

    pci_register_bar(dev, 0, PCI_BASE_ADDRESS_SPACE_MEMORY, &d->mmio);

    d->set_irq = false;
    d->exiting = false;
    d->is_idle = false;
    d->det.enabled = icount_enabled();
    if (d->det.enabled) {
        d->det.timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, mcpx_apu_det_tick, d);
        d->det.rearm = true;
        d->det.loaded = true;
    }
    qatomic_set(&d->pause_requested, true);
    qemu_mutex_init(&d->lock);
    qemu_mutex_lock(&d->lock);
    qemu_cond_init(&d->cond);
    qemu_cond_init(&d->idle_cond);

    mcpx_apu_vp_init(d);
    mcpx_apu_dsp_init(d);

    Error *local_err = NULL;
    mcpx_apu_monitor_init(d, &local_err);
    if (local_err) {
        warn_reportf_err(local_err, "mcpx_apu_monitor_init failed: ");
    }

    qemu_add_vm_change_state_handler(mcpx_apu_vm_state_change, d);
    qemu_thread_create(&d->apu_thread, "mcpx.apu_thread", mcpx_apu_frame_thread,
                       d, QEMU_THREAD_JOINABLE);
    mcpx_apu_wait_for_idle(d);
    qemu_mutex_unlock(&d->lock);
}

static void mcpx_apu_exitfn(PCIDevice *dev)
{
    MCPXAPUState *d = MCPX_APU_DEVICE(dev);

    bql_unlock();
    qemu_mutex_lock(&d->lock);
    mcpx_apu_wait_for_idle(d);
    qatomic_set(&d->exiting, true);
    qemu_cond_signal(&d->cond);
    qemu_mutex_unlock(&d->lock);
    bql_lock();

    qemu_thread_join(&d->apu_thread);
    if (d->det.timer) {
        timer_free(d->det.timer);
        d->det.timer = NULL;
    }
    mcpx_apu_vp_finalize(d);
    mcpx_apu_monitor_finalize(d);
}

static bool vp_dsp_dma_read_count_needed(void *opaque)
{
    DSPDMAState *s = opaque;
    return s->dma_read_count != 0;
}

static const VMStateDescription vmstate_vp_dsp_dma_read_count = {
    .name = "mcpx-apu/dsp-state/dma/dma_read_count",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = vp_dsp_dma_read_count_needed,
    .fields = (VMStateField[]) {
        VMSTATE_UINT32(dma_read_count, DSPDMAState),
        VMSTATE_END_OF_LIST()
    }
};

const VMStateDescription vmstate_vp_dsp_dma_state = {
    .name = "mcpx-apu/dsp-state/dma",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields      = (VMStateField[]) {
        VMSTATE_UINT32(configuration, DSPDMAState),
        VMSTATE_UINT32(control, DSPDMAState),
        VMSTATE_UINT32(start_block, DSPDMAState),
        VMSTATE_UINT32(next_block, DSPDMAState),
        VMSTATE_BOOL(error, DSPDMAState),
        VMSTATE_BOOL(eol, DSPDMAState),
        VMSTATE_END_OF_LIST()
    },
    .subsections = (const VMStateDescription * const []) {
        &vmstate_vp_dsp_dma_read_count,
        NULL
    }
};

const VMStateDescription vmstate_vp_dsp_core_state = {
    .name = "mcpx-apu/dsp-state/core",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields      = (VMStateField[]) {
        VMSTATE_UINT16(instr_cycle, DspCoreState),
        VMSTATE_UINT32(pc, DspCoreState),
        VMSTATE_UINT32_ARRAY(registers, DspCoreState, DSP_REG_MAX),
        VMSTATE_UINT32_2DARRAY(stack, DspCoreState, 2, 16),
        VMSTATE_UINT32_ARRAY(xram, DspCoreState, DSP_XRAM_SIZE),
        VMSTATE_UINT32_ARRAY(yram, DspCoreState, DSP_YRAM_SIZE),
        VMSTATE_UINT32_ARRAY(pram, DspCoreState, DSP_PRAM_SIZE),
        VMSTATE_UINT32_ARRAY(mixbuffer, DspCoreState, DSP_MIXBUFFER_SIZE),
        VMSTATE_UINT32_ARRAY(periph, DspCoreState, DSP_PERIPH_SIZE),
        VMSTATE_UINT32(loop_rep, DspCoreState),
        VMSTATE_UINT32(pc_on_rep, DspCoreState),
        VMSTATE_UINT16(interrupt_state, DspCoreState),
        VMSTATE_UINT16(interrupt_instr_fetch, DspCoreState),
        VMSTATE_UINT16(interrupt_save_pc, DspCoreState),
        VMSTATE_UINT16(interrupt_counter, DspCoreState),
        VMSTATE_UINT16(interrupt_ipl_to_raise, DspCoreState),
        VMSTATE_UINT16(interrupt_pipeline_count, DspCoreState),
        VMSTATE_INT16_ARRAY(interrupt_ipl, DspCoreState, 12),
        VMSTATE_UINT16_ARRAY(interrupt_is_pending, DspCoreState, 12),
        VMSTATE_UNUSED(4),   /* was num_inst */
        VMSTATE_UINT32(cur_inst_len, DspCoreState),
        VMSTATE_UINT32(cur_inst, DspCoreState),
        VMSTATE_UNUSED(273), /* was: unused(1) + disasm_memory_ptr(4) +
                              * exception_debugging(1) + disasm_prev_inst_pc(4) +
                              * disasm_is_looping(1) + disasm_cur_inst(4) +
                              * disasm_cur_inst_len(2) +
                              * disasm_registers_save(256) */
        VMSTATE_END_OF_LIST()
    }
};

const VMStateDescription vmstate_vp_dsp_state = {
    .name = "mcpx-apu/dsp-state",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (VMStateField[]) {
        VMSTATE_STRUCT(core, DSPState, 1, vmstate_vp_dsp_core_state, DspCoreState),
        VMSTATE_STRUCT(dma, DSPState, 1, vmstate_vp_dsp_dma_state, DSPDMAState),
        VMSTATE_INT32(save_cycles, DSPState),
        VMSTATE_UINT32(interrupts, DSPState),
        VMSTATE_END_OF_LIST()
    }
};


const VMStateDescription vmstate_vp_ssl_data = {
    .name = "mcpx_apu_voice_data",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (VMStateField[]) {
        VMSTATE_UINT32_ARRAY(base, MCPXAPUVPSSLData, MCPX_HW_SSLS_PER_VOICE),
        VMSTATE_UINT8_ARRAY(count, MCPXAPUVPSSLData, MCPX_HW_SSLS_PER_VOICE),
        VMSTATE_INT32(ssl_index, MCPXAPUVPSSLData),
        VMSTATE_INT32(ssl_seg, MCPXAPUVPSSLData),
        VMSTATE_END_OF_LIST()
    }
};

/*
 * Deterministic mode (icount): what the APU carries across a frame besides
 * its registers and guest RAM. Without it a load starts these afresh
 * (mcpx_apu_pre_load), and a run continued past a savevm differs from one
 * loaded from it. Only icount saves carry it, so normal-mode savestates
 * keep their format; a load without it still starts afresh.
 */
static bool mcpx_apu_history_needed(void *opaque)
{
    return icount_enabled();
}

static int mcpx_apu_history_pre_save(void *opaque)
{
    MCPXAPUState *d = opaque;
    DSPState *dsps[2] = { d->gp.dsp, d->ep.dsp };

    mcpx_apu_vp_history_pre_save(d);
    for (int i = 0; i < 2; i++) {
        /* The DSPs synced to dsp->core when the VM stopped. */
        d->det.dsp_cycles[i] = dsps[i]->core.cycle_count;
        d->det.dsp_idle[i] = dsps[i]->core.halt_requested;
    }
    /*
     * Between a load and the next start the timer may still hold the old
     * session's deadline; the start puts it on the grid instead (rearm),
     * so a save made then must too, or its restore differs from the load.
     */
    d->det.deadline = d->det.timer && !d->det.rearm &&
                      timer_pending(d->det.timer) ?
                      timer_expire_time_ns(d->det.timer) : -1;
    return 0;
}

static int mcpx_apu_history_post_load(void *opaque, int version_id)
{
    MCPXAPUState *d = opaque;
    DSPState *dsps[2] = { d->gp.dsp, d->ep.dsp };

    mcpx_apu_vp_history_post_load(d);
    for (int i = 0; i < 2; i++) {
        dsps[i]->core.cycle_count = d->det.dsp_cycles[i];
        dsps[i]->core.halt_requested = d->det.dsp_idle[i];
    }
    if (d->det.enabled && d->det.deadline >= 0) {
        /* Continue on the saved schedule, mid-burst or retrying alike. */
        timer_mod_ns(d->det.timer, d->det.deadline);
        d->det.rearm = false;
    }
    return 0;
}

static const VMStateDescription vmstate_mcpx_apu_history = {
    .name = "mcpx-apu/history",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = mcpx_apu_history_needed,
    .pre_save = mcpx_apu_history_pre_save,
    .post_load = mcpx_apu_history_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT_ARRAY(vp.filters, MCPXAPUState, MCPX_HW_MAX_VOICES, 1,
                             vmstate_vp_voice_history, MCPXAPUVoiceFilter),
        VMSTATE_INT32(vp.hrtf.current_entry, MCPXAPUState),
        VMSTATE_BUFFER_UNSAFE(vp.hrtf.entries, MCPXAPUState, 0,
                              sizeof(((MCPXAPUVPState *)0)->hrtf.entries)),
        VMSTATE_INT32(ep_frame_div, MCPXAPUState),
        VMSTATE_BOOL(set_irq, MCPXAPUState),
        VMSTATE_BOOL(det.in_burst, MCPXAPUState),
        VMSTATE_INT64(det.deadline, MCPXAPUState),
        VMSTATE_UINT32_ARRAY(det.dsp_cycles, MCPXAPUState, 2),
        VMSTATE_BOOL_ARRAY(det.dsp_idle, MCPXAPUState, 2),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_mcpx_apu = {
    .name = "mcpx-apu",
    .version_id = 1,
    .minimum_version_id = 1,
    .pre_load = mcpx_apu_pre_load,
    .post_load = mcpx_apu_post_load,
    .fields = (VMStateField[]) {
        VMSTATE_PCI_DEVICE(parent_obj, MCPXAPUState),
        VMSTATE_STRUCT_POINTER(gp.dsp, MCPXAPUState, vmstate_vp_dsp_state,
                               DSPState),
        VMSTATE_UINT32_ARRAY(gp.regs, MCPXAPUState, 0x10000),
        VMSTATE_STRUCT_POINTER(ep.dsp, MCPXAPUState, vmstate_vp_dsp_state,
                               DSPState),
        VMSTATE_UINT32_ARRAY(ep.regs, MCPXAPUState, 0x10000),
        VMSTATE_UINT32_ARRAY(regs, MCPXAPUState, 0x20000),
        VMSTATE_UINT32(vp.inbuf_sge_handle, MCPXAPUState),
        VMSTATE_UINT32(vp.outbuf_sge_handle, MCPXAPUState),
        VMSTATE_STRUCT_ARRAY(vp.ssl, MCPXAPUState, MCPX_HW_MAX_VOICES, 1,
                             vmstate_vp_ssl_data, MCPXAPUVPSSLData),
        VMSTATE_INT32(vp.ssl_base_page, MCPXAPUState),
        VMSTATE_UINT8_ARRAY(vp.hrtf_submix, MCPXAPUState, 4),
        VMSTATE_UINT8(vp.hrtf_headroom, MCPXAPUState),
        VMSTATE_UINT8_ARRAY(vp.submix_headroom, MCPXAPUState, NUM_MIXBINS),
        VMSTATE_UINT64_ARRAY(vp.voice_locked, MCPXAPUState, 4),
        VMSTATE_END_OF_LIST()
    },
    .subsections = (const VMStateDescription * const []) {
        &vmstate_mcpx_apu_history,
        &vmstate_vp_fe_fifo,
        &vmstate_vp_walk,
        NULL
    },
};

static void mcpx_apu_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);

    k->vendor_id = PCI_VENDOR_ID_NVIDIA;
    k->device_id = PCI_DEVICE_ID_NVIDIA_MCPX_APU;
    k->revision = 177;
    k->class_id = PCI_CLASS_MULTIMEDIA_AUDIO;
    k->realize = mcpx_apu_realize;
    k->exit = mcpx_apu_exitfn;

    rc->phases.hold = mcpx_apu_reset_hold;

    dc->desc = "MCPX Audio Processing Unit";
    dc->vmsd = &vmstate_mcpx_apu;
}

static const TypeInfo mcpx_apu_info = {
    .name = "mcpx-apu",
    .parent = TYPE_PCI_DEVICE,
    .instance_size = sizeof(MCPXAPUState),
    .class_init = mcpx_apu_class_init,
    .interfaces =
        (InterfaceInfo[]){
            { INTERFACE_CONVENTIONAL_PCI_DEVICE },
            {},
        },
};

static void mcpx_apu_register(void)
{
    type_register_static(&mcpx_apu_info);
}
type_init(mcpx_apu_register);

void mcpx_apu_init(PCIBus *bus, int devfn, MemoryRegion *ram)
{
    PCIDevice *dev = pci_create_simple(bus, devfn, "mcpx-apu");
    MCPXAPUState *d = MCPX_APU_DEVICE(dev);

    g_state = d;

    d->ram = ram;
    d->ram_ptr = memory_region_get_ram_ptr(d->ram);
    d->ram_size = memory_region_size(d->ram);
}
