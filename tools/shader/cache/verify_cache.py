#!/usr/bin/env python3
"""Compare the extracted shader blocks with the installed SPIR-V cache.

The cache is built in two halves that can drift apart: the archives are mined into
``build/xc3-shaders`` (``code_<hash>.bin`` / ``ctrl_<hash>.bin`` per shader) and the
translated ``<hash>.spv`` files are installed into ``build/shader_cache/spirv``. A block
that is extracted but never installed is invisible until the game asks for it, and then
its program does not link and every draw that uses it is skipped (the "missing geometry
or a black scene, with the UI still drawn" case). That is how ten shaders of an Event
Theater cutscene came to be absent while the cache looked complete.

    tools/shader/cache/verify_cache.py --extracted build/xc3-shaders --cache build/shader_cache/spirv

Reports the gap, and with ``--stage DIR`` copies the pairs of every missing shader into
DIR in the layout ``spirv_harness --batch`` reads:

    tools/shader/cache/verify_cache.py ... --stage /tmp/missing
    build/xc3-shader-tools/bin/spirv_harness --batch /tmp/missing --out /tmp/missing/spv
    cp /tmp/missing/spv/*.spv build/shader_cache/spirv/

``--validate`` additionally runs spirv-val on the cached file (slower). Exit code 0 when
every extracted shader is cached and valid, 1 otherwise. Nothing here writes into the
dump or the cache unless ``--stage`` or ``--copy`` is given.
"""
from __future__ import annotations

import argparse
import os
import re
import shutil
import subprocess
import sys
from collections import defaultdict

HASH_RE = re.compile(r"code_([0-9a-f]{16})\.bin$")


def is_shader_code(path: str) -> bool:
    """True when the block starts like NVN shader code.

    Every translated block in the archives begins with a four-byte header whose first byte is 0x81
    or 0x82, whose third byte is 0x0c and whose fourth is 0x00 or 0x02 (sampled over 5000 of them).
    A block that does not is not shader code: the full-archive scan (work-full) also produces
    delimiter false positives such as zero-filled or compressed chunks, which no translation can
    help and which the game never requests. Counting those as "missing" makes a complete cache look
    broken.
    """
    try:
        with open(path, "rb") as f:
            h = f.read(4)
    except OSError:
        return False
    return len(h) == 4 and h[0] in (0x81, 0x82) and h[2] == 0x0C and h[3] in (0x00, 0x02)


def scan_extracted(root: str) -> dict[str, tuple[str, str]]:
    """hash -> (code path, ctrl path) for every extracted shader block under root."""
    code: dict[str, str] = {}
    ctrl: dict[str, str] = {}
    for dirpath, _dirnames, filenames in os.walk(root):
        for name in filenames:
            m = HASH_RE.match(name)
            if m:
                code.setdefault(m.group(1), os.path.join(dirpath, name))
            elif name.startswith("ctrl_") and name.endswith(".bin"):
                h = name[5:-4]
                if re.fullmatch(r"[0-9a-f]{16}", h):
                    ctrl.setdefault(h, os.path.join(dirpath, name))
    out = {}
    for h in code:
        if h not in ctrl:
            continue
        if is_shader_code(code[h]):
            out[h] = (code[h], ctrl[h])
        else:
            NOT_SHADER.add(h)
    return out


NOT_SHADER: set[str] = set()


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--extracted", default="build/xc3-shaders", help="directory holding the extracted code_/ctrl_ blocks")
    ap.add_argument("--cache", default="build/shader_cache/spirv", help="directory holding the installed <hash>.spv files")
    ap.add_argument("--stage", help="copy the pairs of the missing shaders into this directory")
    ap.add_argument("--copy", help="copy the cached files of the *extracted* shaders into this directory (a full cache)")
    ap.add_argument("--validate", action="store_true", help="also run spirv-val on the cached files (needs spirv-val)")
    ap.add_argument("--quiet", action="store_true", help="print only the summary")
    args = ap.parse_args()

    if not os.path.isdir(args.extracted):
        sys.exit(f"verify_cache: no extracted directory at {args.extracted}")
    if not os.path.isdir(args.cache):
        sys.exit(f"verify_cache: no cache directory at {args.cache}")

    blocks = scan_extracted(args.extracted)
    missing = sorted(h for h in blocks if not os.path.isfile(os.path.join(args.cache, h + ".spv")))
    cached = len(blocks) - len(missing)

    by_dir: dict[str, list[str]] = defaultdict(list)
    for h in missing:
        rel = os.path.relpath(blocks[h][0], args.extracted).split(os.sep)[0]
        by_dir[rel].append(h)

    if not args.quiet:
        print(f"extracted shader blocks: {len(blocks)}")
        print(f"installed in the cache:  {cached}")
        print(f"missing from the cache:  {len(missing)}")
        if NOT_SHADER:
            print(f"not shader code (ignored): {len(NOT_SHADER)} blocks (e.g. the work-full scan's delimiter false positives)")
        for d in sorted(by_dir):
            print(f"  {d}: {len(by_dir[d])}")
        for h in missing[:50]:
            print(f"  missing {h}  ({os.path.relpath(blocks[h][0], args.extracted)})")
        if len(missing) > 50:
            print(f"  ... {len(missing) - 50} more")

    bad: list[str] = []
    if args.validate:
        if not shutil.which("spirv-val"):
            sys.exit("verify_cache: --validate needs spirv-val on PATH")
        for h in sorted(blocks):
            path = os.path.join(args.cache, h + ".spv")
            if not os.path.isfile(path):
                continue
            r = subprocess.run(["spirv-val", path], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            if r.returncode != 0:
                bad.append(h)
        print(f"invalid cached modules:  {len(bad)}")
        for h in bad[:50]:
            print(f"  invalid {h}")
        if len(bad) > 50:
            print(f"  ... {len(bad) - 50} more")

    if args.stage and missing:
        os.makedirs(args.stage, exist_ok=True)
        for h in missing:
            for src in blocks[h]:
                dst = os.path.join(args.stage, os.path.basename(src))
                if not os.path.exists(dst):
                    shutil.copy2(src, dst)
        print(f"staged {len(missing)} pair(s) in {args.stage}: run spirv_harness --batch {args.stage} --out {args.stage}/spv")

    if args.copy:
        os.makedirs(args.copy, exist_ok=True)
        n = 0
        for h in sorted(blocks):
            src = os.path.join(args.cache, h + ".spv")
            if os.path.isfile(src):
                dst = os.path.join(args.copy, h + ".spv")
                if not os.path.exists(dst):
                    shutil.copy2(src, dst)
                    n += 1
        print(f"copied {n} cached module(s) into {args.copy}")

    return 1 if (missing or bad) else 0


if __name__ == "__main__":
    sys.exit(main())
