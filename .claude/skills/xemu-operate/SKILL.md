---
name: xemu-operate
description: >-
  Build, run, test and ship xemu-macos: build.sh/ninja and build failures,
  launching xemu (open vs binary, monitor, loadvm, input pipe), benchmark
  scripts and savestate anchors, XEMU_* env vars and xemu.toml flags,
  commits, tags, releases.
---

# xemu-operate

Paths are repo-relative. `../fixtures` is the test folder next to the
checkout. Internals and diagnostics are in `xemu-internals`; past attempts
are in `xemu-history`.

## Hard rules

- **Never touch the personal setup:** `~/Documents/Xemu/` and
  `~/Library/Application Support/xemu/xemu/` (`xemu.toml`, `eeprom.bin`,
  caches). Tests keep their caches in the bench cache instead
  (`XEMU_BASE_PATH`, below); the Azurik harness checks that folder is
  unchanged after its sittings.
- **Mark every automated launch** (the Azurik harness waits for any
  unmarked xemu, which may be the owner playing). The macOS launchers in
  `scripts/` do all of this through `scripts/xemu_lease.py` /
  `xemu-lease.zsh`; a launch by hand goes through `python3 -I
  scripts/xemu_lease.py run [--env K=V] -- <xemu> -config_path <toml> …`
  (it execs the xemu, same pid). Each xemu gets:
  - `nice -n 10`, out of `PRIO_DARWIN_BG` (an agent's shell can sit at
    PRI 4, where a 7.5 s run took 37 min; the launcher says `lease:
    launcher was at PRIO_DARWIN_BG (PRI 4); cleared`);
  - the marker `-name xemu-fork-auto` right after the binary;
  - `XEMU_BASE_PATH` = `$XEMU_BENCH_CACHE` (default
    `~/Library/Caches/xemu-fork-bench`, shared by every bench, cold the
    first time; a binary older than `XEMU_BASE_PATH` gets a per-batch
    cache in its clone, and in bench-abx the other arm does too);
  - one of `XEMU_FORK_SLOTS`=4 slots for its whole life, even if the
    launcher is killed (all busy: `lease: all 4 fork-xemu slots busy`,
    it waits and names the holders past their expected end; raise the
    count only on a quiet box), and a `/tmp/xemu-leases/<pid>.json`
    lease (`python3 scripts/xemu_lease.py` lists them);
  - no start while an owner demo runs (`/tmp/xemu-leases/owner-demo.json`
    names a live pid, also under any `XEMU_LEASE_DIR`: `lease: owner
    demo running`, it waits; `XEMU_OWNER_DEMO_WAIT=0` exits 75);
  - none of the automation variables it inherited (`python3 -I
    scripts/xemu_lease.py --automation-env`: the RAM shm, pipe, record
    and log files, live pads, `XEMU_VK_DRIVER`, `XEMU_LANGUAGE`, the
    harness opt-ins that change RAM, cycles or QMP events); set them per
    run. Normal-mode switches pass through.

  The launchers refuse a binary under a checkout's `dist/`, and one
  without `XEMU_BASE_PATH` (a build older than v0.15) unless its clone
  is portable. The Windows bench adds only the marker, the mute and its
  own bench cache (`%LOCALAPPDATA%\xemu-fork-bench`). Never mark an xemu
  the owner plays. Every launch line in a doc or skill carries the
  marker or `XEMU_BASE_PATH`. The contract: `docs/automation.md`,
  Automated-run marker.
- **Every launch** uses a `cp -Rc` bundle clone, `cp -c` HDD and EEPROM
  clones, and `-config_path <scratch copy of ../fixtures/xemu.toml>`. xemu
  saves its config on exit, so skipping `-config_path` overwrites the
  owner's. (Adding a savestate: `../fixtures/README.md`.)
- **Scratch goes in `$TMPDIR`** (`/Volumes/Work/tmp`), never `/tmp`: `cp -c`
  clones only within one APFS volume, so on `/tmp` every HDD and disc
  clone becomes a 2-3 GB copy onto the system disk (bench-det warns).
  `/tmp` keeps only sockets and `/tmp/xemu-leases`.
