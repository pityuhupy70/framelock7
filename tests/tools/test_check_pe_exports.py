#!/usr/bin/env python3
"""Self-test for tools/check_pe_exports.py. Builds small synthetic PE32/PE32+ DLL images in memory (no compiler or
Windows needed) and checks that the verifier accepts the correct export table and rejects every broken one. The
dumpbin samples reproduce the two forms `dumpbin /exports` prints: name only, and "name = symbol" when a PDB exists."""
import os
import struct
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "tools"))
import check_pe_exports as c  # noqa: E402

NAME = "vkNegotiateLoaderLayerInterfaceVersion"


def build_pe(machine, names, pe32plus=False, dll=True, unnamed=0, forward=None):
    """Minimal PE image: headers + one .edata section at RVA 0x1000 holding the export directory."""
    sect_rva, sect_raw = 0x1000, 0x400
    nfunc = len(names) + unnamed
    # layout inside the section
    dir_off = 0
    funcs_off = 40
    names_off = funcs_off + 4 * nfunc
    ords_off = names_off + 4 * len(names)
    str_off = ords_off + 2 * len(names) + 2
    strings = b""
    name_rvas = []
    for n in ["test.dll"] + list(names) + ([forward] if forward else []):
        name_rvas.append(sect_rva + str_off + len(strings))
        strings += n.encode() + b"\0"
    dll_name_rva, name_rvas, fwd_rva = name_rvas[0], name_rvas[1:1 + len(names)], (name_rvas[-1] if forward else 0)
    exp_size = str_off + len(strings)
    sec = bytearray(exp_size)
    struct.pack_into("<IIHHIIIIIII", sec, dir_off, 0, 0, 0, 0, dll_name_rva, 1, nfunc, len(names),
                     sect_rva + funcs_off, sect_rva + names_off, sect_rva + ords_off)
    for i in range(nfunc):
        rva = 0x2000 + 0x10 * i
        if forward and i == 0:
            rva = fwd_rva            # points inside the export directory -> forwarder string
        struct.pack_into("<I", sec, funcs_off + 4 * i, rva)
    for i, r in enumerate(name_rvas):
        struct.pack_into("<I", sec, names_off + 4 * i, r)
        struct.pack_into("<H", sec, ords_off + 2 * i, i)
    sec[str_off:str_off + len(strings)] = strings

    opt_size = 240 if pe32plus else 224
    img = bytearray(sect_raw + len(sec))
    img[0:2] = b"MZ"
    struct.pack_into("<I", img, 0x3C, 0x80)
    img[0x80:0x84] = b"PE\0\0"
    struct.pack_into("<HHIIIHH", img, 0x84, machine, 1, 0, 0, 0, opt_size, 0x2102 if dll else 0x0102)
    opt = 0x98
    struct.pack_into("<H", img, opt, 0x20B if pe32plus else 0x10B)
    nrva_off, dd_off = (opt + 108, opt + 112) if pe32plus else (opt + 92, opt + 96)
    struct.pack_into("<I", img, nrva_off, 16)
    struct.pack_into("<II", img, dd_off, sect_rva, exp_size)
    st = opt + opt_size
    struct.pack_into("<8sIIII", img, st, b".edata", len(sec), sect_rva, len(sec), sect_raw)
    img[sect_raw:] = sec
    return bytes(img)


X86, X64 = 0x14C, 0x8664
HDR = "Dump of file FrameLockHook32.dll\n\nFile Type: DLL\n\n  Section contains the following exports for FrameLockHook32.dll\n\n" \
      "           1 number of functions\n           1 number of names\n\n    ordinal hint RVA      name\n\n"
