#!/usr/bin/env python3
"""`adr x30, #8; b helper` is a call: function discovery and the lifter treat it as `bl helper`
(patch `tools/lifter/patches/0006-adr-x30-branch-call.patch`).

Hand-written code caves in exefs patches (the Xenoblade 3 Unburger re-translation's IPS) call a shared helper this way.
Lifted as a plain `b` it became a tail call, so the helper's `ret` left the cave and its caller early and the game
crashed at boot. Compiled code has no such pair, so vanilla lifts are unchanged.

Needs the bootstrapped recompiler tree (`third_party/nxrecomp`, see docs/BUILD_AND_RUN.md); the class is skipped when it
is not there, so this test does not require a network fetch.
"""
import struct
import sys
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
NXRECOMP = ROOT / "third_party" / "nxrecomp" / "recomp"

HAVE_NXRECOMP = (NXRECOMP / "nxrecomp" / "funcs.py").is_file()
if HAVE_NXRECOMP:
    sys.path.insert(0, str(NXRECOMP))
    from nxrecomp import funcs  # noqa: E402
    from nxrecomp.image import Image  # noqa: E402
    from nxrecomp.program import Env, lift_function  # noqa: E402

BASE = 0x7100000000
ADR_X30_8 = 0x1000005E  # adr x30, #8
ADR_X30_12 = 0x1000007E  # adr x30, #12
RET = 0xD65F03C0
MOV_X0_1 = 0xD2800020
MOV_X1_2 = 0xD2800041
MOV_X2_3 = 0xD2800062


def b(pc, target):
    return 0x14000000 | (((target - pc) // 4) & 0x03FFFFFF)


def image(words):
    mem = struct.pack("<%dI" % len(words), *words)
    return Image("main", BASE, mem, (0, len(mem)))


def cave(first):
    # 0x00 first; 0x04 b 0x20; 0x08 mov x0, #1; 0x0c ret; padding; 0x20 helper: mov x1, #2; ret
    return [first, b(0x04, 0x20), MOV_X0_1, RET, 0, 0, 0, 0, MOV_X1_2, RET]


def rows_by_start(img):
    return {r["start"]: r for r in funcs.analyse(img)[0]}


def lifted(img, entry=0, extra=()):
    env = Env(img)
    env.compute_starts(extra)
    return lift_function(env, BASE + entry)[0]


@unittest.skipUnless(HAVE_NXRECOMP, "third_party/nxrecomp is not bootstrapped (see docs/BUILD_AND_RUN.md)")
class AdrX30CallTests(unittest.TestCase):
    def test_pair_makes_the_helper_a_called_function(self):
        rows = rows_by_start(image(cave(ADR_X30_8)))
        self.assertIn("B", rows[0x20]["src"])
        self.assertNotIn("T", rows[0x20]["src"])
        # the cave is not cut after the `b`: the code after it stays in the same function
        self.assertIn(0x00, rows)
        self.assertNotIn(0x08, rows)
        self.assertGreaterEqual(rows[0x00]["end"], 0x10)

    def test_pair_lifts_as_a_call_that_comes_back(self):
        text = lifted(image(cave(ADR_X30_8)))
        call = "c->x[30] = 0x%xULL; f_%x(c);" % (BASE + 0x08, BASE + 0x20)
        self.assertIn(call, text)
        self.assertNotIn("{ f_%x(c); return; }" % (BASE + 0x20), text)
        # the instruction after the pair is still lifted, after the call
        self.assertLess(text.index(call), text.index("c->x[0] = (uint64_t)(0x1ULL);"))

    def test_a_lone_b_is_still_a_jump(self):
        img = image(cave(MOV_X2_3))
        rows = rows_by_start(img)
        self.assertNotIn("B", rows[0x20]["src"])
        self.assertIn(0x08, rows)  # cut after the `b`, as before
        self.assertIn("{ f_%x(c); return; }" % (BASE + 0x20), lifted(img))

    def test_adr_x30_to_another_address_is_not_a_call(self):
        img = image(cave(ADR_X30_12))
        self.assertNotIn("B", rows_by_start(img)[0x20]["src"])
        self.assertIn("{ f_%x(c); return; }" % (BASE + 0x20), lifted(img))

    def test_adr_in_the_previous_function_does_not_count(self):
        # the `b` starts a function of its own (an extra entry): x30 is whatever its caller left there
        text = lifted(image(cave(ADR_X30_8)), entry=0x04, extra=(0x04,))
        self.assertIn("{ f_%x(c); return; }" % (BASE + 0x20), text)


if __name__ == "__main__":
    unittest.main()
