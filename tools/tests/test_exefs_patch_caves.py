#!/usr/bin/env python3
"""Code-cave patches may use the page padding after an NSO segment, but must not reach the next segment.

Hand-written patches (the Xenoblade 3 Unburger re-translation's IPS) place a helper in the padding between the end of
`.text` and the next segment's page. The console maps a segment page-rounded, so those bytes are inside the mapping and
safe to use; our patcher used to reject them. The check is a boundary guard, so a patch that spans into the next segment
still fails instead of corrupting it.

The cases follow MorpheusCode117/xc3-ns2-recomp's tools/tests/test_exefs_patch_caves.py (GPL-3.0-or-later).
"""
import hashlib
import struct
import sys
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "mods"))

import exefs_patch  # noqa: E402


def make_nso(text, rodata, data, ro_moff=0x2000, data_moff=0x3000):
    """An uncompressed NSO0 with the three segments, hash checks on and no compression (flags 0x38)."""
    hdr = bytearray(exefs_patch.NSO_HDR_SIZE)
    hdr[:4] = exefs_patch.NSO_MAGIC
    struct.pack_into("<I", hdr, 0x0C, 0x38)
    cursor = exefs_patch.NSO_HDR_SIZE
    out = bytearray(hdr)
    for i, ((ho, cso), (moff, seg)) in enumerate(
        zip(((0x10, 0x60), (0x20, 0x64), (0x30, 0x68)), ((0x0, text), (ro_moff, rodata), (data_moff, data)))
    ):
        struct.pack_into("<III", out, ho, cursor, moff, len(seg))
        struct.pack_into("<I", out, cso, len(seg))
        out[0xA0 + i * 0x20 : 0xC0 + i * 0x20] = hashlib.sha256(seg).digest()
        out.extend(seg)
        cursor += len(seg)
    return bytes(out)


class CodeCavePaddingTests(unittest.TestCase):
    def test_code_cave_grows_text_into_page_padding(self):
        # .text is 0x1790 bytes (page end 0x2000), .rodata starts at 0x2000.
        nso = make_nso(b"\x11" * 0x1790, b"\x22" * 0x100, b"\x33" * 0x100)
        cave = b"\xDE\xAD\xBE\xEF" * 4
        patched = exefs_patch.patch_nso_bytes(nso, [(0x100 + 0x1790, cave)], "cave-mod")

        t_foff, t_moff, t_dsize = struct.unpack_from("<III", patched, 0x10)
        self.assertEqual(t_moff, 0)
        self.assertEqual(t_dsize, 0x17A0)
        seg = patched[t_foff : t_foff + t_dsize]
        self.assertEqual(seg[0x1790:0x17A0], cave)
        self.assertEqual(seg[0x17A0:], b"")          # nothing invented past the cave
        self.assertEqual(patched[0xA0:0xC0], hashlib.sha256(seg).digest())

    def test_rejects_a_patch_crossing_into_the_next_segment(self):
        nso = make_nso(b"\x11" * 0x1790, b"\x22" * 0x100, b"\x33" * 0x100)
        # 0x1FF8..0x2008 spans the .text/.rodata boundary: the page padding is 0x1790..0x2000 only.
        with self.assertRaises(ValueError):
            exefs_patch.patch_nso_bytes(nso, [(0x100 + 0x1FF8, b"\x00" * 16)], "bad-mod")

    def test_rejects_a_patch_past_the_page_with_no_next_segment(self):
        # .rodata well away from .text: the page end (0x2000) is still the limit, not the gap.
        nso = make_nso(b"\x11" * 0x1790, b"\x22" * 0x100, b"\x33" * 0x100, ro_moff=0x4000, data_moff=0x5000)
        with self.assertRaises(ValueError):
            exefs_patch.patch_nso_bytes(nso, [(0x100 + 0x1FF0, b"\x00" * 0x20)], "too-far")

    def test_a_normal_in_segment_patch_is_unchanged(self):
        nso = make_nso(b"\x11" * 0x100, b"\x22" * 0x100, b"\x33" * 0x100)
        patched = exefs_patch.patch_nso_bytes(nso, [(0x100 + 0x10, b"\xAA" * 8)], "plain")
        t_foff, _t_moff, t_dsize = struct.unpack_from("<III", patched, 0x10)
        self.assertEqual(t_dsize, 0x100)             # no growth for an in-bounds patch
        self.assertEqual(patched[t_foff + 0x10 : t_foff + 0x18], b"\xAA" * 8)


if __name__ == "__main__":
    unittest.main()
