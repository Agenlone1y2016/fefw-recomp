#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Packs a built fefw_rt.dll + fefw_rt.pdb into a small drop-in tester zip and matching symbols archive.

    python3 tools/pack_test_rt.py --build-dir work/build-rtdll --label issue-315
    python3 tools/pack_test_rt.py --build-dir game-build/fefw/build/rtdll --label issue-318 --out work/test-builds

Outputs two archives in --out (default: work/test-builds):
  fefw-rt-test-<label>-<sha>.zip          drop-in fefw_rt.dll (+ any astcdec shared DLLs), HOW_TO_TEST.txt, SHA256SUMS.txt
  fefw-rt-test-<label>-<sha>-symbols.zip  fefw_rt.dll + fefw_rt.pdb (verified via tools/symbolize.py --self-test)
"""

from __future__ import annotations

import argparse
import hashlib
import json
import re
import subprocess
import sys
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


def sanitize_label(raw: str) -> str:
    cleaned = re.sub(r"[^A-Za-z0-9._-]+", "-", raw.strip()).strip(".-")
    return cleaned[:48] or "adhoc"


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while chunk := f.read(1 << 20):
            h.update(chunk)
    return h.hexdigest()


def read_macro(path: Path, name: str) -> str:
    if not path.is_file():
        return ""
    text = path.read_text(encoding="utf-8", errors="replace")
    m = re.search(rf"^\s*#\s*define\s+{re.escape(name)}\s+([^\r\n/]+)", text, re.MULTILINE)
    if not m:
        return ""
    return m.group(1).strip().strip('"').rstrip("uU")


def detect_git_short_sha(repo_root: Path) -> str:
    try:
        out = subprocess.run(
            ["git", "-C", str(repo_root), "rev-parse", "--short=7", "HEAD"],
            capture_output=True,
            text=True,
            check=False,
        )
        if out.returncode == 0 and out.stdout.strip():
            return out.stdout.strip()
    except OSError:
        pass
    return "nogit"


def detect_build_id(build_dir: Path, repo_root: Path, short_sha: str) -> str:
    hdr = build_dir / "fefw_build_id.h"
    val = read_macro(hdr, "FEFW_BUILD_ID")
    if val:
        return val
    pkg = repo_root / "launcher" / "package.json"
    ver = ""
    if pkg.is_file():
        try:
            ver = json.loads(pkg.read_text(encoding="utf-8")).get("version", "")
        except (OSError, ValueError):
            ver = ""
    return f"fefw {ver or 'unknown'} ({short_sha})"


def check_astc_enabled(dll_path: Path) -> None:
    if b"NXRT_ASTC2BC7=OFF" in dll_path.read_bytes():
        raise ValueError(
            "fefw_rt.dll was built without the ASTC transcoder (NXRT_ASTC2BC7=OFF): "
            "reconfigure with -DNXRT_ASTC2BC7=ON"
        )


def verify_symbols(dll_path: Path, repo_root: Path, llvm_bin: str | None) -> None:
    symbolize = repo_root / "tools" / "symbolize.py"
    cmd = [sys.executable, str(symbolize), "--self-test", str(dll_path)]
    if llvm_bin:
        cmd.extend(["--llvm-bin", llvm_bin])
    res = subprocess.run(cmd, capture_output=True, text=True, check=False)
    if res.returncode != 0:
        detail = (res.stderr or res.stdout).strip() or f"exit code {res.returncode}"
        raise RuntimeError(f"symbol self-test failed: {detail}")


def render_instructions(
    *,
    stem: str,
    build_id: str,
    dll_sha256: str,
    abi_version: str,
    rt_api: str,
    extra_dlls: list[str],
) -> str:
    all_dlls = ["fefw_rt.dll", *extra_dlls]
    files_list = ", ".join(all_dlls)
    backup_note = (
        f"rename your existing {files_list} (any that are present) to *.bak"
        if extra_dlls
        else "rename your existing fefw_rt.dll to fefw_rt.dll.bak"
    )
    revert_note = (
        f"Delete every test DLL copied from this zip ({files_list}), rename each *.bak file "
        "back to its original name (leaving removed any DLL that did not exist before the test), "
        "and repeat in your separate Run folder if you use one."
        if extra_dlls
        else "Delete the test fefw_rt.dll, rename fefw_rt.dll.bak back to fefw_rt.dll, "
        "and repeat in your separate Run folder if you use one."
    )
    return f"""fefw-recomp ad-hoc test build: {stem}
Build ID:      {build_id}
DLL SHA-256:   {dll_sha256}
ABI / RT API:  ABI {abi_version or '?'} / FEFW_RT_API {rt_api or '?'}
Files:         {files_list}

This is a single-issue test build of the runtime DLL only (no game files, no launcher).
It works as a drop-in replacement for any install whose fefw.exe was built with ABI {abi_version or '?'}
(no rebuild needed unless the game reports an ABI mismatch).

How to test (Windows)
---------------------
1. Close the game and the launcher.
2. Open your fefw-recomp install folder (next to fefw-launcher.exe).
3. Back up every file being replaced so you can revert easily: {backup_note}.
4. Copy {files_list} from this zip into that folder.
   (If you use a separate Run folder, starting via fefw-launcher.exe automatically syncs
   the runtime DLLs into the Run folder; otherwise back up and copy {files_list} next to fefw.exe too.)
5. Start the game and reproduce the issue.

How to test (Linux / Steam Deck)
--------------------------------
1. Switch to Desktop Mode and close the game/launcher.
2. Open your fefw-recomp install folder (the installer defaults to ~/Games/fefw-recomp;
   use the folder you chose if you changed it).
