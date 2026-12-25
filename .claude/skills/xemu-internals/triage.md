# Triage and diagnostics

V and J as in the other files here.

## Triage (one change per fresh launch)

| Symptom | First check | Discriminating experiment | Owner |
|---|---|---|---|
| Fix didn't take effect | Title `xemu \| v…` vs `git describe`; `pgrep -fl xemu` | Kill the stale process, relaunch | build |
| Finder ≠ terminal | `env \| grep -E 'MVK_CONFIG\|XEMU_'` in each; bundle plist | Export nothing, then one variable at a time | launch env |
| Small Morton magenta squares; stale or late textures | nsprof `tex_upload` active? `texbind_skip` high? | Rebuild with `content_check_skipped` forced false (per-bind checks) | V`texture.c` bind fast path |
| Large screen-aligned magenta rects | Effective prefill | Export `MVK_CONFIG_PREFILL_METAL_COMMAND_BUFFERS=0` | MVK config |
| Garbled geometry | Recent vertex change? `vtx_exact_skip` or `vtx_wait_skip` > 0? `XEMU_VTX_SPAN_REFUTE=1` violations? | Rebuild with `read_span_content_differs` returning true (finish and wait on every conflict) | V`vertex.c` |
| Depth artifacts after a render-target switch | Same switch every time? | Rebuild with `skip_readback` false (zeta readback on shape switch) | V`surface.c` zeta switch |
| Wrong pixels around a clear (a clear lost, or drawn over or under the wrong draws) | Does `XEMU_VK_CLEAR_IN_PASS=0` fix it? Is nsprof `clear_at_load` > 0 (both settings clear a pass-opening full-area clear at load)? | Yes: in-pass clear ordering or the driver's meta clear (MoltenVK `MVKCmdClearAttachments`, KosmicKrisp `vk_meta_clear_attachments`); still wrong with `clear_at_load` firing: rebuild with `pass_clear_request` forced 0 | V`draw.c` `pgraph_vk_clear_surface` |
| AGX `setVisibilityResultMode` crash | Prefill 0? `primer_index` present? | `XEMU_MAX_QUERIES=64`: gone at 64 = capacity; crashes either way = primer/first pass | V`reports.c`/`draw.c` |
| `vkWaitForFences timeout … (>5s)` abort | Which wait (`where`) | `sample xemu 5`; usually a MoltenVK deadlock | V`command.c` |
| One thread at ~100% CPU, QMP silent, SIGTERM ignored | `sample xemu 1`: that thread's top frame is a bare PC with no callee | Disassemble the PC: a `brk` is a trap re-executing on a SIGTRAP-blocked thread (builds before the unmask); the stderr line before it names the call | `util/qemu-thread-posix.c` |
| screendump or `quit` never returns (QMP was fine until then) | `sample xemu 1`: main thread in `promptToIgnorePersistentState` | A build without `xemu_os_ignore_persistent_state`: answer the alert, or run `XEMU_HEADLESS=null` | `ui/xemu-os-utils-macos.m` |
| A live xemu's `-qmp unix:` socket refuses connections or is missing | `lstat` the path; `lsof -a -U -p <pid>` lists the listener's own path | `ECONNREFUSED` with the file present: a client holds the monitor (one client at a time; macOS queues one more and refuses the rest), or another process re-bound the path. Missing: another process bound the same path and later exited (builds before the unix listener guard) | `util/qemu-sockets.c` |
| pbkit homebrew or nxdk test hangs after its first frame, or aborts with "Reserved pb command" | stderr's assert line; was PFIFO busy for >100 ms (`XEMU_PFIFO_HEARTBEAT=1`, nsprof `fence_wait`)? | `XEMU_PFIFO_RING_FREEZE=0` brings back the overrun; the xemu-test suite runs locally (README of xemu-test: `python -m xemutest --no-mcpx --sysram 128 <xemu> <private> <results>`, through a wrapper that marks, mutes and leases the xemu) | `nv2a/pfifo.c` |
| Frozen picture / black screen at level load | Just loaded a snapshot? (failed loads toast and resume) | `XEMU_PFIFO_HEARTBEAT=1` (see below) | `pfifo.c` |
| SIGSEGV/SIGILL after a JIT change | Fault address in a MAP_JIT region? | `dsp_jit.enabled=false`; then audit the W^X windows | J |
| SIGSEGV `flatview_read_continue` (OHCI) | Build contains `13afd5f244`? | Check the walking thread is RCU-registered | `physmem.c` |
| Startup hang, dock icon bounces | `XEMU_DSP_JIT_DIFF*` set? | Unset it; else `sample xemu 5` | DSP diff validator |
| Boot wedge with validators on | More than 2 refuters stacked? | Keep 2; `DIFF=10` | APU `d->lock` |
| Audio crackle | `XEMU_APU_PROF=1` ≈100% or well under 1500 frames/s? | Per run: `dsp_jit.enabled=false` (then also `use_dsp_jit=false`); `XEMU_DSP_JIT_DIFF=10` | APU/DSP |
| loadvm "Unknown section …usb-hub" | Pads bound at save time? CLI `-loadvm` fails unless `XEMU_LOADVM_ADD_PADS=1` | Monitor `loadvm` after boot, with `usb-hub` at `1.<xemu_input_hub_ports[i]>`, `{3,4,1,2}`, or `XEMU_LOADVM_ADD_PADS=1` | `ui/xemu-input.c`, `ui/xemu-input-bind.c` |
| fps dropped | nsprof `draws per_flip` within 15%? (if not, a different scene) | Diff `finish_*` (`finish_reports_submit`, `finish_vtx_dirty`), `vtx_exact_skip`, `vtx_wait_skip` and `fence_wait` | VK sync policy |

