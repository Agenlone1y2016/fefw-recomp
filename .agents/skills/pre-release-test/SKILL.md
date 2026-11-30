---
name: pre-release-test
description: >-
  Run structured pre-release regression and performance verification for fefw-recomp
  comparing the latest git release tag (base) against master HEAD (candidate) on
  either the local desktop PC or a remote Linux/SteamOS handheld (such as ROG Ally X)
  over SSH. Use this skill when preparing a release, verifying that merged fixes and
  optimizations work without regressions, testing feature toggles like FSR 3 frame
  generation on vs off, auditing logs against merged PRs, or generating verified
  performance metrics for release notes.
---

# Pre-Release Testing (`fefw-recomp`)

End-to-end verification before tagging a release: builds the latest release tag (base)
and `master` HEAD (candidate) from clean git worktrees, derives a change-aware A/B test
matrix from the merge commits between them, runs scripted performance routes on the
desktop PC or a remote handheld over SSH, audits metrics and logs against Pass/Warn/Fail
gates, checks merged PR fixes against the logs, and drafts copy-ready release-notes
metrics when clear wins exist.

Read [metrics-and-gates.md](./references/metrics-and-gates.md) for threshold tables,
metric caveats (Wine RAM discount, cap-limited scenes, FG vsync rules), subsystem check
mappings, and handheld SSH details.

## Hard Safety Rules

1. **Ask once up front before launching any game runs** (`AGENTS.md`): present the target
   device(s), planned variant matrix, routes, run count, and estimated duration, then
   **wait for a yes** so runs never unexpectedly take over the screen. Once the user
   approves the test session, execute the full matrix—plus any retries or diagnostic
   follow-up runs needed on the approved target(s)—without asking for permission again
   until the session ends or the user says otherwise.
2. **Always disable Switch 2 mouse controls and mouse capture**:
   `NXRT_INPUT_JC2_MOUSE=off NXRT_PLAY_CAPTURE_MOUSE=false`.
3. **Never touch protected personal installs** (check user-local notes such as
   `~/.gemini/GEMINI.md` for protected personal playthrough paths, and pass
   `--protected-dir` / `FEFW_PROTECTED_INSTALL` to `remote_ab.py` if set).
4. **Never commit personal paths or LAN IP addresses**: read machine-local paths (toolchain
   file, game install, local build/benchmark queue wrapper) and the handheld SSH address
   from user-local notes (`~/.gemini/GEMINI.md`) or ask the user at runtime.

---

## Step 1: Confirm Scope & Inventory Changes

1. Confirm with the user (or take from their request):
   - **Target**: `local` (this desktop PC), `remote` (ROG Ally X / handheld over SSH), or `both`.
   - **Refs**: base = latest git tag (`git tag --sort=-v:refname --list 'v*' | head -n 1`),
     candidate = `master` (or an explicit RC branch if requested).
2. Run the change inventory script to inspect every merge commit / PR since the latest tag:
   ```bash
   python3 -I .agents/skills/pre-release-test/scripts/release_audit.py changes \
     --head master \
     --out-json work/perf/release-changes.json \
     --out-md work/perf/release-changes.md
   ```
   (Pass `--base <tag>` to override the base tag.)
3. Inspect the output:
   - **ABI / `fefw.exe` check**: if `needs_exe_rebuild` is true (`NXRECOMP_ABI_VERSION` or
     `recomp/` changed), warn the user that a `fefw_rt.dll`-only swap is not sufficient
     and `fefw.exe` must also be built/tested.
   - **Recommended A/B matrix**: review the auto-proposed variants. Critically, when
     feature-gated paths changed (for example, **FSR 3 frame generation**), include **both**
     `fg-off` (`NXRT_DLSS_FRAME_GEN=0`) to guard core rendering against regressions **and**
     `fg-fsr3` (`NXRT_DLSS_FRAME_GEN=fsr3;NXRT_LATENCY_MODE=off`) so the actual FG
     improvement (`shown fps`, `interpolation ms`, `generation %`) is measured. Add
     `--cold` when ASTC/shader/pipeline changes landed, `leda_intro_short` when AV1/movie
     code changed, or a low-VRAM budget variant when VRAM/residency changed.
   - **Per-PR checklist**: note which merged PRs are log-verifiable vs non-runtime
     (launcher/Decky/UI/docs — verified via CI commands or manual smoke check instead).

