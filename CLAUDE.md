# xemu-macos working agreement

The fork's main branch is `master`; commit straight to it.
`AGENTS.md` applies only to pull requests aimed at upstream
xemu-project/xemu.

On a Windows test machine, `docs/windows-test-plan.md` maps the rules
below to Windows paths and tools. The `windows` branch is kept frozen
as the 2026-10-18 comparison point.

## Keep the loop fast

- Build with `ninja -C build qemu-system-i386`. Use `./build.sh` only for
  a fresh tree or a packaged bundle.
- Test on a bundle clone, headless by default (`XEMU_HEADLESS=1` or
  `null`, frames via QMP `screendump`). Recipes and the change-type map
  are in the `xemu-operate` skill (Test).
- Per change, about 1 min. Before editing, snapshot the base:
  `scripts/refresh-clone.sh $TMPDIR/b.app build/qemu-system-i386`. Then:
  - every change: a clean compile. Docs, skills and CI stop there; a
    script gets its selftest or one run;
  - hw/xbox, libfatx and eeprom: the meson xbox suite;
  - anything outside `ui/xui`, docs, `scripts`, `.github` and the
    skills: `scripts/bench-det.py --check goldens,d98
    new=build/qemu-system-i386` (~10 s) on every step of a batch,
    plus the refuter arm that xemu-internals names for an invariant the
    change touches;
  - renderer and shader generators: also the offscreen cold boot and
    heavy-f1 f300 against `$TMPDIR/b.app`, judged by pixel-diff counts;
  - paths only normal mode runs: one muted windowed run. PFIFO
    threading or locking is risky: it adds the debug-build normal-mode
    runs.

  Only the windowed and offscreen rows wait for the end of a batch.
- A perf claim is one A/B of about 5 min: `scripts/bench-det.py -n 4`
  (deterministic host cycles per frame, which shrugs off host load) for
  CPU, TCG and APU work, or the windowed `scripts/bench-abx.sh` for the
  renderer and real-time pacing, judged by its headroom lines when the
  receipt says CAPPED. Not both. Never wait for a cold box; quote the
  load. Skip soaks, extra pairs and multi-agent reviews unless the
  change is risky or the number will be published.
- Pre-release takes about 15 min on a clone of the CI universal zip
  (`docs/RELEASING-macos.md`). A new feature's heavy first validation
  is one-time and adds no standing gate.
- Commit one logical change as `<subsystem>: <short description>` plus a
  short body. Docs ride in the same commit: README for user-visible
  features only (harness interfaces go in docs/automation.md). No
  separate docs or skills bookkeeping commits, and no measurement logs
  in skills.
- Add an `XEMU_*` switch only for a normal-mode change that the
  deterministic goldens can't verify. No other legacy-path or opt-out
  hatches (owner decision 2026-10-15).

## Agents and workflows

The owner's standing request (2026-12-24): use a workflow for a task that
suits one, without asking, while ultracode stays off. That is the opt-in
the Workflow tool asks for. Pick the tier before a task's first tool call;
when in doubt, the lower one.

1. **Do it yourself:** anything of about 10 tool calls or fewer, a change
   in one subsystem, gates, benches, merges, releases, triage of one bug,
   and docs, memory, settings and handoff notes.
2. **One agent:** one side job that would flood this context (a census, a
   long log, a big diff to digest) or can run beside the main work.
3. **A workflow:** three or more independent pieces that each need tools:
   parallel implementation lanes, a repo-wide audit or sweep, rival
   hypotheses that each need their own build. Usually 3-8 agents; above
   10, propose it in one sentence and ask.

Text-only fan-out (reviews, classification, per-commit triage) goes to
API credits, not agents.

