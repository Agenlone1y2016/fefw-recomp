#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Pre-release change analyzer, A/B metrics/log auditor, and report aggregator.

Subcommands:
  changes    Inspect commits/PRs between a base git tag and candidate ref,
             check ABI/exe compatibility, recommend an A/B test matrix, and
             build a per-PR log verification checklist.
  analyze    Compare baseline (A) and candidate (B) fefw.log files across FPS,
             1% low, frame pacing, hitches + causes, render/GPU stats, FSR 3 /
             DLSS-G frame generation, AV1 movies, RAM, VRAM/VMA allocator, boot
             timeline, and log health (new/resolved errors & warnings), with
             Pass/Warn/Fail gates and release-notes candidate bullets.
  summarize  Combine multiple `analyze --out-json` outputs (e.g. multiple routes,
             FG off/on variants, desktop + handheld) into one pre-release report.
"""
from __future__ import annotations

import argparse
import collections
import datetime
import json
import math
import re
import statistics
import subprocess
import sys
from pathlib import Path
from typing import Any

# ---------------------------------------------------------------------------
# Regexes matching runtime log lines (kept in sync with tools/perf/*.py)
# ---------------------------------------------------------------------------

RE_TS = re.compile(r"^\[\s*([0-9.]+)\s+([EWIDT])\s+t\d+\s+([^\]]*)\]\s*(.*)$")
RE_TS_ONLY = re.compile(r"^\[\s*([0-9.]+)\s")

RE_SCENE_BEGIN = re.compile(r"hitch: scene '([^']*)' begins at frame (\d+)")
RE_SCENE = re.compile(
    r"hitch: scene '([^']*)': (\d+) frames in ([0-9.]+) s(?: \(tail of a longer scene\))?: "
    r"mean ([0-9.]+) fps, 1% low ([0-9.]+) fps, worst ([0-9.]+) ms, "
    r"(\d+) over 25 ms, (\d+) over 50 ms, (\d+) over 2x the median \(([0-9.]+) ms\); "
    r"render thread ms/frame: replay ([0-9.]+), present ([0-9.]+) \(limiter ([0-9.]+)\), idle ([0-9.]+)"
)
RE_SCRIPT_SCENE_START = re.compile(r"script: SCENE start (.+)$")
RE_SCRIPT_SCENE_END = re.compile(r"script: SCENE end (.+)$")
RE_WINDOW = re.compile(
    r"hitch: (\d+) frames in ([0-9.]+) s: mean ([0-9.]+) fps, 1% low ([0-9.]+) fps, "
    r"worst ([0-9.]+) ms, (\d+) over 2x the median(?: \(([0-9.]+) ms\))?"
)
RE_SLOW_FRAME = re.compile(r"hitch: frame (\d+) took ([0-9.]+) ms \(t=([0-9.]+) s\)")
RE_RSTATS = re.compile(
    r"nvn\.rstats: (\d+) frames: replay ([0-9.]+) ms/frame = draw setup ([0-9.]+) .*?\| "
    r"(\d+) draws/frame.*?per draw us:.*? sets ([0-9.]+)"
)
RE_GPU = re.compile(
    r"nvn\.gpustats: (\d+) frames: GPU ms/frame avg ([0-9.]+) p50 ([0-9.]+) p90 ([0-9.]+) p99 ([0-9.]+)"
)
RE_MOVIE = re.compile(
    r"movie: stats: packets (\d+), pictures (\d+), frames acquired (\d+), released (\d+)"
    r"(?:, empty \d+ \(starved (\d+)\), skipped (\d+)\))?"
    r"; decode ([0-9.]+) ms per packet \(slowest ([0-9.]+)\) over (\d+)"
)

# Frame generation lines (runtime/src/gfx/extras/framegen.cpp & framegen_ffx.cpp)
RE_FSR3_FPS = re.compile(
    r"framegen: FSR 3: ([0-9.]+) game fps, ([0-9.]+) shown fps \(swapchain presents\), "
    r"generation on (\d+) of (\d+) frames"
)
RE_FSR3_GPU = re.compile(
    r"framegen: FSR 3 GPU time over (\d+) frames: interpolation ([0-9.]+) ms \(max ([0-9.]+)\), "
    r"prepare (?:([0-9.]+) ms \(max ([0-9.]+)\)|([^\s,]+))"
)
RE_DLSSG_FPS = re.compile(
    r"framegen: ([0-9.]+) game fps, ([0-9.]+) shown fps, generation on (\d+) of (\d+) frames, "
    r"status (\d+), last API error (-?\d+), Reflex sim start -> GPU end ([0-9.]+) ms, "
    r"GPU frame ([0-9.]+) ms \((\d+) frames\)"
)

# RAM & VRAM lines (runtime/src/diag/memguard.cpp & nvn_replay.cpp / video_alloc_stats.h)
RE_MEM_FOOTPRINT = re.compile(
    r"memory: footprint ([0-9.]+) GB \(peak ([0-9.]+) GB, limit ([0-9.]+) GB\)"
)
RE_MEM_SYSTEM = re.compile(
    r"memory: system: RAM ([0-9.]+) GB free of ([0-9.]+) GB, commit ([0-9.]+) GB free of ([0-9.]+) GB"
    r"(?:; video memory: ([0-9.]+) GB in use of a ([0-9.]+) GB budget \(([^,]+), heap ([0-9.]+) GB\), "
    r"driver allocations ([0-9.]+) GB; allocator on that heap: ([0-9.]+) GB taken, ([0-9.]+) GB handed out)?"
)
RE_CENSUS_VIDMEM = re.compile(
    r"nvn\.census: ([^:]+): video memory: images (\d+) / ([0-9.]+) MiB, "
    r"buffers (\d+) / ([0-9.]+) MiB \(device-local\), driver allocations (\d+) / ([0-9.]+) MiB"
)
RE_CENSUS_ALLOC = re.compile(
    r"nvn\.census: ([^:]+): allocator: video heap (\d+) blocks / ([0-9.]+) MiB taken, "
    r"(\d+) allocations / ([0-9.]+) MiB handed out, ([0-9.]+) MiB free inside the blocks "
    r"\((\d+)%"
)
RE_CENSUS_POOL_IMPORTS = re.compile(
    r"nvn\.census: ([^:]+): pool imports: (\d+) pools; host imports ([0-9.]+) MiB, "
    r"in shared \d+ MiB slabs ([0-9.]+) MiB \((\d+) slabs, ([0-9.]+) MiB of RAM pinned\); "
    r".*?mirrors (\d+), ([0-9.]+) MiB of video memory"
)
RE_BOOT_TIMELINE = re.compile(
    r"boot: timeline, seconds since start.*?first frame ([0-9.]+) \(\+[0-9.]+\); longest step: (.*)"
)
RE_CONFIG = re.compile(r"config: \[(\w+)\] (\w+) = (.*) \((env|ini|default)\)$")
RE_RUNTIME_VER = re.compile(r"runtime: fefw ([^\s]+)(?: \(([^)]+)\))? starting")
RE_GPU_NAME = re.compile(r"nvn\.gpu: NVN back end up on ([^(]+?)(?: \(|$)")
RE_GFX_GPU = re.compile(r"gfx: using GPU \d+: ([^(]+?)(?: \(|$)")
RE_CPU_INFO = re.compile(r"boot: CPU: ([^:]+): (\d+) cores.*RAM ([0-9.]+) GB")

SETUP_PATTERNS = [
    ("runtime", RE_RUNTIME_VER, lambda m: f"{m.group(1)} ({m.group(2)})" if m.group(2) else m.group(1)),
    ("gpu", RE_GPU_NAME, lambda m: m.group(1).strip()),
    ("gpu", RE_GFX_GPU, lambda m: m.group(1).strip()),
    ("cpu_build", re.compile(r"boot: fefw\.exe build: (\S+)"), lambda m: m.group(1)),
    ("output", re.compile(r"fefw: render config 0: output (\d+x\d+) from (\d+x\d+)"), lambda m: f"{m.group(1)} from {m.group(2)}"),
    ("hdr", re.compile(r"gfx: HDR: mode (\d+), scene (\w+), wanted output (\w+)"), lambda m: f"{m.group(3)} (scene {m.group(2)})"),
    ("upscaler", re.compile(r"nvn\.dlss: network \d+: first evaluation, ([^:]+):"), lambda m: m.group(1).strip()),
    ("dlss_model", re.compile(r"dlss: (?:DLSS|DLAA): mode (\w+), model preset (\w+)"), lambda m: f"{m.group(1)}, preset {m.group(2)}"),
    ("framegen", re.compile(r"framegen: (FSR 3 frame generation: amd_fidelityfx_vk\.dll loaded|DLSS Frame Generation available)"), lambda m: "FSR 3" if "FSR 3" in m.group(1) else "DLSS-G"),
    ("ultrawide", re.compile(r"fefw: ultrawide: output (\d+x\d+)"), lambda m: m.group(1)),
    ("astc_gpu", re.compile(r"ASTC textures are decoded and encoded on the GPU"), lambda _m: "gpu"),
    ("astc_gpu", re.compile(r"ASTC textures are transcoded on the CPU"), lambda _m: "cpu"),
]

# Hard failures (any occurrence in candidate triggers FAIL)
HARD_FAIL_PATTERNS = [
    (re.compile(r"tt: run ended: (fail|error)"), "scripted route failed or errored"),
    (re.compile(r"watchdog: FREEZE"), "freeze watchdog triggered"),
    (re.compile(r"MEMORY LIMIT EXCEEDED"), "host memory limit exceeded"),
    (re.compile(r"VK_ERROR_DEVICE_LOST"), "Vulkan device lost (VK_ERROR_DEVICE_LOST)"),
    (re.compile(r"VK_ERROR_OUT_OF_DEVICE_MEMORY|out of video memory"), "out of video memory"),
    (re.compile(r"zstd decompression stuck in error loop"), "zstd decompression error loop trap"),
    (re.compile(r"framegen: FSR 3 frame generation: (?:LoadLibrary.*failed|the swapchain.*not made|context .* was not made|configure failed|prepare failed)"), "FSR 3 frame generation initialization/runtime failure"),
    (re.compile(r"framegen: slDLSSGSetOptions failed|framegen: slSetConstants failed|framegen: slSetTagForFrame failed"), "DLSS-G runtime failure"),
    (re.compile(r"sl\.interposer\.dll is missing"), "Streamline DLLs missing"),
    (re.compile(r"is not a known setting and was not read|is not a setting in \["), "unknown/misplaced ini setting warning"),
    (re.compile(r"FATAL|CRASH REPORT|unhandled exception|access violation", re.IGNORECASE), "fatal error or crash in log"),
]

# Soft warnings (flagged in report, do not auto-fail unless regressed or specific to PR)
SOFT_WARN_PATTERNS = [
    (re.compile(r"vk\.memory: allocation failed"), "vk.memory allocation failure"),
    (re.compile(r"video memory is at (\d+)% of the OS budget"), "VRAM exceeded 95% of OS budget"),
    (re.compile(r"footprint .* is past 75% of the .* limit"), "RAM footprint exceeded 75% limit"),
    (re.compile(r"textures are no longer demoted"), "texture residency auto-disabled"),
    (re.compile(r"framegen: frame generation paused"), "frame generation paused (vsync/refresh constraint)"),
    (re.compile(r"framegen: \[dlss\] frame_gen = fsr3, but .*"), "FSR 3 framegen requested but DLL missing"),
    (re.compile(r"framegen: FSR 3 frame generation needs 3 queues"), "FSR 3 framegen disabled (insufficient Vulkan queues)"),
    (re.compile(r"GPU ASTC transcode is not used on"), "GPU ASTC self-test/init fell back to CPU"),
    (re.compile(r"AudioRenderer: slow frame"), "AudioRenderer slow frame"),
    (re.compile(r"hitch: no frame presented in the last"), "long frame-present stall (window unfocused/paused or hang)"),
]

# Known harmless/noisy warning substrings to label as expected background noise in diffs
EXPECTED_NOISE_PATTERNS = [
    re.compile(r"streamline.*ota\.cpp.*Failed to open manifest file"),
    re.compile(r"streamline.*processPluginHooks.*Hook sl\.common:Vulkan:"),
    re.compile(r"streamline.*getOptimalSettings.*returns invalid size"),
    re.compile(r"nvn\.gpu: not implemented, skipped: statistics counters"),
    re.compile(r"hitch: frame \d+ took "),
    re.compile(r"CopyTextureToTexture with mirror flags"),
    re.compile(r"platform: XInput has a controller that SDL does not list"),
]


# ---------------------------------------------------------------------------
# Default regression thresholds
# ---------------------------------------------------------------------------

DEFAULT_THRESHOLDS: dict[str, float] = {
    "fps_warn_pct": -3.0,            # mean fps drop (%)
    "fps_fail_pct": -5.0,
    "low1_warn_pct": -5.0,           # 1% low fps drop (%)
    "low1_fail_pct": -10.0,
    "gpu_ms_warn_pct": 5.0,          # GPU ms/frame rise (%)
    "gpu_ms_fail_pct": 10.0,
    "replay_ms_warn_pct": 5.0,       # render thread replay ms rise (%)
    "replay_ms_fail_pct": 10.0,
    "fg_shown_fps_warn_pct": -3.0,   # FG shown fps drop (%)
    "fg_shown_fps_fail_pct": -5.0,
    "fg_interp_ms_warn_pct": 8.0,    # FSR 3 interp ms rise (%)
    "fg_interp_ms_fail_pct": 15.0,
    "worst_ms_warn_pct": 15.0,       # worst frame ms rise (%), gated by min delta ms
    "worst_ms_min_delta_ms": 10.0,
    "hitch_gp50_warn_delta": 3.0,    # extra gameplay hitches >=50ms
    "hitch_gp100_fail_delta": 2.0,   # extra gameplay hitches >=100ms
    "vram_warn_pct": 8.0,            # VRAM peak rise (%), gated by min delta GB
    "vram_fail_pct": 15.0,
    "vram_min_delta_gb": 0.25,
    "ram_warn_pct": 10.0,            # RAM delta rise (%), gated by min delta GB
    "ram_min_delta_gb": 0.50,
    "noise_pct": 3.0,                # below this treated as within noise
    "highlight_pct": 5.0,            # minimum delta to propose for release notes
}


# ---------------------------------------------------------------------------
# Subsystem rules for `changes`
# ---------------------------------------------------------------------------

SUBSYSTEM_RULES: list[dict[str, Any]] = [
    {
        "id": "framegen_fsr3",
        "label": "FSR 3 / Frame Generation",
        "path_rx": re.compile(r"(framegen|ffx_|temporal_ffx|UPSCALERS\.md)", re.IGNORECASE),
        "text_rx": re.compile(r"\b(fsr\s*3|frame\s*gen|framegen|ffx|dlss-?g|interpolation|async compute)\b", re.IGNORECASE),
        "variants": ["fg_off", "fg_fsr3"],
        "routes": ["dagsion", "battle"],
        "log_checks_must_see": [
            "framegen: FSR 3 frame generation: amd_fidelityfx_vk.dll loaded",
            "framegen: FSR 3: ... shown fps (swapchain presents), generation on",
            "framegen: FSR 3 GPU time over ... interpolation ... ms",
            "framegen: HUD-less colour: the scene before the UI",
        ],
        "log_checks_must_not_see": [
            "FSR 3 frame generation.*failed",
            "frame generation paused",
            "protected memory",
        ],
    },
    {
        "id": "upscalers",
        "label": "Upscalers (DLSS / FSR 3 / XeSS / TAAU)",
        "path_rx": re.compile(r"(temporal_|api_dlss|extras_state|UPSCALERS\.md)", re.IGNORECASE),
        "text_rx": re.compile(r"\b(dlss|xess|taau|upscal\w*|streamline)", re.IGNORECASE),
        "variants": ["default"],
        "routes": ["dagsion", "battle"],
        "log_checks_must_see": [
            "nvn.dlss: network ... first evaluation",
        ],
        "log_checks_must_not_see": [
            "sl.interposer.dll is missing",
            "is not known: taau",
        ],
    },
    {
        "id": "vram_residency",
        "label": "VRAM / VMA Pools / Texture Residency / Pool Mirrors",
        "path_rx": re.compile(r"(nvn_resid|nvn_gpu_pool|nvn_mirror|video_alloc_stats|vk_device\.cpp|memguard)", re.IGNORECASE),
        "text_rx": re.compile(r"\b(vram|vma|residency|compact\w*|demot\w*|evict\w*|pool_mirror|pool mirror|memory budget|low-vram|carveout)", re.IGNORECASE),
        "variants": ["default", "low_vram_optional"],
        "routes": ["dagsion", "battle"],
        "log_checks_must_see": [
            "nvn.census: loaded",
            "memory: system: ... video memory:",
        ],
        "log_checks_must_not_see": [
            "VK_ERROR_OUT_OF_DEVICE_MEMORY",
            "out of video memory",
            "textures are no longer demoted",
            "video memory is at .* of the OS budget",
            "vk.memory: allocation failed",
        ],
    },
    {
        "id": "astc_textures_shaders",
        "label": "ASTC / Texture Prep / Shaders / Pipelines",
        "path_rx": re.compile(r"(nvn_astc|nvn_tex|nvn_shaders|nvn_pipeline|nvn_spirv)", re.IGNORECASE),
        "text_rx": re.compile(r"\b(astc|bc7|texprep|stand-?in|shader|pipeline|prewarm|spir-?v)\b", re.IGNORECASE),
        "variants": ["default", "cold_cache_optional"],
        "routes": ["dagsion"],
        "log_checks_must_see": [
            "ASTC textures are decoded and encoded on the GPU (or CPU on iGPU as configured)",
            "nvn.texprep: scheduled",
        ],
        "log_checks_must_not_see": [
            "GPU ASTC transcode is not used",
            "failed [1-9]|crashed [1-9]",
        ],
    },
    {
        "id": "gpu_barriers_replay",
        "label": "NVN Replay / Barriers / Sync / Hitches",
        "path_rx": re.compile(r"(nvn_replay|nvn_gpu\.cpp|nvn_present|nvn_checkpoints|kernel_sync|sched|write_watch)", re.IGNORECASE),
        "text_rx": re.compile(r"\b(barrier|replay|hitch|stutter|sync|wait_spin|starvation|compute_shadow|write_watch|pool import)\b", re.IGNORECASE),
        "variants": ["default"],
        "routes": ["dagsion", "battle"],
        "log_checks_must_see": [
            "hitch: scene",
            "nvn.rstats:",
            "nvn.gpustats:",
        ],
        "log_checks_must_not_see": [
            "VK_ERROR_DEVICE_LOST",
            "watchdog: FREEZE",
        ],
    },
    {
        "id": "movies_av1",
        "label": "AV1 / Movie Playback",
        "path_rx": re.compile(r"(movie|dav1d|codec)", re.IGNORECASE),
        "text_rx": re.compile(r"\b(av1|dav1d|movie|cutscene|video decoder)\b", re.IGNORECASE),
        "variants": ["default"],
        "routes": ["leda_intro_short"],
        "log_checks_must_see": [
            "movie: movie::VideoDecoder on the host: AV1 through dav1d",
            "movie: stats: packets",
        ],
        "log_checks_must_not_see": [
            "starved [1-9]",
        ],
    },
    {
        "id": "hdr_display",
        "label": "HDR / Monitor / Display / FPS Pacing",
        "path_rx": re.compile(r"(hdr|play_display|platform\.cpp|play\.cpp|lowlat)", re.IGNORECASE),
        "text_rx": re.compile(r"\b(hdr|monitor|refresh|vsync|fps_limit|smooth_step|ultrawide|pause_unfocused)\b", re.IGNORECASE),
        "variants": ["default"],
        "routes": ["dagsion"],
        "log_checks_must_see": [
            "gfx: HDR:",
        ],
        "log_checks_must_not_see": [
            "is not a known setting",
        ],
    },
    {
        "id": "hle_stability",
        "label": "HLE / Memory / Watchdog / Stability",
        "path_rx": re.compile(r"(fefw_hle|watchdog|mem/|svc_)", re.IGNORECASE),
        "text_rx": re.compile(r"\b(zstd|watchdog|crash|freeze|trap|hle|memory limit|exit 53|deadlock|hang)\b", re.IGNORECASE),
        "variants": ["default"],
        "routes": ["dagsion", "battle"],
        "log_checks_must_see": [
            "tt: run ended: pass",
        ],
        "log_checks_must_not_see": [
            "zstd decompression stuck in error loop",
            "watchdog: FREEZE",
            "MEMORY LIMIT EXCEEDED",
        ],
    },
    {
        "id": "audio",
        "label": "Audio Renderer / Sink",
        "path_rx": re.compile(r"(audio|audren)", re.IGNORECASE),
        "text_rx": re.compile(r"\b(audio|xaudio|audren|underrun)\b", re.IGNORECASE),
        "variants": ["default"],
        "routes": ["dagsion"],
        "log_checks_must_see": [],
        "log_checks_must_not_see": [
            "AudioRenderer: slow frame",
        ],
    },
    {
        "id": "launcher_decky_ui",
        "label": "Launcher / Decky / Translations / Docs (non-runtime)",
        "path_rx": re.compile(r"^(launcher/|decky/|locales/|docs/|\.github/)", re.IGNORECASE),
        "text_rx": re.compile(r"\b(launcher|decky|translation|locale|readme|screenshot|mod browser|mod manager|f1 menu)\b", re.IGNORECASE),
        "variants": [],
        "routes": [],
        "log_checks_must_see": [],
        "log_checks_must_not_see": [],
    },
]


# ---------------------------------------------------------------------------
# Helpers: git
# ---------------------------------------------------------------------------

def run_git(repo: Path, *args: str, check: bool = True) -> str:
    cp = subprocess.run(
        ["git", "-C", str(repo), *args],
        capture_output=True,
        text=True,
        check=False,
    )
    if check and cp.returncode != 0:
        raise SystemExit(f"git {' '.join(args)} failed: {cp.stderr.strip()}")
    return cp.stdout.strip()


def resolve_latest_tag(repo: Path) -> str:
    tags = run_git(repo, "tag", "--sort=-v:refname", "--list", "v*").splitlines()
    if tags:
        return tags[0].strip()
    desc = run_git(repo, "describe", "--tags", "--abbrev=0", check=False)
    if desc:
        return desc
    raise SystemExit("No git tags found; pass --base <ref> explicitly.")


def resolve_abi_version(repo: Path, ref: str) -> int | None:
    txt = run_git(repo, "show", f"{ref}:recomp/include/nxrecomp/ctx.h", check=False)
    m = re.search(r"#define\s+NXRECOMP_ABI_VERSION\s+(\d+)", txt)
    return int(m.group(1)) if m else None


# ---------------------------------------------------------------------------
# Subcommand: changes
# ---------------------------------------------------------------------------

def collect_changes(repo: Path, base_ref: str, head_ref: str) -> dict[str, Any]:
    base_sha = run_git(repo, "rev-parse", "--short=10", base_ref)
    head_sha = run_git(repo, "rev-parse", "--short=10", head_ref)
    base_abi = resolve_abi_version(repo, base_ref)
    head_abi = resolve_abi_version(repo, head_ref)

    # First-parent commits between base and head (captures every merge PR + any direct commits)
    fmt = "%H%x1f%h%x1f%P%x1f%s%x1f%b%x1e"
    raw = run_git(repo, "log", "--first-parent", f"{base_ref}..{head_ref}", f"--format={fmt}")
    commits: list[dict[str, Any]] = []
    for rec in raw.split("\x1e"):
        rec = rec.strip()
        if not rec:
            continue
        parts = rec.split("\x1f")
        if len(parts) < 5:
            continue
        full_sha, short_sha, parents, subject, body = parts[0], parts[1], parts[2], parts[3], parts[4].strip()
        parent_list = parents.split()
        is_merge = len(parent_list) > 1
        # Files changed by this commit (relative to first parent)
        if parent_list:
            files_out = run_git(repo, "diff", "--name-only", f"{parent_list[0]}..{full_sha}", check=False)
        else:
            files_out = run_git(repo, "show", "--pretty=format:", "--name-only", full_sha, check=False)
        files = [f.strip() for f in files_out.splitlines() if f.strip()]

        pr_match = re.search(r"Merge pull request #(\d+)", subject) or re.search(r"\(#(\d+)\)", subject)
        pr_num = int(pr_match.group(1)) if pr_match else None
        # For merge PRs, the human title is usually the first non-empty line of the body
        title = body.splitlines()[0].strip() if (is_merge and body) else subject
        text_blob = f"{subject}\n{body}"

        subsystems: list[str] = []
        runtime_touched = any(
            f.startswith(("runtime/", "game-build/fefw/src/", "recomp/"))
            for f in files
        )
        for rule in SUBSYSTEM_RULES:
            if rule["id"] == "launcher_decky_ui" and runtime_touched:
                continue
            path_hit = any(rule["path_rx"].search(f) for f in files)
            text_hit = bool(rule["text_rx"].search(text_blob))
            if path_hit or (text_hit and (runtime_touched or rule["id"] == "launcher_decky_ui")):
                subsystems.append(rule["id"])

        verifiable_in_logs = runtime_touched and any(s != "launcher_decky_ui" for s in subsystems)
        commits.append({
            "sha": short_sha,
            "is_merge": is_merge,
            "pr": pr_num,
            "subject": subject,
            "title": title,
            "files": files,
            "runtime_touched": runtime_touched,
            "subsystems": subsystems or (["other_runtime"] if runtime_touched else ["non_runtime"]),
            "verifiable_in_logs": verifiable_in_logs,
        })

    # Check whether fefw.exe rebuild might be required
    diff_files_all = [
        f.strip() for f in run_git(repo, "diff", "--name-only", f"{base_ref}..{head_ref}").splitlines() if f.strip()
    ]
    recomp_files = [f for f in diff_files_all if f.startswith("recomp/")]
    game_build_exe_files = [
        f for f in diff_files_all
        if f.startswith("game-build/fefw/") and not f.startswith("game-build/fefw/src/") and not f.endswith(".md")
    ]
    needs_exe_rebuild = (base_abi != head_abi) or any(
        f.startswith(("recomp/include/nxrecomp/", "recomp/src/", "recomp/games/fefw/")) for f in recomp_files
    )

    # Aggregate active subsystems & build recommended A/B matrix
    active_subsystems: set[str] = set()
    for c in commits:
        active_subsystems.update(c["subsystems"])

    routes: list[str] = ["dagsion", "battle"]
    if "movies_av1" in active_subsystems:
        routes.append("leda_intro_short")

    variants: list[dict[str, Any]] = []
    if "framegen_fsr3" in active_subsystems:
        variants.append({
            "name": "fg-off",
            "reason": "Baseline game rendering & frame pacing without frame generation (detects core regressions)",
            "env_a": ["NXRT_DLSS_FRAME_GEN=0"],
            "env_b": ["NXRT_DLSS_FRAME_GEN=0"],
            "routes": routes,
            "runs": 3,
            "cold": False,
            "targets": ["local", "remote"],
        })
        variants.append({
            "name": "fg-fsr3",
            "reason": "FSR 3 frame generation changed since base tag; only FG-on exercises interpolation, async compute, and shown FPS",
            "env_a": ["NXRT_DLSS_FRAME_GEN=fsr3;NXRT_LATENCY_MODE=off"],
            "env_b": ["NXRT_DLSS_FRAME_GEN=fsr3;NXRT_LATENCY_MODE=off"],
            "routes": ["dagsion", "battle"],
            "runs": 3,
            "cold": False,
            "targets": ["local", "remote"],
            "note": "Ensure vsync is off in controls.ini so FG is not display-capped/paused; check upscalers/fsr/amd_fidelityfx_vk.dll exists.",
        })
    else:
        variants.append({
            "name": "default",
            "reason": "Standard pre-release regression suite with target's normal ini settings",
            "env_a": [],
            "env_b": [],
            "routes": routes,
            "runs": 3,
            "cold": False,
            "targets": ["local", "remote"],
        })

    if "astc_textures_shaders" in active_subsystems:
        variants.append({
            "name": "cold-cache",
            "reason": "ASTC/texture/shader/pipeline paths changed; cold cache run checks first-visit transcode & compile hitches",
            "env_a": ["NXRT_DLSS_FRAME_GEN=0"],
            "env_b": ["NXRT_DLSS_FRAME_GEN=0"],
            "routes": ["dagsion"],
            "runs": 2,
            "cold": True,
            "targets": ["local", "remote"],
            "optional": True,
        })

    if "vram_residency" in active_subsystems:
        variants.append({
            "name": "vram-pressure",
            "reason": "VRAM/VMA/residency/pool-mirror paths changed; tight-budget stress verifies demotion, compaction, and VRAM savings",
            "env_a": ["NXRT_DLSS_FRAME_GEN=0;NXRT_GFX_RESIDENCY_TEST_BUDGET_MB=3072"],
            "env_b": ["NXRT_DLSS_FRAME_GEN=0;NXRT_GFX_RESIDENCY_TEST_BUDGET_MB=3072"],
            "routes": ["dagsion"],
            "runs": 2,
            "cold": False,
            "targets": ["local"],
            "optional": True,
            "note": "On ROG Ally X (unified memory), the normal fg-off / fg-fsr3 runs already exercise real low-VRAM/UMA behavior.",
        })

    # Build deduplicated log checklist from active subsystems
    must_see: list[str] = ["tt: run ended: pass"]
    must_not_see: list[str] = [
        "watchdog: FREEZE",
        "VK_ERROR_DEVICE_LOST",
        "VK_ERROR_OUT_OF_DEVICE_MEMORY",
        "MEMORY LIMIT EXCEEDED",
        "unknown/misplaced ini setting warning",
    ]
    for rule in SUBSYSTEM_RULES:
        if rule["id"] in active_subsystems:
            for item in rule["log_checks_must_see"]:
                if item not in must_see:
                    must_see.append(item)
            for item in rule["log_checks_must_not_see"]:
                if item not in must_not_see:
                    must_not_see.append(item)

    return {
        "base_ref": base_ref,
        "base_sha": base_sha,
        "head_ref": head_ref,
        "head_sha": head_sha,
        "base_abi": base_abi,
        "head_abi": head_abi,
        "needs_exe_rebuild": needs_exe_rebuild,
        "recomp_files": recomp_files,
        "game_build_exe_files": game_build_exe_files,
        "commit_count": len(commits),
        "runtime_commit_count": sum(1 for c in commits if c["runtime_touched"]),
        "active_subsystems": sorted(active_subsystems),
        "commits": commits,
        "recommended_matrix": variants,
        "log_checklist": {
            "must_see": must_see,
            "must_not_see": must_not_see,
        },
        "ci_checks_recommended": {
            "runtime_tests": any(c["runtime_touched"] for c in commits),
            "launcher_checks": any(f.startswith("launcher/") for f in diff_files_all),
            "decky_checks": any(f.startswith("decky/") for f in diff_files_all),
            "translations_check": any(
                f.startswith(("launcher/locales/", "launcher/src/locales/", "locales/")) for f in diff_files_all
            ),
            "python_checks": any(f.endswith(".py") for f in diff_files_all),
            "oracle_check": any(f.startswith("recomp/oracle/") for f in diff_files_all),
        },
    }


def format_changes_md(data: dict[str, Any]) -> str:
    lines: list[str] = []
    lines.append(f"# Pre-Release Change Inventory: `{data['base_ref']}` ({data['base_sha']}) -> `{data['head_ref']}` ({data['head_sha']})")
    lines.append("")
    lines.append(f"- **First-parent commits / PRs**: {data['commit_count']} ({data['runtime_commit_count']} touch runtime/game-build/recomp)")
    lines.append(f"- **ABI version**: base `{data['base_abi']}` -> candidate `{data['head_abi']}`")
    if data["needs_exe_rebuild"]:
        lines.append("- **Build warning**: `recomp/` or `NXRECOMP_ABI_VERSION` changed! Verify whether `fefw.exe` must be rebuilt (not just `fefw_rt.dll`).")
    else:
        lines.append("- **Build mode**: `fefw_rt.dll`-only swap is ABI-compatible with existing `fefw.exe`.")
    lines.append(f"- **Active subsystems**: {', '.join(data['active_subsystems']) or 'none'}")
    lines.append("")

    lines.append("## Recommended A/B Test Matrix")
    lines.append("")
    lines.append("| Variant | Required | Routes | Runs | Cold | Env overrides | Why |")
    lines.append("|---|---|---|---|---|---|---|")
    for v in data["recommended_matrix"]:
        req = "optional" if v.get("optional") else "core"
        env_txt = "; ".join(v["env_b"]) if v["env_b"] else "(ini defaults)"
        lines.append(
            f"| `{v['name']}` | {req} | {', '.join(v['routes'])} | {v['runs']} | {'yes' if v['cold'] else 'no'} | `{env_txt}` | {v['reason']} |"
        )
    notes = [f"- **`{v['name']}`**: {v['note']}" for v in data["recommended_matrix"] if v.get("note")]
    if notes:
        lines.append("")
        lines.extend(notes)

    lines.append("")
    lines.append("## Merged PRs / Commits & Verifiability")
    lines.append("")
    lines.append("| Ref | PR | Subsystems | Log-verifiable? | Summary |")
    lines.append("|---|---|---|---|---|")
    for c in data["commits"]:
        pr = f"#{c['pr']}" if c["pr"] else "-"
        ver = "yes (runtime log)" if c["verifiable_in_logs"] else ("runtime (check manually)" if c["runtime_touched"] else "no (non-runtime / CI / manual)")
        title = c["title"].replace("|", "\\|")
        lines.append(f"| `{c['sha']}` | {pr} | {', '.join(c['subsystems'])} | {ver} | {title} |")

    lines.append("")
    lines.append("## Automated Log Audit Checklist")
    lines.append("")
    lines.append("**Confirm present in candidate logs (where feature is enabled):**")
    for s in data["log_checklist"]["must_see"]:
        lines.append(f"- `{s}`")
    lines.append("")
    lines.append("**Confirm absent in candidate logs:**")
    for s in data["log_checklist"]["must_not_see"]:
        lines.append(f"- `{s}`")

    ci = [k for k, v in data["ci_checks_recommended"].items() if v]
    if ci:
        lines.append("")
        lines.append(f"**Recommended non-game CI checks**: {', '.join(ci)}")
    lines.append("")
    return "\n".join(lines)


# ---------------------------------------------------------------------------
# Log parsing (extends tools/perf/perf_report.py + hitch_report.py)
# ---------------------------------------------------------------------------

def _num(rx: str, line: str, default: float = 0.0) -> float:
    m = re.search(rx, line)
    return float(m.group(1)) if m else default


def _classify_hitch(r: dict[str, Any]) -> str:
    T, ev = r["took"], r["ev"]
    if r["replay"] >= 0.5 * T:
        if ev.get("bc7_cache_read_ms_render", 0) >= 0.3 * r["replay"]:
            return "render: BC7 cache reads on render thread"
        if r["uploads"] >= 0.4 * r["replay"]:
            return "render: texture upload / cache read / transcode"
        if r["pipe"] >= 0.4 * r["replay"]:
            return "render: pipeline compile at draw"
        if ev.get("bc7_transcodes") or ev.get("texture_uploads"):
            return "render: texture prep outside uploads"
        if ev.get("write_faults") or ev.get("pool_mirror_copied_kb"):
            return "render: pool mirror copies / write faults"
        return "render: replay, other"
    if r["present"] >= 0.5 * T:
        return "present back pressure (GPU / swapchain)"
    if r["ipc"] >= 0.3 * T:
        return "game: IPC / file I/O"
    if r["sys"] >= 0.3 * T:
        return "game: system-call waits"
    if r["gpusync"] >= 0.3 * T:
        return "game: GPU sync waits"
    if r["poolimp"] >= 0.3 * T:
        return "game: memory pool import (vkAllocateMemory)"
    if ev.get("texprep_staged_kb", 0) >= 1024 or ev.get("texture_uploads"):
        return "game: stall while textures stream"
    if ev.get("pipelines_created"):
        return "game: stall while pipelines build"
    return "game: guest CPU, untracked"


def _normalize_log_template(msg: str) -> str:
    """Normalize addresses, numbers, paths, and IDs to deduplicate E/W templates."""
    s = re.sub(r"0x[0-9a-fA-F]+", "0x<HEX>", msg)
    s = re.sub(r"\b(?:[0-9a-fA-F]{10,16}|(?=[0-9a-fA-F]*[a-fA-F])[0-9a-fA-F]{8,16})\b", "<ADDR>", s)
    s = re.sub(r"Z:/[^\s'\"(),]+|Z:\\[^\s'\"(),]+|/home/[^\s'\"(),]+", "<PATH>", s)
    s = re.sub(r"\[\d+-\d+-\d+\]\[streamline\]\[[^\]]+\]\[tid:\d+\]\[\d+s:\d+ms:\d+us\]", "[streamline]", s)
    s = re.sub(r"\b\d+(?:\.\d+)?\b", "<N>", s)
    return s.strip()[:180]


def _is_expected_noise(msg: str) -> bool:
    return any(rx.search(msg) for rx in EXPECTED_NOISE_PATTERNS)


def parse_log(path: Path) -> dict[str, Any]:
    r: dict[str, Any] = {
        "path": str(path),
        "setup": {},
        "overrides": {},
        "scenes": {},
        "script_scenes": {},
        "windows": [],
        "slow_frames": [],
        "rstats": [],
        "gpu": [],
        "movie": [],
        "fg_fsr3": [],
        "fg_fsr3_gpu": [],
        "fg_dlssg": [],
        "hudless_active": False,
        "mem_footprint": [],
        "mem_system": [],
        "census": {},
        "boot_first_frame_s": None,
        "boot_longest_step": None,
        "tt_ended": None,
        "hard_fails": [],
        "soft_warns": [],
        "error_templates": collections.Counter(),
        "warn_templates": collections.Counter(),
        "end_s": 0.0,
    }
    scene_starts: dict[str, float] = {}
    script_starts: dict[str, float] = {}
    loading = False
    NUM = r"([0-9.]+)"

    with path.open(encoding="utf-8", errors="replace") as f:
        for raw_line in f:
            line = raw_line.rstrip("\r\n")
            m_ts = RE_TS.match(line)
            level = None
            msg = line
            if m_ts:
                t = float(m_ts.group(1))
                level = m_ts.group(2)
                msg = m_ts.group(4)
                r["end_s"] = max(r["end_s"], t)
            else:
                m_t = RE_TS_ONLY.match(line)
                t = float(m_t.group(1)) if m_t else r["end_s"]
                r["end_s"] = max(r["end_s"], t)

            # Loading state for hitch classification
            if "nvn.replay: loading start" in msg or "pacing off: loading" in msg:
                loading = True
            elif "nvn.replay: loading end" in msg or "nvn.replay: pacing on" in msg:
                loading = False

            # Track normalized E/W lines (excluding expected noisy spam)
            if level == "E":
                r["error_templates"][_normalize_log_template(msg)] += 1
            elif level == "W" and not _is_expected_noise(msg):
                r["warn_templates"][_normalize_log_template(msg)] += 1

            # Hard fails & soft warns
            for rx, desc in HARD_FAIL_PATTERNS:
                if rx.search(msg) and desc not in r["hard_fails"]:
                    r["hard_fails"].append(desc)
            for rx, desc in SOFT_WARN_PATTERNS:
                if rx.search(msg) and desc not in r["soft_warns"]:
                    r["soft_warns"].append(desc)

            if "tt: run ended:" in msg:
                m_end = re.search(r"tt: run ended:\s*(\S+)", msg)
                if m_end:
                    r["tt_ended"] = m_end.group(1)

            # Setup extraction
            for key, rx, fmt_fn in SETUP_PATTERNS:
                if key not in r["setup"]:
                    ms = rx.search(msg)
                    if ms:
                        r["setup"][key] = fmt_fn(ms)

            if "cpu" not in r["setup"]:
                mc = RE_CPU_INFO.search(msg)
                if mc:
                    r["setup"]["cpu"] = f"{mc.group(1).strip()} ({mc.group(2)}c, {mc.group(3)} GB RAM)"

            # Config overrides
            m_cfg = RE_CONFIG.search(msg)
            if m_cfg:
                if m_cfg.group(4) == "env":
                    r["overrides"][f"[{m_cfg.group(1)}] {m_cfg.group(2)}"] = m_cfg.group(3)
                continue

            # Boot timeline
            if "boot: timeline" in msg:
                mb = RE_BOOT_TIMELINE.search(msg)
                if mb:
                    r["boot_first_frame_s"] = float(mb.group(1))
                    r["boot_longest_step"] = mb.group(2).strip()
                continue

            # Script scene boundaries
            if "script: SCENE " in msg:
                ms = RE_SCRIPT_SCENE_START.search(msg)
                if ms:
                    script_starts[ms.group(1).strip()] = t
                    continue
                me = RE_SCRIPT_SCENE_END.search(msg)
                if me:
                    name = me.group(1).strip()
                    if name in script_starts:
                        r["script_scenes"].setdefault(name, []).append((script_starts.pop(name), t))
                    continue

            # Scene hitch summaries
            if "hitch: scene" in msg:
                mb = RE_SCENE_BEGIN.search(msg)
                if mb:
                    scene_starts[mb.group(1)] = t
                    continue
                m = RE_SCENE.search(msg)
                if m:
                    g = m.groups()
                    secs = float(g[2])
                    t0 = scene_starts.pop(g[0], max(0.0, t - secs))
                    r["scenes"].setdefault(g[0], []).append({
                        "t0": t0,
                        "t1": t,
                        "frames": int(g[1]),
                        "secs": secs,
                        "fps": float(g[3]),
                        "low1": float(g[4]),
                        "worst": float(g[5]),
                        "over25": int(g[6]),
                        "over50": int(g[7]),
                        "over2x": int(g[8]),
                        "median_ms": float(g[9]),
                        "replay_ms": float(g[10]),
                        "present_ms": float(g[11]),
                        "limiter_ms": float(g[12]),
                        "idle_ms": float(g[13]),
                    })
                continue

            # Individual slow frames (for whole-run hitch classification)
            if "hitch: frame " in msg:
                mf = RE_SLOW_FRAME.search(msg)
                if mf:
                    ev: dict[str, int] = {}
                    dm = re.search(r"during it: (.*?); render thread", msg)
                    if dm:
                        for k, v in re.findall(r"(\w+) \+(\d+)", dm.group(1)):
                            ev[k] = int(v)
                    sf = {
                        "frame": int(mf.group(1)),
                        "took": float(mf.group(2)),
                        "t": float(mf.group(3)),
                        "loading": loading,
                        "ev": ev,
                        "idle": _num(r"render thread ms: idle " + NUM, msg),
                        "replay": _num(r"replay " + NUM, msg),
                        "uploads": _num(r"uploads " + NUM, msg),
                        "pipe": _num(r"pipeline creation " + NUM, msg),
                        "present": _num(r"present " + NUM + r" \(", msg),
                        "sys": _num(r"presenting thread in system calls " + NUM, msg),
                        "ipc": _num(r"IPC " + NUM, msg),
                        "gpusync": _num(r"GPU sync waits \(all threads\) " + NUM, msg),
                        "poolimp": _num(r"memory pool imports " + NUM, msg),
                    }
                    sf["cause"] = _classify_hitch(sf)
                    r["slow_frames"].append(sf)
                continue

            # 10 s hitch windows
            mw = RE_WINDOW.search(msg)
            if mw:
                w: dict[str, Any] = {
                    "t": t,
                    "frames": int(mw.group(1)),
                    "secs": float(mw.group(2)),
                    "fps": float(mw.group(3)),
                    "low1": float(mw.group(4)),
                    "worst": float(mw.group(5)),
                    "over2x": int(mw.group(6)),
                }
                if mw.group(7) is not None:
                    w["median_ms"] = float(mw.group(7))
                r["windows"].append(w)
                continue

            # NVN replay & GPU stats
            mr = RE_RSTATS.search(msg)
            if mr:
                prev_t = r["rstats"][-1]["t"] if r["rstats"] else None
                r["rstats"].append({
                    "t": t,
                    "prev_t": prev_t,
                    "frames": int(mr.group(1)),
                    "replay_ms": float(mr.group(2)),
                    "setup_ms": float(mr.group(3)),
                    "draws": int(mr.group(4)),
                    "sets_us": float(mr.group(5)),
                })
                continue

            mg = RE_GPU.search(msg)
            if mg:
                prev_t = r["gpu"][-1]["t"] if r["gpu"] else None
                r["gpu"].append({
                    "t": t,
                    "prev_t": prev_t,
                    "frames": int(mg.group(1)),
                    "avg": float(mg.group(2)),
                    "p50": float(mg.group(3)),
                    "p99": float(mg.group(5)),
                })
                continue

            # Movie stats
            mm = RE_MOVIE.search(msg)
            if mm:
                prev = r["movie"][-1] if r["movie"] else None
                acq = int(mm.group(3))
                starved = int(mm.group(5)) if mm.group(5) is not None else None
                dt = (t - prev["t"]) if prev and 0.0 < t - prev["t"] <= 10.0 and acq >= prev["acq"] else None
                dacq = (acq - prev["acq"]) if dt is not None else None
                dstarved = (
                    (starved - prev["starved"])
                    if (dt is not None and starved is not None and prev["starved"] is not None and starved >= prev["starved"])
                    else None
                )
                r["movie"].append({
                    "t": t,
                    "prev_t": prev["t"] if dt is not None else None,
                    "acq": acq,
                    "dt": dt,
                    "dacq": dacq,
                    "starved": starved,
                    "dstarved": dstarved,
                    "decode_ms": float(mm.group(7)),
                    "slowest_ms": float(mm.group(8)),
                    "over": int(mm.group(9)),
                })
                continue

            # Frame generation stats
            if "framegen:" in msg:
                if "HUD-less colour: the scene before the UI" in msg:
                    r["hudless_active"] = True
                m_ff = RE_FSR3_FPS.search(msg)
                if m_ff:
                    r["fg_fsr3"].append({
                        "t": t,
                        "game_fps": float(m_ff.group(1)),
                        "shown_fps": float(m_ff.group(2)),
                        "gen_on": int(m_ff.group(3)),
                        "gen_total": int(m_ff.group(4)),
                    })
                    continue
                m_fg = RE_FSR3_GPU.search(msg)
                if m_fg:
                    r["fg_fsr3_gpu"].append({
                        "t": t,
                        "frames": int(m_fg.group(1)),
                        "interp_ms": float(m_fg.group(2)),
                        "interp_max_ms": float(m_fg.group(3)),
                        "prep_ms": float(m_fg.group(4)) if m_fg.group(4) else None,
                        "prep_max_ms": float(m_fg.group(5)) if m_fg.group(5) else None,
                    })
                    continue
                m_dg = RE_DLSSG_FPS.search(msg)
                if m_dg:
                    r["fg_dlssg"].append({
                        "t": t,
                        "game_fps": float(m_dg.group(1)),
                        "shown_fps": float(m_dg.group(2)),
                        "gen_on": int(m_dg.group(3)),
                        "gen_total": int(m_dg.group(4)),
                        "status": int(m_dg.group(5)),
                        "api_err": int(m_dg.group(6)),
                        "reflex_ms": float(m_dg.group(7)),
                        "gpu_ms": float(m_dg.group(8)),
                        "frames": int(m_dg.group(9)),
                    })
                    continue

            # Memory footprint & system RAM/VRAM lines
            if "memory:" in msg:
                m_fp = RE_MEM_FOOTPRINT.search(msg)
                if m_fp:
                    r["mem_footprint"].append({
                        "t": t,
                        "cur_gb": float(m_fp.group(1)),
                        "peak_gb": float(m_fp.group(2)),
                        "limit_gb": float(m_fp.group(3)),
                    })
                    continue
                m_sys = RE_MEM_SYSTEM.search(msg)
                if m_sys:
                    entry: dict[str, Any] = {
                        "t": t,
                        "ram_free_gb": float(m_sys.group(1)),
                        "ram_total_gb": float(m_sys.group(2)),
                        "commit_free_gb": float(m_sys.group(3)),
                        "commit_total_gb": float(m_sys.group(4)),
                    }
                    if m_sys.group(5) is not None:
                        entry.update({
                            "vram_use_gb": float(m_sys.group(5)),
                            "vram_budget_gb": float(m_sys.group(6)),
                            "vram_source": m_sys.group(7),
                            "vram_heap_gb": float(m_sys.group(8)),
                            "vram_driver_gb": float(m_sys.group(9)),
                            "vma_taken_gb": float(m_sys.group(10)),
                            "vma_used_gb": float(m_sys.group(11)),
                        })
                    r["mem_system"].append(entry)
                    continue

            # NVN census lines (keep latest per tag, prioritizing `loaded *` for steady state)
            if "nvn.census:" in msg:
                m_cv = RE_CENSUS_VIDMEM.search(msg)
                if m_cv:
                    tag = m_cv.group(1).strip()
                    c = r["census"].setdefault(tag, {"t": t, "tag": tag})
                    c["t"] = t
                    c["images_cnt"] = int(m_cv.group(2))
                    c["images_mib"] = float(m_cv.group(3))
                    c["buffers_cnt"] = int(m_cv.group(4))
                    c["buffers_mib"] = float(m_cv.group(5))
                    c["driver_allocs_cnt"] = int(m_cv.group(6))
                    c["driver_allocs_mib"] = float(m_cv.group(7))
                    continue
                m_ca = RE_CENSUS_ALLOC.search(msg)
                if m_ca:
                    tag = m_ca.group(1).strip()
                    c = r["census"].setdefault(tag, {"t": t, "tag": tag})
                    c["t"] = t
                    c["vma_blocks"] = int(m_ca.group(2))
                    c["vma_taken_mib"] = float(m_ca.group(3))
                    c["vma_allocs"] = int(m_ca.group(4))
                    c["vma_used_mib"] = float(m_ca.group(5))
                    c["vma_free_mib"] = float(m_ca.group(6))
                    c["vma_free_pct"] = float(m_ca.group(7))
                    continue
                m_cp = RE_CENSUS_POOL_IMPORTS.search(msg)
                if m_cp:
                    tag = m_cp.group(1).strip()
                    c = r["census"].setdefault(tag, {"t": t, "tag": tag})
                    c["t"] = t
                    c["host_imports_mib"] = float(m_cp.group(3))
                    c["pinned_ram_mib"] = float(m_cp.group(6))
                    c["mirrors_cnt"] = int(m_cp.group(7))
                    c["mirrors_mib"] = float(m_cp.group(8))
                    continue

    # Check if scripted route finished cleanly when test script was active
    if r["scenes"] or r["script_scenes"]:
        if r["tt_ended"] is None:
            r["hard_fails"].append("scripted route did not log 'tt: run ended: pass' (truncated/killed?)")
        elif r["tt_ended"] != "pass":
            msg = f"scripted route ended with '{r['tt_ended']}'"
            if msg not in r["hard_fails"]:
                r["hard_fails"].append(msg)

    # Check if FG was requested via env but produced zero generated frames
    fg_env = r["overrides"].get("[dlss] frame_gen", "").lower()
    if fg_env in ("fsr3", "fsr", "3", "dlss", "dlssg", "1", "on"):
        all_fg = r["fg_fsr3"] + r["fg_dlssg"]
        total_gen = sum(x["gen_on"] for x in all_fg)
        if not all_fg or total_gen == 0:
            r["hard_fails"].append(f"frame generation ({fg_env}) was requested but generated 0 frames")

    return r


def _in_spans(entry: dict[str, Any], spans: list[tuple[float, float]], fallback_fps: float) -> bool:
    t1 = entry["t"]
    fps = fallback_fps if fallback_fps > 1.0 else 60.0
    est_dur = entry["frames"] / fps
    prev = entry.get("prev_t")
    if prev is not None and 0.0 < t1 - prev <= max(2.0 * est_dur, 1.0):
        t0 = prev
    else:
        t0 = max(prev if prev is not None else 0.0, t1 - est_dur)
    dur = t1 - t0
    if dur <= 0.0:
        return any(a <= t1 <= b + 0.5 for a, b in spans)
    return any((min(t1, b) - max(t0, a)) >= 0.5 * dur for a, b in spans)


def _point_in_spans(t: float, spans: list[tuple[float, float]], pad: float = 0.25) -> bool:
    return any((a - pad) <= t <= (b + pad) for a, b in spans)


def extract_scene_metrics(r: dict[str, Any]) -> dict[str, dict[str, float]]:
    out: dict[str, dict[str, float]] = {}
    if not r["scenes"]:
        return out
    for name, xs in r["scenes"].items():
        m: dict[str, float] = {
            k: statistics.mean(x[k] for x in xs)
            for k in xs[0]
            if k not in ("t0", "t1")
        }
        spans = [(x["t0"], x["t1"]) for x in xs]
        fps = m.get("fps", 60.0)

        rs = [s for s in r["rstats"] if _in_spans(s, spans, fps)]
        if rs:
            m["draws"] = statistics.mean(s["draws"] for s in rs)
            nz = [s for s in rs if s["draws"]]
            if nz:
                m["replay_per_1k"] = statistics.mean(1000.0 * s["replay_ms"] / s["draws"] for s in nz)
            m["sets_us"] = statistics.mean(s["sets_us"] for s in rs)

        gp = [g for g in r["gpu"] if _in_spans(g, spans, fps)]
        if gp:
            m["gpu_ms"] = statistics.mean(g["avg"] for g in gp)
            m["gpu_p99"] = statistics.mean(g["p99"] for g in gp)

        # Attach frame generation metrics overlapping this scene
        fg_f = [x for x in r["fg_fsr3"] if _point_in_spans(x["t"], spans, pad=0.5)]
        fg_d = [x for x in r["fg_dlssg"] if _point_in_spans(x["t"], spans, pad=0.5)]
        fg_all = fg_f or fg_d
        if fg_all:
            m["fg_game_fps"] = statistics.mean(x["game_fps"] for x in fg_all)
            m["fg_shown_fps"] = statistics.mean(x["shown_fps"] for x in fg_all)
            tot_n = sum(x["gen_total"] for x in fg_all)
            if tot_n > 0:
                m["fg_gen_pct"] = 100.0 * sum(x["gen_on"] for x in fg_all) / tot_n
        if fg_d:
            m["fg_reflex_ms"] = statistics.mean(x["reflex_ms"] for x in fg_d)
            m["fg_dlssg_gpu_ms"] = statistics.mean(x["gpu_ms"] for x in fg_d)

        fg_gpu = [x for x in r["fg_fsr3_gpu"] if _point_in_spans(x["t"], spans, pad=0.5)]
        if fg_gpu:
            m["fg_interp_ms"] = statistics.mean(x["interp_ms"] for x in fg_gpu)
            m["fg_interp_max_ms"] = max(x["interp_max_ms"] for x in fg_gpu)
            preps = [x["prep_ms"] for x in fg_gpu if x["prep_ms"] is not None]
            if preps:
                m["fg_prep_ms"] = statistics.mean(preps)

        # Movie metrics
        mv = [v for v in r["movie"] if _point_in_spans(v["t"], spans, pad=1.0)]
        if mv:
            tot_over = sum(v["over"] for v in mv if v["over"] > 0)
            if tot_over > 0:
                m["movie_decode_ms"] = sum(v["decode_ms"] * v["over"] for v in mv if v["over"] > 0) / tot_over
            else:
                m["movie_decode_ms"] = statistics.mean(v["decode_ms"] for v in mv)
            m["movie_decode_max"] = max(v["slowest_ms"] for v in mv)
            dts = [(v["dacq"], v["dt"]) for v in mv if v["dt"] is not None and v["dacq"] is not None]
            if dts and sum(dt for _, dt in dts) > 0:
                m["movie_fps"] = sum(da for da, _ in dts) / sum(dt for _, dt in dts)
            st = [v["dstarved"] for v in mv if v["dstarved"] is not None]
            if st:
                m["movie_starved"] = float(sum(st))

        out[name] = m
    return out


def extract_run_metrics(r: dict[str, Any]) -> dict[str, Any]:
    m: dict[str, float] = {}

    # Boot time
    if r["boot_first_frame_s"] is not None:
        m["boot_first_frame_s"] = r["boot_first_frame_s"]

    # Whole-run hitch counts (split gameplay vs loading, excluding initial 15s boot/title)
    gp50 = [sf for sf in r["slow_frames"] if not sf["loading"] and sf["t"] >= 15.0 and sf["took"] >= 50.0]
    gp100 = [sf for sf in gp50 if sf["took"] >= 100.0]
    ld100 = [sf for sf in r["slow_frames"] if sf["loading"] and sf["took"] >= 100.0]
    m["hitch_gp50_cnt"] = float(len(gp50))
    m["hitch_gp50_total_ms"] = sum(sf["took"] for sf in gp50)
    m["hitch_gp50_worst_ms"] = max((sf["took"] for sf in gp50), default=0.0)
    m["hitch_gp100_cnt"] = float(len(gp100))
    m["hitch_ld100_cnt"] = float(len(ld100))
    m["hitch_ld100_worst_ms"] = max((sf["took"] for sf in ld100), default=0.0)

    # RAM metrics
    if r["mem_footprint"]:
        peak_fp = max(x["peak_gb"] for x in r["mem_footprint"])
        if peak_fp > 0.0:
            m["ram_footprint_peak_gb"] = peak_fp
    if r["mem_system"]:
        init_ram_free = r["mem_system"][0]["ram_free_gb"]
        min_ram_free = min(x["ram_free_gb"] for x in r["mem_system"])
        m["ram_sys_delta_gb"] = max(0.0, init_ram_free - min_ram_free)
        init_com_free = r["mem_system"][0]["commit_free_gb"]
        min_com_free = min(x["commit_free_gb"] for x in r["mem_system"])
        m["commit_sys_delta_gb"] = max(0.0, init_com_free - min_com_free)

        vram_entries = [x for x in r["mem_system"] if "vram_use_gb" in x]
        if vram_entries:
            peak_v = max(vram_entries, key=lambda x: x["vram_use_gb"])
            m["vram_os_peak_gb"] = peak_v["vram_use_gb"]
            if peak_v["vram_budget_gb"] > 0:
                m["vram_os_peak_pct"] = 100.0 * peak_v["vram_use_gb"] / peak_v["vram_budget_gb"]
            m["vram_driver_peak_gb"] = max(x["vram_driver_gb"] for x in vram_entries)
            m["vma_taken_peak_gb"] = max(x["vma_taken_gb"] for x in vram_entries)
            m["vma_used_peak_gb"] = max(x["vma_used_gb"] for x in vram_entries)

    # Latest `loaded` census (or latest overall census)
    if r["census"]:
        loaded_tags = [c for tag, c in r["census"].items() if tag.startswith("loaded")]
        chosen = max(loaded_tags, key=lambda c: c["t"]) if loaded_tags else max(r["census"].values(), key=lambda c: c["t"])
        for ck, mk in [
            ("images_mib", "census_images_mib"),
            ("buffers_mib", "census_buffers_mib"),
            ("driver_allocs_mib", "census_driver_mib"),
            ("vma_taken_mib", "census_vma_taken_mib"),
            ("vma_used_mib", "census_vma_used_mib"),
            ("vma_free_mib", "census_vma_free_mib"),
            ("vma_free_pct", "census_vma_free_pct"),
            ("mirrors_mib", "census_mirrors_mib"),
            ("pinned_ram_mib", "census_pinned_ram_mib"),
        ]:
            if ck in chosen:
                m[mk] = float(chosen[ck])

    # Hitch cause breakdown (gameplay >= 50ms)
    causes: dict[str, list[float]] = {}
    for sf in gp50:
        row = causes.setdefault(sf["cause"], [0.0, 0.0, 0.0])
        row[0] += 1.0
        row[1] += sf["took"]
        row[2] = max(row[2], sf["took"])

    return {"metrics": m, "gp50_causes": causes}


# ---------------------------------------------------------------------------
# Metric definitions: (key, label, better [+1 higher, -1 lower, 0 neutral], fmt)
# ---------------------------------------------------------------------------

SCENE_METRICS: list[tuple[str, str, int, str]] = [
    ("fps", "mean fps", 1, "{:.1f}"),
    ("low1", "1% low fps", 1, "{:.1f}"),
    ("median_ms", "median frame ms", -1, "{:.2f}"),
    ("worst", "worst frame ms", -1, "{:.1f}"),
    ("over25", "frames > 25 ms", -1, "{:.0f}"),
    ("over50", "frames > 50 ms", -1, "{:.0f}"),
    ("over2x", "frames > 2x median", -1, "{:.0f}"),
    ("replay_ms", "render replay ms/frame", -1, "{:.2f}"),
    ("replay_per_1k", "replay ms / 1k draws", -1, "{:.2f}"),
    ("sets_us", "descriptor sets us/draw", -1, "{:.2f}"),
    ("draws", "draws/frame", 0, "{:.0f}"),
    ("gpu_ms", "GPU ms/frame", -1, "{:.2f}"),
    ("gpu_p99", "GPU ms/frame p99", -1, "{:.2f}"),
    ("fg_game_fps", "FG game fps", 1, "{:.1f}"),
    ("fg_shown_fps", "FG shown fps", 1, "{:.1f}"),
    ("fg_gen_pct", "FG generated %", 1, "{:.1f}%"),
    ("fg_interp_ms", "FSR 3 interp ms", -1, "{:.2f}"),
    ("fg_interp_max_ms", "FSR 3 interp max ms", -1, "{:.2f}"),
    ("fg_prep_ms", "FSR 3 prepare ms", -1, "{:.2f}"),
    ("fg_reflex_ms", "DLSS-G Reflex ms", -1, "{:.2f}"),
    ("fg_dlssg_gpu_ms", "DLSS-G GPU ms", -1, "{:.2f}"),
    ("movie_fps", "video fps", 1, "{:.1f}"),
    ("movie_decode_ms", "video decode ms/pkt", -1, "{:.2f}"),
    ("movie_decode_max", "video slowest decode ms", -1, "{:.1f}"),
    ("movie_starved", "video starved frames", -1, "{:.0f}"),
]

RUN_METRICS: list[tuple[str, str, int, str]] = [
    ("boot_first_frame_s", "boot to first frame (s)", -1, "{:.2f}"),
    ("hitch_gp50_cnt", "gameplay hitches >= 50 ms", -1, "{:.0f}"),
    ("hitch_gp50_total_ms", "gameplay >= 50 ms total (ms)", -1, "{:.0f}"),
    ("hitch_gp50_worst_ms", "gameplay worst hitch (ms)", -1, "{:.1f}"),
    ("hitch_gp100_cnt", "gameplay hitches >= 100 ms", -1, "{:.0f}"),
    ("hitch_ld100_cnt", "loading hitches >= 100 ms", -1, "{:.0f}"),
    ("hitch_ld100_worst_ms", "loading worst hitch (ms)", -1, "{:.1f}"),
    ("ram_footprint_peak_gb", "RAM peak footprint (GB)", -1, "{:.2f}"),
    ("ram_sys_delta_gb", "RAM system delta (GB)", -1, "{:.2f}"),
    ("commit_sys_delta_gb", "Commit system delta (GB)", -1, "{:.2f}"),
    ("census_pinned_ram_mib", "pinned RAM slabs (MiB)", -1, "{:.0f}"),
    ("vram_os_peak_gb", "VRAM OS in-use peak (GB)", -1, "{:.2f}"),
    ("vram_os_peak_pct", "VRAM peak % of OS budget", -1, "{:.1f}%"),
    ("vram_driver_peak_gb", "VRAM driver allocs peak (GB)", -1, "{:.2f}"),
    ("vma_taken_peak_gb", "VMA allocator taken peak (GB)", -1, "{:.2f}"),
    ("vma_used_peak_gb", "VMA allocator handed out peak (GB)", -1, "{:.2f}"),
    ("census_images_mib", "census video images (MiB)", -1, "{:.0f}"),
    ("census_buffers_mib", "census video buffers (MiB)", -1, "{:.0f}"),
    ("census_driver_mib", "census driver allocs (MiB)", -1, "{:.0f}"),
    ("census_vma_taken_mib", "census VMA taken (MiB)", -1, "{:.0f}"),
    ("census_vma_used_mib", "census VMA handed out (MiB)", -1, "{:.0f}"),
    ("census_vma_free_mib", "census VMA free-in-blocks (MiB)", -1, "{:.0f}"),
    ("census_vma_free_pct", "census VMA fragmentation (%)", -1, "{:.0f}%"),
    ("census_mirrors_mib", "census pool mirrors (MiB)", -1, "{:.0f}"),
]


# ---------------------------------------------------------------------------
# Comparison & Regression Gates (`analyze`)
# ---------------------------------------------------------------------------

def _non_overlapping(xa: list[float], xb: list[float], better: int) -> bool:
    if len(xa) < 2 or len(xb) < 2:
        return False
    if better > 0:
        return min(xb) > max(xa)
    if better < 0:
        return max(xb) < min(xa)
    return False


def _compare_metric_series(
    key: str,
    label: str,
    better: int,
    fmt: str,
    xa: list[float],
    xb: list[float],
    noise_pct: float,
) -> dict[str, Any] | None:
    if not xa and not xb:
        return None
    med_a = statistics.median(xa) if xa else None
    med_b = statistics.median(xb) if xb else None
    pct = None
    delta = None
    direction = "neutral"
    if med_a is not None and med_b is not None:
        delta = med_b - med_a
        if abs(med_a) > 1e-9:
            pct = (delta / abs(med_a)) * 100.0
            if better != 0 and abs(pct) >= noise_pct:
                direction = "better" if (pct > 0) == (better > 0) else "worse"
        elif better != 0 and abs(delta) > 1e-9:
            direction = "better" if (delta > 0) == (better > 0) else "worse"
    return {
        "key": key,
        "label": label,
        "better": better,
        "fmt": fmt,
        "a_med": med_a,
        "a_min": min(xa) if xa else None,
        "a_max": max(xa) if xa else None,
        "a_n": len(xa),
        "b_med": med_b,
        "b_min": min(xb) if xb else None,
        "b_max": max(xb) if xb else None,
        "b_n": len(xb),
        "delta": delta,
        "pct": pct,
        "direction": direction,
        "clear_improvement": direction == "better" and _non_overlapping(xa, xb, better),
    }


def _evaluate_gates(
    scenes_cmp: dict[str, list[dict[str, Any]]],
    run_cmp: list[dict[str, Any]],
    logs_a: list[dict[str, Any]],
    logs_b: list[dict[str, Any]],
    new_errors: list[str],
    thresholds: dict[str, float],
) -> tuple[str, list[dict[str, str]]]:
    findings: list[dict[str, str]] = []

    # 1. Hard log failures in candidate B
    for lg in logs_b:
        for hf in lg["hard_fails"]:
            findings.append({"severity": "FAIL", "area": "log", "detail": f"{Path(lg['path']).name}: {hf}"})
    for err in new_errors:
        findings.append({"severity": "FAIL", "area": "new_error", "detail": f"New error in candidate log: {err}"})

    # Soft warnings new in candidate B (not present in A)
    warns_a = {w for lg in logs_a for w in lg["soft_warns"]}
    warns_b = {w for lg in logs_b for w in lg["soft_warns"]}
    for sw in sorted(warns_b - warns_a):
        findings.append({"severity": "WARN", "area": "log_warn", "detail": f"New warning in candidate: {sw}"})

    # 2. Scene performance gates
    for sc, rows in scenes_cmp.items():
        by_k = {r["key"]: r for r in rows}
        is_load_scene = "load" in sc.lower() or "transition" in sc.lower()

        def check_drop(k: str, warn_t: float, fail_t: float, label: str) -> None:
            row = by_k.get(k)
            if not row or row["pct"] is None:
                return
            if row["pct"] <= fail_t:
                findings.append({"severity": "FAIL", "area": sc, "detail": f"{label} regressed {row['pct']:+.1f}% ({row['a_med']:.1f} -> {row['b_med']:.1f})"})
            elif row["pct"] <= warn_t:
                findings.append({"severity": "WARN", "area": sc, "detail": f"{label} dropped {row['pct']:+.1f}% ({row['a_med']:.1f} -> {row['b_med']:.1f})"})

        def check_rise(k: str, warn_t: float, fail_t: float, label: str) -> None:
            row = by_k.get(k)
            if not row or row["pct"] is None:
                return
            if row["pct"] >= fail_t:
                findings.append({"severity": "FAIL", "area": sc, "detail": f"{label} regressed {row['pct']:+.1f}% ({row['a_med']:.2f} -> {row['b_med']:.2f})"})
            elif row["pct"] >= warn_t:
                findings.append({"severity": "WARN", "area": sc, "detail": f"{label} increased {row['pct']:+.1f}% ({row['a_med']:.2f} -> {row['b_med']:.2f})"})

        check_drop("fps", thresholds["fps_warn_pct"], thresholds["fps_fail_pct"], "mean fps")
        # 1% low on loading scenes is inherently noisier; treat as WARN only on load scenes
        if is_load_scene:
            row = by_k.get("low1")
            if row and row["pct"] is not None and row["pct"] <= thresholds["low1_fail_pct"]:
                findings.append({"severity": "WARN", "area": sc, "detail": f"1% low fps in load scene dropped {row['pct']:+.1f}% ({row['a_med']:.1f} -> {row['b_med']:.1f})"})
        else:
            check_drop("low1", thresholds["low1_warn_pct"], thresholds["low1_fail_pct"], "1% low fps")

        check_rise("gpu_ms", thresholds["gpu_ms_warn_pct"], thresholds["gpu_ms_fail_pct"], "GPU ms/frame")
        check_rise("replay_ms", thresholds["replay_ms_warn_pct"], thresholds["replay_ms_fail_pct"], "render replay ms/frame")
        check_drop("fg_shown_fps", thresholds["fg_shown_fps_warn_pct"], thresholds["fg_shown_fps_fail_pct"], "FG shown fps")
        check_rise("fg_interp_ms", thresholds["fg_interp_ms_warn_pct"], thresholds["fg_interp_ms_fail_pct"], "FSR 3 interp ms")

        w_row = by_k.get("worst")
        if w_row and w_row["pct"] is not None and w_row["delta"] is not None:
            if w_row["pct"] >= thresholds["worst_ms_warn_pct"] and w_row["delta"] >= thresholds["worst_ms_min_delta_ms"]:
                findings.append({
                    "severity": "WARN",
                    "area": sc,
                    "detail": f"worst frame ms increased {w_row['pct']:+.1f}% ({w_row['a_med']:.1f} -> {w_row['b_med']:.1f} ms)",
                })

    # 3. Whole-run hitches, RAM, VRAM gates
    run_by_k = {r["key"]: r for r in run_cmp}
    gp100 = run_by_k.get("hitch_gp100_cnt")
    if gp100 and gp100["delta"] is not None and gp100["delta"] >= thresholds["hitch_gp100_fail_delta"]:
        findings.append({
            "severity": "FAIL",
            "area": "hitches",
            "detail": f"gameplay hitches >= 100 ms increased by {gp100['delta']:+.0f} ({gp100['a_med']:.0f} -> {gp100['b_med']:.0f})",
        })
    gp50 = run_by_k.get("hitch_gp50_cnt")
    if gp50 and gp50["delta"] is not None and gp50["delta"] >= thresholds["hitch_gp50_warn_delta"]:
        findings.append({
            "severity": "WARN",
            "area": "hitches",
            "detail": f"gameplay hitches >= 50 ms increased by {gp50['delta']:+.0f} ({gp50['a_med']:.0f} -> {gp50['b_med']:.0f})",
        })

    for vk, vlabel in [("vram_os_peak_gb", "VRAM OS peak"), ("vma_taken_peak_gb", "VMA taken peak")]:
        vr = run_by_k.get(vk)
        if vr and vr["pct"] is not None and vr["delta"] is not None and vr["delta"] >= thresholds["vram_min_delta_gb"]:
            if vr["pct"] >= thresholds["vram_fail_pct"]:
                findings.append({"severity": "FAIL", "area": "vram", "detail": f"{vlabel} increased {vr['pct']:+.1f}% ({vr['a_med']:.2f} -> {vr['b_med']:.2f} GB)"})
            elif vr["pct"] >= thresholds["vram_warn_pct"]:
                findings.append({"severity": "WARN", "area": "vram", "detail": f"{vlabel} increased {vr['pct']:+.1f}% ({vr['a_med']:.2f} -> {vr['b_med']:.2f} GB)"})

    rr = run_by_k.get("ram_sys_delta_gb")
    if rr and rr["pct"] is not None and rr["delta"] is not None:
        if rr["pct"] >= thresholds["ram_warn_pct"] and rr["delta"] >= thresholds["ram_min_delta_gb"]:
            findings.append({"severity": "WARN", "area": "ram", "detail": f"RAM system delta increased {rr['pct']:+.1f}% ({rr['a_med']:.2f} -> {rr['b_med']:.2f} GB)"})

    verdict = "PASS"
    if any(f["severity"] == "FAIL" for f in findings):
        verdict = "FAIL"
    elif any(f["severity"] == "WARN" for f in findings):
        verdict = "WARN"
    return verdict, findings


def _build_release_highlights(
    label: str,
    target: str,
    names: list[str],
    setup: dict[str, str],
    scenes_cmp: dict[str, list[dict[str, Any]]],
    run_cmp: list[dict[str, Any]],
    n_a: int,
    n_b: int,
    thresholds: dict[str, float],
) -> list[str]:
    hw_bits = [setup.get("gpu", ""), setup.get("output", ""), setup.get("upscaler", "")]
    if setup.get("framegen"):
        hw_bits.append(f"{setup['framegen']} FG")
    hw_ctx = ", ".join(b for b in hw_bits if b) or target
    hi_pct = thresholds["highlight_pct"]
    bullets: list[str] = []

    highlight_scene_keys = {"fps", "low1", "fg_shown_fps", "fg_interp_ms", "gpu_ms", "worst"}
    for sc, rows in scenes_cmp.items():
        by_k = {r["key"]: r for r in rows}
        # Skip cap-limited FPS mentions (e.g. both sides pinned at 120.0 / 60.0 fps)
        fps_row = by_k.get("fps")
        cap_limited = bool(
            fps_row
            and fps_row["a_med"] is not None
            and fps_row["b_med"] is not None
            and abs(fps_row["b_med"] - fps_row["a_med"]) < 0.3
            and any(abs(fps_row["a_med"] - c) < 0.5 for c in (30.0, 60.0, 120.0))
        )
        parts: list[str] = []
        for r in rows:
            if r["key"] not in highlight_scene_keys:
                continue
            if r["key"] == "fps" and cap_limited:
                continue
            if r["direction"] != "better" or r["pct"] is None:
                continue
            if abs(r["pct"]) < hi_pct:
                continue
            # Require non-overlapping spread when n >= 2 so we don't brag about noisy wins
            if n_a >= 2 and n_b >= 2 and not r["clear_improvement"]:
                continue
            if r["key"] == "worst" and abs(r["delta"]) < 10.0:
                continue
            a_s = r["fmt"].format(r["a_med"])
            b_s = r["fmt"].format(r["b_med"])
            parts.append(f"{r['label']} {a_s} -> {b_s} ({r['pct']:+.1f}%)")
        if parts:
            tag_prefix = f"[{label}] " if label else ""
            bullets.append(
                f"{tag_prefix}**{sc}** ({hw_ctx}, {names[0]} -> {names[1]}, n={min(n_a, n_b)}): " + "; ".join(parts)
            )

    # Whole-run VRAM / RAM / boot highlights
    mem_parts: list[str] = []
    for r in run_cmp:
        if r["key"] not in ("vram_os_peak_gb", "census_vma_taken_mib", "ram_sys_delta_gb", "boot_first_frame_s"):
            continue
        if r["direction"] != "better" or r["pct"] is None or abs(r["pct"]) < hi_pct:
            continue
        if n_a >= 2 and n_b >= 2 and not r["clear_improvement"]:
            continue
        a_s = r["fmt"].format(r["a_med"])
        b_s = r["fmt"].format(r["b_med"])
        mem_parts.append(f"{r['label']} {a_s} -> {b_s} ({r['pct']:+.1f}%)")
    if mem_parts:
        tag_prefix = f"[{label}] " if label else ""
        bullets.append(
            f"{tag_prefix}**Memory / Boot** ({hw_ctx}, {names[0]} -> {names[1]}, n={min(n_a, n_b)}): " + "; ".join(mem_parts)
        )
    return bullets


def analyze_logs(
    a_paths: list[Path],
    b_paths: list[Path],
    names: list[str],
    label: str = "",
    target: str = "local",
    thresholds: dict[str, float] | None = None,
) -> dict[str, Any]:
    th = dict(DEFAULT_THRESHOLDS)
    if thresholds:
        th.update(thresholds)

    logs_a = [parse_log(p) for p in a_paths]
    logs_b = [parse_log(p) for p in b_paths]

    # Setup consistency check
    setup_notes: list[str] = []
    all_setup_keys = sorted({k for lg in logs_a + logs_b for k in lg["setup"]})
    for k in all_setup_keys:
        if k == "runtime":
            continue
        va = sorted({lg["setup"].get(k, "-") for lg in logs_a})
        vb = sorted({lg["setup"].get(k, "-") for lg in logs_b})
        if set(va) != set(vb):
            setup_notes.append(f"Setup differs on `{k}`: {names[0]}={va} vs {names[1]}={vb}")

    # Scene comparisons
    sa = [extract_scene_metrics(lg) for lg in logs_a]
    sb = [extract_scene_metrics(lg) for lg in logs_b]
    scenes = sorted({sc for d in sa + sb for sc in d})
    scenes_cmp: dict[str, list[dict[str, Any]]] = {}
    for sc in scenes:
        rows = []
        for k, mlabel, better, fmt in SCENE_METRICS:
            xa = [d[sc][k] for d in sa if sc in d and k in d[sc]]
            xb = [d[sc][k] for d in sb if sc in d and k in d[sc]]
            row = _compare_metric_series(k, mlabel, better, fmt, xa, xb, th["noise_pct"])
            if row:
                rows.append(row)
        scenes_cmp[sc] = rows

    # Whole-run comparisons (RAM, VRAM, hitches, boot)
    ra = [extract_run_metrics(lg) for lg in logs_a]
    rb = [extract_run_metrics(lg) for lg in logs_b]
    run_cmp: list[dict[str, Any]] = []
    for k, mlabel, better, fmt in RUN_METRICS:
        xa = [d["metrics"][k] for d in ra if k in d["metrics"]]
        xb = [d["metrics"][k] for d in rb if k in d["metrics"]]
        row = _compare_metric_series(k, mlabel, better, fmt, xa, xb, th["noise_pct"])
        if row:
            run_cmp.append(row)

    # Hitch cause diff (median total ms across runs)
    all_causes = sorted({c for d in ra + rb for c in d["gp50_causes"]})
    hitch_causes: list[dict[str, Any]] = []
    for c in all_causes:
        a_cnt = statistics.median(d["gp50_causes"].get(c, [0.0, 0.0, 0.0])[0] for d in ra)
        b_cnt = statistics.median(d["gp50_causes"].get(c, [0.0, 0.0, 0.0])[0] for d in rb)
        a_ms = statistics.median(d["gp50_causes"].get(c, [0.0, 0.0, 0.0])[1] for d in ra)
        b_ms = statistics.median(d["gp50_causes"].get(c, [0.0, 0.0, 0.0])[1] for d in rb)
        hitch_causes.append({"cause": c, "a_cnt": a_cnt, "b_cnt": b_cnt, "a_ms": a_ms, "b_ms": b_ms})
    hitch_causes.sort(key=lambda x: -(x["b_ms"] + x["a_ms"]))

    # Normalized Error & Warning template diffs
    errs_a = set().union(*(lg["error_templates"].keys() for lg in logs_a))
    errs_b = set().union(*(lg["error_templates"].keys() for lg in logs_b))
    warns_a = set().union(*(lg["warn_templates"].keys() for lg in logs_a))
    warns_b = set().union(*(lg["warn_templates"].keys() for lg in logs_b))
    new_errors = sorted(errs_b - errs_a)
    resolved_errors = sorted(errs_a - errs_b)
    new_warns = sorted(warns_b - warns_a)
    resolved_warns = sorted(warns_a - warns_b)

    verdict, findings = _evaluate_gates(scenes_cmp, run_cmp, logs_a, logs_b, new_errors, th)

    rep_setup = dict(logs_b[0]["setup"]) if logs_b else {}
    highlights = _build_release_highlights(
        label, target, names, rep_setup, scenes_cmp, run_cmp, len(logs_a), len(logs_b), th
    )

    return {
        "label": label or f"{names[0]}-vs-{names[1]}",
        "target": target,
        "names": names,
        "n_a": len(logs_a),
        "n_b": len(logs_b),
        "setup_a": logs_a[0]["setup"] if logs_a else {},
        "setup_b": rep_setup,
        "setup_notes": setup_notes,
        "verdict": verdict,
        "findings": findings,
        "scenes": scenes_cmp,
        "run_metrics": run_cmp,
        "hitch_causes": hitch_causes,
        "log_diff": {
            "new_errors": new_errors,
            "resolved_errors": resolved_errors,
            "new_warnings": new_warns,
            "resolved_warnings": resolved_warns,
            "hard_fails_a": sorted({h for lg in logs_a for h in lg["hard_fails"]}),
            "hard_fails_b": sorted({h for lg in logs_b for h in lg["hard_fails"]}),
            "soft_warns_a": sorted({w for lg in logs_a for w in lg["soft_warns"]}),
            "soft_warns_b": sorted({w for lg in logs_b for w in lg["soft_warns"]}),
        },
        "release_highlights": highlights,
    }


def _fmt_cell(row: dict[str, Any], side: str) -> str:
    med = row[f"{side}_med"]
    if med is None:
        return "-"
    f = row["fmt"]
    s = f.format(med)
    if row[f"{side}_n"] > 1:
        s += f" [{f.format(row[f'{side}_min'])}..{f.format(row[f'{side}_max'])}]"
    return s


def _fmt_change(row: dict[str, Any]) -> str:
    if row["pct"] is not None:
        tag = f" **{row['direction']}**" if row["direction"] != "neutral" else ""
        star = " *" if row["clear_improvement"] else ""
        return f"{row['pct']:+.1f}%{tag}{star}"
    if row["delta"] is not None and abs(row["delta"]) > 1e-9:
        tag = f" **{row['direction']}**" if row["direction"] != "neutral" else ""
        return f"{row['delta']:+.1f}{tag}"
    return "-"


def format_analysis_md(res: dict[str, Any]) -> str:
    na, nb = res["names"]
    lines: list[str] = []
    lines.append(f"# Pre-Release A/B Audit: `{res['label']}` ({res['target']}) — **{res['verdict']}**")
    lines.append("")
    sb = res["setup_b"]
    lines.append(f"- **Comparison**: `{na}` (n={res['n_a']}) -> `{nb}` (n={res['n_b']})")
    if sb.get("gpu"):
        lines.append(f"- **GPU**: {sb['gpu']}")
    if sb.get("cpu"):
        lines.append(f"- **CPU**: {sb['cpu']}")
    if sb.get("output"):
        lines.append(f"- **Output**: {sb['output']} | **Upscaler**: {sb.get('upscaler', '-')} | **Frame Gen**: {sb.get('framegen', 'off')} | **HDR**: {sb.get('hdr', '-')}")
    if res["setup_a"].get("runtime") or sb.get("runtime"):
        lines.append(f"- **Runtime builds**: `{res['setup_a'].get('runtime', '-')}` -> `{sb.get('runtime', '-')}`")
    for note in res["setup_notes"]:
        lines.append(f"- **SETUP NOTE**: {note}")
    lines.append("")

    # Gate findings
    if res["findings"]:
        lines.append("## Gate Findings")
        lines.append("")
        for f in res["findings"]:
            lines.append(f"- **[{f['severity']}]** `{f['area']}`: {f['detail']}")
        lines.append("")
    else:
        lines.append("## Gate Findings")
        lines.append("")
        lines.append("- All performance, memory, hitch, and log health gates passed.")
        lines.append("")

    # Scene tables
    for sc, rows in res["scenes"].items():
        lines.append(f"## Scene: `{sc}`")
        lines.append("")
        lines.append(f"| Metric | {na} (n={res['n_a']}) | {nb} (n={res['n_b']}) | Change |")
        lines.append("|---|---:|---:|---:|")
        for r in rows:
            lines.append(f"| {r['label']} | {_fmt_cell(r, 'a')} | {_fmt_cell(r, 'b')} | {_fmt_change(r)} |")
        lines.append("")

    # Whole-run RAM / VRAM / Hitches / Boot table
    if res["run_metrics"]:
        lines.append("## Whole-Run Metrics (Boot, Hitches, RAM, VRAM)")
        lines.append("")
        lines.append(f"| Metric | {na} (n={res['n_a']}) | {nb} (n={res['n_b']}) | Change |")
        lines.append("|---|---:|---:|---:|")
        for r in res["run_metrics"]:
            lines.append(f"| {r['label']} | {_fmt_cell(r, 'a')} | {_fmt_cell(r, 'b')} | {_fmt_change(r)} |")
        lines.append("")

    # Gameplay hitch causes
    if res["hitch_causes"]:
        lines.append("## Gameplay Hitch Breakdown (>= 50 ms, median per run)")
        lines.append("")
        lines.append(f"| Cause | {na} cnt / ms | {nb} cnt / ms |")
        lines.append("|---|---:|---:|")
        for hc in res["hitch_causes"]:
            lines.append(f"| {hc['cause']} | {hc['a_cnt']:.0f} / {hc['a_ms']:.0f} ms | {hc['b_cnt']:.0f} / {hc['b_ms']:.0f} ms |")
        lines.append("")

    # Log health diff
    ld = res["log_diff"]
    lines.append("## Log Health Diff")
    lines.append("")
    lines.append(f"- **Hard failures**: base={len(ld['hard_fails_a'])}, candidate={len(ld['hard_fails_b'])}")
    lines.append(f"- **New errors in candidate**: {len(ld['new_errors'])} | **Resolved errors**: {len(ld['resolved_errors'])}")
    lines.append(f"- **New warnings in candidate**: {len(ld['new_warnings'])} | **Resolved warnings**: {len(ld['resolved_warnings'])}")
    for e in ld["new_errors"][:15]:
        lines.append(f"  - NEW ERROR: `{e}`")
    for e in ld["resolved_errors"][:10]:
        lines.append(f"  - RESOLVED ERROR: `{e}`")
    for w in ld["new_warnings"][:15]:
        lines.append(f"  - NEW WARN: `{w}`")
    for w in ld["resolved_warnings"][:10]:
        lines.append(f"  - RESOLVED WARN: `{w}`")
    lines.append("")

    # Release-notes candidates
    lines.append("## Release-Notes Candidate Metrics")
    lines.append("")
    if res["release_highlights"]:
        lines.append("_Non-overlapping improvements >= 5% (`*` in tables above):_")
        lines.append("")
        for b in res["release_highlights"]:
            lines.append(f"- {b}")
    else:
        lines.append("- No >= 5% non-overlapping improvements to highlight in release notes (stability/parity run).")
    lines.append("")
    return "\n".join(lines)


# ---------------------------------------------------------------------------
# Subcommand: summarize (multi-variant / multi-target master report)
# ---------------------------------------------------------------------------

def format_summary_md(reports: list[dict[str, Any]], changes: dict[str, Any] | None) -> str:
    overall = "PASS"
    if any(r["verdict"] == "FAIL" for r in reports):
        overall = "FAIL"
    elif any(r["verdict"] == "WARN" for r in reports):
        overall = "WARN"

    lines: list[str] = []
    hdr = "Pre-Release Verification Summary"
    if changes:
        hdr += f": `{changes['base_ref']}` -> `{changes['head_ref']}` ({changes['head_sha']})"
    lines.append(f"# {hdr} — **{overall}**")
    lines.append("")
    lines.append(f"Generated: {datetime.datetime.now().isoformat(timespec='seconds')}")
    lines.append("")

    lines.append("## Variant Matrix Results")
    lines.append("")
    lines.append("| Variant | Target | GPU | Upscaler / FG | Runs | Verdict | Findings |")
    lines.append("|---|---|---|---|---:|---|---|")
    for r in reports:
        sb = r.get("setup_b", {})
        up = sb.get("upscaler", "-")
        fg = sb.get("framegen", "off")
        fc = f"{sum(1 for f in r['findings'] if f['severity'] == 'FAIL')}F / {sum(1 for f in r['findings'] if f['severity'] == 'WARN')}W"
        lines.append(
            f"| `{r['label']}` | {r['target']} | {sb.get('gpu', '-')} | {up} / {fg} | {r['n_a']}/{r['n_b']} | **{r['verdict']}** | {fc} |"
        )
    lines.append("")

    all_findings = [(r["label"], r["target"], f) for r in reports for f in r["findings"]]
    if all_findings:
        lines.append("## All Regressions & Warnings")
        lines.append("")
        for lbl, tgt, f in all_findings:
            lines.append(f"- **[{f['severity']}]** `{lbl}` ({tgt}) / `{f['area']}`: {f['detail']}")
        lines.append("")

    all_highlights = [b for r in reports for b in r.get("release_highlights", [])]
    lines.append("## Release-Notes Candidate Metrics")
    lines.append("")
    if all_highlights:
        for b in all_highlights:
            lines.append(f"- {b}")
    else:
        lines.append("- No clear >= 5% performance/memory deltas to call out in release notes.")
    lines.append("")

    if changes:
        lines.append("## Merged PR Coverage Since Base Tag")
        lines.append("")
        lines.append(f"Total first-parent commits: {changes['commit_count']} ({changes['runtime_commit_count']} runtime).")
        lines.append("")
        for c in changes["commits"]:
            pr = f"#{c['pr']}" if c["pr"] else c["sha"]
            tag = "runtime" if c["runtime_touched"] else "non-runtime"
            lines.append(f"- **{pr}** [{tag}] ({', '.join(c['subsystems'])}): {c['title']}")
        lines.append("")

    return "\n".join(lines)


# ---------------------------------------------------------------------------
# CLI
# ---------------------------------------------------------------------------

def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)

    p_ch = sub.add_parser("changes", help="Inspect merge commits from base tag to candidate ref and propose A/B matrix")
    p_ch.add_argument("--repo", type=Path, default=Path.cwd(), help="Git repository root (default: cwd)")
    p_ch.add_argument("--base", default=None, help="Base git tag/ref (default: latest semver v* tag)")
    p_ch.add_argument("--head", default="master", help="Candidate git ref (default: master)")
    p_ch.add_argument("--json", action="store_true", help="Print JSON instead of Markdown")
    p_ch.add_argument("--out-json", type=Path, default=None, help="Also save structured JSON to this path")
    p_ch.add_argument("--out-md", type=Path, default=None, help="Also save Markdown to this path")

    p_an = sub.add_parser("analyze", help="Analyze A vs B fefw.log sets for performance, hitches, RAM/VRAM, FG, and log health")
    p_an.add_argument("--a", nargs="+", type=Path, required=True, help="Baseline fefw.log file(s)")
    p_an.add_argument("--b", nargs="+", type=Path, required=True, help="Candidate fefw.log file(s)")
    p_an.add_argument("--names", nargs=2, default=["base", "candidate"], metavar=("BASE", "CAND"))
    p_an.add_argument("--label", default="", help="Variant label (e.g. dagsion-fg-fsr3)")
    p_an.add_argument("--target", default="local", help="Target device label (e.g. desktop, ally-x)")
    p_an.add_argument("--thresholds", type=Path, default=None, help="Optional JSON file overriding DEFAULT_THRESHOLDS")
    p_an.add_argument("--json", action="store_true", help="Print JSON instead of Markdown")
    p_an.add_argument("--out-json", type=Path, default=None, help="Save JSON report to this path")
    p_an.add_argument("--out-md", type=Path, default=None, help="Save Markdown report to this path")

    p_sum = sub.add_parser("summarize", help="Aggregate multiple analyze JSON reports (+ optional changes JSON) into one summary")
    p_sum.add_argument("--reports", nargs="+", type=Path, required=True, help="JSON files written by `analyze --out-json`")
    p_sum.add_argument("--changes", type=Path, default=None, help="Optional JSON file written by `changes --out-json`")
    p_sum.add_argument("--out-md", type=Path, default=None, help="Write Markdown summary to this path")

    args = ap.parse_args()

    if args.cmd == "changes":
        repo = args.repo.resolve()
        base_ref = args.base or resolve_latest_tag(repo)
        data = collect_changes(repo, base_ref, args.head)
        if args.out_json:
            args.out_json.parent.mkdir(parents=True, exist_ok=True)
            args.out_json.write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8")
        md = format_changes_md(data)
        if args.out_md:
            args.out_md.parent.mkdir(parents=True, exist_ok=True)
            args.out_md.write_text(md, encoding="utf-8")
        print(json.dumps(data, indent=2) if args.json else md)
        return 0

    if args.cmd == "analyze":
        for p in args.a + args.b:
            if not p.is_file():
                ap.error(f"Log file not found: {p}")
        th = json.loads(args.thresholds.read_text(encoding="utf-8")) if args.thresholds else None
        res = analyze_logs(args.a, args.b, args.names, label=args.label, target=args.target, thresholds=th)
        if args.out_json:
            args.out_json.parent.mkdir(parents=True, exist_ok=True)
            args.out_json.write_text(json.dumps(res, indent=2) + "\n", encoding="utf-8")
        md = format_analysis_md(res)
        if args.out_md:
            args.out_md.parent.mkdir(parents=True, exist_ok=True)
            args.out_md.write_text(md, encoding="utf-8")
        print(json.dumps(res, indent=2) if args.json else md)
        return 0 if res["verdict"] != "FAIL" else 1

    if args.cmd == "summarize":
        reps = [json.loads(p.read_text(encoding="utf-8")) for p in args.reports]
        ch = json.loads(args.changes.read_text(encoding="utf-8")) if args.changes else None
        md = format_summary_md(reps, ch)
        if args.out_md:
            args.out_md.parent.mkdir(parents=True, exist_ok=True)
            args.out_md.write_text(md, encoding="utf-8")
        print(md)
        return 0 if all(r["verdict"] != "FAIL" for r in reps) else 1

    return 2


if __name__ == "__main__":
    sys.exit(main())
