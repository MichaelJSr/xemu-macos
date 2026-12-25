# Headless mode

Use it for every agent run that needs no eyes on the window: no focus
steal, no Dock icon, no host audio. `XEMU_HEADLESS=1` hides the window
and skips the UI, but the guest still renders. `XEMU_HEADLESS=null` adds
the null renderer, for logic, RAM and gdbstub work. stderr then shows
`xemu: headless mode: offscreen|null`. For frames, use QMP `screendump`
(PNG with `"format":"png"`); it works windowed too, but not from HMP.
Deterministic, bit-exact replays: add `-S -icount shift=2,align=off,sleep=off`
(null renderer), `loadvm`, write `+N` pipe lines while paused, then
`xemu-frame-advance`; same inputs give the same RAM (`docs/automation.md`).
Compare runs with QMP `xemu-ram-digest` (RAM's sha256, no file; `against`
a checkpoint lists the pages that changed). Branch loops:
`xemu-checkpoint-save` with `base`, then `xemu-checkpoint-restore` with
`incremental` (`docs/automation.md`); audit the dirty log with `verify`
(`pages-missed` 0) after touching any device that writes RAM.
A demo played in real time yet deterministic: `XEMU_ICOUNT_LIVE_PADS=1` with
`-icount shift=2,align=on,sleep=on` (host pads read at vblanks); its
`XEMU_INPUT_RECORD` replays under `sleep=off` to the same RAM (it holds one
port, `XEMU_INPUT_RECORD_PORT=1-4`, default the first bound one: keep live
sources on it; windowed replays are exact on macOS).
fps runs stay windowed, because headless never presents and so measures
a different pipeline. Code: `xemu_headless_mode()` in `ui/xemu.c`.
`docs/automation.md` lists the harness interfaces:
analog and frame-tagged pipe input, `xemu-frame-advance` (any stop it
didn't make, such as a gdbstub attach, ^C or SIGTERM, ends it with that
run state in `stopped`), `query-xemu-display` (frame and load count at
the guest's last flip, the picture `screendump` writes),
`xemu-run-until` (stop at a guest PC with conditions and hit counts,
frames as the budget; pause first), `xemu-hooks-set`/`-clear` (copy
memory at guest PCs into records the next advance returns, optionally
stopping on an `expect` mismatch, and write the next entry of a queue
there: `write`/`set`, `stop-empty`, `xemu-hooks-push`; they persist
until cleared; `xemu-hooks-drain` takes the records without pausing),
`xemu-run` (one call: restore a checkpoint, queue pipe
lines, run until frames, a PC or a value leaving `[lo,hi]` or changing;
three calls and a pipe in one; hooks keep hit numbers and queues across
its restore, so clear and set them per candidate), the `xemu: ready` /
`xemu: state loaded` lines and their QMP events (`XEMU_READY`,
`XEMU_STATE_LOADED`, `XEMU_DEVICE_LOST`; `ui/xemu-events.c`),
park/resume via `migrate file:`. QMP sends events only after
`qmp_capabilities`, and `XEMU_READY` often goes out first: check
`query-xemu-status` after negotiating.
gdbstub drivers: only the first `Z0` at a PC retranslates its page, and
lifting and re-arming around a resume (`z0`/`s`/`Z0`/`c`) invalidates
nothing; still, `s` steps over a breakpoint under the PC, and after
`Qxemu.stepover:1` a plain `c` does, which saves the packets. Batch
independent reads at a stop with `qxemu.read`. To find who reads or
writes a field, use the QMP access log (`xemu-watch-start`,
no stops) rather than `Z2`-`Z4`, which work but stop at every hit. gdbstub
memory packets never reach MMIO (`E14`); HMP `xp` and `pmemsave` do, so
keep those to RAM.
