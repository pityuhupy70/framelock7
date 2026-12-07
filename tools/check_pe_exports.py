#!/usr/bin/env python3
"""Verify the export table and machine type of a Windows PE image (FrameLockHook{32,64}.dll).

The Vulkan loader finds a layer's entry point with GetProcAddress("vkNegotiateLoaderLayerInterfaceVersion"), which
matches the *exported name* only. This tool reads that name directly from the PE export directory, so the result does
not depend on how a disassembler chooses to print symbols.

Checks (all must pass):
  * the file is a PE image of the requested machine type (x86 = 0x14C, x64 = 0x8664) and is a DLL;
  * the exported names are EXACTLY the --expect set: nothing missing, nothing extra;
  * no exported name is decorated (no '@', no leading '_' or '?');
  * no export is ordinal-only (unnamed) and none is forwarded to another DLL;
  * with --dumpbin-exports FILE (output of `dumpbin /exports`): dumpbin's exported-name column lists exactly the same
    names. When dumpbin also shows the linked symbol ("name = _name@4", printed when a PDB is available), an x86
    symbol for an expected name must be the __stdcall form _name@N. A cdecl symbol (_name) means the entry point does
    not use VKAPI_CALL and would corrupt the stack when the loader calls it.

Exit code 0 = pass, 1 = verification failure, 2 = usage or unreadable file.
"""
import argparse
import re
import struct
import sys

MACHINES = {"x86": 0x014C, "x64": 0x8664}
IMAGE_FILE_DLL = 0x2000


class PeError(Exception):
    pass


def _u16(b, o):
    if o < 0 or o + 2 > len(b):
        raise PeError("truncated file (offset 0x%X)" % o)
    return struct.unpack_from("<H", b, o)[0]


def _u32(b, o):
    if o < 0 or o + 4 > len(b):
        raise PeError("truncated file (offset 0x%X)" % o)
    return struct.unpack_from("<I", b, o)[0]


def _cstr(b, o):
    if o < 0 or o >= len(b):
        raise PeError("string offset 0x%X outside the file" % o)
    end = b.find(b"\0", o)
    if end < 0:
        raise PeError("unterminated string at 0x%X" % o)
    return b[o:end].decode("ascii", "replace")


def read_pe_exports(data):
    """Return dict(machine, is_dll, named=[(name, ordinal, rva, forwarded)], unnamed=[ordinal])"""
    if data[:2] != b"MZ":
        raise PeError("not a PE file (no MZ header)")
    pe = _u32(data, 0x3C)
    if data[pe:pe + 4] != b"PE\0\0":
        raise PeError("not a PE file (no PE signature)")
    coff = pe + 4
    machine = _u16(data, coff)
    nsect = _u16(data, coff + 2)
    opt_size = _u16(data, coff + 16)
    chars = _u16(data, coff + 18)
    opt = coff + 20
    magic = _u16(data, opt)
    if magic == 0x10B:
        nrva_off, dd_off = opt + 92, opt + 96
    elif magic == 0x20B:
        nrva_off, dd_off = opt + 108, opt + 112
    else:
        raise PeError("unknown optional header magic 0x%X" % magic)
    sections = []
    st = opt + opt_size
    for i in range(nsect):
        s = st + 40 * i
        vsize, va, rawsize, rawptr = (_u32(data, s + 8), _u32(data, s + 12), _u32(data, s + 16), _u32(data, s + 20))
        sections.append((va, max(vsize, rawsize), rawptr, rawsize))

    def rva2off(rva):
        for va, size, rawptr, rawsize in sections:
            if va <= rva < va + size:
                if rva - va >= rawsize:
                    raise PeError("RVA 0x%X is in uninitialised section data" % rva)
                return rawptr + (rva - va)
        raise PeError("RVA 0x%X is not inside any section" % rva)

    result = {"machine": machine, "is_dll": bool(chars & IMAGE_FILE_DLL), "named": [], "unnamed": []}
    if _u32(data, nrva_off) < 1:
        return result
    exp_rva, exp_size = _u32(data, dd_off), _u32(data, dd_off + 4)
    if exp_rva == 0 or exp_size == 0:
        return result
    e = rva2off(exp_rva)
    base = _u32(data, e + 16)
    nfunc, nnames = _u32(data, e + 20), _u32(data, e + 24)
    a_funcs, a_names, a_ords = _u32(data, e + 28), _u32(data, e + 32), _u32(data, e + 36)
    if nfunc > 65536 or nnames > nfunc:
        raise PeError("implausible export directory (%d functions, %d names)" % (nfunc, nnames))
    funcs = [_u32(data, rva2off(a_funcs) + 4 * i) for i in range(nfunc)] if nfunc else []
    named_idx = set()
    for i in range(nnames):
        name = _cstr(data, rva2off(_u32(data, rva2off(a_names) + 4 * i)))
        idx = _u16(data, rva2off(a_ords) + 2 * i)
        if idx >= nfunc:
            raise PeError("export name %r points past the function table" % name)
        rva = funcs[idx]
        forwarded = exp_rva <= rva < exp_rva + exp_size
        result["named"].append((name, base + idx, rva, forwarded))
        named_idx.add(idx)
    result["unnamed"] = [base + i for i, rva in enumerate(funcs) if rva != 0 and i not in named_idx]
    return result


