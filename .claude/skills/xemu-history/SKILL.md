---
name: xemu-history
description: Has this been tried? Settled dead ends, reverts, fenced/dark flags, GPU frame-cost campaign state and the open frontier. Load before proposing an optimization or retrying/reverting anything, for "why was X reverted", "why is this flag here", what to work on next, or GPU frame-cost work.
---

# xemu history: what's been tried, what's open

Past attempts are one table, `dead-ends.md` (47 KB, ~12k tokens): grep it
for the idea's nouns, symbols and flags, and read it whole only when
choosing what to work on next.

```sh
grep -n -i 'prewarm\|pipeline cache' .claude/skills/xemu-history/dead-ends.md
```

Its groups: Renderer / MoltenVK, Present / MetalFX, DSP / APU, TCG / x87 / CPU, PFIFO / threading, Build / CI / release / harness. Reopen a row only with a
fresh number, on today's binary, that beats its reason. A new row is one
line there, in the commit that settles it. The long record is
`docs/optimizations.md` (Failed/Settled) and `docs/roadmap.md`.

## GPU frame-cost campaign (2026-10-13)
- Anchor `azurik-heavy-f1` (replaced F8 on 2026-10-11): ~679 draws/flip, ~28.5 passes/flip, fence_wait ~3.9 ms/flip, `pipeline_gen`≈0, 28.9 fps on a loaded box. `azurik-heavy-w2` (2026-10-16, 9a8cb87de9): holds the 60 fps cap at ~305 draws/flip, 9 passes/flip, fence_wait ~18 µs/flip; xemu's GPU is busy 36% of wall, 72% of that MetalFX 2x interpolation (the old 323 draws, ~22 passes, 23.3 fps predate the vCPU QoS fix); cost not per-draw (`../fixtures/README.md`).
- The 2026-07-04 F5 run (`038f596332`, `9b625f1126`) killed every mechanism. A1 subrange merge: zero opportunity. A2 cross-block merge: 10.6% candidates at ~0 PFIFO cost per call, since prefill=0 encodes on MoltenVK's thread. B per-draw CPU: <1 ms/flip. C pass cuts: savings land in ~14 ms/flip of GPU slack (clears were the top cause, 5.0/flip; since 2026-10-23 clears stay in the open pass, `XEMU_VK_CLEAR_IN_PASS`: heavy-f1 9.8 → 6.2 passes a flip windowed, W2 9.1 → 6.1, pbkit text frames 1700 → 2).
- `da_multi_subrange` = 0 on heavy-f1 too, so A1 is closed (counter removed 2026-10-23, v0.16.1; restore it from `038f596332` to re-check. `vk_draw_call` above `draws` proves multi-subrange draws, but not the reverse: a nop draw (`r->nop_draw`) or an empty one counts in `draws` and issues no call). D `vkCmdDrawMultiEXT`: never wire it; MoltenVK unrolls it per draw. Re-check on a pin bump.
- The scene is guest-CPU bound. vCPU% says nothing (the title busy-polls); PFIFO starvation is the signal.
- If A2 is ever built: compare inline vertex-attribute values (no dirty flag), and never merge across a report or zpass-enable boundary. The census was `038f596332` (removed 2026-10-23); it counted pairs across in-pass clears and never broke at reports, so rebuild it before measuring.
- Metal System Trace (2026-10-15, M2 Ultra, W2 and heavy-f1): the GPU is ≤41% busy; ~70% of xemu's share is MetalFX 2x interpolation at 2880×2160, the emulated frame's own work is ~1.2 ms, and MoltenVK's triangle-fan conversion is about half of that. Both anchors are vCPU-bound; with the vCPU at UI QoS they usually sit at the 60 fps cap (see Capped anchors below). Reopen A2/C only if GPU time ≈ frame time.