## Diagnostics

| Knob / output | Healthy | Bad |
|---|---|---|
| `XEMU_NV2A_NSPROF=1`: 5 s intervals (`=<ms>`, 100 or more, sets it), `N flips (X/s)` + per-counter `ev total per_flip max`; `flip_gap` max = the interval's longest frame; `shader_gen` splits into `glsl_gen`, `spv_load`, `spv_reflect`, `glslang`, `vk_module`, `pipeline_gen`'s driver share is `drv_pipeline`; `nsprof: slow draw|clear pipeline` lines name creations of 10 ms or more | `draws`/flip = scene ID (menu ~3, attract 350-390, heavy-f1 ~576 at the 60 fps cap and ~679 at 29 fps, heavy-w2 ~305 at the cap); `renderpass` a flip windowed ~6-7 on heavy-f1 and heavy-w2 (~10 with `XEMU_VK_CLEAR_IN_PASS=0`), menu ~2.5; `clears` ~4 on both heavies (`rpcause_clear` > 0 = clears ending passes again), `clear_at_load` 3 a flip on heavy-f1; `fence_wait` 1-3.5 ms; `finish_flip_stall` ≈1; `pipeline_gen` ≈0 warm; `flip_idle` ≈1000/fps at cap | Passes in the hundreds; `fence_wait` ≥8 ms with few draws (sync bug); `pipeline_gen` bursts = stutter; `flip_idle`→0 = below cap. Drop the first interval after loadvm |
| `XEMU_APU_PROF=1`: `apu: utilization N% (M frames/s)`, covers VP+DSP | 3-5% (heavy-f1, DSP JIT on), ~1500 frames/s | ≈100%, or frames/s well below 1500 |
| `XEMU_PFIFO_HEARTBEAT=1`: every ~2 s, `iters halt flush sync waiting_flip …` (a line only when the thread's loop runs) | `iters` advancing; under icount with null or Vulkan the pusher runs on the vCPU and the thread iterates only for other threads' requests (present and screendump syncs, downloads, report deliveries), so few or no lines is normal | `iters` frozen = PFIFO stuck (an inline run stuck shows in `sample` as the RR thread under `pfifo_icount_sync`, with the heartbeat quiet); `flush`/`sync` stuck at 1 = hung in fence/submit; `waiting_flip` stuck with `flip_idle` growing = vblank/present stuck |
| `XEMU_DSP_JIT_STATS=1` (exit, one block per core) | executed ≫ translated (heavy-f1 1200 frames: GP 44, EP ~86 translations; GP ~1.0M, EP ~0.4M dispatcher entries); exits mostly `return` and `pc other` (two-word mode-6 ops), chain sites passed ≫ exits | A big `cf_fallback` bucket = inline it next; EP `blocks_translated` in the thousands = block churn is back; `taken` / `not taken` / `loop rewind` exits in the millions = a chain site stopped routing; `auto-throttled on GP/EP core` = retranslations >1/16 of dispatcher entries (a chained run is one); ALU/CF counters are translate-time and process-wide (both cores); stats mode adds a store per exit and a counter per chain site |
| `XEMU_DSP_JIT_DIFF=N` (1 = every translation, N = sample), `_SYNC` | At quit, one `validator (… core, async\|sync) final:` line per core: `failures=0 pending=0`, enqueued = checked + skipped (live I/O, replay I/O) | `DIFF FAILURE in block pc_start=…`, then the counts and abort; `pending>0` at quit = a producer ran after the worker stopped |
| `XEMU_DSP_JIT_PIN_AUDIT=1` | No output | `pin audit FAIL: which= pc=` (no abort) |
| `XEMU_X87_REFUTE`, other refuters | `violations=0` with a large `checks=` | Any violation; never left on during an fps run. A clean x87 run covers TBs up to ~260 guest bytes only: its checks emit ~1 KB of host code per guest insn against the 64 KB a TB may hold (production TBs reach ~800), so a fault that needs a longer block needs a stress build |

Notes: `XEMU_INV_PROF`'s `(f)` line reads ~0 in normal mode (the `can_do_io` elision removes the recompiles it counts); only icount runs populate it. `info jit` "TLB full flushes" is always 0 on this guest; use (Δpartial+Δelided)/16. Host: `sample xemu 5 1 -file /tmp/s.txt`; `xcrun xctrace record --template 'Time Profiler' --attach xemu --time-limit 10s --output /tmp/x.trace`. Normal-mode idle shows up as halt, not spin (KiIdleLoop, 2026-10-16), so the vCPU's CPU% falls by the idle share (at the cap: heavy-f1 ~75%, the movie ~30%). One near 100% still doesn't prove CPU-bound (Azurik also busy-polls in its own threads); look at PFIFO starvation (cond_wait − `flip_idle`) instead.

## Analysis recipes
1. **Budget**: sum all nsprof counters against measured frame time; if short, instrument more before ranking causes.
2. **CPU- or GPU-bound**: remove a wait class structurally. If total wait and fps stay flat, it is GPU time; confirm with a second, structurally different attempt at the same draws/flip.
3. **Bisect**: list the full good-vs-bad delta (launch path!), reproduce the failure first, flip one variable per fresh launch, run the all-but-X control, and score frames with an automated oracle.
4. **Driver crash survives a structural fix**: read the pinned MoltenVK version's source; fix by construction.
5. **Pool cadence changes**: worst-case demand vs per-slot capacity; add a runtime guard with its own finish reason; prove it fires by shrinking the pool (`XEMU_MAX_QUERIES=64` shrinks the query pool only; the report pool has no knob).