- Every spawn, `agent()` calls in workflows included (`agentType`; a
  script's `subagent_type` is silently ignored), is an
  `xemu-scout` (Sonnet, read-only: find, count, digest) or an
  `xemu-worker` (Opus: edit, build, measure). They get no skills, MCP
  servers or CLAUDE.md, so they start at ~6k tokens; general-purpose and
  untyped workflow agents carry all of it (~18k).
- The brief carries what they lack: the goal, the files, what is ruled
  out, the one or two `.claude/skills/xemu-internals/<topic>.md` to read,
  and for a lane the base sha. Never "load the skill" or "read CLAUDE.md".
- Lanes that edit code use worktree isolation, run
  `scripts/lane-setup.sh` first, and gate and commit their own work. This
  session snapshots the base before merging, merges, re-runs the gate
  once and does the offscreen, windowed and debug-build rows. At most 4
  lanes build at a time.
- No reviewer or verifier phase by default: the gate and a credits review
  of the merged commits (`diff: "<base sha>..HEAD"`, read before any push)
  cover it. Scripts catch a failed `agent()` call and carry on; results
  are short, with long evidence in a file.
- Launch a workflow in the turn of the request it serves: its agents are
  shown the latest user message and follow it over their brief.
- Growth costs more than startup: every call re-reads the whole context
  (in a sample of 150 agents, those past 200k tokens made 97% of the
  re-reads). Narrow briefs, two small agents over one long one; here too,
  grep a topic file before reading it, and send builds and long output to
  a log, printing the tail.

## Hard rules

- Scratch and clones go in `$TMPDIR`, never `/tmp`: it is on another
  volume, where every HDD or disc clone is a 2-3 GB copy.
- Never touch the personal setup (`~/Documents/Xemu`,
  `~/Library/Application Support/xemu`) or the `../fixtures` baselines.
  Never launch `dist/xemu.app` itself for tests; launch a clone.
- Never execute an xemu binary without `-config_path <scratch toml>`,
  not even `--version`, `-help` or a bare path left in a compound
  command: it boots the owner's config and HDD and re-saves the toml.
  Inspect a binary with `strings`/`otool`; launch it through
  `scripts/xemu_lease.py` or the bench scripts.
- Mute every test run (`[audio] volume_limit = 0`), or run it headless.
- `MVK_CONFIG_PREFILL_METAL_COMMAND_BUFFERS` stays `0`. Published tags
  are immutable.

## API credits

- `claude-credits` spends the plan's monthly Claude Platform credits,
  which sit apart from the subscription limits and expire each month.
  MCP `credits_review` asks Fable or Opus about files, a diff, images or
  text; `credits_bulk` runs one instruction over many items (batch is
  half price); `credits_job` and `credits_status` go with them. Workflow
  scripts use the CLI (`claude-credits review|bulk|job`). The API models
  have no tools.
- A Fable seat that hits the subscription's Fable limit sends its
  text-only or image-judging work to Fable on credits instead of falling
  back to Opus; work that needs tools still falls back to Opus (owner
  decision 2026-12-09).
- Spend them freely wherever they buy accuracy, without asking (owner
  decision 2026-12-10): unused credit expires. Fable at high effort takes
  2-5 min, so start a call first and run the local checks beside it.
  Standing uses:
  - every code commit the goldens row covers: a review of the working
    diff (`diff: "HEAD"`) with `role_file:
    .claude/credits/xemu-reviewer.md`, attaching the
    `.claude/skills/xemu-internals/` files for the subsystems it touches
    and the code around the change; read it before committing;
  - triage: a premise check of the leading hypothesis, with the log and
    the code, before the first experiment;
  - a merge diff (upstream or community) against the invariants, and
    each upstream commit against the fork hazards (`config_spec.yml`
    defaults, renamed `getenv` strings, 0F-map SSE opcodes that need
    xemu-strict-cpuid rows, nv2a leaf handlers) with `credits_bulk`;
  - a release's whole diff (`docs/RELEASING-macos.md`);
  - pgraph-tests DIFF images, shot diffs outside the KK bar, the rare
    new warnings among `build.log`'s ~1,000 known-noise ones, and
    players' logs against the code they name.
- A reply is an opinion: verify it against the code before acting on
  it. A failed or lapsed call never blocks a step: carry on without it,
  and don't claim it (a commit body, a release's Validation line).
- Game data in pieces is fine to send whenever it helps (owner decision
  2026-12-10): RAM excerpts and digests, logs, traces, disassembly,
  screenshots. Whole images stay home: the fixtures' ISO, qcow2, EEPROM,
  MCPX and flash BIOS, and full RAM dumps (the tool refuses them too).

## Skills (load on demand)

`xemu-operate` (build, run, test, ship), `xemu-internals` (invariants,
triage), `xemu-history` (dead ends, open work). Each `SKILL.md` is an
index or the common path; the topic files next to it hold the rest.
