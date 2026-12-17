#!/usr/bin/env python3
"""Unit tests for the repository guards under tools/ci/ (no game dump, no network).

The game-data guard is the safety net that keeps a dump, an extraction or a translated cache out of the tree and out of a
release package; these cases pin the rules it claims in its docstring, so relaxing one is a visible decision.
"""
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "ci"))

import check_no_game_data as guard  # noqa: E402


class GameDataGuardTests(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.root = Path(self._tmp.name)

    def tearDown(self):
        self._tmp.cleanup()

    def make(self, rel, head=b"", size=None):
        p = self.root / rel
        p.parent.mkdir(parents=True, exist_ok=True)
        data = head if size is None else head + b"\0" * max(0, size - len(head))
        p.write_bytes(data)
        return p

    def run_guard(self, profile="payload"):
        return guard.main(["--root", str(self.root), "--profile", profile])

    def test_clean_tree_passes(self):
        self.make("app/runtime/libxc3_rt.so", b"\x7fELF")
        self.make("app/engine/xc3_setup.py", b"import sys\n")
        self.make("app/fonts/DejaVuSans.ttf", b"\0\1\0\0")
        self.assertEqual(self.run_guard(), 0)

    def test_game_containers_are_rejected_by_extension(self):
        for name in ("game.nsp", "pack.nca", "shader.spv", "table.bdat", "menu/icon_button.wilay"):
            with self.subTest(name=name):
                p = self.make(name, b"\0\0\0\0")
                self.assertEqual(self.run_guard(), 1, name)
                p.unlink()

    def test_a_renamed_dump_is_caught_by_the_first_bytes(self):
        cases = {
            "app/data/main.bin": b"NSO0",
            "app/data/romfs.bin": b"PFS0",
            "app/tools/x.dat": b"\x03\x02\x23\x07",       # SPIR-V
            "app/tools/programs.bin": b"MPRPRG01",
        }
        for rel, head in cases.items():
            with self.subTest(rel=rel):
                p = self.make(rel, head)
                self.assertEqual(self.run_guard(), 1, rel)
                p.unlink()

    def test_folders_only_an_install_creates_are_rejected(self):
        for rel in ("romfs/data.bin", "exefs/main", "dump/shader_cache/spirv/x", "out/spirv/mod"):
            with self.subTest(rel=rel):
                p = self.make(rel, b"\0")
                self.assertEqual(self.run_guard(), 1, rel)
                p.unlink()

    def test_repo_profile_rejects_oversized_files_but_payload_profile_does_not(self):
        big = "app/fonts/huge.otf"
        p = self.make(big, b"\0", size=guard.MAX_BYTES_REPO + 1024)
        self.assertEqual(self.run_guard("repo"), 1)
        self.assertEqual(self.run_guard("payload"), 0)
        p.unlink()

    def test_repo_profile_rejects_build_and_game_prefixes(self):
        for rel in ("build/native/xc3_boot", "game/extracted/x"):
            with self.subTest(rel=rel):
                p = self.make(rel, b"\0")
                self.assertEqual(self.run_guard("repo"), 1, rel)
                p.unlink()

    def test_allow_list_skips_a_path_in_the_repo_profile(self):
        self.make("third_party/thing/fixture.bin", b"\0")
        allow = self.root / "tools" / "ci" / "game_data_allow.txt"
        allow.parent.mkdir(parents=True, exist_ok=True)
        allow.write_text("third_party/thing/fixture.bin\n", encoding="utf-8")
        self.assertEqual(self.run_guard("repo"), 0)

    def test_allow_list_is_not_honoured_in_the_payload_profile(self):
        self.make("romfs/data.bin", b"\0")
        allow = self.root / "tools" / "ci" / "game_data_allow.txt"
        allow.parent.mkdir(parents=True, exist_ok=True)
        allow.write_text("romfs/data.bin\n", encoding="utf-8")
        self.assertEqual(self.run_guard("payload"), 1)


class TrackedTreeTests(unittest.TestCase):
    def test_the_checked_out_tree_is_clean(self):
        # The tree this test runs from must itself pass the guard: that is the property CI enforces.
        self.assertEqual(guard.main(["--root", str(ROOT), "--profile", "repo"]), 0)


if __name__ == "__main__":
    unittest.main()
