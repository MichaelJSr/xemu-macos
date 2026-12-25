---
name: xemu-internals
description: xemu-macos invariants and triage. Load before touching hw/xbox/nv2a (pgraph/vk, PFIFO), hw/xbox/mcpx/apu, accel/tcg, tcg/aarch64 or target/i386/tcg (x87, SSE, pinned registers, TLB memo), deterministic/icount mode, the ui/xemu.c / xemu-metal.m present path, BQL or clocks; when triaging a crash, hang, artifact or fps regression; or when reading XEMU_* diagnostic output.
---

# xemu internals: what must not break, and how to triage

The rules are split by subsystem. Read the file for the code you touch,
not all of them (the set is ~28k tokens). For a one-function change, first
grep the symbols and file names you touch:

```sh
grep -n 'surface_access_callback\|texture.c' .claude/skills/xemu-internals/*.md
```

| Touching | Read (KB) |
|---|---|
| `hw/xbox/nv2a/pgraph` (vk, glsl, vertex, texture, surface), prewarm, pipeline cache, MVK config | `nv2a-vk.md` (23) |
| `nv2a/pfifo.c`, doorbells, `pfifo.lock`/`pgraph.lock`, NV2A interrupts and reset, device DMA and the BQL | `pfifo.md` (11) |
| `hw/xbox/mcpx/apu`, the DSP JIT, voices, the FE | `apu-dsp.md` (9) |
| `ui/xemu.c`, `ui/xemu-metal.m`, present ring, vblank, launch environment, window | `present.md` (6) |
| Anything that runs under `-icount`; hooks, `xemu-run-until`, gdbstub, frame advance, shared RAM, loads | `determinism.md` (11) |
| x87, MMX, SSE, `target/i386/tcg` FP code, FPCR | `x87-sse.md` (14) |
| `accel/tcg`, `tcg/aarch64`, `tcg-tlbm`, softmmu TLB, TB cache, pinned registers, ret memo, dirty log, W^X | `tcg.md` (21) |
| BQL, QoS, idle halt, clocks, mmap buffers, sockets, fatal paths | `threads-clocks.md` (7) |
| `ui/xemu-snapshots.c`, `ui/xemu-disc-fingerprint.c`, the snapshot data format | `savestates.md` (1) |
| A crash, hang, artifact or fps drop; a diagnostic's output; analysis recipes | `triage.md` (10) |

Symbols, not line numbers: re-grep before relying on one. For past failed
attempts, see xemu-history. A new rule goes in its subsystem file, as short
as it can be: what must hold → what breaks → where.

## Checks named in a rule

They are its per-change trigger (xemu-operate, Test). A change inside a rule that names a refuter (`XEMU_X87_REFUTE`, `XEMU_TLB_REVAL_REFUTE`, `XEMU_TLB_WCLEAN_REFUTE`, `XEMU_TB_REVAL_REFUTE`, `XEMU_VTX_SPAN_REFUTE`; for the sub-page store prefilter, `tcg/xemu-subpage-fast.c`, `XEMU_SUBPAGE_FAST_REFUTE`) adds that refuter's arm to its `bench-det.py --check goldens,d98` batch, at most two; a rule that says "check with a `--debug` build" runs the goldens on a debug build (xemu-operate, On demand: Debug builds). They catch wrong state on paths that happen not to move the golden hashes.

## Glossary (fork-specific)
- **flip**: guest `FLIP_STALL`; flips/s = guest fps (cap 60). **finish**: `pgraph_vk_finish(reason)` = submit + wait on the previous slot's fence.
- **zeta shape switch**: Azurik flips one depth allocation between 1280×480 and 256×256 swizzled every frame.
- **zpass report**: occlusion query delivered at flip or slot reclaim; plain submit after 300 µs of FIFO idle (`REPORTS_IDLE_BUDGET_NS`). Under icount, delivered lazily (see Deterministic reports).
- **EP** DSP runs at 1/8 of GP's rate, enters blocks mid-way and stores data into P-space next to its code (no overlays). **hard_fpu**: x87 math in double precision (`hard_fpu=false` for exact). **Anchors**: `azurik-heavy-f1`, `-w2`, F5, listed in `../fixtures/README.md`.