---

## Step 2: Reuse Existing Game Binaries & Build Only What Changed + CI Checks

### How Existing Builds & Caches Are Reused

- **No relifting / no `fefw.exe` rebuild for normal releases**: When `needs_exe_rebuild`
  is `false` (`NXRECOMP_ABI_VERSION` and `recomp/` unchanged), **both** the desktop PC
  and the remote handheld reuse their existing built `fefw.exe`, `renhdrum.dll`,
  `fefw.sites`, `nup_dump`, `exefs`, `shader_cache`, and `upscalers` (hardlinked/reflinked
  or symlinked into isolated test dirs — never mutating the installed copy). Only the
  ~14 MB `fefw_rt.dll` runtime is built and swapped.
- **Cross-worktree `ccache` & cached deps for `fefw_rt.dll`**: Create temporary worktrees
  as **siblings** of the main checkout (`../fefw-rel-base`, `../fefw-rel-cand`) and keep
  each build dir at **depth 2** (`<worktree>/work/build-rtdll`). This matches `ccache`'s
  `base_dir` depth rule so unchanged C++ translation units hit `ccache` across worktrees
  and third-party archives reuse `NXRT_DEPS_DIR` (`~/.cache/nxrt/deps`), reducing each
  `fefw_rt.dll` build to seconds.
- **Reusing an already-built `fefw_rt.dll` (optional)**: If an existing build directory
  (e.g. `work/build-rtdll-master` or a previous release build) already matches the exact
  base tag or candidate SHA (verify via `fefw_build_id.h` / `git rev-parse`), you may
  reuse it directly (or pass it via `--build-a` / `--build-b` to `remote_ab.py`) and skip
  rebuilding that side.
- **When `recomp/` or `NXRECOMP_ABI_VERSION` *does* change (`needs_exe_rebuild: true`)**:
  Reflink-copy the existing game install (including `<game>/build/objcache/`) into an
  isolated test copy and run `game-build/release/fefw_build.py --game <copy>` so unchanged
  lifted modules hit `build/objcache/` instead of recompiling all lifted units from
  scratch. On remote handhelds, pass `--exe-a` / `--exe-b` to `remote_ab.py` to upload the
  rebuilt `fefw.exe` alongside `fefw_rt.dll`.

### Build Commands (Normal `fefw_rt.dll` Path)

1. Create clean detached **sibling** worktrees for `<base_tag>` and `<head_ref>` (one
   level up from the repo root so `<wt>/work/build-rtdll` stays at depth 2 for `ccache`):
   ```bash
   git worktree add --detach ../fefw-rel-base <base_tag>
   git worktree add --detach ../fefw-rel-cand <head_ref>
   ```
   *(If either worktree already exists from an earlier test run, reuse its `work/build-rtdll`
   incremental build directory and just `git -C ../fefw-rel-base checkout --detach <base_tag>`
   for an instant incremental Ninja + `ccache` build!)*
2. Configure (first time only) and build `fefw_rt` in each sibling worktree (routing
   compiles through any local build queue wrapper configured in user-local notes, and
   running `cmake`/`ninja` unsandboxed when the MSVC sysroot/deps live outside the
   workspace; see `AGENTS.md`):
   ```bash
   cmake -S game-build/fefw -B work/build-rtdll -G Ninja \
     -DCMAKE_BUILD_TYPE=Release \
     -DCMAKE_TOOLCHAIN_FILE=<path/to/win64-clang-cl.cmake> \
     -DFEFW_RT_DLL=ON -DNXRT_DAV1D_ASM=ON \
     -DNXRT_DEPS_DIR="$HOME/.cache/nxrt/deps"
   cmake --build work/build-rtdll --target fefw_rt -j $(nproc)
   ```
3. Verify PDB exports on both builds:
   ```bash
   python3 tools/symbolize.py --self-test <wt>/work/build-rtdll/fefw_rt.dll --llvm-bin /usr/bin
   ```
4. Run relevant non-game CI checks on the candidate worktree (`AGENTS.md`):
   - **Always**: Python checks (`python3 -m compileall -q recomp tools`, unit tests) and
     oracle hash lock (`python3 recomp/scripts/oracle_sums.py check`).
   - **If `runtime/` changed**: build & run `nxrt_tests.exe` under Wine
     (`WINEDEBUG=-all WINEDLLOVERRIDES=winedbg.exe=d wine work/build-tests/nxrt_tests.exe`).
   - **If `locales/` or `launcher/locales/` changed**:
     `node launcher/scripts/check-translations.mjs`, `python3 tools/check_menu_translations.py`,
     `python3 tools/check_menu_translations_test.py`.
   - **If `launcher/` changed**: `npm ci && npm run build` and
     `cargo fmt --check && cargo clippy --release --all-targets -- -D warnings && cargo test --release`.

