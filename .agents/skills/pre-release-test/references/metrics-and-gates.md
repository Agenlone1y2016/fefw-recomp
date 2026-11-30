# Pre-Release Metrics, Regression Gates, and Hardware Notes

Reference companion to [SKILL.md](../SKILL.md).

## 1. Metrics Collected by `release_audit.py analyze`

All metrics come directly from `fefw.log` produced during `tools/perf/ab_run.py --stats 300` runs.

### Per-Scene Frame Rate, Pacing, and Render/GPU

| Metric | Log Source | Direction | Notes |
|---|---|---|---|
| `mean fps` | `hitch: scene '...'` | higher is better | Watch for FPS caps (`30`/`60`/`120`): if both sides sit at the cap, check `GPU ms/frame`, `replay ms/frame`, and `1% low fps` instead. |
| `1% low fps` | `hitch: scene '...'` | higher is better | Key stutter/pacing indicator; noisier inside `*_load` scenes than steady `*_still`/`*_walk`/`*_rotate`/`*_camera` scenes. |
| `median frame ms` | `hitch: scene '...'` | lower is better | Stable frame-time baseline. |
| `worst frame ms` | `hitch: scene '...'` | lower is better | Single worst hitch in the scene. |
| `frames > 25 ms`, `> 50 ms`, `> 2x median` | `hitch: scene '...'` | lower is better | Hitch count inside the measured scene. |
| `render replay ms/frame` | `hitch: scene '...'` | lower is better | CPU render-thread replay cost. |
| `replay ms / 1k draws`, `descriptor sets us/draw`, `draws/frame` | `nvn.rstats:` (`--stats 300`) | lower is better (`draws` neutral) | Isolates CPU draw-submission efficiency independent of scene draw count. |
| `GPU ms/frame`, `GPU ms/frame p99` | `nvn.gpustats:` (`--stats 300`) | lower is better | True GPU frame time — stays informative even when FPS is capped. |

### Per-Scene Frame Generation (when active)

| Metric | Log Source | Direction | Notes |
|---|---|---|---|
| `FG game fps` | `framegen: FSR 3:` or DLSS-G line | higher is better | Underlying rendered game FPS while FG is active. |
| `FG shown fps` | `framegen: FSR 3:` or DLSS-G line | higher is better | Actual presented FPS (swapchain presents, including generated frames). Primary metric for FSR 3 / DLSS-G improvements. |
| `FG generated %` | `generation on U of V frames` | higher is better | Drops below ~95–100% in steady gameplay indicate pacing drops, missing motion/depth, or vsync pausing. |
| `FSR 3 interp ms` (avg & max) | `framegen: FSR 3 GPU time` | lower is better | GPU cost of FSR 3 interpolation (`[dlss] frame_gen_gpu_time = 1`, default on). |
| `FSR 3 prepare ms` | `framegen: FSR 3 GPU time` | lower is better | GPU cost of FFX prepare pass. |
| `DLSS-G Reflex ms`, `DLSS-G GPU ms` | `framegen: ... Reflex sim start -> GPU end` | lower is better | NVIDIA DLSS Frame Generation latency and GPU time. |

### Whole-Run Hitches, RAM, VRAM, and Boot

| Metric | Log Source | Direction | Notes |
|---|---|---|---|
| `boot to first frame (s)` | `boot: timeline` | lower is better | Start-up time through Vulkan init, shader pack read, RomFS, and first frame. |
| `gameplay hitches >= 50 ms` / `>= 100 ms` | `hitch: frame N took X ms` (after `t=15s`, outside loading) | lower is better | Paired with cause breakdown (`hitch_report.py` classification) to pinpoint render vs game vs GPU causes. |
| `loading hitches >= 100 ms` | `hitch: frame N took X ms` (during loading) | lower is better | Tracks loading-screen upload/compile stalls. |
| `RAM peak footprint (GB)` | `memory: footprint ... (peak X.XX GB)` | lower is better | Host private commit minus GPU discount. **Caveat**: on NVIDIA under Wine/Proton, GPU discount can exceed private commit so `footprint` logs `0.00 GB` after boot — always check `RAM system delta (GB)` alongside it. |
| `RAM system delta (GB)` | `memory: system: RAM X.X GB free of Y.Y GB` | lower is better | `initial_free - min_free` over the run; works reliably on both desktop NVIDIA Wine and AMD RADV handhelds. Slightly sensitive to background host apps. |
| `Commit system delta (GB)` | `memory: system: ... commit X.X GB free` | lower is better | System-wide commit delta over the run. |
| `pinned RAM slabs (MiB)` | `nvn.census: loaded ... pool imports:` | lower is better | Host RAM pinned in shared host-import slabs. |
| `VRAM OS in-use peak (GB)` & `% of OS budget` | `memory: system: ... video memory: X.XX GB in use of a Y.YY GB budget` | lower is better | OS-reported (`VK_EXT_memory_budget`) process VRAM peak. Crossing 95% risks PCIe paging and FPS collapse. |
| `VRAM driver allocs peak (GB)` | `memory: system: ... driver allocations` | lower is better | Total driver allocations across heaps. |
| `VMA allocator taken` / `handed out` | `memory: system:` & `nvn.census: loaded ... allocator:` | lower is better | Difference is fragmentation (`free inside the blocks`, reported in MiB and `%`). |
| `census video images` / `buffers` / `pool mirrors` | `nvn.census: loaded` | lower is better | Steady-state VRAM breakdown after loading completes. |