TAIL = "\n  Summary\n\n        1000 .data\n"
DUMP_PLAIN = HDR + "          1    0 00012340 %s\n" % NAME + TAIL
DUMP_PDB_STDCALL = HDR + "          1    0 00012340 %s = _%s@4\n" % (NAME, NAME) + TAIL
DUMP_PDB_CDECL = HDR + "          1    0 00012340 %s = _%s\n" % (NAME, NAME) + TAIL
DUMP_DECORATED = HDR + "          1    0 00012340 _%s@4 = _%s@4\n" % (NAME, NAME) + TAIL
DUMP_ILT = HDR + "          1    0 00011005 %s = @ILT+0(_%s@4)\n" % (NAME, NAME) + TAIL
DUMP_X64_PDB = HDR + "          1    0 00012340 %s = %s\n" % (NAME, NAME) + TAIL

failures = 0


def check(label, data, machine, dump=None, expect_ok=True, expect_text=None, expected=(NAME,)):
    global failures
    try:
        errs = c.verify(data, machine, list(expected), dump, out=lambda *_: None)
    except c.PeError as e:
        errs = ["PeError: %s" % e]
    ok = not errs
    good = ok == expect_ok and (expect_text is None or any(expect_text in e for e in errs))
    print("%s  %-52s %s" % ("ok  " if good else "FAIL", label, "; ".join(errs) or "pass"))
    if not good:
        failures += 1


good32 = build_pe(X86, [NAME])
good64 = build_pe(X64, [NAME], pe32plus=True)

# the shipped forms must pass
check("x86 correct, no dumpbin", good32, "x86")
check("x64 correct, no dumpbin", good64, "x64")
check("x86 + dumpbin without PDB symbols", good32, "x86", DUMP_PLAIN)
# Regression: the old regex check rejected exactly this valid output (PDB symbol annotation of an undecorated export).
check("x86 + dumpbin 'name = _name@4' (PDB present)", good32, "x86", DUMP_PDB_STDCALL)
check("x86 + dumpbin incremental-link thunk", good32, "x86", DUMP_ILT)
check("x64 + dumpbin 'name = name' (PDB present)", good64, "x64", DUMP_X64_PDB)

# every broken form must fail
check("decorated export name", build_pe(X86, ["_%s@4" % NAME]), "x86", expect_ok=False, expect_text="decorated")
check("decorated export, dumpbin agrees", build_pe(X86, ["_%s@4" % NAME]), "x86", DUMP_DECORATED,
      expect_ok=False, expect_text="decorated")
check("cdecl entry point (calling convention)", good32, "x86", DUMP_PDB_CDECL, expect_ok=False,
      expect_text="calling convention")
check("export missing", build_pe(X86, []), "x86", expect_ok=False, expect_text="missing")
check("extra export", build_pe(X86, [NAME, "Helper"]), "x86", expect_ok=False, expect_text="unexpected")
check("ordinal-only export", build_pe(X86, [NAME], unnamed=1), "x86", expect_ok=False, expect_text="without a name")
check("forwarded export", build_pe(X86, [NAME], forward="OTHER.vkNeg"), "x86", expect_ok=False,
      expect_text="forwarded")
check("x64 DLL checked as x86", good64, "x86", expect_ok=False, expect_text="wrong machine")
check("x86 DLL checked as x64", good32, "x64", expect_ok=False, expect_text="wrong machine")
check("not a DLL", build_pe(X86, [NAME], dll=False), "x86", expect_ok=False, expect_text="not a DLL")
check("dumpbin disagrees with PE", good32, "x86", DUMP_PLAIN.replace(NAME, "Other"), expect_ok=False,
      expect_text="dumpbin lists")
check("dumpbin output without export table", good32, "x86", "Dump of file x\n", expect_ok=False,
      expect_text="no export table")
check("not a PE file", b"hello" * 20, "x86", expect_ok=False, expect_text="not a PE")
check("truncated PE file", good32[:0x90], "x86", expect_ok=False, expect_text="truncated")

print("\n%s: %d failure(s)" % ("FAILED" if failures else "PASSED", failures))
sys.exit(1 if failures else 0)
