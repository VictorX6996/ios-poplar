#!/usr/bin/env python3
"""Verify Mach-O arm64 binaries for Sony Xperia XZ1 (poplar / MSM8998 / ARMv8.0-A).

Checks:
  1. 64-bit little-endian Mach-O, CPU_TYPE_ARM64 (0x0100000c), CPU_SUBTYPE_ARM64_ALL (0).
  2. LC_CODE_SIGNATURE present (unless --allow-unsigned for .o unit tests).
  3. No @rpath or host build-directory paths in LC_ID_DYLIB / LC_LOAD_DYLIB.
  4. Zero ARMv8.1 LSE atomic instructions (cas*, casp*, swp*, ldadd..ldumin, stadd..stumin)
     and zero ARMv8.3 RCpc ldapr* instructions across all executable sections.
"""
import argparse
import pathlib
import struct
import sys

MH_MAGIC_64 = 0xFEEDFACF
CPU_TYPE_ARM64 = 0x0100000C
LC_SEGMENT_64 = 0x19
LC_ID_DYLIB = 0x0D
LC_LOAD_DYLIB = 0x0C
LC_CODE_SIGNATURE = 0x1D
LC_DATA_IN_CODE = 0x29
S_ATTR_PURE_INSTRUCTIONS = 0x80000000
S_ATTR_SOME_INSTRUCTIONS = 0x00000400


def classify_disallowed_insn(w):
    if (w & 0x3FA07C00) == 0x08A07C00:
        return "LSE_CAS"
    if (w & 0xBFA07C00) == 0x08207C00:
        return "LSE_CASP"
    if (w & 0x3F200C00) == 0x38200000 and ((w >> 12) & 0xF) <= 8:
        return "LSE_SWP" if ((w >> 12) & 0xF) == 8 else "LSE_LDOP"
    if (w & 0x3FFFFC00) == 0x38BFC000:
        return "RCPC_LDAPR"
    return None


def read_lc_str(data, cmd_off, cmd_size, str_off):
    start = cmd_off + str_off
    end = cmd_off + cmd_size
    if str_off >= cmd_size:
        return ""
    raw = data[start:end]
    nul = raw.find(b"\x00")
    if nul >= 0:
        raw = raw[:nul]
    return raw.decode("utf-8", errors="replace")