### Cutscene / AV1 Metrics (when `leda_intro*` runs)

| Metric | Log Source | Direction |
|---|---|---|
| `video fps` | `movie: stats:` | higher / target |
| `video decode ms/pkt` & `slowest decode ms` | `movie: stats:` | lower is better |
| `video starved frames` | `movie: stats:` | lower is better (`0` ideal) |

---

## 2. Default Pass / Warn / Fail Regression Thresholds

Defaults inside `release_audit.py` (`DEFAULT_THRESHOLDS`; override with `--thresholds <file.json>`):

| Category | WARN | FAIL | Gate Notes |
|---|---|---|---|
| Scene `mean fps` | `<= -3.0%` | `<= -5.0%` | Ignore if both sides are pinned at an FPS cap. |
| Scene `1% low fps` (steady) | `<= -5.0%` | `<= -10.0%` | On `*_load` / `*_transition` scenes, `<= -10%` triggers WARN only (higher natural variance). |
| Scene `GPU ms/frame` | `>= +5.0%` | `>= +10.0%` | Primary GPU cost signal on cap-limited scenes. |
| Scene `render replay ms/frame` | `>= +5.0%` | `>= +10.0%` | Primary CPU render-thread signal. |
| Scene `FG shown fps` | `<= -3.0%` | `<= -5.0%` | Only evaluated when FG is active. |
| Scene `FSR 3 interp ms` | `>= +8.0%` | `>= +15.0%` | Only evaluated when FSR 3 FG GPU timing is logged. |
| Scene `worst frame ms` | `>= +15%` AND `>= +10 ms` | — | Gated by absolute +10 ms so 10 ms -> 12 ms does not spam warnings. |
| Gameplay hitches `>= 50 ms` | `>= +3` hitches | — | Median count across runs. |
| Gameplay hitches `>= 100 ms` | — | `>= +2` hitches | Any jump of 2+ severe gameplay hitches fails the gate. |
| VRAM OS peak / VMA taken peak | `>= +8%` AND `>= +0.25 GB` | `>= +15%` AND `>= +0.50 GB` | Absolute floor avoids false positives on tiny shifts. |
| RAM system delta | `>= +10%` AND `>= +0.50 GB` | — | Advisory because host background processes share system RAM. |
| Hard log failures | — | Any occurrence | Route didn't pass, freeze watchdog, memory limit, device lost, OOM, zstd trap, FG/upscaler init failure, unknown ini setting warning, crash, or any **new** `E` log template absent from baseline. |
| Soft log warnings | Any **new** warning | — | `vk.memory: allocation failed`, VRAM >= 95% budget, RAM > 75% limit, residency auto-disabled, FG paused by vsync, GPU ASTC fallback to CPU. |

---

## 3. Change-Driven Variant Matrix Guide

When `release_audit.py changes` detects commits in a subsystem, pair these A/B configurations:

| Changed Subsystem | Recommended Variant(s) | Key Env Overrides (`--a` and `--b`) | Primary Metrics to Inspect |
|---|---|---|---|
| **FSR 3 / Frame Gen** (`framegen_ffx.cpp`, `ffx_device_proc.h`, `temporal_ffx.cpp`) | `fg-off` **AND** `fg-fsr3` | `fg-off`: `NXRT_DLSS_FRAME_GEN=0`<br>`fg-fsr3`: `NXRT_DLSS_FRAME_GEN=fsr3;NXRT_LATENCY_MODE=off` | `fg-off`: core FPS/hitches.<br>`fg-fsr3`: `FG shown fps`, `FG generated %`, `FSR 3 interp ms`, `1% low fps`, HUD-less capture active. |
| **DLSS / DLSS-G** (desktop RTX only) | `fg-off` **AND** `fg-dlss` | `fg-dlss`: `NXRT_DLSS_UPSCALER=dlss;NXRT_DLSS_FRAME_GEN=dlss` | `FG shown fps`, `DLSS-G Reflex ms`, `DLSS-G GPU ms`, zero `last API error`. |
| **VRAM / VMA / Residency / Pool Mirrors** | `default` + optional `vram-pressure` (desktop) or **Ally X** run | `vram-pressure`: `NXRT_DLSS_FRAME_GEN=0;NXRT_GFX_RESIDENCY_TEST_BUDGET_MB=3072` | `VRAM OS in-use peak`, `census VMA taken`, `census VMA fragmentation (%)`, `census pool mirrors`, zero OOM/eviction hitches. |
| **ASTC / Texture Prep / Shaders / Pipelines** | `default` + optional `cold-cache` | `--cold` (isolated `pipeline_cache`/`keys`/`order` + fresh `NXRT_NVN_SPIRV_SALT`) | `dagsion_load` worst frame ms, `hitch_ld100_cnt`, `nvn.texprep` stats, GPU ASTC rate/cache lines. |
| **AV1 / Movies** | Add `leda_intro_short` (or `leda_intro`) route | — | `video fps`, `video decode ms/pkt`, `slowest decode ms`, `video starved frames == 0`. |
| **HDR / Monitor / Display** | `default` (on HDR monitor if available) | — | `gfx: HDR:` startup detection line, `boot: timeline`, no unknown config warnings. |