## Open frontier (ranked)
1. **x87 helpers and flush bookkeeping.** What stays in helpers is small (2026-10-16 census, det heavy-f1 per frame): ~6.3K calls whose bodies are 1.0-1.7% of vCPU samples: fwait 3.2K (row below), fxam 760, fsin and fcos ~500 each, fpatan 413 (0.3-0.9%), fild m64 400, fprem 381; PC=single blocks run no x87 and fucom* falls back 15 times. Most x87 cost is inline now (14% of heavy-f1 vCPU samples, fld/fstp m32 the largest) plus the bookkeeping at each flush (~125K flushes, 193K double stores, 124K exception-pointer landings per frame). Pinning the doubles across TBs bounds at ~1% (row below). fpatan's body costs ~35% less since 2026-10-16 (its four `estimateDiv128To64`, 8 UDIVs, are much of what is left). Left: a slimmer exception-pointer landing (FCS/FDS folded into FIP/FDP words: 0.5-1% Minsns, cycles likely under 0.3%).
2. **APU tick remainder.** Det heavy-f1 spans (~22 Mcyc/frame in all): GP ~0.78 Mcyc/frame, EP ~0.31 (on the JIT since 2026-10-15), VP ~0.75 (HRTF ~38% of it, measured before the unsettled-frame vector pass). The DSP JIT is below cycle resolution now: chaining cut dispatcher entries ~80%, the exits left are under 0.3% of cycles, and two cuts of 0.2-0.45% Minsns/frame showed no cycle gain (DSP rows, 2026-10-16). Re-profile VP before ranking.
3. **Thread priority follow-up** (needs its own A/B; `qemu_main` at UI QoS shipped 2026-10-16): `VK_KHR_global_priority` HIGH at device creation (MoltenVK's queue is USER_INITIATED, PRI 37). With the vCPU fixed, fence_wait medians are 18-82 µs/flip at the cap (one heavy-f1 session read 1.5-2 ms), so expect little.
4. **Real-hardware validation debt.** `docs/windows-gating-audit.md`'s list. Windows x86_64 had its first plan run on 2026-10-18 (i7-4770K, TITAN Xp: the audit's report), which settled `XEMU_SSE_HOST=2` and a lockless-MMIO soak there; owed: AMD/Intel GPUs, Windows ARM64, Linux, geometry-shader vs CPU-emulated primitive parity, non-Apple aarch64 `XEMU_DSP_JIT_DIFF`. On x86_64 the vCPU still limits (heavy-f1 ~39, W2 ~41 fps windowed on that box against the Mac's 60 cap); the remaining gaps are backend ports. Shared TLB walks landed on 2026-10-19 (they were ~37% of det heavy-f1 TB host instructions on x86_64; Rosetta census: walks per frame −45%, TB host insns −12.6%), like the deferred x87 stack and FDP and the guest-page x87 operands (~6%) before them; Windows numbers owed for all three (`det_golden.py --pmc`, 6 pairs per commit). Next: EIP pinned in R15 alone, built and Rosetta-checked as tag `archive/x86-eip-pin` (goldens and fault-injected poison checks; det Minsns/frame −0.15% heavy-f1, −0.6% stream-e2, TB host insns −3.2%); it lands only after Win64's spill curve and `det_golden.py --pmc` pairs on the box show a gain (the vet's pressure probe: each call-saved register taken costs +0.25..+1.6% body insns in spills, so no CC_* or ESP pins), then inline packed-single SSE with exact MXCSR flags. Keeping x87 values in the host x87 stack within a run waits on a Windows dose probe (one redundant fstpt/fldt round trip per x87 op, 4 interleaved `det_golden.py --pmc` pairs): build it only if removing ~60% of the round trips predicts ≥3% core cycles.
5. **Real depth on super-width titles.** Resolve the zeta to scanout size at flip so `XEMU_MFX_REAL_DEPTH=2` engages. A quality change, ~0 fps.
6. **PAL 50 Hz guest vblank: shipped opt-in** (`[sys] vblank_rate`, 2026-10-23). Left: a title's own 50/60 Hz choice against the console's (needs the programmed video timing, unsaved today).
7. **BINK via VideoToolbox.** Needs theory: there's no hook, and Azurik's movie never touches PVIDEO.
8. **GL renderer under the Metal window.** Compatibility only.
9. **Unexplained white window** in 2 of 13 warm `azurik-stream-e2` walks while nsprof looked normal. Needs an in-app screenshot hook.
10. **Pipeline-cache merge on save.** Instances sharing a base path still lose each other's new entries (last rename wins; only cold multi-instance runs). Union with the file on disk in the save thread: scratch `VkPipelineCache` from the file, `vkMergePipelineCaches` ours into it, write that. Watch MoltenVK's merge and the doubled memory.
11. **KosmicKrisp back on Auto.** The C1 fix (occlusion results read as zeros under load), C2 (state out of KK's shader keys, an upstream change; the fork files no Mesa issues), then Mesa 26.3.0 final through the Auto-back gate. Bars and next steps: `docs/kosmickrisp.md`, Open items.
12. **NV2A accuracy against nxdk_pgraph_tests** (`scripts/pgraph-tests.py`). v0.16.7 matches hardware on about as many images as upstream does, KK on as many as MoltenVK. Left: Volume_texture A8B8G8R8 garbled (magenta) when it runs after Texture_render_target in one process, and TexFmt R16B16(_L) and Volume_texture R16B16/R6G5B5 aborting xemu (both as in v0.16.6); GeometrySuperscreen depending on the suite order (state a game could carry between scenes too); Texture_border 1/18; Texture_shadow_comparator's 3F24/3P24 pixels where depth equals the reference (-6/-193) follow MoltenVK's fast math, which neither setting gets right everywhere (4 match hardware with it on, 2 with it off; keeping that depth an integer changed nothing).

Parked, with bars: the reports safety valve (`REPORTS_SUBMIT`: 0 submits per flip with both anchors at the cap, 2026-10-16; fence_wait medians 18 µs (W2) and 82 µs (heavy-f1) at load 81-110, though another heavy-f1 session read 1.5-2 ms/flip at 60 fps; a 100 ms budget drops draws/flip 693 → 601, so the title consumes reports mid-frame; reopen when an anchor below the cap submits more than once per flip); dynamic rendering (no measured upside); MTLResidencySet (MoltenVK has none).

## Benchmarking traps
- Scene identity: check draws/flip in both arms (a ~3 draws/flip menu baseline once faked "−30%"). Select intervals by content, not log position.
- Composition shift: Azurik spends freed CPU on more effect draws. When the arms' draws/flip differ, compare draws/s.
- A loaded box or leftover harness loops: run `pgrep -fl xemu`, quote the load and add pairs rather than waiting. A 3+/2− sign split is noise.
- Warm vs cold caches: shared pipeline/shader caches hide first-visit hitches (`cast-probe.py` and `cast-probe.py --walk` start cold unless `--base`; bench-abx `--isolate-caches`). Static A/Bs miss streaming costs.
- Wrong binary or config: a running process keeps its old binary; Finder and shell launches get different environments; harnessing `dist/xemu.app` loses the config on rebuild.
- Cheap-helper deletions: removing cheap, high-IPC helper calls shows in Minsns/frame (1-2%) but not in Mcycles/frame on this box, and heavy load widens the Mcycles/frame spread (28-40): interleave and add pairs.
- Capped anchors: since the vCPU QoS change both heavy anchors usually sit at the 60 fps cap (6 of 8 UI-QoS runs at ≥59 fps; single runs dipped to 40.6 and 53.5 fps at load 31-43 through short 1-29 fps stalls, so load doesn't predict it and one dipped run isn't a regression). Draws/flip at the cap: heavy-f1 ~576, W2 ~306. Windowed fps hides renderer and CPU gains there; use bench-det, or quote draws/s and per-flip nsprof costs. Older loaded-box windowed receipts partly measure the vCPU's default-QoS share.
- Absolute bench-det numbers from before 2026-10-17 (`xemu_os_set_app_role`) ran a squashed vCPU partly on E-cores: the fix cut Mcycles/frame 16-32% (load-dependent; the old base is bimodal as it gets P-cores or not) and raised wall fps 2-4.5x on a loaded box. Arms within one session were fair (both squashed); never compare across the change.
- Stale instruments: re-measure proxies on today's binary. Suspend samplers park on barriers (`pthread_jit_write_protect_np` ~10% is skid). Unfocused windows present unpaced.

Full pre-2026-10-13 sagas: `git show ad569d78c5:.claude/skills/<old-skill-name>/SKILL.md` for `xemu-failure-archaeology`, `xemu-gpu-frame-campaign`, `xemu-frontier-and-positioning`, `xemu-research-methodology`.
