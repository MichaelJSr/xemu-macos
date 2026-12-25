# Flags

`XEMU_*` vars are read once at launch. `vk/` is `hw/xbox/nv2a/pgraph/vk/`,
`mcpx/` is `hw/xbox/mcpx/`, `tcg/` is `accel/tcg/` (the top-level
`tcg/` is written out), `i386/` is `target/i386/tcg/`. To list them all:
`git grep -n 'getenv("XEMU_' -- '*.c' '*.cc' '*.m' '*.h'`.

| Var | Effect | Read in |
|---|---|---|
| *Off by default* | | |
| `XEMU_GUEST_MO=1` | Keep every guest memory-order barrier (normal mode drops the load-load ones and icount all, until a network backend attaches) | top-level `tcg/tcg-op-ldst.c` |
| `XEMU_SUBPAGE_FAST=1` | Non-Apple aarch64 opt-in for the sub-page store prefilter (arm b), unvalidated there; always on in Apple builds, inert on x86_64 | `tcg/xemu-subpage-fast.c` |
| `XEMU_SSE_HOST=2` | Differential self-check of the host SSE fast path (on by default with `hard_fpu` on every host), any host, which also keeps packed add/sub/mul/div off the inline path | `i386/fpu_helper.c` |
| `XEMU_STRICT_CPUID=1` | Instructions the guest CPU model lacks raise #UD (pentium3: SSE2, SSE3's FISTTP, LFENCE), reported on stderr and as QMP `XEMU_CPUID_FAULT`; by default TCG runs them. A new legacy 0F-map SSE opcode from an upstream merge needs a row in its table | `i386/xemu_strict_cpuid.c` (table: `i386/xemu-strict-cpuid.c.inc`) |
| `XEMU_PFIFO_PUT_LOCK=1` | Normal mode: the DMA_PUT doorbell and USER reads take `pfifo.lock` again | `hw/xbox/nv2a/nv2a.c` |
| `XEMU_PFIFO_STALL_DOORBELL=0` | Normal mode: a DMA_PUT doorbell inside a flip stall wakes the PFIFO thread again (by default it only publishes PUT) | `hw/xbox/nv2a/nv2a.c` |
| `XEMU_PFIFO_RING_FREEZE=0` | Normal mode: the pusher reads a restarted ring's unread tail from guest RAM again instead of the copy the doorbell froze (`pfifo_frozen.h`) | `hw/xbox/nv2a/nv2a.c` |
| `XEMU_NV2A_RESET_IRQ=0` | A machine reset (`system_reset`, and the one every load runs first) keeps the NV2A interrupt enables and PGRAPH's pending bits again, as v0.16 did, instead of clearing them as power-on does (see xemu-internals, NV2A interrupts across a reset) | `hw/xbox/nv2a/nv2a.c` |
| `XEMU_VCPU_QOS=0` | macOS normal mode: leave the vCPU and main-loop threads at default QoS instead of `USER_INTERACTIVE` (less P-core time and power, slower under load); Windows: leave the normal-mode vCPU, PFIFO and APU frame threads at normal priority instead of `THREAD_PRIORITY_ABOVE_NORMAL` | `tcg/tcg-accel-ops-mttcg.c`, `ui/xemu.c`, `hw/xbox/nv2a/pfifo.c`, `mcpx/apu/apu.c` |
| `XEMU_INTERP_GATE=0` | Metal backend: run the configured frame-interpolation mode every flip again, even when the display can't show its steps, with step holds as computed (by default a mode runs only while a guest frame lasts `mode` refreshes, e.g. 2x at ≤33 fps on 60 Hz; 4x drops to 2x, then off; steps held whole refreshes; nsprof `interp_degraded`, `interp_gated`) | `vk/display.c`, `ui/xemu.c` |
| `XEMU_OHCI_HCCA_FIRST=0` | Normal mode: an OHCI frame raises FNO/WDH/SF before its HCCA write-back and rewrites HccaDoneHead every frame again (the order behind Azurik's V22 boot hang; by default the write-back lands first and HccaDoneHead goes only with a done queue) | `hw/usb/hcd-ohci.c` |
| `XEMU_VBLANK_KQUEUE=0` | macOS normal mode: the vblank thread waits with `SDL_DelayPrecise` again (1 ms nanosleep chunks plus an overshoot spin) instead of one kqueue timer and a 25 µs spin | `ui/xemu.c` |
| `XEMU_PFIFO_LOCK_BATCH=0` | Normal mode: the threaded puller swaps `pfifo.lock` and `pgraph.lock` around every command again instead of keeping `pgraph.lock` across a batch | `hw/xbox/nv2a/nv2a.c` (the batching: `hw/xbox/nv2a/pfifo.c`) |
| `XEMU_PFIFO_FUSE=0` | Normal mode: the threaded pusher runs every command per word again instead of running leaf kelvin methods back to back under both locks | `hw/xbox/nv2a/nv2a.c` (the fusing: `hw/xbox/nv2a/pfifo.c`) |
| `XEMU_KI_IDLE_HALT=0` | Normal mode: the vCPU spins in the guest kernel's idle loop again instead of halting after 50 µs (icount always halts) | `i386/translate.c` |
| `XEMU_BQL_SPIN=0` | Normal mode: the vCPU sleeps on a contended BQL at once instead of polling it for up to 10 µs first (icount never spins) | `system/cpus.c` |
| `XEMU_VK_CLEAR_IN_PASS=0` | Vulkan: each clear ends the render pass and gets one of its own again, instead of recording into the open pass (pbkit text frames: ~1700 passes a flip again) | `vk/draw.c` |
| `XEMU_BASE_PATH=<dir>` | Data folder (shader/pipeline caches; `xemu.toml`/`eeprom.bin` when nothing names them), ahead of portable mode. The benches set it | `ui/xemu-settings.cc` |
| `XEMU_LOADVM_ADD_PADS=1` | A load or checkpoint restore that stops at a pad (hub) the machine lacks plugs it and loads again | `ui/xemu-input-bind.c`, `migration/savevm.c` |
| `XEMU_LANGUAGE=<fr\|de\|…\|n>` | The console language the guest reads (EEPROM reads; every load sets it in the kernel's EEPROM copy in RAM, so a load in another language differs from a plain one); QMP `xemu-set-language` while stopped; the EEPROM file stays untouched | `hw/xbox/smbus_storage.c`, `ui/xemu-language.c` |
| `XEMU_TRACE_RECORD=<file>` (+ `XEMU_TRACE_REGIONS`) | A line of guest memory per vblank, `# load` per load; regions are fixed or hook address expressions re-evaluated every line; QMP `xemu-trace-regions` swaps the list; never changes the run | `ui/xemu-trace-record.c` |
| `XEMU_ICOUNT_LIVE_PADS=1` | Under icount, host gamepads and keyboard drive their ports, read at vblanks (recordable); with `sleep=on`, exact idle warps paced on real time, `align=on` at most 0.1 s behind | `ui/xemu-input.c`, `accel/tcg/icount-common.c` |
| `XEMU_RENDER_NULL_RAM`, `XEMU_QMP_WATCH`, `XEMU_SOCKET_BACKLOG`, `XEMU_LOADVM_SHRINK_RAM`, `XEMU_AGP_FULL_DECODE`, `XEMU_CSTATUS_FULL_RAM` | Harness opt-ins that change a run's RAM, cycles or QMP events (`docs/automation.md`; `RENDER_NULL_RAM` and `QMP_WATCH` also in xemu-internals). Launchers drop inherited ones | `vk/renderer.c`, `monitor/xemu-qmp-watch.c`, `chardev/char-socket.c`, `migration/ram.c`, `hw/xbox/xbox_pci.c`, `hw/xbox/nv2a/pfb.c` |
| `XEMU_VK_DRIVER=kosmickrisp\|moltenvk\|<dylib>` | Diagnostic: the Vulkan driver, overriding `display.vulkan.driver` and the MoltenVK pin (KK benches, windowed or headless; no strike marker); a failure exits 1. Launchers drop an inherited one | `vk/instance.c` |
| *Diagnostics (stderr)* | | |
| `XEMU_NV2A_NSPROF=1` | fps, draws, passes, fence every 5 s | `hw/xbox/nv2a/nsprof.c` |
| `XEMU_APU_PROF=1`, `XEMU_PFIFO_HEARTBEAT=1` | APU load; PFIFO liveness | `mcpx/apu/apu.c`, `hw/xbox/nv2a/pfifo.c` |
| `XEMU_LOAD_VERIFY=1` | One line when guest RAM changed between a load and the VM's start (or the next load) | `ui/xemu-load-verify.c` |
| `XEMU_GUEST_BUGCHECK=1` | A line and QMP event per guest KeBugCheckEx call (code, parameters, caller; found from the kernel's export table) and per HLT with interrupts disabled (the 4627 kernel's halt, EIP 0x800151EF) | `i386/system/xemu-bugcheck.c` |
| `XEMU_VTX_SPAN_REFUTE=1` | Checks every skipped vertex finish/wait against the draws' actual vertex bindings; exit line `xemu: vtx-span refute checks=N violations=M` (needs `quit`) | `vk/vertex.c` |
| `XEMU_DSP_JIT_STATS=1`, `_DIFF=N` | DSP JIT stats; validator | `mcpx/apu/dsp/interp/dsp56k_jit_arm64.c` |
| `XEMU_INV_PROF=1`, `XEMU_TB_PROF=1` | Exit dumps (need `quit`) | `tcg/tb-maint.c`, `tcg/cpu-exec.c` |
| `XEMU_BLOCK_LOG=<file>` | One TSV row per IDE/ATAPI data command (`docs/automation.md`; QMP `xemu-block-log-start`/`-stop`); 1-2% host time while on | `hw/ide/xemu-block-log.c` |
| `XEMU_VOICE_LOG=<file>`, `XEMU_AUDIO_WAV=<file>` | One TSV row per APU voice start/release/pause/resume/stop (buffer's physical runs, format, pitch, volume); the APU's output as a 48 kHz WAV, with no host device (`docs/automation.md`; QMP `xemu-voice-log-*`, `xemu-audio-wav-*`). Deterministic under icount | `mcpx/apu/xemu-audio-log.c` |

Never time fps with `*_REFUTE`, `XEMU_X87_CENSUS`, `XEMU_GUEST_PROF` or
`XEMU_MMIO_PROF` set.

| `xemu.toml` (`config_spec.yml`) | Default | Note |
|---|---|---|
| `audio.dsp_jit.enabled` | true | The only switch for the fork's DSP JIT (both cores, GP and EP; AArch64 POSIX hosts). Off falls back to `use_dsp_jit` |
| `audio.use_dsp_jit` | true | Upstream's JIT. The fork owns this default (upstream ships false); re-check it after merges |
| `display.window.presentation_backend` | auto | Metal under Vulkan; restart to change |
| `display.vulkan.moltenvk_fast_math` | true | MoltenVK compiles shaders with Metal fast math (`MVK_CONFIG_FAST_MATH_ENABLED`, set before the driver loads; an exported value wins); breaks NV2A infinities/NaNs and cross-program position bits; one pipeline cache file per mode; restart to change |
| `display.vulkan.driver` | auto | macOS arm64: Auto runs MoltenVK; `kosmickrisp` opts in to KosmicKrisp on macOS 26 (Metal 4, Metal presentation), else or on failure (or after a strike, until picked again) MoltenVK; icount and offscreen pin MoltenVK; restart to change |
| `automation.ram_shm`, `.qmp`, `.enabled` | "", "", true | The player's tracker endpoints (as `XEMU_RAM_SHM`, `-qmp`); applied only to the pref dir's config with no `-config_path`, `XEMU_BASE_PATH` or marker (`docs/automation.md`) |

Add a knob only for a normal-mode change the det goldens can't verify, a
diagnostic, a harness interface or a user tuning knob (CLAUDE.md). Read
`getenv` once into a static, latch it before the first TB if it changes
emitted code, and give POSIX-only code a `_WIN32` branch.

**MVK parity:** five `MVK_CONFIG_*` values live in `Info.plist`
`LSEnvironment` (applied only by `open`/Finder) and in the `setenv(…, 0)`
calls in `ui/xemu.c`'s `main()`. Add new ones to both, or shell tests
silently diverge, which is how the pink-tile bug hid. Exported values win.
`MVK_CONFIG_FAST_MATH_ENABLED` is the exception: it follows
`display.vulkan.moltenvk_fast_math` (on), set in `vk/instance.c`
`resolve_driver` before any driver loads, so A/B it with `--b-set`/`--e-set`
or an exported value.
