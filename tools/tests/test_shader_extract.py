#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""extract_embedded.parse_record on a synthetic HCPS container: every block keeps its own code and stage.

The HSPS/SLCT tables are what stop the extractor from walking the code area contiguously: the padding between blocks is
not code, so a contiguous scan drifts and labels fragment code as vertex. That class of bug cost the shader cache
17,583 -> 28,785 blocks to find, and no game data is needed to pin it: the container below is built from scratch.

The container shape and the test follow MorpheusCode117/xc3-ns2-recomp's tools/tests/test_shader_extract.py
(GPL-3.0-or-later); ours keeps the same rules but asserts against this extractor's own tuple layout.
"""
import hashlib
import importlib.util
import pathlib
import struct
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[2]


def load_extractor():
    spec = importlib.util.spec_from_file_location(
        "extract_embedded", ROOT / "tools" / "shader" / "cache" / "extract_embedded.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def control(code_size, stage):
    """One 0xd8 control block: magic, id 201, the code size at +0x44 and the stage at +0x56."""
    ctrl = bytearray(0xd8)
    ctrl[0:4] = b"\x34\x12\x76\x98"
    struct.pack_into("<I", ctrl, 4, 201)
    struct.pack_into("<I", ctrl, 0x44, code_size)
    struct.pack_into("<H", ctrl, 0x56, stage)
    return bytes(ctrl)


def hcps(blocks):
    """blocks: [(code, stage)]. One SLCT; each code area starts at the previous start + its size rounded up to 0x100."""
    ctrl_sec, code_sec, slct_sec = 0x200, 0x400, 0x100
    ctrls = b"".join(control(len(code), stage) for code, stage in blocks)
    codes = b""
    for code, _ in blocks:
        codes += code + b"\xee" * (((len(code) + 0xff) & ~0xff) - len(code))     # padding between blocks
    data = bytearray(code_sec + len(codes))
    struct.pack_into("<12I", data, 0,
                     0x53504348, 1, 0x30, 1, 0, 0,        # HCPS, version, SLCT table at 0x30, one entry
                     slct_sec, 0x40,                      # SLCT section offset/size
                     code_sec, len(codes),                # code section offset/size
                     ctrl_sec, len(ctrls))                # control section offset/size
    struct.pack_into("<II", data, 0x30, 0, 0)             # SLCT entry 0: relative offset 0
    data[slct_sec:slct_sec + 4] = b"SLCT"
    struct.pack_into("<IIII", data, slct_sec + 0x28, 0, len(ctrls), 0, len(codes))
    data[ctrl_sec:ctrl_sec + len(ctrls)] = ctrls
    data[code_sec:code_sec + len(codes)] = codes
    return bytes(data)


class HcpsExtractionTests(unittest.TestCase):
    def test_each_block_keeps_its_code_and_stage(self):
        ee = load_extractor()
        vertex = bytes([1]) * 0x90          # 0x90 rounds up to 0x100, so real padding follows it
        fragment = bytes([2]) * 0x40
        groups, _ndsr_rec, _ndsr_blocks, entries, programs = ee.parse_record(hcps([(vertex, 0), (fragment, 1)]))
        self.assertEqual(groups, 1)
        self.assertEqual([e[0] for e in entries], [vertex, fragment])
        self.assertEqual([e[2] for e in entries], [hashlib.sha1(c).hexdigest()[:16] for c in (vertex, fragment)])
        self.assertEqual([e[3].split("\t")[1] for e in entries], ["vertex", "fragment"])
        self.assertEqual(programs, [(int(entries[0][2], 16), int(entries[1][2], 16), 0)])

    def test_padding_between_blocks_is_not_taken_for_code(self):
        # The regression this guards: a contiguous scan would read the 0x70 bytes of padding after the vertex block as the
        # start of the next block and label it from the wrong control.
        ee = load_extractor()
        vertex = bytes([3]) * 0x90
        fragment = bytes([4]) * 0x40
        _g, _nr, _nb, entries, _p = ee.parse_record(hcps([(vertex, 0), (fragment, 1)]))
        self.assertTrue(all(b"\xee" not in e[0] for e in entries), "a padded block leaked into a code area")
        self.assertEqual(len(entries), 2)

    def test_zstd_payload_round_trip(self):
        try:
            import zstandard
        except ImportError:
            self.skipTest("zstandard is not installed")
        ee = load_extractor()
        raw = bytes(range(256)) * 40
        self.assertEqual(ee.decompress_payload(zstandard.ZstdCompressor().compress(raw), len(raw)), raw)


if __name__ == "__main__":
    unittest.main()