- **Mute:** per-run `[audio] volume_limit = 0` (`scripts/harness-config.py`).
  To check sound, write it with `XEMU_AUDIO_WAV` (and `XEMU_VOICE_LOG`)
  instead of listening.
- **`dist/xemu.app` is the owner's bundle.** You may rebuild it. Never
  launch it for tests and never add files to it; a
  `Contents/Resources/xemu.toml` hijacks their next launch.
- `MVK_CONFIG_PREFILL_METAL_COMMAND_BUFFERS` stays `0` (otherwise textures
  corrupt and AGX crashes).
- Never set `XEMU_X87_REFUTE=1`, `XEMU_SUBPAGE_FAST_REFUTE=1` and
  `XEMU_DSP_JIT_DIFF=1` together: boot deadlocks.
- Published tags are immutable (Ship).

## Build

Needs macOS 14+, Xcode CLT, `brew install pkg-config ninja cmake dylibbundler`,
`pip3 install pyyaml requests`, and network on the first build. The
`roms/*` submodules aren't needed.

`./build.sh` wipes `dist/`, then builds and packages `dist/xemu.app`
(log: `build.log`). Flags: `--debug` turns on asserts, `-j8` takes no
space, `-p <platform>` and `-a <arch>` do. Other args go to configure.

Incremental: `ninja -C build qemu-system-i386` (it tracks `config_spec.yml`
and `meson.build`) doesn't update any bundle. To put the new binary in a
clone (a bare `cp` dies in dyld): `scripts/refresh-clone.sh <dst.app>
build/qemu-system-i386 [--from dist/xemu.app]` (re-points the MacPorts
dylibs, resets rpaths, re-signs; refuses `dist/`).

**PGO:** CI arm64 releases use the committed `pgo/default.profdata`;
locally, set `XEMU_PGO=use`. To retrain, export
`SDKROOT=/Library/Developer/CommandLineTools/SDKs/MacOSX26.5.sdk` (a
MacOSX26.5.sdk, the SDK version CI builds with; CI's copy is Xcode
26.6's), build with `XEMU_PGO=generate` (it records
`pgo/PROVENANCE.pending`), `rm -f pgo/*.profraw`, run
`scripts/pgo-train.py` on a clone of `dist/xemu.app` (~15 min; its
windowed sessions open muted, unfocused windows), rebuild with `use` in
the same shell (its merge moves the record to `pgo/PROVENANCE`), pass
`bench-det.py --check goldens,d98 new=build/qemu-system-i386` (a retrain
must keep the goldens) and commit `pgo/default.profdata` and
`pgo/PROVENANCE`.
The SDK's libc++ headers enter the C++ profile hashes: a `use` build on
another SDK than `pgo/PROVENANCE` names warns and runs glslang and the
other C++ unprofiled; C code keeps its profile.

**MoltenVK:** build.sh bundles the first arm64 dylib in
`macos-libs/<arch>/opt/local/lib`, `/usr/local/lib` or `/opt/homebrew/lib`,
and otherwise downloads `XEMU_MOLTENVK_VERSION` (1.4.2, which CI ships).
This Mac uses `/usr/local/lib` from `scripts/build-moltenvk.sh` (1.4.3, no
LTO). Look for `Bundling MoltenVK from …` in the log. arm64 builds also
bundle KosmicKrisp: the pinned release asset (`kk_asset_sha256`, cached
in `macos-libs/arm64`), or `XEMU_KK_PREFIX=../kk/install-<tag>`; look for
`Bundling KosmicKrisp from … (Mesa …)`.

| Failure | Fix |
|---|---|
| `GLIB_SIZEOF_SIZE_T` mismatch | `rm -rf macos-libs macos-pkgs build dist && ./build.sh` |
| `libintl.h` missing at an old path (repo moved from `~/Documents/Xemu/tools/xemu-macos`) | `python3 scripts/download-macos-libs.py arm64` (build.sh runs it). Otherwise fix the include in `macos-libs/arm64/opt/local/include/glib-2.0/glib/gi18n.h`, or `rm -rf macos-libs macos-pkgs` |
| dyld: duplicate `LC_RPATH` | Rebuild, or `scripts/refresh-clone.sh` |
| No `libMoltenVK.dylib` | Network, or `scripts/build-moltenvk.sh` |
| `SDK >= 14.0 not found` | Install a CLT with a `MacOSX<N>.<M>.sdk` |
| Moved wrap pin ignored | `rm -rf subprojects/<name>` (a dirty `roms/edk2` is harmless) |

