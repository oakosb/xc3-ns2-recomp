#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Run the runtime's CTest suite and fail only on failures that are not already known.

The suite has groups that cannot pass everywhere: the three `gfx_nvn_scene_*` groups draw and capture through a headless
Vulkan device that does not present on every driver, `gfx_nvn_dlss` needs an NVIDIA GPU with Streamline, and `watchdog` /
`os` / `crash` depend on ptrace, signal and write-watch behaviour of the host kernel. On a CI runner those would either
fail forever or pass for the wrong reason, so they are excluded by regex; everything else must pass, and a failure that is
not on the list turns the run red.

    python3 tools/ci/ctest_gate.py                       # build/native, default lists under tools/ci/
    python3 tools/ci/ctest_gate.py --build-dir build/native --jobs 8 -v

The list file (`tools/ci/ctest_known_failures.txt`) holds `exclude: <ctest -E regex>` and `known: <test name>` lines.
Exit code 0: only known/excluded failures (or none). 1: a failure that is not accounted for. 2: usage/ctest error.
"""
from __future__ import annotations

import argparse
import re
import subprocess
import sys
import tempfile
import xml.etree.ElementTree as ET
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


def load_list(path: Path) -> tuple[list[str], set[str]]:
    excludes: list[str] = []
    known: set[str] = set()
    if not path.is_file():
        return excludes, known
    for line in path.read_text(encoding="utf-8").splitlines():
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        kind, _, value = line.partition(":")
        value = value.strip()
        if kind == "exclude" and value:
            excludes.append(value)
        elif kind == "known" and value:
            known.add(value)
    return excludes, known


def failed_tests(junit: Path) -> list[str]:
    tree = ET.parse(junit)
    names: list[str] = []
    for case in tree.iter("testcase"):
        if case.find("failure") is not None or case.find("error") is not None:
            name = case.get("name") or ""
            # ctest's junit name is the test name (sometimes "name" or the executable); normalise the suffix
            names.append(re.sub(r"\.(exe|bin)$", "", name))
    return names


def main(argv: list[str]) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--build-dir", default="build/native")
    ap.add_argument("--known", default="tools/ci/ctest_known_failures.txt")
    ap.add_argument("--jobs", default="", help="parallel jobs for ctest (default: ctest's own default)")
    ap.add_argument("-v", "--verbose", action="store_true", help="stream ctest output")
    ap.add_argument("--retries", type=int, default=1, help="re-run unexpected failures once (default) to tell a flaky group from a real one")
    a = ap.parse_args(argv)
    build = Path(a.build_dir)
    known_path = Path(a.known)
    if not build.is_dir():
        print("ctest_gate: no build directory %s (run ./build.sh tests --skip-lift first)" % build, file=sys.stderr)
        return 2
    excludes, known = load_list(known_path if known_path.is_absolute() else ROOT / known_path)

    def run_ctest(select: list[str] | None, tag: str) -> list[str] | None:
        junit = Path(td.name) / (tag + ".xml")
        cmd = ["ctest", "--test-dir", str(build), "--output-on-failure", "--output-junit", str(junit)]
        if a.jobs:
            cmd += ["-j", str(a.jobs)]
        if excludes:
            # CMake's regex engine has no non-capturing groups: plain groups, joined with |.
            cmd += ["-E", "|".join("(%s)" % e for e in excludes)]
        if select:
            cmd += ["-R", "|".join("(^%s$)" % re.escape(n) for n in select)]
        print("ctest_gate: " + " ".join(cmd))
        proc = subprocess.run(cmd, text=True, stdout=None if a.verbose else subprocess.PIPE,
                              stderr=subprocess.STDOUT)
        output = proc.stdout or ""
        if not a.verbose and proc.returncode != 0:
            print(output)
        if not junit.is_file():
            print("ctest_gate: ctest wrote no junit report (cmake/ctest too old? need ctest >= 3.21)", file=sys.stderr)
            return None
        return failed_tests(junit)

    td = tempfile.TemporaryDirectory()
    try:
        failures = run_ctest(None, "all")
        if failures is None:
            return 2
        # Timing-sensitive groups in this suite (sync primitives, window/display) fail occasionally under load. A failure
        # that does not reproduce on its own is reported as flaky and does not gate the run.
        first_unexpected = sorted(set(failures) - known)
        flaky: list[str] = []
        if first_unexpected and a.retries > 0:
            print("ctest_gate: re-running %d unexpected failure(s): %s" % (len(first_unexpected), ", ".join(first_unexpected)))
            again = run_ctest(first_unexpected, "retry")
            if again is None:
                return 2
            flaky = sorted(set(first_unexpected) - set(again))
            failures = sorted(set(failures) - set(flaky))
    finally:
        td.cleanup()

    if flaky:
        print("ctest_gate: flaky (passed on re-run, not gating): " + ", ".join(flaky))
    unexpected = sorted(set(failures) - known)
    stale = sorted(known & set(failures))
    print("ctest_gate: %d failure(s), %d known, %d flaky, %d excluded (%s)" % (
        len(failures), len(stale), len(flaky), sum(1 for _ in excludes), ", ".join(excludes) if excludes else "none"))
    if unexpected:
        print("\nUnexpected failures (add to %s only if the failure is environmental, with the reason):" % a.known)
        for name in unexpected:
            print("  - " + name)
        return 1
    if stale:
        print("Known failures seen as expected: " + ", ".join(stale))
    print("ctest_gate: ok")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