---

## Step 3: Preflight & Explicit User Approval Gate

1. **If targeting a remote handheld (ROG Ally X over SSH)**, run the read-only preflight
   first (never launches the game; needs unsandboxed SSH/network):
   ```bash
   python3 .agents/skills/pre-release-test/scripts/remote_ab.py \
     --host <user@host> --preflight
   ```
   Check the preflight output:
   - `HAS_EXE=1`, `HAS_INI=1`, `HAS_PYTHON3=1`, and `HAS_FSR_FG=1` (if testing FSR 3 FG).
   - `WAYLAND_DISPLAY` or `DISPLAY` is populated (if empty, ask the user to wake/unlock
     the handheld in Desktop Mode or Game Mode).
   - `AC_ONLINE=1` (if on battery, remind the user to plug in and lock TDP profile so
     A/B numbers don't drift).
   - `CONTROLS_VSYNC`: if `1` while testing frame generation (`fg-fsr3`), note that vsync
     can cap or pause FG; ask whether to test with a temporary `controls.ini` copy
     (`NXRT_PLAY_CONTROLS`) with `vsync = 0` or keep current settings.
2. **Present the benchmark plan and WAIT for a single session approval**:
   - Target device(s) and hardware/display mode
   - Base (`<base_tag>`) vs Candidate (`<head_ref>`)
   - Exact matrix: each variant, env overrides (`--a`/`--b`), routes, `--runs N` (typically
     `3`, or `2` on slower handhelds if the user prefers faster turnaround), `--cold` if any
   - Total game launches (`2 * runs` per route/variant) and estimated wall-clock time
     (typical single run: `dagsion` ~70 s, `battle` ~65 s, `leda_intro_short` ~95 s,
     `fefw_map` ~60 s; add ~15–30 s cooldown/overhead per run).
   - Once the user says yes, run all approved variants, retries, and follow-up diagnostic
     runs on the approved target(s) uninterrupted until the session finishes or the user
     says stop (only re-ask if adding a different target device).

---

## Step 4: Execute the A/B Matrix

Store all release-test outputs under one timestamped folder:
`work/perf/release-<base_tag>-to-<head_sha>/<target>/<variant>/`.

### Option A: Local Desktop PC

If your machine-local rules (e.g. `~/.gemini/GEMINI.md`) define a local build/benchmark
queue wrapper, stage and submit each variant through that wrapper (passing the base tag
and candidate build directories, `--names <base_tag> <cand_label>`, routes, `--runs 3`,
`--stats 300`, `--a`/`--b` variant env overrides, and `--out`) and start the queue only
after user approval.

Otherwise, stage two isolated play directories (hardlinking `fefw.exe`/`renhdrum.dll`/
`fefw.sites`, symlinking read-only game data, and placing base vs candidate `fefw_rt.dll`)
and run `tools/perf/ab_run.py` directly:
```bash
NXRT_INPUT_JC2_MOUSE=off NXRT_PLAY_CAPTURE_MOUSE=false \
python3 tools/perf/ab_run.py \
  --exe-a <base_play_dir>/fefw.exe --exe-b <cand_play_dir>/fefw.exe \
  --ini <path/to/fefw.ini> \
  --names <base_tag> <cand_label> \
  --route work/perf/routes/dagsion.tt --save-dir work/perf/saves/dagsion \
  --runs 3 --stats 300 \
  --a "<env_for_variant>" --b "<env_for_variant>" \
  --out work/perf/release-<base_tag>-to-<head_sha>/desktop/<variant>/dagsion
```
(Fallback if local `work/perf/routes/*` are absent: `tools/perf/routes/fefw_map.tt`, see
`docs/PERF_ROUTES.md`.)

### Option B: Remote Handheld (ROG Ally X over SSH from this PC)

Run [remote_ab.py](./scripts/remote_ab.py) once per route/variant (needs unsandboxed SSH):
```bash
python3 .agents/skills/pre-release-test/scripts/remote_ab.py \
  --host <user@host> \
  --build-a <base_wt>/work/build-rtdll \
  --build-b <cand_wt>/work/build-rtdll \
  --names <base_tag> <cand_label> \
  --label "<route>-<variant>" \
  --target-name ally-x \
  --route work/perf/routes/dagsion.tt \
  --save-dir work/perf/saves/dagsion \
  --runs 3 --stats 300 \
  --a "<env_for_variant>" --b "<env_for_variant>" \
  --out work/perf/release-<base_tag>-to-<head_sha>/ally-x/<route>-<variant> \
  --audit
```
`remote_ab.py` stages isolated `play-base` and `play-cand` directories on the handheld
(reflinking binaries/caches, symlinking read-only RomFS/upscalers, never modifying the
base install), runs `ab_run.py` with mouse capture disabled, pulls all logs + `report.md`
back to this PC, and runs `release_audit.py analyze` when `--audit` is passed.

---

## Step 5: Audit Metrics, Hitches, Memory, and Logs

1. For every route/variant output folder (desktop runs, or remote runs without `--audit`),
   run `release_audit.py analyze`:
   ```bash
   python3 -I .agents/skills/pre-release-test/scripts/release_audit.py analyze \
     --a <dir>/<base_tag>_*.log \
     --b <dir>/<cand_label>_*.log \
     --names <base_tag> <cand_label> \
     --label "<route>-<variant>" \
     --target <desktop|ally-x> \
     --out-json <dir>/audit.json \
     --out-md <dir>/audit.md
   ```
2. If any hitch regression or slow-frame anomaly appears, drill in with existing tools:
   ```bash
   python3 -I tools/perf/hitch_report.py <dir>/<base_tag>_1.log <dir>/<cand_label>_1.log --min-ms 50
   python3 -I tools/perf/hitch_detail.py <dir>/<cand_label>_1.log --min-ms 50
   ```
3. Combine all variants into one master pre-release summary:
   ```bash
   python3 -I .agents/skills/pre-release-test/scripts/release_audit.py summarize \
     --reports work/perf/release-<base_tag>-to-<head_sha>/*/*/audit.json \
     --changes work/perf/release-changes.json \
     --out-md work/perf/release-<base_tag>-to-<head_sha>/SUMMARY.md
   ```

---

## Step 6: Cross-Check Merged PRs Against Candidate Logs

Using `work/perf/release-changes.md` and the pulled candidate logs:
1. Verify every `must_not_see` regression signature is absent across all candidate logs
   (and inspect the `Log Health Diff` section of `audit.md` for any NEW `E`/`W` templates).
2. Verify every feature/fix `must_see` activation line appears in the matching variant's
   candidate logs (e.g., FSR 3 FG swapchain + async compute + `shown fps` + HUD-less
   capture in `fg-fsr3`, GPU ASTC speed/cache lines, HDR monitor detection, VMA pools /
   residency census).
3. For merged PRs that cannot be verified by automated route logs (launcher UI, Decky
   plugin, translations, specific crash triggers like corrupt `.zst` RomFS), record them
   explicitly as verified by CI unit tests or pending manual check — never overclaim.

---

## Step 7: Report Verdict, Release-Notes Metrics, and Clean Up

1. Deliver a concise final summary with:
   - **Overall Verdict**: `GO` (`PASS`), `GO WITH NOTES` (`WARN` — explain noise/caveats),
     or `NO-GO` (`FAIL` — name exact regression or log failure).
   - **Key Metric Deltas** per target & variant (FPS, 1% low, shown FPS / FG interp ms,
     hitches, RAM delta, VRAM peak / VMA fragmentation).
   - **PR Log Audit Summary** (confirmed active/fixed, unresolved issues, non-log items).
   - **Release-Notes Candidate Bullets**: include only verified, non-overlapping wins
     (`*` in `audit.md`), stating hardware, resolution, upscaler/FG setting, scene, and
     `base -> candidate` figures. Omit noisy (<3–5% or overlapping spread) or cap-limited
     numbers.
2. Clean up temporary release worktrees (or keep `../fefw-rel-base` and
   `../fefw-rel-cand` around for instant incremental Ninja rebuilds on the next release;
   `work/perf/release-*` reports always stay in the main repo):
   ```bash
   git worktree remove ../fefw-rel-base
   git worktree remove ../fefw-rel-cand
   ```