### Handling `vsync` When Testing Frame Generation

`[display] vsync` lives in `controls.ini` (not a standalone `NXRT_DISPLAY_VSYNC` env var).
If `controls.ini` has `vsync = 1`, frame generation may cap at half the refresh rate or log
`framegen: frame generation paused`. To test FG uncapped without editing the user's real
`controls.ini`:
1. Copy `controls.ini` to a temporary file inside the run output directory (e.g.
   `controls_novsync.ini`) and set `vsync = 0`.
2. Pass `NXRT_PLAY_CONTROLS=<Z:/path/to/controls_novsync.ini>` in both `--a` and `--b`.

---

## 4. ROG Ally X / CachyOS Handheld SSH Testing Notes

- **Never put the device's LAN IP address in committed files.** Look up the SSH target in
  user-local notes (`~/.gemini/GEMINI.md`) or pass `--host user@ip` / `FEFW_REMOTE_HOST`.
- **Power & thermal consistency**:
  - Plug the handheld into AC power (`AC_ONLINE=1` in preflight) and keep a fixed TDP
    profile (e.g. 25 W / 30 W Turbo or 15 W Performance — note which TDP was used in the
    report!) so battery saving or thermal swings do not bias A vs B.
  - Because `ab_run.py` alternates `A B, B A, A B`, slow thermal drift averages out, but
    avoid switching TDP profiles mid-run.
- **Display session over SSH**:
  - `remote_ab.py --preflight` checks `systemctl --user show-environment` and
    `/run/user/$(id -u)/` for `gamescope-0`, `wayland-0`, and `:0`.
  - **Desktop Mode** (KDE Wayland) is usually simplest for unattended multi-run A/B
    sessions; keep the screen awake/unlocked (disable auto-sleep during the run).
  - **Game Mode** (`gamescope`) works when `WAYLAND_DISPLAY=gamescope-0` is active and
    the display is awake; note that opening the Steam/QAM overlay pauses the game
    (`pause_unfocused` / Decky pause) and can stall a scripted route!
- **Isolation**: `remote_ab.py` always stages separate `play-base` and `play-cand`
  folders under `~/Games/fefw-test-bench` using hardlinks/reflinks and symlinks to the
  existing `~/Games/fefw-recomp` install, and passes `--save-dir` copies per run. The
  handheld's personal install and saves are never modified.
- **Runtime expectations on Ally X (Ryzen Z1 Extreme / RADV PHOENIX)**:
  - Runs at `1920x1080` from `960x540` with FSR 3 (and FSR 3 FG when enabled) — unlike a
    high-end RTX desktop, Ally X is GPU/bandwidth-bound (~35–45 game fps in Dagsion,
    ~70–85 shown fps with FSR 3 FG) and uses unified memory (~15.3 GB RAM / 10.4 GB
    device-local heap), making it ideal for verifying both FSR 3 FG gains and low-VRAM /
    UMA memory changes.

---

## 5. Writing Release-Notes Performance Metrics

Include a metric in release notes **only** when:
1. It improved by at least ~5% (or a meaningful absolute drop, e.g. >= 100 ms off load
   hitches or >= 0.5 GB off VRAM), **and**
2. With `n >= 2` alternating runs, the `[min..max]` ranges of Base and Candidate do **not**
   overlap (marked `*` in `release_audit.py analyze` output), **and**
3. Neither side had setup mismatches, route failures, or cap-limited FPS distortions.

Always include full reproducibility context in the bullet:
- **Hardware** (GPU + platform, e.g. `ROG Ally X (RADV PHOENIX)` or `RTX 4070 Linux/Proton`)
- **Settings** (output resolution, upscaler, frame gen on/off, TDP if handheld)
- **Scene & sample count** (e.g. `Dagsion street walk, n=3 alternating`)
- **Exact Base -> Candidate numbers and % change** (e.g. `shown FPS 71.2 -> 82.4 (+15.7%), FSR 3 interpolation 6.42 -> 5.05 ms (-21.3%)`)
