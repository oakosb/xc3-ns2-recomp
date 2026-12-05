# SPDX-License-Identifier: GPL-3.0-or-later
"""Per-game configuration of Xenoblade Chronicles 3 - Nintendo Switch 2 Edition (title 010074F013262000).

Feasibility-stage config, ported from games/xc2ns2/config.py. Only what has been verified from the extracted ExeFS is
claimed: the module list, the build ids, and the mapped extents that make the base table collision-free. The module
bases are the loader's, not the binary's: main is the console's 0x7100000000; sdk/subsdk*/rtld reuse the XC2 layout
(the FEFW fork's SDK region, nxrt/memory.h: kSdkBase..kHeapBase) until an NS2 boot trace confirms them. Lifting is
base-relative inside one module, so a wrong secondary base changes cross-module call targets, not the code of the
module itself. The mapped extents measured from the NSO segment headers (text+rodata+data+bss, module-relative) are

    main 0x2300000   sdk 0x1060000   subsdk0 0xd0000   rtld 0x20000
    subsdk1 0x2ba0000   subsdk2 0x1450000   subsdk3 0xe0000

so at these bases no two modules overlap and none reaches the next one's base; main (0x7100000000 + 0x2300000 =
0x7102300000) also stays below the 0x7500000000 SDK region, as it does for XC2.

main is 14.27 MB of NSO0 (flags 0x3f, LZ4 text/rodata/data), text 0x1494790. Its .eh_frame_hdr is intact and covers the
text almost completely, but its .dynsym is stripped down to 540 entries (61 defined, 27 sized FUNC symbols in .text):
function discovery is therefore driven by the FDEs alone and finds 85,634 functions, 85,634 of them with an FDE and
only 27 with a sized FUNC symbol as well. That is the opposite balance to XC2's main (48,739 of ~49.9k with both), and
it is why tools/analysis/symat.py cannot name an address in this module.

The SDK is the same build as XC2's: sdk, subsdk0, subsdk3 and rtld carry the same build ids as games/xc2ns2/config.py
records (NintendoSDK 21.4.4 "Ounce", see the sdk's own FS_ACCESS format string), so XC2's sdk/rtld hook sites and its
rtld extra entries are expected to transfer unchanged. main, subsdk1 and subsdk2 are XC3's own code.
"""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))))
from nxrecomp.config import GameConfig, ModuleSpec          # noqa: E402


class Config(GameConfig):
    name = 'xc3ns2'
    title_id = '010074F013262000'
    version = 'NS2 Edition'
    # Build ids of the ExeFS, from the NSO headers (offset 0x40, first 20 bytes). `main` is the one people check; the
    # rest are recorded so a dump from another region or revision is easy to spot. Not enforced anywhere: the lift is
    # module-relative, and a matching sdk/subsdk* layout is what actually matters. sdk, subsdk0, subsdk3 and rtld are
    # byte-for-byte the same build ids games/xc2ns2/config.py lists.
    build_id = 'D93B70BCB9347C11C815F29B6F18BDA0C4ACBEF1'      # main
    build_ids = {
        'main': 'D93B70BCB9347C11C815F29B6F18BDA0C4ACBEF1',
        'sdk': '41D4DE4A3B78214AD20C896960DF0E5EA0ED595F',
        'subsdk0': '593524E167FECD3C7A42A184C9DA3963B207F7C4',
        'subsdk1': 'E07DB55579B1943E3CD867967ED9A05A309BF2CD',
        'subsdk2': '9A28F421C8E4E9FDA325FDCD963C93F9AA05E12B',
        'subsdk3': '07E685D1C23A77A389FD205288AE904C34E059A0',
        'rtld': 'D7A368B573CE3DEF3C8EF1ADEBE16D91DC45608F',
    }
    modules = [
        ModuleSpec('main', 0x7100000000, 'main'),
        ModuleSpec('sdk', 0x7500000000, 'sdk'),
        ModuleSpec('subsdk0', 0x7600000000, 'subsdk0'),
        ModuleSpec('rtld', 0x7700000000, 'rtld'),      # the runtime's loader does rtld's job; lifted for completeness
        # The ExeFS carries three more modules, the same seven-module set XC2's retail 3.0.1 has. They come last so the
        # four above keep indices 0..3: the index only has to be unique per module (it is the top 12 bits of an import
        # id, NX_IMPORT_ID in include/nxrecomp/ctx.h; the low 20 bits are the symbol index, and the largest dynsym
        # table here is sdk's 28,484 entries).
        ModuleSpec('subsdk1', 0x7640000000, 'subsdk1'),
        ModuleSpec('subsdk2', 0x7680000000, 'subsdk2'),
        ModuleSpec('subsdk3', 0x76C0000000, 'subsdk3'),
    ]
    overrides = {}
    # rtld 0x0: the process entry. rtld 0x1470: kept from XC2, whose rtld is the same build (same build id). In this
    # rtld 0x1470 is a `b.eq` in the middle of the FDE function that starts at 0x1460 - the prologue-less body of a
    # shrink-wrapped helper whose address the module's own pointer table (R_AARCH64_RELATIVE at rtld+0x41b8) holds as
    # 0x1460 - so rooting 0x1470 splits that function and gives the address its own 4-byte lifted entry, which is what
    # the XC2 boot code's hook expects. rtld's real PLT0 lazy-resolution stub is a different address, 0x2710, and is
    # not a function entry in the FDE map (it is reached by `br` from the PLT stubs, never called).
    extra_entries = {'rtld': [0x0, 0x1470]}
    # JPEG SIMD callbacks in the relocated SDK table at 0xe74ef8..0xe74f77.
    # They have no unwind records or function symbols. Each ends at a RET.
    jpeg_simd_boundaries = (
        0x5BF50, 0x5C1B8, 0x5C420, 0x5C688, 0x5C8F0, 0x5CB58, 0x5D034, 0x5D354,
        0x5D674, 0x5D938, 0x5DBFC, 0x5DEC0, 0x5E184, 0x5E448, 0x5E70C, 0x5EA88, 0x5EE04,
    )
    extra_function_ranges = {'sdk': tuple(zip(jpeg_simd_boundaries, jpeg_simd_boundaries[1:]))}
    patches = None