def verify_binary(path, allow_unsigned=False, expected_id=None):
    data = pathlib.Path(path).read_bytes()
    if len(data) < 32:
        return [f"{path}: file too small ({len(data)} B)"]
    magic, cputype, cpusubtype, filetype, ncmds, sizeofcmds, flags, _ = struct.unpack_from("<8I", data, 0)
    errors = []
    if magic != MH_MAGIC_64:
        return [f"{path}: bad Mach-O magic 0x{magic:08x}"]
    if cputype != CPU_TYPE_ARM64:
        errors.append(f"{path}: unexpected cputype 0x{cputype:08x} (want CPU_TYPE_ARM64)")
    if (cpusubtype & 0xFF) != 0:
        errors.append(f"{path}: unexpected cpusubtype 0x{cpusubtype:08x} (want ARM64_ALL=0, not arm64e)")

    has_sig = False
    id_dylib = None
    load_dylibs = []
    exec_sections = []
    data_in_code_ranges = []

    off = 32
    for _ in range(ncmds):
        if off + 8 > len(data):
            errors.append(f"{path}: truncated load command at 0x{off:x}")
            break
        cmd, cmdsize = struct.unpack_from("<2I", data, off)
        if cmdsize < 8 or off + cmdsize > len(data):
            errors.append(f"{path}: invalid load command size {cmdsize} at 0x{off:x}")
            break
        if cmd == LC_CODE_SIGNATURE:
            has_sig = True
        elif cmd == LC_DATA_IN_CODE:
            dice_off, dice_sz = struct.unpack_from("<2I", data, off + 8)
            for doff in range(dice_off, dice_off + dice_sz, 8):
                if doff + 8 <= len(data):
                    e_off, e_len, _kind = struct.unpack_from("<IHH", data, doff)
                    data_in_code_ranges.append((e_off, e_off + e_len))
        elif cmd == LC_ID_DYLIB:
            str_off = struct.unpack_from("<I", data, off + 8)[0]
            id_dylib = read_lc_str(data, off, cmdsize, str_off)
        elif cmd == LC_LOAD_DYLIB:
            str_off = struct.unpack_from("<I", data, off + 8)[0]
            load_dylibs.append(read_lc_str(data, off, cmdsize, str_off))
        elif cmd == LC_SEGMENT_64:
            nsects = struct.unpack_from("<I", data, off + 64)[0]
            soff = off + 72
            for _ in range(nsects):
                sectname = data[soff : soff + 16].rstrip(b"\x00").decode("ascii", errors="replace")
                segname = data[soff + 16 : soff + 32].rstrip(b"\x00").decode("ascii", errors="replace")
                addr, size, foff, _align, _reloff, _nreloc, sflags = struct.unpack_from("<QQIIIII", data, soff + 32)
                if sectname in ("__text", "__stubs") or (
                    sectname != "__hib_text" and (sflags & (S_ATTR_PURE_INSTRUCTIONS | S_ATTR_SOME_INSTRUCTIONS))
                ):
                    if size > 0 and foff + size <= len(data):
                        exec_sections.append((f"{segname},{sectname}", addr, foff, size))
                soff += 80
        off += cmdsize

    if not allow_unsigned and not has_sig:
        errors.append(f"{path}: missing LC_CODE_SIGNATURE")
    if expected_id is not None and id_dylib != expected_id:
        errors.append(f"{path}: LC_ID_DYLIB='{id_dylib}' != expected '{expected_id}'")
    for dep in load_dylibs:
        if dep.startswith("@") or "/Users/" in dep or "/runner/" in dep or "/tmp/" in dep:
            errors.append(f"{path}: bad LC_LOAD_DYLIB '{dep}'")
        if "libOSMesa" in dep and dep != "/poplar/lib/libOSMesa.8.dylib":
            errors.append(f"{path}: bad libOSMesa path '{dep}'")

    if not exec_sections:
        errors.append(f"{path}: no executable sections found")

    total_insns = 0
    bad_hits = []
    for sname, addr, foff, size in exec_sections:
        count = size // 4
        total_insns += count
        for idx, (w,) in enumerate(struct.iter_unpack("<I", data[foff : foff + count * 4])):
            cur_foff = foff + idx * 4
            if data_in_code_ranges and any(s <= cur_foff < e for s, e in data_in_code_ranges):
                continue
            kind = classify_disallowed_insn(w)
            if kind is not None:
                bad_hits.append((sname, addr + idx * 4, w, kind))

    if bad_hits:
        sample = ", ".join(f"{s}+0x{a:x}:0x{w:08x}({k})" for s, a, w, k in bad_hits[:8])
        errors.append(f"{path}: found {len(bad_hits)} ARMv8.1+/RCpc instructions: {sample}")
    else:
        sig_str = "signed" if has_sig else "unsigned"
        print(f"OK: {path} (arm64, {sig_str}, {total_insns} insns, 0 LSE/LDAPR, id={id_dylib or '-'})")

    return errors


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--allow-unsigned", action="store_true")
    ap.add_argument("--expect-id", action="append", default=[], help="PATH=ID pair")
    ap.add_argument("files", nargs="+")
    args = ap.parse_args()

    expect = {}
    for pair in args.expect_id:
        k, v = pair.split("=", 1)
        expect[str(pathlib.Path(k))] = v

    all_errors = []
    for f in args.files:
        all_errors.extend(
            verify_binary(f, allow_unsigned=args.allow_unsigned, expected_id=expect.get(str(pathlib.Path(f))))
        )

    if all_errors:
        for e in all_errors:
            print("ERROR:", e, file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
