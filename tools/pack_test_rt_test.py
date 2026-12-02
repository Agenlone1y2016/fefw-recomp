#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Unit tests for tools/pack_test_rt.py."""

import tempfile
import unittest
import zipfile
from pathlib import Path

import pack_test_rt as ptr


class PackTestRtTests(unittest.TestCase):
    def test_sanitize_label(self):
        self.assertEqual(ptr.sanitize_label("issue/315 astc!"), "issue-315-astc")
        self.assertEqual(ptr.sanitize_label("   "), "adhoc")
        self.assertEqual(ptr.sanitize_label("..foo.."), "foo")

    def test_packs_tester_and_symbols_zips(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            build = root / "build"
            out = root / "out"
            build.mkdir()
            (build / "fefw_rt.dll").write_bytes(b"MZfake-runtime-dll")
            (build / "fefw_rt.pdb").write_bytes(b"Microsoft C/C++ MSF 7.00")
            (build / "astcdec-avx2-shared.dll").write_bytes(b"MZfake-astc")
            (build / "fefw_build_id.h").write_text('#define FEFW_BUILD_ID "fefw 0.6.1-beta.1 (v0.6.0-5-gabc1234)"\n', encoding="utf-8")

            info = ptr.pack(build, out, "issue 315/astc", skip_symbol_test=True, short_sha="abc1234")
            self.assertEqual(info["stem"], "fefw-rt-test-issue-315-astc-abc1234")
            self.assertEqual(info["build_id"], "fefw 0.6.1-beta.1 (v0.6.0-5-gabc1234)")

            tester = Path(info["tester_zip"])
            symbols = Path(info["symbols_zip"])
            self.assertTrue(tester.is_file())
            self.assertTrue(symbols.is_file())

            with zipfile.ZipFile(tester) as z:
                self.assertEqual(sorted(z.namelist()), ["HOW_TO_TEST.txt", "SHA256SUMS.txt", "astcdec-avx2-shared.dll", "fefw_rt.dll"])
                how = z.read("HOW_TO_TEST.txt").decode("utf-8")
                self.assertIn("fefw 0.6.1-beta.1 (v0.6.0-5-gabc1234)", how)
                self.assertIn("~/Games/fefw-recomp", how)
                self.assertIn("separate Run folder", how)
                self.assertIn("astcdec-avx2-shared.dll", how)
                self.assertIn("*.bak", how)
                sums = z.read("SHA256SUMS.txt").decode("utf-8")
                self.assertIn(info["dll_sha256"], sums)
                self.assertIn("astcdec-avx2-shared.dll", sums)

            with zipfile.ZipFile(symbols) as z:
                self.assertEqual(sorted(z.namelist()), ["fefw_rt.dll", "fefw_rt.pdb"])

    def test_rejects_dll_without_astc_transcoder(self):
        with tempfile.TemporaryDirectory() as tmp:
            build = Path(tmp) / "build"
            build.mkdir()
            (build / "fefw_rt.dll").write_bytes(b"MZ...NXRT_ASTC2BC7=OFF...")
            (build / "fefw_rt.pdb").write_bytes(b"pdb")
            with self.assertRaisesRegex(ValueError, "NXRT_ASTC2BC7=OFF"):
                ptr.pack(build, Path(tmp) / "out", "bad", skip_symbol_test=True, short_sha="abc1234")

    def test_requires_both_dll_and_pdb(self):
        with tempfile.TemporaryDirectory() as tmp:
            build = Path(tmp) / "build"
            build.mkdir()
            (build / "fefw_rt.dll").write_bytes(b"MZok")
            with self.assertRaises(FileNotFoundError):
                ptr.pack(build, Path(tmp) / "out", "nopdb", skip_symbol_test=True, short_sha="abc1234")


if __name__ == "__main__":
    unittest.main()
