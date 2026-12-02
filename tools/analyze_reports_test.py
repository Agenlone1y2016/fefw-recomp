#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Tests of analyze_reports.py (and what it reads from fetch_reports.py) on made-up reports:

python3 tools/analyze_reports_test.py
"""

import argparse
import contextlib
import io
import json
import tempfile
import unittest
from pathlib import Path
from unittest import mock

import analyze_reports as a
import fetch_reports as f


def summary(end: float, fps: float, low: float = 50.0) -> str:
    return (f"[{end:.6f} I t2 hitch] hitch: 600 frames in 10.0 s: mean {fps} fps, 1% low {low} fps, "
            "worst 40.0 ms, 0 over 2x the median (16.7 ms)")


def clock(at: float, target: int) -> str:
    return f"[{at:.6f} I t3 fefw] fefw: game clock: 1.000x real time over 10 s (target {target} fps, display 60, x)"


def log_of(count: int, fps: float, target: int = 60, first: float = 110.0) -> str:
    lines = []
    for i in range(count):
        end = first + 10 * i
        lines += [clock(end - 5, target), summary(end, fps)]
    return "\n".join(lines)


class FpsTest(unittest.TestCase):
    def test_boot_is_left_out(self):
        self.assertEqual(len(a.fps_windows(log_of(10, 60, first=10.0))), 1)   # only the window ending at 100 s

    def test_loading_screens_are_left_out(self):
        load = ("\n[150.000000 I t1 nvn-render] nvn.replay: loading start (present 1, 1 draws)"
                "\n[165.000000 I t1 nvn-render] nvn.replay: loading end (present 9, 40 draws)")
        lines = sorted((log_of(12, 60) + load).splitlines(), key=lambda x: float(a._TIME.match(x)[1]))
        # 148 s to 168 s covers the windows ending at 150, 160 and 170 s
        self.assertEqual(len(a.fps_windows("\n".join(lines))), 9)

    def test_windows_around_a_target_change_are_left_out(self):
        log = log_of(6, 60) + "\n" + log_of(6, 30, target=30, first=170.0)
        targets = [t for t, _, _ in a.fps_windows(log)]
        self.assertEqual(targets, [60] * 5 + [30] * 5)

    def test_no_clock_line_no_judgement(self):
        self.assertEqual(a.fps_windows(summary(120.0, 60.0)), [])


class ExcerptTest(unittest.TestCase):
    def test_exception_report_keeps_its_host_stack(self):
        report = "\n".join(
            ["HOST EXCEPTION 0xC0000005 at host address 0x1 on thread main (tid 1)", *["  memory"] * 40,
             "guest registers:", "  x0 0", "guest frame chain (x29): lr=0x1", "host call stack (innermost first):",
             *[f"  fefw_rt.dll+0x{i:x}" for i in range(32)], "guest call stack (innermost first): f_1", "threads:",
             "  main tid=1", "last files opened (oldest first):"])
        kept = a.crash_excerpt(report)
        self.assertEqual(sum("fefw_rt.dll+0x" in x for x in kept), 32)
        self.assertEqual(sum(x == "  memory" for x in kept), 29)   # 30 header lines with the title
        self.assertEqual(kept[-1], "guest call stack (innermost first): f_1")
        self.assertNotIn("  x0 0", kept)

    def test_thread_report_keeps_the_first_stacks(self):
        threads = [x for name in "abc" for x in (f"thread {name}", f"  #0 {name}.dll+0x1")]
        kept = a.crash_excerpt("\n".join(["FREEZE: no frame tick", *threads]))
        self.assertEqual(kept, ["FREEZE: no frame tick", *threads[:4]])


class SyncTest(unittest.TestCase):
    def test_a_damaged_upload_date_is_repaired(self):
        row = {"id": "aaaa", "created_at": "2026-11-26T00:00:00Z"}
        with tempfile.TemporaryDirectory() as tmp:
            dest = Path(tmp) / "aaaa"
            dest.mkdir()
            (dest / "report.json").write_text("{}", encoding="utf-8")
            (dest / "server.json").write_text('{"id": "aa', encoding="utf-8")
            args = argparse.Namespace(out=tmp, offset=0, limit=None)
            with (
                mock.patch.object(f, "_list_page", return_value=[row]),
                mock.patch.object(f, "_fetch_stats", return_value=[]),
                contextlib.redirect_stdout(io.StringIO()),
            ):
                f._sync("unused", "unused", args)
            self.assertEqual(json.loads((dest / "server.json").read_text(encoding="utf-8")), row)
            self.assertEqual(sorted(p.name for p in dest.iterdir()), ["report.json", "server.json"])

    def test_sync_merges_usage_stats_preserving_older_days(self):
        with tempfile.TemporaryDirectory() as tmp:
            stats_path = Path(tmp) / "stats.json"
            old_row = {
                "day": "2025-10-01", "build_id": "0.5.0", "os": "windows", "gpu_vendor": "nvidia",
                "new_players": 5, "daily_active": 5, "weekly_active": 5,
            }
            stale_today = {
                "day": "2026-11-30", "build_id": "0.6.0", "os": "windows", "gpu_vendor": "nvidia",
                "new_players": 10, "daily_active": 12, "weekly_active": 12,
            }
            stats_path.write_text(json.dumps({"rows": [old_row, stale_today]}), encoding="utf-8")
            updated_today = {
                "day": "2026-11-30", "build_id": "0.6.0", "os": "windows", "gpu_vendor": "nvidia",
                "new_players": 18, "daily_active": 25, "weekly_active": 25,
            }
            linux_amd = {
                "day": "2026-11-30", "build_id": "0.6.0", "os": "linux", "gpu_vendor": "amd",
                "new_players": 4, "daily_active": 4, "weekly_active": 4,
            }
            args = argparse.Namespace(out=tmp, offset=0, limit=None)
            with (
                mock.patch.object(f, "_list_page", return_value=[]),
                mock.patch.object(f, "_fetch_stats", return_value=[updated_today, linux_amd]),
                contextlib.redirect_stdout(io.StringIO()),
            ):
                f._sync("unused", "unused", args)
            saved = json.loads(stats_path.read_text(encoding="utf-8"))
            self.assertEqual(len(saved["rows"]), 3)
            by_key = {(r["day"], r["build_id"], r["os"], r["gpu_vendor"]): r for r in saved["rows"]}
            self.assertEqual(by_key[("2025-10-01", "0.5.0", "windows", "nvidia")]["new_players"], 5)
            self.assertEqual(by_key[("2026-11-30", "0.6.0", "windows", "nvidia")]["daily_active"], 25)
            self.assertEqual(by_key[("2026-11-30", "0.6.0", "linux", "amd")]["new_players"], 4)

    def test_fetch_stats_deduplicates_rows_repeated_across_pages(self):
        row1 = {
            "day": "2026-11-30", "build_id": "0.6.0", "os": "windows", "gpu_vendor": "nvidia",
            "new_players": 10, "daily_active": 20, "weekly_active": 20,
        }
        row2 = {
            "day": "2026-11-29", "build_id": "0.6.0", "os": "windows", "gpu_vendor": "nvidia",
            "new_players": 5, "daily_active": 8, "weekly_active": 8,
        }
        row1_updated = {**row1, "daily_active": 21}
        pages = [
            json.dumps({"stats": [row1, row2]}).encode("utf-8"),
            json.dumps({"stats": [row1_updated]}).encode("utf-8"),
        ]
        args = argparse.Namespace(since=None, build_id=None, os=None, gpu_vendor=None)
        with mock.patch.object(f, "STATS_PAGE_SIZE", 2), mock.patch.object(f, "_request", side_effect=pages):
            rows = f._fetch_stats("https://worker.test", "tok", args)
        self.assertEqual(len(rows), 2)
        by_key = {f._stats_key(r): r for r in rows}
        self.assertEqual(by_key[("2026-11-30", "0.6.0", "windows", "nvidia")]["daily_active"], 21)
        self.assertEqual(by_key[("2026-11-29", "0.6.0", "windows", "nvidia")]["daily_active"], 8)


class ReportTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        menus = log_of(20, 60, target=60, first=500.0)
        self.add("aaaa", trigger="hitch", build_id="fefw 0.4.1 (abc)", settings={"fefw.fps120": "1"},
                 log=log_of(15, 90, target=120) + "\n" + menus)
        self.add("bbbb", trigger="crash", build_id="0.4.0", exit_code=5, gpu="unknown", settings=["not", "a", "dict"],
                 crash_files={"fefw_crash.txt": "GPU DEVICE LOST\n  GPU: Test GPU (vendor 0x1, x)\nthread main\n  #0 a.dll+0x1\n"},
                 log="[1.000000 E t1 gfx] gfx: bad \x1b[31mthing 7\n[2.000000 E t1 gfx] gfx: bad \x1b[31mthing 8")

    def add(self, name, created="2026-11-26T00:00:00Z", **data):
        d = self.root / name
        d.mkdir()
        (d / "report.json").write_text(json.dumps(data), encoding="utf-8")
        (d / "server.json").write_text(json.dumps({"created_at": created}), encoding="utf-8")

    def run_tool(self, *argv) -> str:
        out = io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(io.StringIO()):
            a.main([*argv, "--reports", str(self.root)])
        return out.getvalue()

    def test_fps_judges_only_play_at_the_setting(self):
        result = json.loads(self.run_tool("fps", "--json", "--list"))
        (session,) = result["sessions"]
        self.assertEqual(session["setting"], 120)
        self.assertAlmostEqual(session["reached"], 0.75)
        self.assertEqual(session["at_target"], 0)
        self.assertEqual(result["groups"][0]["group"], {"setting": "120"})

    def test_summary_names_failures_and_gpu(self):
        result = json.loads(self.run_tool("summary", "--json"))
        self.assertEqual(result["failures"], {"GPU DEVICE LOST": ["bbbb"]})
        self.assertEqual(result["counts"]["gpu"]["Test GPU"], 1)
        self.assertEqual(result["counts"]["version"], {"0.4.1": 1, "0.4.0": 1})

    def test_filters(self):
        self.assertIn("1 of 1 reports match", self.run_tool("search", "thing", "--trigger", "crash"))
        self.assertIn("0 of 0 reports match", self.run_tool("search", "thing", "--since", "2026-11-27"))
        self.assertIn("0 of 1 reports match", self.run_tool("search", "thing", "--set", "setting=120"))

    def test_output_has_no_control_characters(self):
        for out in (self.run_tool("search", "thing"), self.run_tool("show", "bb")):
            self.assertNotIn("\x1b", out)
        shown = self.run_tool("show", "bb")
        self.assertIn("2x [2.000000 E t1 gfx]", shown)
        self.assertIn("#0 a.dll+0x1", shown)

    def test_unreadable_report_is_skipped(self):
        (self.root / "cccc").mkdir()
        (self.root / "cccc" / "report.json").write_text("{not json", encoding="utf-8")
        self.assertIn("2 reports", self.run_tool("summary"))

    def test_players_and_summary_compute_rates_with_stats(self):
        self.add(
            "cccc",
            created="2026-11-30T10:00:00Z",
            trigger="crash",
            build_id="fefw 0.6.0 (v0.6.0)",
            os="windows",
            gpu="NVIDIA GeForce RTX 4070",
            log="[0.200000 I t1 -] gfx: device ready: NVIDIA GeForce RTX 4070 (vendor 0x10de, device 0x2786)\n",
        )
        stats = {
            "rows": [
                {
                    "day": "2026-11-29", "build_id": "0.6.0", "os": "windows", "gpu_vendor": "nvidia",
                    "new_players": 40, "daily_active": 40, "weekly_active": 40,
                },
                {
                    "day": "2026-11-30", "build_id": "0.6.0", "os": "windows", "gpu_vendor": "nvidia",
                    "new_players": 10, "daily_active": 60, "weekly_active": 10,
                },
                {
                    "day": "2026-11-30", "build_id": "0.6.1", "os": "linux", "gpu_vendor": "amd",
                    "new_players": 25, "daily_active": 25, "weekly_active": 25,
                },
            ]
        }
        (self.root / "stats.json").write_text(json.dumps(stats), encoding="utf-8")

        summary_json = json.loads(self.run_tool("summary", "--json"))
        by_ver = {row["group"]["version"]: row for row in summary_json["players"]}
        self.assertEqual(by_ver["0.6.0"]["new_players"], 50)
        self.assertEqual(by_ver["0.6.0"]["peak_dau"], 60)
        self.assertEqual(by_ver["0.6.0"]["player_days"], 100)
        self.assertEqual(by_ver["0.6.0"]["crashes"], 1)
        self.assertAlmostEqual(by_ver["0.6.0"]["crashes_per_100_player_days"], 1.0)
        self.assertEqual(by_ver["0.6.1"]["new_players"], 25)
        self.assertEqual(by_ver["0.6.1"]["reports"], 0)
        self.assertAlmostEqual(by_ver["0.6.1"]["crashes_per_100_player_days"], 0.0)

        players_json = json.loads(self.run_tool("players", "--by", "version,gpu_vendor", "--gpu-vendor", "nvidia", "--json"))
        self.assertEqual(len(players_json["groups"]), 1)
        self.assertEqual(players_json["groups"][0]["group"], {"version": "0.6.0", "gpu_vendor": "nvidia"})
        self.assertEqual(players_json["groups"][0]["crashes"], 1)

        # Zero-report folder with only stats.json should still work in both `players` and `summary`.
        with tempfile.TemporaryDirectory() as empty_dir:
            (Path(empty_dir) / "stats.json").write_text(json.dumps(stats), encoding="utf-8")
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                a.main(["players", "--version", "0.6.1", "--json", "--reports", empty_dir])
            only_stats = json.loads(out.getvalue())
            self.assertEqual(only_stats["groups"][0]["new_players"], 25)
            self.assertEqual(only_stats["groups"][0]["reports"], 0)

            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                a.main(["summary", "--version", "0.6.1", "--json", "--reports", empty_dir])
            only_stats_summary = json.loads(out.getvalue())
            self.assertEqual(only_stats_summary["reports"], 0)
            self.assertEqual(only_stats_summary["players"][0]["new_players"], 25)
            self.assertAlmostEqual(only_stats_summary["players"][0]["crashes_per_100_player_days"], 0.0)

        # Sub-day --since widens both reports and check-ins to the same whole UTC day for rates.
        self.add(
            "dddd",
            created="2026-11-30T16:00:00Z",
            trigger="crash",
            build_id="fefw 0.6.0 (v0.6.0)",
            os="windows",
            gpu="NVIDIA GeForce RTX 4070",
            log="[0.200000 I t1 -] gfx: device ready: NVIDIA GeForce RTX 4070 (vendor 0x10de, device 0x2786)\n",
        )
        subday_summary = json.loads(self.run_tool("summary", "--since", "2026-11-30T12:00:00Z", "--json"))
        self.assertEqual(subday_summary["reports"], 1)  # only afternoon report in summary counts
        self.assertEqual(subday_summary["rate_since_day"], "2026-11-30")
        v60_rate = next(r for r in subday_summary["players"] if r["group"]["version"] == "0.6.0")
        self.assertEqual(v60_rate["player_days"], 60)
        self.assertEqual(v60_rate["crashes"], 2)  # both morning + afternoon crashes align with the full day's 60 player-days
        self.assertAlmostEqual(v60_rate["crashes_per_100_player_days"], round(2 * 100.0 / 60, 2))

        subday_players = json.loads(self.run_tool("players", "--version", "0.6.0", "--since", "2026-11-30T12:00:00Z", "--json"))
        self.assertEqual(subday_players["rate_since_day"], "2026-11-30")
        self.assertEqual(subday_players["groups"][0]["crashes"], 2)
        self.assertIn("full UTC days from 2026-11-30 onward", self.run_tool("players", "--version", "0.6.0", "--since", "2026-11-30T12:00:00Z"))

        # Archived reports from days without check-in data stay in totals but do not inflate rates.
        self.add(
            "eeee",
            created="2026-11-25T10:00:00Z",
            trigger="crash",
            build_id="fefw 0.6.0 (v0.6.0)",
            os="windows",
            gpu="NVIDIA GeForce RTX 4070",
            log="[0.200000 I t1 -] gfx: device ready: NVIDIA GeForce RTX 4070 (vendor 0x10de, device 0x2786)\n",
        )
        archived_players = json.loads(self.run_tool("players", "--version", "0.6.0", "--json"))
        row60 = archived_players["groups"][0]
        self.assertEqual(row60["crashes"], 3)  # all-time total includes Nov 25 archived crash
        self.assertEqual(row60["rate_crashes"], 2)  # only Nov 30 crashes matched recorded check-in days
        self.assertEqual(row60["excluded_from_rate"], 1)
        self.assertAlmostEqual(row60["crashes_per_100_player_days"], 2.0)  # 2 / 100 player-days, not 3 / 100
        self.assertIn("1 report(s) outside recorded check-in days", self.run_tool("players", "--version", "0.6.0"))

        # Grouping by OS must NOT let a same-day crash from an older version without check-ins inflate rates.
        self.add(
            "ffff",
            created="2026-11-30T11:00:00Z",
            trigger="crash",
            build_id="fefw 0.5.0 (v0.5.0)",
            os="windows",
            gpu="NVIDIA GeForce RTX 4070",
            log="[0.200000 I t1 -] gfx: device ready: NVIDIA GeForce RTX 4070 (vendor 0x10de, device 0x2786)\n",
        )
        by_os = json.loads(self.run_tool("players", "--by", "os", "--os", "windows", "--json"))
        win_row = by_os["groups"][0]
        self.assertEqual(win_row["crashes"], 4)  # 3 on 0.6.0 + 1 on 0.5.0
        self.assertEqual(win_row["rate_crashes"], 2)  # only the 2 covered (2026-11-30, 0.6.0, windows, nvidia) crashes
        self.assertEqual(win_row["excluded_from_rate"], 2)
        self.assertAlmostEqual(win_row["crashes_per_100_player_days"], 2.0)

        # Case-insensitive --os and --set os/gpu_vendor filters keep reports and stats aligned.
        mixed_case = json.loads(self.run_tool("players", "--os", "Windows", "--set", "gpu_vendor=NVIDIA", "--version", "0.6.0", "--json"))
        self.assertEqual(mixed_case["groups"][0]["player_days"], 100)
        self.assertEqual(mixed_case["groups"][0]["rate_crashes"], 2)
        mixed_set_os = json.loads(self.run_tool("players", "--set", "os=Windows", "--version", "0.6.0", "--json"))
        self.assertEqual(mixed_set_os["groups"][0]["rate_crashes"], 2)

        # Pre-GPU startup failure (gpu_vendor="unknown") on a covered (day, version, os) still counts in version/OS rates.
        self.add(
            "gggg",
            created="2026-11-30T18:00:00Z",
            trigger="fatal",
            build_id="0.6.0",
            os="windows",
            gpu="unknown",
            log="",
        )
        ver_with_startup = json.loads(self.run_tool("players", "--version", "0.6.0", "--json"))
        self.assertEqual(ver_with_startup["groups"][0]["rate_crashes"], 3)
        self.assertAlmostEqual(ver_with_startup["groups"][0]["crashes_per_100_player_days"], 3.0)
        # An older version's startup failure on the same day is still excluded from --by os rates.
        self.add(
            "hhhh",
            created="2026-11-30T18:30:00Z",
            trigger="fatal",
            build_id="0.5.0",
            os="windows",
            gpu="unknown",
            log="",
        )
        os_with_startup = json.loads(self.run_tool("players", "--by", "os", "--os", "windows", "--json"))
        self.assertEqual(os_with_startup["groups"][0]["rate_crashes"], 3)

    def test_normalize_version_keeps_prerelease_separate_from_stable(self):
        self.assertEqual(a.normalize_version("fefw 0.6.0 (v0.5.3-42-gabcdef0)"), "0.6.0")
        self.assertEqual(a.normalize_version("fefw 0.6.1-beta.1 (v0.6.0-12-gabcdef0)"), "0.6.1-beta.1")
        self.assertEqual(a.normalize_version("fefw 0.6.1-1 (v0.6.0-12-gabcdef0)"), "0.6.1-1")
        self.assertEqual(a.normalize_version("0.6.1-1.2"), "0.6.1-1.2")
        self.assertEqual(a.normalize_version("v0.6.1-1-3-gabcdef0-dirty"), "0.6.1-1")
        self.assertEqual(a.normalize_version("fefw 0.6.1-rc.2 (v0.6.1-rc.2)"), "0.6.1-rc.2")
        self.assertEqual(a.normalize_version("v0.6.1-beta.1-3-gabcdef0-dirty"), "0.6.1-beta.1")
        self.assertEqual(a.normalize_version("v0.6.0-42-gabcdef0"), "0.6.0")
        self.assertEqual(a.normalize_version("v0.6.0-42-gabcdef0-dirty"), "0.6.0")
        self.assertEqual(a.normalize_version("v0.6.0-dirty"), "0.6.0")
        self.assertEqual(a.normalize_version("", "0.6.1-beta.2"), "0.6.1-beta.2")


if __name__ == "__main__":
    unittest.main()
