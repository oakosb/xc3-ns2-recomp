#!/usr/bin/env python3
"""Add the secondary-signature declarations to an older mingw-w64 wintrust.h.

NVIDIA Streamline's sl_security.h (verifyEmbeddedSignature, used by src/gfx/extras/temporal_dlss.cpp) does a
WinVerifyTrust that asks for the secondary-signature count. It needs two things that mingw-w64 only gained
during 2026:

  * _WINTRUST_DATA::pSignatureSettings
  * WINTRUST_SIGNATURE_SETTINGS, WSS_VERIFY_SPECIFIC, WSS_GET_SECONDARY_SIG_COUNT

Everything else it uses - CERT_STRONG_SIGN_PARA, CERT_STRONG_SIGN_OID_INFO_CHOICE and
szOID_CERT_STRONG_SIGN_OS_CURRENT - is already in the older wincrypt.h, so nothing is redefined here.

The llvm-mingw releases carrying LLVM 19 (which the bundled zig 0.14.0 can link against, see
.github/workflows/release.yml) ship the older header, so the Windows build otherwise fails with
"unknown type name 'WINTRUST_SIGNATURE_SETTINGS'". The declarations below are the Windows SDK's, and the
structures are only ever handed to WinVerifyTrust, which interprets them, so the real system call still does the
work - this is a build-environment fix, not a stubbed-out security check.

Idempotent and safe to call unconditionally: a header that already has the declarations is left alone.
"""
import sys
from pathlib import Path

# Appended to _WINTRUST_DATA, matching the SDK (the member is a pointer to the tagged struct below, guarded
# there by NTDDI_VERSION >= NTDDI_WIN8, which is always true here).
OLD_TAIL = "    DWORD dwUIContext;\n  } WINTRUST_DATA,*PWINTRUST_DATA;"
NEW_TAIL = ("    DWORD dwUIContext;\n"
            "    /* added by tools/setup/patch_mingw_wintrust.py */\n"
            "    struct WINTRUST_SIGNATURE_SETTINGS_ *pSignatureSettings;\n"
            "  } WINTRUST_DATA,*PWINTRUST_DATA;")

DECLARATIONS = """
/* --- added by tools/setup/patch_mingw_wintrust.py: the SDK's secondary-signature types --- */
typedef struct WINTRUST_SIGNATURE_SETTINGS_ {
    DWORD cbStruct;
    DWORD dwIndex;
    DWORD dwFlags;
    DWORD cSecondarySigs;
    DWORD dwVerifiedSigIndex;
    PCERT_STRONG_SIGN_PARA pCryptoPolicy;
  } WINTRUST_SIGNATURE_SETTINGS,*PWINTRUST_SIGNATURE_SETTINGS;

#define WSS_VERIFY_SPECIFIC 0x00000001
#define WSS_GET_SECONDARY_SIG_COUNT 0x00000002
"""

MARKER = "  } WINTRUST_DATA,*PWINTRUST_DATA;"


def patch(header: Path) -> str:
    text = header.read_text(encoding="utf-8", errors="surrogateescape")

    if "WINTRUST_SIGNATURE_SETTINGS" in text:
        return "already has WINTRUST_SIGNATURE_SETTINGS"
    if OLD_TAIL not in text:
        raise SystemExit(
            "%s: _WINTRUST_DATA does not end the way this patch expects; the mingw-w64 layout changed, so "
            "this needs revisiting rather than skipping" % header)

    text = text.replace(OLD_TAIL, NEW_TAIL, 1)
    at = text.index(MARKER) + len(MARKER)
    text = text[:at] + "\n" + DECLARATIONS + text[at:]

    header.write_text(text, encoding="utf-8", errors="surrogateescape")
    return "patched"


def main() -> int:
    if len(sys.argv) != 2:
        print("usage: patch_mingw_wintrust.py <mingw include dir or wintrust.h>", file=sys.stderr)
        return 2
    target = Path(sys.argv[1])
    # In the release tarball x86_64-w64-mingw32/include is a symlink to generic-w64-mingw32/include; resolving
    # puts the write on the real file instead of depending on how the link resolves under the caller's umask.
    header = (target / "wintrust.h" if target.is_dir() else target).resolve()
    if not header.is_file():
        print("no wintrust.h at %s" % header, file=sys.stderr)
        return 1
    print("%s: %s" % (header, patch(header)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