3. Back up every file being replaced: {backup_note}.
4. Copy {files_list} from this zip into that folder.
   (If you use a separate Run folder, Steam shortcuts launch fefw.exe directly from that Run folder:
   either back up and copy {files_list} beside fefw.exe in the Run folder too, or launch the game once
   through fefw-launcher.AppImage so it syncs the updated runtime DLLs before returning to Game Mode.)
5. Launch the game (from Desktop Mode or back in Game Mode) and reproduce the issue.

How to revert
-------------
{revert_note}
(Or re-extract the original runtime DLLs from your stable release archive.)

Sharing results
---------------
Please attach fefw.log (and any fefw_crash.txt / fefw_freeze.txt if it crashed or froze)
to the GitHub issue. The matching PDB symbols for this exact DLL were archived separately
so any crash stack can be symbolized.
"""


def pack(
    build_dir: Path,
    out_dir: Path,
    label: str = "",
    *,
    repo_root: Path = ROOT,
    llvm_bin: str | None = None,
    skip_symbol_test: bool = False,
    short_sha: str | None = None,
) -> dict[str, object]:
    build_dir = build_dir.resolve()
    out_dir = out_dir.resolve()
    dll = build_dir / "fefw_rt.dll"
    pdb = build_dir / "fefw_rt.pdb"
    if not dll.is_file():
        raise FileNotFoundError(f"missing {dll}")
    if not pdb.is_file():
        raise FileNotFoundError(f"missing {pdb}")

    check_astc_enabled(dll)
    if not skip_symbol_test:
        verify_symbols(dll, repo_root, llvm_bin)

    sha = short_sha or detect_git_short_sha(repo_root)
    slug = sanitize_label(label)
    stem = f"fefw-rt-test-{slug}-{sha}"
    build_id = detect_build_id(build_dir, repo_root, sha)
    abi_version = read_macro(repo_root / "recomp" / "include" / "nxrecomp" / "ctx.h", "NXRECOMP_ABI_VERSION")
    rt_api = read_macro(repo_root / "game-build" / "fefw" / "src" / "fefw_rt_api.h", "FEFW_RT_API")

    extra_dlls = sorted(p for p in build_dir.glob("astcdec-*-shared.dll") if p.is_file())
    dll_sha = sha256_file(dll)
    checksums = [f"{dll_sha}  fefw_rt.dll"]
    for p in extra_dlls:
        checksums.append(f"{sha256_file(p)}  {p.name}")

    instructions = render_instructions(
        stem=stem,
        build_id=build_id,
        dll_sha256=dll_sha,
        abi_version=abi_version,
        rt_api=rt_api,
        extra_dlls=[p.name for p in extra_dlls],
    )

    out_dir.mkdir(parents=True, exist_ok=True)
    tester_zip = out_dir / f"{stem}.zip"
    symbols_zip = out_dir / f"{stem}-symbols.zip"

    with zipfile.ZipFile(tester_zip, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=9) as z:
        z.write(dll, "fefw_rt.dll")
        for p in extra_dlls:
            z.write(p, p.name)
        z.writestr("HOW_TO_TEST.txt", instructions)
        z.writestr("SHA256SUMS.txt", "\n".join(checksums) + "\n")

    with zipfile.ZipFile(symbols_zip, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=6) as z:
        z.write(dll, "fefw_rt.dll")
        z.write(pdb, "fefw_rt.pdb")

    return {
        "stem": stem,
        "build_id": build_id,
        "abi_version": abi_version,
        "rt_api": rt_api,
        "dll_sha256": dll_sha,
        "tester_zip": str(tester_zip),
        "tester_bytes": tester_zip.stat().st_size,
        "symbols_zip": str(symbols_zip),
        "symbols_bytes": symbols_zip.stat().st_size,
    }


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Pack an ad-hoc fefw_rt.dll test build and its symbols archive.")
    parser.add_argument("--build-dir", default=str(ROOT / "work" / "build-rtdll"), help="Folder containing fefw_rt.dll and fefw_rt.pdb")
    parser.add_argument("--label", default="", help="Short label for the archive name (e.g. issue-315)")
    parser.add_argument("--out", default=str(ROOT / "work" / "test-builds"), help="Output directory for the zips")
    parser.add_argument("--llvm-bin", default=None, help="Directory containing llvm-symbolizer (forwarded to tools/symbolize.py)")
    parser.add_argument("--skip-symbol-test", action="store_true", help="Skip tools/symbolize.py --self-test")
    parser.add_argument("--json", action="store_true", dest="as_json", help="Print result summary as JSON")
    args = parser.parse_args(argv)

    try:
        info = pack(
            Path(args.build_dir),
            Path(args.out),
            args.label,
            llvm_bin=args.llvm_bin,
            skip_symbol_test=args.skip_symbol_test,
        )
    except (OSError, ValueError, RuntimeError) as e:
        print(f"pack_test_rt: {e}", file=sys.stderr)
        return 1

    if args.as_json:
        print(json.dumps(info))
    else:
        mb = lambda n: n / (1024 * 1024)
        print(f"Build ID:    {info['build_id']}")
        print(f"DLL SHA-256: {info['dll_sha256']}")
        print(f"Tester zip:  {info['tester_zip']} ({mb(info['tester_bytes']):.2f} MiB)")
        print(f"Symbols zip: {info['symbols_zip']} ({mb(info['symbols_bytes']):.2f} MiB)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
