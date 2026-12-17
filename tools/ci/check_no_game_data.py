#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Fail when this tree - or a release payload - holds something derived from the game.

The repository ships no game code, assets or keys, and the release packages ship only our own build (launcher, runtime
libraries, setup engine, the Python and Zig toolchains). This is a safety net, not a legal review: it looks at file names,
directory names, size and the first bytes of every file, so a renamed dump is caught as well. The idea and the shape of
the check come from MorpheusCode117/xc3-ns2-recomp's tools/ci/check_no_game_data.py (GPL-3.0-or-later), adapted to this
tree's layout and extended with the `payload` profile the release workflow uses.

    python3 tools/ci/check_no_game_data.py                       # the tracked tree (git ls-files)
    python3 tools/ci/check_no_game_data.py --profile payload --root dist/xc3-package

Exit code 0: clean. 1: something suspicious (listed). 2: usage error.
"""
from __future__ import annotations

import argparse
import os
import subprocess
import sys
from pathlib import Path

# File types that only a dump, an extraction or a translation of the game produces. `.inc` is deliberately not here: the
# runtime's own shaders are checked in as C arrays of SPIR-V words, and `taau_shaders.inc` / `extras_shaders.inc` are ours.
BAD_SUFFIXES = {
    ".nup", ".nsp", ".xci", ".xcz", ".nca", ".nso", ".nro", ".npdm", ".nss", ".kef", ".kips", ".kip",
    ".ard", ".arh", ".bdat", ".bntx", ".wilay", ".wipac", ".sav", ".tmb", ".spv", ".spvasm",
}
# Directory names that only a local install or an extraction creates.
BAD_DIRS = {"exefs", "romfs", "nup_dump", "extracted", "shader_cache", "spirv", "game_dump", "pkg0"}
# Tracked paths that must never exist here whatever their contents are.
BAD_PREFIXES = ("game/", "build/", "work/")
# First bytes of the containers and of the files that are generated from the game.
BAD_MAGIC = {
    b"NSO0": "NSO executable",
    b"NRO0": "NRO executable",
    b"NPDM": "NPDM metadata",
    b"HFS0": "partition filesystem",
    b"PFS0": "partition filesystem",
    b"NCA2": "NCA container",
    b"NCA3": "NCA container",
    b"\x03\x02\x23\x07": "SPIR-V module",
    b"MPRPRG01": "paired program list (generated from the game)",
    b"LAHD": "wilay container",
}
# Above this a tracked file is suspicious: nothing we write comes close. The largest legitimate one is the bundled CJK
# font (16.5 MB); a dump or a shader pack is orders of magnitude bigger. Not applied to a release payload, which is
# assembled from our own build and legitimately carries that font, Python and Zig.
MAX_BYTES_REPO = 24 * 1024 * 1024


def tracked_files(root: Path) -> list[Path]:
    if (root / ".git").exists():
        out = subprocess.run(["git", "-C", str(root), "ls-files", "-z"], capture_output=True, check=True).stdout
        return [root / p for p in out.decode("utf-8", "surrogateescape").split("\0") if p]
    return payload_files(root)


def payload_files(root: Path) -> list[Path]:
    files = []
    for base, dirs, names in os.walk(root):
        dirs[:] = sorted(d for d in dirs if d != ".git")
        files.extend(Path(base) / n for n in names)
    return files


def load_allow(path: Path) -> set[str]:
    if not path.is_file():
        return set()
    return {ln.strip() for ln in path.read_text(encoding="utf-8").splitlines() if ln.strip() and not ln.startswith("#")}


def check_file(rel: str, f: Path, profile: str) -> str | None:
    parts = rel.lower().split("/")
    suffix = f.suffix.lower()
    if suffix in BAD_SUFFIXES:
        return "%s: file type %s is not allowed here" % (rel, suffix)
    if any(p in BAD_DIRS for p in parts[:-1]):
        return "%s: lives in a folder that only a local install or an extraction creates" % rel
    if profile == "repo":
        if any(rel.lower().startswith(p) for p in BAD_PREFIXES):
            return "%s: this path never belongs in the tree" % rel
        try:
            size = f.stat().st_size
        except OSError:
            return None
        if size > MAX_BYTES_REPO:
            return "%s: %.1f MB is larger than %d MB (add it to the allow list if this is not game data)" % (
                rel, size / 1048576, MAX_BYTES_REPO // 1048576)
    try:
        with open(f, "rb") as fh:
            head = fh.read(8)
    except OSError:
        return None
    for magic, what in BAD_MAGIC.items():
        if head.startswith(magic):
            return "%s: starts like a %s" % (rel, what)
    return None


def main(argv: list[str]) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--root", default=".", help="the checkout, or a release payload directory")
    ap.add_argument("--profile", choices=("repo", "payload"), default="repo")
    ap.add_argument("--allow", default="tools/ci/game_data_allow.txt",
                    help="repo-relative paths to skip, one per line (repo profile only)")
    a = ap.parse_args(argv)
    root = Path(a.root).resolve()
    if not root.is_dir():
        print("check_no_game_data: no such folder: %s" % root, file=sys.stderr)
        return 2
    allow_path = Path(a.allow)
    allow = set() if a.profile == "payload" else load_allow(allow_path if allow_path.is_absolute() else root / allow_path)

    files = tracked_files(root)
    problems: list[str] = []
    for f in files:
        try:
            rel = f.relative_to(root).as_posix()
        except ValueError:
            continue
        if rel in allow or not f.is_file() or f.is_symlink():
            continue
        problem = check_file(rel, f, a.profile)
        if problem:
            problems.append(problem)

    if problems:
        print("check_no_game_data: %d suspicious file(s) among %d (%s profile, %s):" % (len(problems), len(files), a.profile, root))
        for p in problems:
            print("  - " + p)
        print("\nThis project must not contain game data, keys, dumps or anything extracted or generated from them.")
        return 1
    print("check_no_game_data: clean (%d files checked, %s profile, %s)" % (len(files), a.profile, root))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
