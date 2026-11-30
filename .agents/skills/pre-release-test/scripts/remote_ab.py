#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Run fefw-recomp A/B performance routes on a remote Linux/SteamOS handheld over SSH.

Repo-safe: contains no personal paths or LAN IP addresses. Pass --host <user@host>
(or set FEFW_REMOTE_HOST) at runtime.

Workflow:
  1. --preflight: read-only check of SSH connectivity, remote GPU/power/TDP/temp,
     active display session (Desktop Mode or Game Mode / gamescope), and game install.
  2. Staging: creates two isolated play folders under <remote-bench-dir>/play-{base,cand}
     (reflinking binaries/caches and symlinking read-only game data from <remote-game-dir>,
     never touching the base install or personal saves), uploads base/candidate fefw_rt.dll
     (+ optional pdb/locales/fonts), tools/perf/{ab_run,perf_report}.py, routes, and saves.
  3. Execution: runs ab_run.py on the remote device with NXRT_INPUT_JC2_MOUSE=off and
     NXRT_PLAY_CAPTURE_MOUSE=false, then pulls logs & report.md back to local --out.

Never runs the game during --preflight or --dry-run. Always obtain explicit user
approval before running without --preflight / --dry-run.
"""
from __future__ import annotations

import argparse
import datetime
import json
import os
import shlex
import shutil
import subprocess
import sys
from pathlib import Path
from typing import Any

SCRIPT_DIR = Path(__file__).resolve().parent
REPO_ROOT = SCRIPT_DIR.parents[3]
AB_RUN = REPO_ROOT / "tools" / "perf" / "ab_run.py"
PERF_REPORT = REPO_ROOT / "tools" / "perf" / "perf_report.py"
RELEASE_AUDIT = SCRIPT_DIR / "release_audit.py"

PROTECTED_ENV_VAR = "FEFW_PROTECTED_INSTALL"
_PROTECTED_PATHS: list[str] = []

PREFLIGHT_REMOTE_SH = r'''
set -eu
GAME_DIR="$1"
BENCH_DIR="$2"
# Expand leading ~
case "$GAME_DIR" in "~/"*) GAME_DIR="$HOME/${GAME_DIR#\~/}" ;; esac
case "$BENCH_DIR" in "~/"*) BENCH_DIR="$HOME/${BENCH_DIR#\~/}" ;; esac

echo "HOST=$(hostname)"
echo "USER=$(whoami)"
echo "KERNEL=$(uname -r)"
echo "GAME_DIR=$GAME_DIR"
echo "BENCH_DIR=$BENCH_DIR"
echo "HAS_EXE=$( [ -f "$GAME_DIR/fefw.exe" ] && echo 1 || echo 0 )"
echo "HAS_INI=$( [ -f "$GAME_DIR/fefw.ini" ] && echo 1 || echo 0 )"
echo "HAS_FSR_FG=$( [ -f "$GAME_DIR/upscalers/fsr/amd_fidelityfx_vk.dll" ] || [ -f "$GAME_DIR/upscalers/fsr3/amd_fidelityfx_vk.dll" ] || [ -f "$GAME_DIR/amd_fidelityfx_vk.dll" ] && echo 1 || echo 0 )"
VSYNC_VAL="unknown"
if [ -f "$GAME_DIR/controls.ini" ]; then
    VSYNC_VAL="$(awk -F= '/^[[:space:]]*vsync[[:space:]]*=/{gsub(/[[:space:]]/,"",$2); print $2; exit}' "$GAME_DIR/controls.ini" 2>/dev/null || echo unknown)"
fi
echo "CONTROLS_VSYNC=${VSYNC_VAL:-unknown}"
echo "HAS_PYTHON3=$( command -v python3 >/dev/null 2>&1 && echo 1 || echo 0 )"
echo "HAS_RSYNC=$( command -v rsync >/dev/null 2>&1 && echo 1 || echo 0 )"
echo "DISK_FREE=$(df -h "$(dirname "$BENCH_DIR")" 2>/dev/null | awk 'NR==2{print $4 " avail (" $5 " used)"}')"
echo "RUNNING_FEFW=$(pgrep -fa fefw.exe 2>/dev/null | wc -l)"

# Discover GUI display environment from systemd --user and /run/user/$UID
UID_NUM="$(id -u)"
RT_DIR="/run/user/$UID_NUM"
SYS_ENV="$(systemctl --user show-environment 2>/dev/null || true)"
WD="$(printf '%s\n' "$SYS_ENV" | awk -F= '$1=="WAYLAND_DISPLAY"{print $2; exit}')"
DISP="$(printf '%s\n' "$SYS_ENV" | awk -F= '$1=="DISPLAY"{print $2; exit}')"
DBUS="$(printf '%s\n' "$SYS_ENV" | awk -F= '$1=="DBUS_SESSION_BUS_ADDRESS"{sub(/^[^=]+=/,""); print; exit}')"
XAUTH="$(printf '%s\n' "$SYS_ENV" | awk -F= '$1=="XAUTHORITY"{sub(/^[^=]+=/,""); print; exit}')"
if [ -z "$XAUTH" ] && [ -d "$RT_DIR" ]; then
    for xf in "$RT_DIR"/xauth_* "$HOME/.Xauthority"; do
        if [ -r "$xf" ]; then
            XAUTH="$xf"
            break
        fi
    done
fi

if [ -z "$WD" ] && [ -d "$RT_DIR" ]; then
    for sock in gamescope-0 wayland-0 wayland-1; do
        if [ -S "$RT_DIR/$sock" ]; then
            WD="$sock"
            break
        fi
    done
fi
if [ -z "$DISP" ]; then
    for xsock in /tmp/.X11-unix/X0 /tmp/.X11-unix/X1; do
        if [ -S "$xsock" ]; then
            DISP=":${xsock##*X}"
            break
        fi
    done
fi
[ -z "$DBUS" ] && [ -S "$RT_DIR/bus" ] && DBUS="unix:path=$RT_DIR/bus"

SESSION_MODE="unknown"
if pgrep -x gamescope >/dev/null 2>&1; then
    SESSION_MODE="gamescope (Game Mode)"
elif [ -n "$WD" ] || [ -n "$DISP" ]; then
    SESSION_MODE="desktop"
fi

echo "XDG_RUNTIME_DIR=$RT_DIR"
echo "WAYLAND_DISPLAY=$WD"
echo "DISPLAY=$DISP"
echo "XAUTHORITY=$XAUTH"
echo "DBUS_SESSION_BUS_ADDRESS=$DBUS"
echo "SESSION_MODE=$SESSION_MODE"

# Power / battery / thermal telemetry (best-effort)
AC_ONLINE="unknown"
for p in /sys/class/power_supply/*/online; do
    [ -r "$p" ] && AC_ONLINE="$(cat "$p" 2>/dev/null || echo unknown)" && break
done
BAT_CAP="unknown"
BAT_STATUS="unknown"
for p in /sys/class/power_supply/BAT*/capacity; do
    if [ -r "$p" ]; then
        BAT_CAP="$(cat "$p" 2>/dev/null || echo unknown)"
        BAT_STATUS="$(cat "${p%capacity}status" 2>/dev/null || echo unknown)"
        break
    fi
done
echo "AC_ONLINE=$AC_ONLINE"
echo "BATTERY=${BAT_CAP}% (${BAT_STATUS})"

GPU_TEMP="unknown"
for hw in /sys/class/hwmon/hwmon*; do
    [ -r "$hw/name" ] || continue
    nm="$(cat "$hw/name" 2>/dev/null || true)"
    if [ "$nm" = "amdgpu" ] && [ -r "$hw/temp1_input" ]; then
        raw="$(cat "$hw/temp1_input" 2>/dev/null || echo 0)"
        GPU_TEMP="$((raw / 1000)) C"
        break
    fi
done
echo "GPU_TEMP=$GPU_TEMP"
'''

STAGE_REMOTE_SH = r'''
set -eu
GAME_DIR="$1"
DEST_DIR="$2"
WARM_CACHE="$3"
PROTECTED_DIR="${4:-}"
case "$GAME_DIR" in "~/"*) GAME_DIR="$HOME/${GAME_DIR#\~/}" ;; esac
case "$DEST_DIR" in "~/"*) DEST_DIR="$HOME/${DEST_DIR#\~/}" ;; esac
case "$PROTECTED_DIR" in "~/"*) PROTECTED_DIR="$HOME/${PROTECTED_DIR#\~/}" ;; esac

if [ "$DEST_DIR" = "$GAME_DIR" ]; then
    echo "REFUSED: staging dir must not equal game install dir ($GAME_DIR)" >&2
    exit 2
fi
if [ -n "$PROTECTED_DIR" ]; then
    case "$GAME_DIR" in "$PROTECTED_DIR"|"$PROTECTED_DIR"/*) echo "REFUSED: touches protected install" >&2; exit 2 ;; esac
    case "$DEST_DIR" in "$PROTECTED_DIR"|"$PROTECTED_DIR"/*) echo "REFUSED: touches protected install" >&2; exit 2 ;; esac
fi

mkdir -p "$DEST_DIR"
for f in fefw.exe renhdrum.dll fefw.sites; do
    if [ -f "$GAME_DIR/$f" ]; then
        rm -f "$DEST_DIR/$f"
        ln "$GAME_DIR/$f" "$DEST_DIR/$f" 2>/dev/null || cp --reflink=auto -p "$GAME_DIR/$f" "$DEST_DIR/$f"
    fi
done

for entry in build controls.ini exefs mods nup_dump pipeline_keys.bin shader_cache shader_order.txt tools upscalers; do
    if [ -e "$GAME_DIR/$entry" ]; then
        rm -rf "$DEST_DIR/$entry"
        ln -s "$GAME_DIR/$entry" "$DEST_DIR/$entry"
    fi
done

if [ -f "$GAME_DIR/romfs_cache.bin" ]; then
    cp --reflink=auto -p "$GAME_DIR/romfs_cache.bin" "$DEST_DIR/romfs_cache.bin"
fi
if [ "$WARM_CACHE" = "1" ] && [ -f "$GAME_DIR/pipeline_cache.bin" ]; then
    cp --reflink=auto -p "$GAME_DIR/pipeline_cache.bin" "$DEST_DIR/pipeline_cache.bin"
else
    rm -f "$DEST_DIR/pipeline_cache.bin"
fi
'''


def assert_safe(text: str) -> None:
    if not _PROTECTED_PATHS:
        return
    norm = text.rstrip("/")
    for raw in _PROTECTED_PATHS:
        prot = raw.rstrip("/")
        if not prot:
            continue
        if norm == prot or norm.startswith(prot + "/") or prot in norm:
            raise SystemExit(f"REFUSED: path references protected install ({prot}): {text}")


def ssh_base_args(host: str, port: int | None) -> list[str]:
    cmd = ["ssh", "-o", "BatchMode=yes", "-o", "ConnectTimeout=10"]
    if port:
        cmd.extend(["-p", str(port)])
    cmd.append(host)
    return cmd


def run_ssh_script(host: str, port: int | None, script: str, script_args: list[str], capture: bool = True) -> subprocess.CompletedProcess[str]:
    remote_cmd = "sh -s -- " + " ".join(shlex.quote(a) for a in script_args)
    cmd = ssh_base_args(host, port) + [remote_cmd]
    return subprocess.run(cmd, input=script, text=True, capture_output=capture, check=False)


def parse_kv(text: str) -> dict[str, str]:
    out: dict[str, str] = {}
    for line in text.splitlines():
        if "=" in line:
            k, v = line.split("=", 1)
            out[k.strip()] = v.strip()
    return out


def sync_to_remote(host: str, port: int | None, src: Path, remote_dst: str, is_dir: bool = False, use_rsync: bool = True) -> None:
    assert_safe(str(src))
    assert_safe(remote_dst)
    if use_rsync and shutil.which("rsync"):
        rsh = f"ssh -o BatchMode=yes -o ConnectTimeout=10" + (f" -p {port}" if port else "")
        src_str = str(src.resolve()) + ("/" if is_dir else "")
        dst_str = f"{host}:{remote_dst}" + ("/" if is_dir else "")
        cmd = ["rsync", "-az", "--delete" if is_dir else "--times", "-e", rsh, src_str, dst_str]
    else:
        cmd = ["scp", "-o", "BatchMode=yes", "-o", "ConnectTimeout=10"]
        if port:
            cmd.extend(["-P", str(port)])
        if is_dir:
            cmd.append("-r")
        cmd.extend([str(src.resolve()), f"{host}:{remote_dst}"])
    cp = subprocess.run(cmd, check=False)
    if cp.returncode != 0:
        raise SystemExit(f"Upload failed ({cp.returncode}): {shlex.join(cmd)}")


def pull_from_remote(host: str, port: int | None, remote_src: str, local_dst: Path, pull_shots: bool, use_rsync: bool = True) -> None:
    assert_safe(remote_src)
    assert_safe(str(local_dst))
    local_dst.mkdir(parents=True, exist_ok=True)
    if use_rsync and shutil.which("rsync"):
        rsh = f"ssh -o BatchMode=yes -o ConnectTimeout=10" + (f" -p {port}" if port else "")
        cmd = ["rsync", "-az", "-e", rsh]
        if not pull_shots:
            cmd.extend(["--exclude", "shots_*", "--exclude", "save_*", "--exclude", "cold_*"])
        else:
            cmd.extend(["--exclude", "save_*", "--exclude", "cold_*"])
        cmd.extend([f"{host}:{remote_src.rstrip('/')}/", str(local_dst.resolve()) + "/"])
    else:
        cmd = ["scp", "-r", "-o", "BatchMode=yes", "-o", "ConnectTimeout=10"]
        if port:
            cmd.extend(["-P", str(port)])
        cmd.extend([f"{host}:{remote_src.rstrip('/')}/*.log", f"{host}:{remote_src.rstrip('/')}/report.md", str(local_dst.resolve()) + "/"])
    cp = subprocess.run(cmd, check=False)
    if cp.returncode != 0:
        raise SystemExit(f"Download failed ({cp.returncode}): {shlex.join(cmd)}")


def locate_dll_bundle(build_or_dll: Path) -> tuple[Path, Path | None, Path | None, Path | None]:
    p = build_or_dll.resolve()
    assert_safe(str(p))
    if p.is_file() and p.name.lower() == "fefw_rt.dll":
        bdir = p.parent
        dll = p
    elif p.is_dir():
        bdir = p
        dll = bdir / "fefw_rt.dll"
    else:
        raise SystemExit(f"Expected fefw_rt.dll or build dir, got: {p}")
    if not dll.is_file():
        raise SystemExit(f"fefw_rt.dll not found at: {dll}")
    pdb = bdir / "fefw_rt.pdb"
    fonts = bdir / "fonts"
    # Guess repo locales/ from build dir's parent git root
    cp = subprocess.run(["git", "-C", str(bdir), "rev-parse", "--show-toplevel"], capture_output=True, text=True, check=False)
    locales = (Path(cp.stdout.strip()) / "locales") if cp.returncode == 0 and cp.stdout.strip() else None
    return (
        dll,
        pdb if pdb.is_file() else None,
        fonts if fonts.is_dir() else None,
        locales if (locales and locales.is_dir()) else None,
    )


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--host", default=os.environ.get("FEFW_REMOTE_HOST", ""), help="SSH target user@host (or set FEFW_REMOTE_HOST)")
    ap.add_argument("--port", type=int, default=None, help="Optional SSH port")
    ap.add_argument("--remote-game-dir", default=os.environ.get("FEFW_REMOTE_GAME_DIR", "~/Games/fefw-recomp"), help="Existing fefw install on remote device (read-only source; or set FEFW_REMOTE_GAME_DIR)")
    ap.add_argument("--remote-bench-dir", default=os.environ.get("FEFW_REMOTE_BENCH_DIR", "~/Games/fefw-test-bench"), help="Scratch benchmark dir on remote device (or set FEFW_REMOTE_BENCH_DIR)")
    ap.add_argument("--remote-ini", default=None, help="Override fefw.ini path on remote device (default: <remote-game-dir>/fefw.ini)")
    ap.add_argument("--protected-dir", action="append", default=[], help=f"Path(s) to refuse touching (also reads {PROTECTED_ENV_VAR})")
    ap.add_argument("--preflight", action="store_true", help="Read-only check of SSH, GPU/power/temp, display env, and install (never launches game)")
    ap.add_argument("--build-a", type=Path, default=None, help="Local baseline build dir or fefw_rt.dll")
    ap.add_argument("--build-b", type=Path, default=None, help="Local candidate build dir or fefw_rt.dll")
    ap.add_argument("--exe-a", type=Path, default=None, help="Optional local fefw.exe to upload for A (default: reuse remote <remote-game-dir>/fefw.exe)")
    ap.add_argument("--exe-b", type=Path, default=None, help="Optional local fefw.exe to upload for B (default: reuse remote <remote-game-dir>/fefw.exe)")
    ap.add_argument("--names", nargs=2, default=["base", "candidate"], metavar=("NAME_A", "NAME_B"))
    ap.add_argument("--route", type=Path, nargs="+", default=None, help="Local .tt route file(s) to push and run")
    ap.add_argument("--save-dir", type=Path, default=None, help="Local save directory to push and pass to ab_run.py --save-dir")
    ap.add_argument("--runs", type=int, default=3, help="Runs per variant (default: 3)")
    ap.add_argument("--stats", type=int, default=300, help="Replay/GPU stats interval frames (default: 300, 0 disables)")
    ap.add_argument("--a", action="append", default=[], help="Extra env overrides for A (passed to ab_run.py)")
    ap.add_argument("--b", action="append", default=[], help="Extra env overrides for B (passed to ab_run.py)")
    ap.add_argument("--cold", action="store_true", help="Pass --cold to ab_run.py")
    ap.add_argument("--verify", action="store_true", help="Pass --verify to ab_run.py (1 run on A)")
    ap.add_argument("--timeout", type=int, default=600, help="Per-run timeout in seconds (default: 600)")
    ap.add_argument("--runner", default="auto", help="Linux runner on remote device (default: auto)")
    ap.add_argument("--display", default=None, help="Override DISPLAY on remote device")
    ap.add_argument("--wayland-display", default=None, help="Override WAYLAND_DISPLAY on remote device")
    ap.add_argument("--out", type=Path, default=None, help="Local output dir for pulled logs & reports")
    ap.add_argument("--label", default="", help="Variant label for output naming & release_audit.py")
    ap.add_argument("--target-name", default="ally-x", help="Target label for release_audit.py (default: ally-x)")
    ap.add_argument("--pull-shots", action="store_true", help="Also download route screenshots from remote device")
    ap.add_argument("--audit", action="store_true", help="Run release_audit.py analyze automatically after pulling logs")
    ap.add_argument("--dry-run", action="store_true", help="Run preflight and print planned remote commands without staging or launching")
    args = ap.parse_args()

    if not args.host:
        ap.error("Provide --host user@host or set FEFW_REMOTE_HOST.")
    env_prot = os.environ.get(PROTECTED_ENV_VAR, "").strip()
    _PROTECTED_PATHS.clear()
    if env_prot:
        _PROTECTED_PATHS.extend(p.strip() for p in env_prot.split(":") if p.strip())
    _PROTECTED_PATHS.extend(p.strip() for p in args.protected_dir if p.strip())
    assert_safe(args.remote_game_dir)
    assert_safe(args.remote_bench_dir)
    if args.remote_ini:
        assert_safe(args.remote_ini)

    # Always start with read-only preflight
    pf = run_ssh_script(args.host, args.port, PREFLIGHT_REMOTE_SH, [args.remote_game_dir, args.remote_bench_dir])
    if pf.returncode != 0:
        raise SystemExit(f"SSH preflight failed (exit {pf.returncode}):\n{pf.stderr.strip() or pf.stdout.strip()}")
    info = parse_kv(pf.stdout)

    print("=== Remote Device Preflight ===")
    for k in ("HOST", "USER", "KERNEL", "GAME_DIR", "BENCH_DIR", "HAS_EXE", "HAS_INI", "HAS_FSR_FG", "CONTROLS_VSYNC", "HAS_PYTHON3", "HAS_RSYNC", "DISK_FREE", "SESSION_MODE", "WAYLAND_DISPLAY", "DISPLAY", "XDG_RUNTIME_DIR", "AC_ONLINE", "BATTERY", "GPU_TEMP", "RUNNING_FEFW"):
        print(f"  {k}: {info.get(k, '')}")

    # Helpful preflight warnings
    if info.get("HAS_EXE") != "1":
        print("WARNING: fefw.exe not found in remote game dir!")
    if info.get("HAS_PYTHON3") != "1":
        print("WARNING: python3 not found on remote device (needed for ab_run.py).")
    if info.get("AC_ONLINE") == "0":
        print("WARNING: remote handheld is running on BATTERY — plug in charger & fix TDP profile for repeatable A/B results!")
    if not (args.wayland_display or info.get("WAYLAND_DISPLAY")) and not (args.display or info.get("DISPLAY")):
        print("WARNING: no active WAYLAND_DISPLAY or DISPLAY detected. Wake/unlock the handheld (Desktop Mode or Game Mode) before running.")
    if info.get("RUNNING_FEFW", "0") != "0":
        print("WARNING: fefw.exe appears to be running on the remote device already!")

    if args.preflight:
        return 0

    if not args.build_a or not args.build_b:
        ap.error("--build-a and --build-b are required unless --preflight is set.")
    if not args.route:
        ap.error("Provide at least one --route <.tt file>.")
    for r in args.route:
        if not r.is_file():
            ap.error(f"Route not found: {r}")
    if args.save_dir and not args.save_dir.is_dir():
        ap.error(f"--save-dir not found: {args.save_dir}")
    for flag, opt_exe in (("--exe-a", args.exe_a), ("--exe-b", args.exe_b)):
        if opt_exe:
            assert_safe(str(opt_exe))
            if not opt_exe.is_file():
                ap.error(f"{flag} not found: {opt_exe}")

    bundle_a = locate_dll_bundle(args.build_a)
    bundle_b = locate_dll_bundle(args.build_b)

    game_dir = info["GAME_DIR"]
    bench_dir = info["BENCH_DIR"]
    remote_ini = args.remote_ini or f"{game_dir}/fefw.ini"
    ts = datetime.datetime.now().strftime("%Y%m%d-%H%M%S")
    run_slug = args.label or f"{args.names[0]}-vs-{args.names[1]}-{args.route[0].stem}"
    remote_out = f"{bench_dir}/out-{ts}-{run_slug}"
    local_out = (args.out or (REPO_ROOT / "work" / "perf" / f"remote-{ts}-{run_slug}")).resolve()
    assert_safe(str(local_out))

    wd = args.wayland_display if args.wayland_display is not None else info.get("WAYLAND_DISPLAY", "")
    disp = args.display if args.display is not None else info.get("DISPLAY", "")
    xauth = info.get("XAUTHORITY", "")
    rt_dir = info.get("XDG_RUNTIME_DIR", "")
    dbus = info.get("DBUS_SESSION_BUS_ADDRESS", "")

    env_prefix = [
        "NXRT_INPUT_JC2_MOUSE=off",
        "NXRT_PLAY_CAPTURE_MOUSE=false",
    ]
    if rt_dir:
        env_prefix.append(f"XDG_RUNTIME_DIR={rt_dir}")
    if wd:
        env_prefix.append(f"WAYLAND_DISPLAY={wd}")
    if disp:
        env_prefix.append(f"DISPLAY={disp}")
    if xauth:
        env_prefix.append(f"XAUTHORITY={xauth}")
    if dbus:
        env_prefix.append(f"DBUS_SESSION_BUS_ADDRESS={dbus}")

    remote_routes = [f"{bench_dir}/routes/{r.name}" for r in args.route]
    ab_cmd = [
        "python3",
        f"{bench_dir}/tools/perf/ab_run.py",
        "--exe-a", f"{bench_dir}/play-base/fefw.exe",
        "--exe-b", f"{bench_dir}/play-cand/fefw.exe",
        "--ini", remote_ini,
        "--names", args.names[0], args.names[1],
        "--runs", str(args.runs),
        "--timeout", str(args.timeout),
        "--runner", args.runner,
        "--out", remote_out,
        "--route", *remote_routes,
    ]
    if args.stats:
        ab_cmd.extend(["--stats", str(args.stats)])
    if args.save_dir:
        ab_cmd.extend(["--save-dir", f"{bench_dir}/saves/{args.save_dir.name}"])
    for spec in args.a:
        ab_cmd.extend(["--a", spec])
    for spec in args.b:
        ab_cmd.extend(["--b", spec])
    if args.cold:
        ab_cmd.append("--cold")
    if args.verify:
        ab_cmd.append("--verify")

    remote_exec_str = " ".join(shlex.quote(e) for e in env_prefix) + " " + shlex.join(ab_cmd)

    if args.dry_run:
        print("\n=== Dry-Run Plan ===")
        print(f"  base DLL:   {bundle_a[0]}")
        print(f"  cand DLL:   {bundle_b[0]}")
        if args.exe_a:
            print(f"  base EXE:   {args.exe_a.resolve()} (overrides remote fefw.exe)")
        if args.exe_b:
            print(f"  cand EXE:   {args.exe_b.resolve()} (overrides remote fefw.exe)")
        print(f"  remote out: {remote_out}")
        print(f"  local out:  {local_out}")
        print(f"  remote cmd: {remote_exec_str}")
        return 0

    use_rsync = info.get("HAS_RSYNC") == "1"
    warm_flag = "0" if args.cold else "1"

    # 1. Stage isolated play-base & play-cand directories on remote host
    print("\nStaging isolated play directories on remote host...")
    prot_arg = _PROTECTED_PATHS[0] if _PROTECTED_PATHS else ""
    for sub in ("play-base", "play-cand"):
        cp = run_ssh_script(args.host, args.port, STAGE_REMOTE_SH, [game_dir, f"{bench_dir}/{sub}", warm_flag, prot_arg])
        if cp.returncode != 0:
            raise SystemExit(f"Remote staging failed for {sub}: {cp.stderr.strip()}")

    # Create remote helper dirs
    mk = subprocess.run(
        ssh_base_args(args.host, args.port)
        + [f"mkdir -p {shlex.quote(bench_dir + '/tools/perf')} {shlex.quote(bench_dir + '/routes')} {shlex.quote(bench_dir + '/saves')}"],
        check=False,
    )
    if mk.returncode != 0:
        raise SystemExit(f"Could not create remote bench directories (exit {mk.returncode})")

    # 2. Push DLL bundles (+ optional fefw.exe), ab_run.py/perf_report.py, routes, and save dir
    print("Uploading DLL bundles, scripts, and routes...")
    for sub, (dll, pdb, fonts, locales), opt_exe in (
        ("play-base", bundle_a, args.exe_a),
        ("play-cand", bundle_b, args.exe_b),
    ):
        dst_play = f"{bench_dir}/{sub}"
        if opt_exe:
            if not opt_exe.is_file():
                raise SystemExit(f"Custom fefw.exe not found: {opt_exe}")
            sync_to_remote(args.host, args.port, opt_exe, f"{dst_play}/fefw.exe", use_rsync=use_rsync)
        sync_to_remote(args.host, args.port, dll, f"{dst_play}/fefw_rt.dll", use_rsync=use_rsync)
        if pdb:
            sync_to_remote(args.host, args.port, pdb, f"{dst_play}/fefw_rt.pdb", use_rsync=use_rsync)
        if fonts:
            sync_to_remote(args.host, args.port, fonts, f"{dst_play}/fonts", is_dir=True, use_rsync=use_rsync)
        if locales:
            sync_to_remote(args.host, args.port, locales, f"{dst_play}/locales", is_dir=True, use_rsync=use_rsync)

    sync_to_remote(args.host, args.port, AB_RUN, f"{bench_dir}/tools/perf/ab_run.py", use_rsync=use_rsync)
    sync_to_remote(args.host, args.port, PERF_REPORT, f"{bench_dir}/tools/perf/perf_report.py", use_rsync=use_rsync)
    for r in args.route:
        sync_to_remote(args.host, args.port, r, f"{bench_dir}/routes/{r.name}", use_rsync=use_rsync)
    if args.save_dir:
        sync_to_remote(args.host, args.port, args.save_dir, f"{bench_dir}/saves/{args.save_dir.name}", is_dir=True, use_rsync=use_rsync)

    # 3. Execute A/B run on remote device
    print(f"\nExecuting A/B benchmark on {args.host}...")
    print(f"  {remote_exec_str}\n")
    rc = subprocess.run(ssh_base_args(args.host, args.port) + [remote_exec_str], check=False).returncode

    # 4. Pull logs & report back regardless of exit code so failures can be diagnosed
    print(f"\nPulling logs and reports to {local_out}...")
    pull_from_remote(args.host, args.port, remote_out, local_out, pull_shots=args.pull_shots, use_rsync=use_rsync)

    # Save run metadata
    meta = {
        "host": args.host,
        "remote_out": remote_out,
        "local_out": str(local_out),
        "names": args.names,
        "label": run_slug,
        "target": args.target_name,
        "routes": [r.name for r in args.route],
        "runs": args.runs,
        "a": args.a,
        "b": args.b,
        "cold": args.cold,
        "exit_code": rc,
        "preflight": info,
    }
    (local_out / "remote_meta.json").write_text(json.dumps(meta, indent=2) + "\n", encoding="utf-8")

    # 5. Optional automatic release_audit.py analyze
    if args.audit and not args.verify:
        # Handle single-route or multi-route subfolders
        subdirs = [local_out / r.stem for r in args.route] if len(args.route) > 1 else [local_out]
        for sd in subdirs:
            logs_a = sorted(sd.glob(f"{args.names[0]}_*.log"))
            logs_b = sorted(sd.glob(f"{args.names[1]}_*.log"))
            if logs_a and logs_b:
                lbl = f"{run_slug}-{sd.name}" if len(subdirs) > 1 else run_slug
                aud_cmd = [
                    sys.executable, "-I", str(RELEASE_AUDIT), "analyze",
                    "--a", *[str(p) for p in logs_a],
                    "--b", *[str(p) for p in logs_b],
                    "--names", args.names[0], args.names[1],
                    "--label", lbl,
                    "--target", args.target_name,
                    "--out-json", str(sd / "audit.json"),
                    "--out-md", str(sd / "audit.md"),
                ]
                subprocess.run(aud_cmd, check=False)

    return rc


if __name__ == "__main__":
    sys.exit(main())