## Run

The direct binary inherits only the shell env. `open` passes none of it:
`open -n -a <clone> --env XEMU_BASE_PATH=<bench cache> --env K=V --stdout F
--stderr G --args -name xemu-fork-auto -config_path <scratch toml> …` adds
`LSEnvironment` (no nice: `renice 10` the pid; no slot; a pre-v0.15
binary ignores `XEMU_BASE_PATH` and needs a portable clone,
`Contents/Resources/xemu.toml`, below), but then xemu hangs on
a hidden TCC prompt if its ROM/HDD paths are under `~/Documents` (the
fixtures are), so clone them to `$TMPDIR`. The title
(`xemu | v<git describe>`) names the build.

```sh
W=$(mktemp -d $TMPDIR/xr.XXXX) F=../fixtures
cp -Rc dist/xemu.app $W/; cp -c $F/xbox_hdd.qcow2 $W/hdd.qcow2; cp -c $F/eeprom.bin $W/eeprom.bin
cp $F/xemu.toml $W/xemu.toml   # the clones, screenshots in $W (the fixture's dir is personal),
# fullscreen off, mute, pad stubs (zsh); && because a failed rewrite leaves the fixture's paths
PADS=(${(f)"$(python3 -I scripts/harness-config.py $W/xemu.toml --workdir $W \
    --hdd $W/hdd.qcow2 --eeprom $W/eeprom.bin)"}) &&
XEMU_NV2A_NSPROF=1 python3 -I scripts/xemu_lease.py run -- $W/xemu.app/Contents/MacOS/xemu \
  -config_path $W/xemu.toml -monitor unix:$W/mon.sock,server,nowait $PADS > $W/log 2>&1 &
P=$!; source scripts/xemu-lease.zsh && xemu_wait_ready $W/log $P &&   # `xemu: ready` + 5 s
(echo 'loadvm azurik-heavy-f1'; sleep 3) | nc -U $W/mon.sock | grep -i error
```

- **Monitor:** `loadvm`/`savevm <tag>`, `info snapshots`, `info jit`,
  `quit` (flushes atexit dumps, PGO and config). Send `loadvm` after the
  `xemu: ready` line (`xemu_wait_ready`, above):
  CLI `-loadvm` runs before the pad hubs exist (`Unknown section …usb-hub`)
  unless `XEMU_LOADVM_ADD_PADS=1`, which plugs the pads a state names
  and runs CLI `-loadvm` once the config's pads are bound.
  Use qcow2 tags; errors only reach the socket; socket path ≤104 bytes.
- **Snapshots** live in the HDD qcow2 (locked while xemu runs):
  `cp -c ../fixtures/xbox_hdd.qcow2 $TMPDIR/s.qcow2 && python3 -I scripts/list_snapshots.py $TMPDIR/s.qcow2`.
- **Input:** `XEMU_INPUT_PIPE=<fifo>` takes `down`/`up <sdl_scancode>` and
  `clear` lines (`scripts/inject_input.py`: `create`, `down`, `up`, `tap`,
  `clear`, `send`; any OS) for the keyboard pad (fixture port 2), even
  unfocused. Keys: WASD 26/4/22/7, A 81, B 79, start 42. A call waits up
  to 60 s for xemu's reader, then exits 1; a write to an xemu that has
  exited exits 1 (EPIPE). An untagged
  `clear` also drops queued lines (`+0 clear` keeps them); assert pad
  state and the queue with QMP `query-xemu-input` rather than tracking
  them. A port's pad
  keeps its binding across loads, restores and resets; QMP
  `xemu-input-bind` swaps the source (keyboard/pipe, a gamepad GUID,
  none) under the plugged pad. Never bind the owner's pad in a test run.