# One export row of `dumpbin /exports`:
#   "          1    0 00001000 vkNegotiateLoaderLayerInterfaceVersion = _vkNegotiateLoaderLayerInterfaceVersion@4"
#   "          2      00001010 [NONAME] _foo@4"            (ordinal-only export: no hint column)
#   "          3    1          bar (forwarded to OTHER.baz)"
_ROW = re.compile(r"^\s+(\d+)\s+(?:([0-9A-Fa-f]+)\s+)?(?:([0-9A-Fa-f]{8})\s+)?(\S.*?)\s*$")


def parse_dumpbin_exports(text):
    """Return [(exported_name, linked_symbol_or_None, forwarded)] from `dumpbin /exports` output."""
    rows, in_table = [], False
    for line in text.splitlines():
        if not in_table:
            if re.match(r"^\s*ordinal\s+hint\s+RVA\s+name\s*$", line):
                in_table = True
            continue
        if not line.strip():
            if rows:
                break
            continue
        if line.strip().startswith("Summary"):
            break
        m = _ROW.match(line)
        if not m:
            raise PeError("unrecognised dumpbin export row: %r" % line)
        rest = m.group(4)
        forwarded = "(forwarded to " in rest
        if rest.startswith("[NONAME]"):
            name, sym = "[NONAME]", rest[len("[NONAME]"):].strip() or None
        elif " = " in rest:
            name, sym = rest.split(" = ", 1)
            name, sym = name.strip(), sym.strip()
            ilt = re.match(r"^@ILT\+\d+\((.*)\)$", sym)   # incremental-link thunk
            if ilt:
                sym = ilt.group(1)
        else:
            name, sym = rest.split(" (forwarded to ", 1)[0].strip(), None
        rows.append((name, sym, forwarded))
    if not in_table:
        raise PeError("no export table header ('ordinal hint RVA name') in the dumpbin output")
    return rows


def is_decorated(name):
    return "@" in name or name.startswith("_") or name.startswith("?")


def verify(data, machine, expected, dumpbin_text=None, out=print):
    errors = []
    info = read_pe_exports(data)
    want = MACHINES[machine]
    out("machine: 0x%X (expected 0x%X, %s)" % (info["machine"], want, machine))
    if info["machine"] != want:
        errors.append("wrong machine type 0x%X, expected 0x%X (%s)" % (info["machine"], want, machine))
    if not info["is_dll"]:
        errors.append("IMAGE_FILE_DLL is not set: the file is not a DLL")
    names = [n for n, _, _, _ in info["named"]]
    for n, ordinal, rva, fwd in info["named"]:
        out("export: ordinal %d  rva 0x%08X  %s%s" % (ordinal, rva, n, "  (FORWARDED)" if fwd else ""))
        if fwd:
            errors.append("export %s is forwarded to another DLL" % n)
        if is_decorated(n):
            errors.append("export name %r is decorated; GetProcAddress(%r) would not find it"
                          % (n, re.sub(r"^[_?]|@\d+$", "", n)))
    for o in info["unnamed"]:
        errors.append("ordinal %d is exported without a name" % o)
    if len(set(names)) != len(names):
        errors.append("duplicate export names: %s" % sorted(n for n in set(names) if names.count(n) > 1))
    missing = sorted(set(expected) - set(names))
    extra = sorted(set(names) - set(expected))
    if missing:
        errors.append("missing export(s): %s" % ", ".join(missing))
    if extra:
        errors.append("unexpected export(s): %s" % ", ".join(extra))

    if dumpbin_text is not None:
        rows = parse_dumpbin_exports(dumpbin_text)
        dnames = [n for n, _, _ in rows]
        out("dumpbin exported names: %s" % (", ".join(dnames) or "(none)"))
        if sorted(dnames) != sorted(names):
            errors.append("dumpbin lists %s but the PE export directory has %s" % (sorted(dnames), sorted(names)))
        for n, sym, _ in rows:
            if sym is None:
                continue
            out("dumpbin linked symbol: %s = %s" % (n, sym))
            if machine == "x86" and n in expected and sym.lstrip("_").split("@")[0] == n:
                if not re.match(r"^_" + re.escape(n) + r"@\d+$", sym):
                    errors.append("%s is linked to %r, not the __stdcall symbol _%s@N: wrong calling convention"
                                  % (n, sym, n))
    return errors


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("dll")
    ap.add_argument("--machine", required=True, choices=sorted(MACHINES))
    ap.add_argument("--expect", action="append", required=True, help="exported name; repeat for each")
    ap.add_argument("--dumpbin-exports", help="file with the output of `dumpbin /nologo /exports <dll>`")
    a = ap.parse_args(argv)
    try:
        with open(a.dll, "rb") as f:
            data = f.read()
        text = None
        if a.dumpbin_exports:
            with open(a.dumpbin_exports, "r", encoding="utf-8", errors="replace") as f:
                text = f.read()
        errors = verify(data, a.machine, a.expect, text)
    except (OSError, PeError) as e:
        print("ERROR: %s: %s" % (a.dll, e), file=sys.stderr)
        return 2
    for e in errors:
        print("FAIL: %s: %s" % (a.dll, e), file=sys.stderr)
    if errors:
        return 1
    print("PASS: %s exports exactly %s (%s)" % (a.dll, ", ".join(sorted(a.expect)), a.machine))
    return 0


if __name__ == "__main__":
    sys.exit(main())