- `-dvd_path <iso>` applies to one run; other QEMU flags pass through.
  stderr carries diagnostics and stdout the QEMU command line. For `open`:
  `/usr/bin/log stream --predicate 'process == "xemu"'`.
- An `xemu.toml` in `Contents/Resources/` makes a bundle portable, caches
  included (`--isolate-caches`), unless `XEMU_BASE_PATH` names the data
  folder, which wins.

## Headless mode

`XEMU_HEADLESS=1` (offscreen) or `null` (logic, RAM, gdbstub) for every
agent run that needs no eyes on the window. Before driving xemu over QMP,
the input pipe, hooks, checkpoints or the gdbstub by hand, read
`headless.md` (3 KB); the full interface is `docs/automation.md`. fps runs
stay windowed.

## Test

Every launcher below follows the Hard rules (clone, mute, marker, nice,
slot, lease, owner-demo wait, bench cache, no `dist/`), reads
`../fixtures/xemu.toml` (or `XEMU_TEST_CONFIG`; the Azurik ones the
Modkit's D98 fixtures in `AZURIK_FX`) and accepts `-h`. Never wait for a
quiet box: quote the load with every number.

Before editing, snapshot the base for free:
`scripts/refresh-clone.sh $TMPDIR/b.app build/qemu-system-i386`; after the
build, the same into `$TMPDIR/e.app` gives bench-abx and cast-probe their
new side. bench-det and azurik-pack arms also take a bare binary
(`new=build/qemu-system-i386`, run in a clone of `--bundle`, default
`dist/xemu.app`). The goldens are
codegen-sensitive: configure `build/` once with `XEMU_PGO=use ./build.sh`
(the identity line then says `pgo use`), so the gate binary is what CI's
arm64 release builds.

### Per change (about 1 min)

| Change | Check |
|---|---|
| Every change | `ninja -C build qemu-system-i386`, clean. Docs, skills and `.github` stop here (CI green covers the workflows); a script gets its selftest or one run |
| hw/xbox (DSP, APU, nv2a, PFIFO, PTIMER), libfatx, eeprom, the shared JIT W^X helpers | `cd build && ninja test-xbox && ./pyvenv/bin/meson test --suite xbox --no-rebuild` (~10-30 s; no TCG or x87 coverage) |
| Anything outside `ui/xui`, `docs`, `scripts`, `.github` and the skills | `python3 -I scripts/bench-det.py --check goldens,d98 new=build/qemu-system-i386` (~10 s; `d98: skipped` without `AZURIK_FX`), on every step of a batch: a MOVED found at the end is attributed only by rebuilding each step |
| Inside an invariant that xemu-internals checks with a refuter | its arm in the same batch, at most two: `ref=build/qemu-system-i386:XEMU_X87_REFUTE=1` (pass/fail on its violation lines, ~+10-15 s). `XEMU_TB_REVAL_REFUTE` needs a second load: give the arm to `azurik-pack.py --cases ckpt,10-fork`. `XEMU_VTX_SPAN_REFUTE` needs `--renderer offscreen` |
| Renderer, shader generators | also, in parallel, base against new: `bench-det.py --renderer offscreen -n 1 -t - -f 1800 --hash-at 900,1800 --shot D base=$TMPDIR/b.app new=build/qemu-system-i386` (the boot's fixed-function shaders) and `bench-det.py --renderer offscreen -n 1 -f 300 --shot D base=… new=…` (heavy-f1's vertex programs). Judge the closing `shot diff` block by pixel counts, not sha |
| Paths only normal mode runs (threaded PFIFO, QoS, vblank, present, Metal, MetalFX, UI) | one muted windowed run: `cast-probe.py --app $TMPDIR/e.app --walk --windowed` (~1.5 min, a scored screendump) or `probe-run.sh $TMPDIR/e.app OUT azurik-heavy-f1 30 XEMU_PFIFO_HEARTBEAT=1`. UI: `bench-screenshot.py` |
| PFIFO threading, locking or doorbells (risky) | `PROBE_CYCLES=2 probe-run.sh APP OUT azurik-heavy-f1,azurik-transition-f1,azurik-stream-e2 20 XEMU_PFIFO_HEARTBEAT=1` (~2.5 min: loads, ring restarts, streaming) and the windowed walk, on a debug build (On demand) when fusing or lock reach changed |
| Harness interfaces (QMP, hooks, run-until, the pipe, checkpoints, block or voice log, WAV) | the azurik-pack case that drives it: `--cases 01-w2`, `--cases 10`, `--cases ckpt` (~10-30 s) |
| Upstream merge | the rows its files hit; `audio.use_dsp_jit` still true (`flags.md`); a DSP merge runs `azurik-pack.py --cases 10`. CI runs `nv2a-leaf-audit.py` on the arm64 release leg (locally `python3 -I scripts/nv2a-leaf-audit.py`) |

`--check` exits 0 (OK), 4 (MOVED: add `base=$TMPDIR/b.app` to see whether
the base moves too), 2 (arms disagree) or 1 (a run failed; its log stays
as `$TMPDIR/xbd-fail.<pid>.<label>.log`). In a multi-change batch only the
windowed and offscreen rows wait for the end.

### Perf claim (one A/B, about 5 min)

One A/B per claim, never det plus windowed; soaks, refuters and extra
pairs only for risky changes or published numbers.

- **CPU, TCG or APU:** `bench-det.py -n 4 base=$TMPDIR/b.app
  new=build/qemu-system-i386` (~1-2 min a tag): heavy-f1 by default,
  `-t azurik-stream-e2 -i 'axis ly 1.0' -f 600` for streaming and TB
  lifetime, `-t -` for MMX, boot or CR3 work. Cross-binary (these
  changes get no switch); `NAME=APP:K=V` arms are for existing switches.
  Judge Mcycles/frame (back-to-back runs agree to ~0.5% at load 30;
  compare arms only within one session), check the mechanism with
  Minsns/frame (~0.01%), and require equal RAM hashes.
- **Renderer or real-time pacing:** `bench-abx.sh azurik-heavy-f1 2 45
  --b-app $TMPDIR/b.app --e-app $TMPDIR/e.app` (~5 min); one knob on one
  bundle: `--app A --b-env VAR=0 --e-env VAR=1 --one-warmup` (or
  `--b-set/--e-set "table.key=V"`). Go by the verdict, mean ± sd and
  sign tally; add pairs (3-6 × 75 s) when the delta is under ~2% or
  signs are mixed. CAPPED (the heavy anchors usually sit at the cap):
  judge the headroom lines (flip_idle, process CPU, worst frame), no
  more pairs.
- **First-use hitches** (shader or pipeline compile, prewarm, caches):
  `cast-probe.py` per arm, cold, then warm (`--keep D`, then `--base
  D/base`), with the `async_*` counters (~3 min). TB lifetime or
  invalidation: `cast-probe.py --walk` per arm (~100 s; a healthy
  TB-flush delta is 0-1).

### Pre-release (about 15 min) and on demand

The pre-release tier is a list in `docs/RELEASING-macos.md`: CI green
and the full matrix dispatched on the release commit, then goldens,d98,
the Azurik pack, the offscreen pictures, cast-probe, one windowed A/B
and one KK walk on a clone of the CI universal zip against the previous
release's.

- `azurik-pack.py`: `--all` adds 01-w1 (the hooks-plus-pipe check),
  02-cold-jump, 05-straight and 10-interp; `--cases 05 --renderer
  offscreen` for PVIDEO and surface work; `--cases 10 --dsp
  interp,upstream` for DSP JIT work.
- **Debug builds:** `gh workflow run ci.yml --repo MichaelJSr/xemu-macos
  -f full=true --ref <branch>` builds every debug leg at any commit
  (`gh run download <id> --repo MichaelJSr/xemu-macos -n
  xemu-macos-arm64-debug`), or `./build.sh --debug` in a separate
  worktree and an arm `dbg=<worktree>/build/qemu-system-i386`; timeouts
  scale x4 by themselves. Run the goldens on it. xemu-internals'
  "check with a `--debug` build" rules (pinned registers, TLB memo, ret
  memo) and the `!pfifo.fusing` asserts mean this row.
- **Intentional golden move:** (1) a `base=` arm still matches and only
  new moves; (2) `azurik-pack.py --cases 01`, plus 02 when physics is
  involved; (3) the same commit updates `scripts/det-goldens.json` and
  the moved oracles in `azurik-pack.py`'s tables, with the reason;
  (4) the release note names the moved goldens for the Modkit.
- `probe-run.sh` refuter soaks; `pgo-train.py` on a retrain (then
  goldens,d98); `bench-det.py --timeline` for boot-path work; the KK
  Auto-back gate (`docs/kosmickrisp.md`).
- **nxdk_pgraph_tests** (abaire's hardware-verified NV2A tests): a
  one-time check for renderer accuracy work, not a standing gate.
  `python3 -I scripts/pgraph-tests.py setup` fills
  `~/Library/Caches/xemu-pgraph-tests` once (venv, the latest test ISO,
  extract-xiso, the HW goldens; `--upstream <commit>` adds upstream
  xemu's own results). `pgraph-tests.py run $TMPDIR/e.app --out
  $TMPDIR/pgt-new` runs the 37 suites renderer work touches (~1700 tests,
  ~11 min at load ~40; `--suites rest`, the other ~3500, ~18 min;
  `--suite`, `--kk`, `--env`, `--set`) and grades them against the
  goldens; `compare $TMPDIR/pgt-new --vs $TMPDIR/pgt-base` (or `--vs
  upstream`) adds the other arm and what got worse or better. Read the
  SAME+CLOSE counts relatively: upstream's own run differs from HW in
  over half its images. Two traps the script avoids and a hand run must
  too: `perf.async_pipeline_compile=false` (async skips a test's one draw
  while its pipeline compiles: 353 of 2061 images changed), and a
  private `XEMU_BASE_PATH` (in the bench cache, the tests' surface_scale
  1 keys push Azurik's out of the prewarm manifests).

### Scripts

| Script | Use |
|---|---|
| `bench-det.py NAME=APP[:K=V,TABLE.KEY=V,…] …` | Deterministic headless runs (null, icount), arms interleaved: `-n -t -f -i --hash-at`; `--check goldens,d98,tags:FILE`; `--renderer offscreen` (Vulkan, cold caches, the driver per line); `--shot D` (diffed against the first arm); `--timeline` (cold boot by phase). Per run: Mcycles and Minsns per frame, wall fps, CPU and runnable seconds (runnable well above CPU: it waited for a core), the RAM hash. A dotted K is a config key |
| `bench-abx.sh <tag> [pairs] [secs] [out] --b-app P --e-app P` | The windowed A/B (`--app P` for both): `--b-env/--e-env`, `--b-set/--e-set`, `--one-warmup`, `--isolate-caches`, `--cap-fps N`; pairs B,E then E,B; the receipt (`bench-receipt.py`) has `binary.arms`, `cache_isolation` and `headroom`. Exit 3 = artifact |
| `cast-probe.py --app P [--walk] [--windowed] [--base D] [--keep D] [--set K=V] [VAR=V…]` | First-use probe in real time: Azurik's fire-armor cast in `vanilla-rz-w1-dark` (D98), or `--walk` (stream-e2 forward then back: TB-flush deltas, a scored screendump, KK's C2 count). Exit 3 = artifact |
| `azurik-pack.py NAME=APP …` | The Modkit's packs on `AZURIK_FX` (`--list`, `--cases`, `--all`, `--renderer`, `--dsp`): `tests/azurik/README.md` |
| `pgraph-tests.py setup`, `run APP --out D`, `compare RUN [--vs RUN\|upstream]` | nxdk_pgraph_tests against the HW goldens (Pre-release and on demand): downloads cached in `~/Library/Caches/xemu-pgraph-tests`, sha256 recorded; APP a bundle clone or bare binary; async compile off and a private `XEMU_BASE_PATH` per run; SAME/CLOSE/DIFF per image, per suite, worse/better than the other arm. Exit 1 only on a harness failure |
| `[PROBE_CYCLES=N] probe-run.sh <app> <out> <tag[,tag…]> [dwell=80] [K=V…]` | Windowed dwell per load, atexit dumps. Refuter soak: `PROBE_CYCLES=3 … azurik-heavy-f1,vm-20260704032357 10 XEMU_SUBPAGE_FAST_REFUTE=1` (exit 1 dead or failed load, 3 a nonzero `VIOLATIONS=`) |
| `score_shot.py <png>`, `--diff A B` | Magenta, white and stuck-frame scoring of PNGs, screendumps included (stdlib, any OS; exit 3 ARTIFACT); `--diff`: pixel counts, PSNR, the KK bar (exit 3 FAIL) |
| `bench-screenshot.py <pid> <png>`, `inject_input.py`, `harness-config.py`, `nsprof_summarize.py`, `pgo-train.py` | Window capture by pid, scored; the pipe client; the scratch toml (`--set TABLE.KEY=VALUE`); nsprof tables; the PGO corpus (Build) |

`scripts/win/` and `bench-savestate-ab-win.py` are the frozen Windows kit
(`docs/windows-test-plan.md`).

**Vulkan driver:** icount and offscreen runs pin MoltenVK; windowed runs
follow `[display.vulkan] driver` (Auto: MoltenVK); KK runs set
`XEMU_VK_DRIVER=kosmickrisp`. A/B arms, per-driver caches and strike
markers in the bench cache: `docs/kosmickrisp.md`, Testing on
KosmicKrisp.

Traps: build perf-A/B bases locally, never from CI, which adds PGO and
stock MoltenVK (pre-release compares two CI zips instead); a crashed run
voids its pair; fullscreen captures come out black.

**Anchors** (Azurik only; `../fixtures/README.md` is the source of truth):

| Tag | Role |
|---|---|
| `azurik-heavy-f1` | Primary heavy: ~650-680 draws/flip below the cap, ~576 at it. Usually at the 60 fps cap since the vCPU QoS change; single runs dip to 40-54 fps at load 31-43 (xemu-history, Capped anchors) |
| `azurik-heavy-w2` | Second heavy: ~306-323 draws/flip, vCPU-bound. Usually at the 60 fps cap, same dips as heavy-f1 |
| `vm-20260704032357` (F5) | Close to the 60 fps cap. Regressions and PGO only, never speedups |
| `azurik-stream-e2`, `-transition-f1`, `-movie-e2` | Walk-ins: streaming, area load, cutscene |

## Flags

`flags.md` (10 KB) lists every `XEMU_*` variable and `xemu.toml` key with
its effect and where it is read. Grep it for the one you need:
`grep -n 'XEMU_PFIFO' .claude/skills/xemu-operate/flags.md`.

## Ship

- Commit straight to `master` (no PRs; merges only from
  upstream). Title `<subsystem>: <imperative summary>` (see
  `git log --oneline -- <path>`). Body: why, what, numbers; no
  attribution trailer (a hook strips it). Push only when asked, then
  `gh run list --repo MichaelJSr/xemu-macos --branch master --limit 3`.
  CI also builds Windows and Linux, so `#ifdef` platform-only code in the
  same commit. Push and PR runs build the release legs only; the debug
  legs, `-dbg` bundles and Windows `-pdb` packages come from a tag's run
  or `gh workflow run ci.yml --repo MichaelJSr/xemu-macos -f full=true
  --ref <branch>`. Push a commit to one branch only: the same SHA on a
  side branch and `master` runs CI twice.
- **Release** (when the owner asks), after the pre-release tier
  (`docs/RELEASING-macos.md`):
  `git tag -a vX.Y.Z -m "vX.Y.Z — <headline>" && git push origin vX.Y.Z`.
  `release-on-tag.yml` builds a **draft** release (6 assets; `-dbg`
  builds and `-pdb` zips stay run artifacts, and there are no
  `xemu-win-*-release.zip` aliases). The owner writes short notes
  (`docs/RELEASING-macos.md`) and publishes.
- **Never delete, move, force-push or reuse a published tag.** Deleting one
  turns its release back into a draft. Moving one re-runs the workflow,
  which overwrites the published assets unless you `gh run cancel` it.
  Release a new version instead.
