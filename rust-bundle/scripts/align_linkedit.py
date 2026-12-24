#!/usr/bin/env python3
"""Keep Mach-O LC_SYMTAB string pool 8-byte aligned.

Xcode 27's ld-prime rejects dylibs whose LC_SYMTAB.stroff is not 8-byte aligned
with: "ld: mis-aligned LINKEDIT string pool, fileOffset=0x...".  Rust's linker
output for some iOS slices violates that requirement.

Usage:
    align_linkedit.py fix <thin-macho-dylib>
    align_linkedit.py check <file-or-directory> [...]
"""

import os
import struct
import sys

MH_MAGIC_64 = 0xFEEDFACF
FAT_MAGIC = 0xCAFEBABE
LC_SYMTAB = 0x2
LC_SEGMENT_64 = 0x19
LC_CODE_SIGNATURE = 0x1D
PAGE_SIZE = 0x4000

CPU_NAMES = {
    0x0100000C: "arm64",
    0x01000007: "x86_64",
}


def parse_thin(data, base=0):
    magic = struct.unpack_from("<I", data, base)[0]
    if magic != MH_MAGIC_64:
        raise ValueError(f"not a 64-bit Mach-O (magic=0x{magic:08x})")
    ncmds = struct.unpack_from("<I", data, base + 16)[0]
    off = base + 32
    info = {
        "symtab": None,   # (load_cmd_off, symoff, nsyms, stroff, strsize)
        "codesig": None,  # (load_cmd_off, dataoff, datasize)
        "linkedit": None, # (load_cmd_off, fileoff, filesize, vmsize)
    }
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from("<II", data, off)
        if cmd == LC_SYMTAB:
            symoff, nsyms, stroff, strsize = struct.unpack_from("<IIII", data, off + 8)
            info["symtab"] = (off, symoff, nsyms, stroff, strsize)
        elif cmd == LC_CODE_SIGNATURE:
            dataoff, datasize = struct.unpack_from("<II", data, off + 8)
            info["codesig"] = (off, dataoff, datasize)
        elif cmd == LC_SEGMENT_64:
            segname = bytes(data[off + 8:off + 24]).rstrip(b"\0")
            if segname == b"__LINKEDIT":
                vmsize, fileoff, filesize = struct.unpack_from("<QQQ", data, off + 32)
                info["linkedit"] = (off, fileoff, filesize, vmsize)
        off += cmdsize
    if info["symtab"] is None:
        raise ValueError("LC_SYMTAB not found")
    return info


def fix_thin(path):
    data = bytearray(open(path, "rb").read())
    info = parse_thin(data)
    symtab_off, symoff, nsyms, stroff, strsize = info["symtab"]
    if stroff % 8 == 0:
        print(f"  [ok] {path}: stroff=0x{stroff:x} already 8-byte aligned")
        return False

    shift = 8 - (stroff % 8)
    codesig = info["codesig"]
    linkedit = info["linkedit"]
    gap = None
    if codesig is not None:
        gap = codesig[1] - (stroff + strsize)

    if gap is not None and gap >= shift:
        # Move the string table forward into the existing padding before the
        # code signature; the file size and code-signature offset stay the same.
        new_str = bytes(data[stroff:stroff + strsize])
        data[stroff:stroff + shift] = b"\x00" * shift
        data[stroff + shift:stroff + shift + strsize] = new_str
        struct.pack_into("<I", data, symtab_off + 16, stroff + shift)
    else:
        # No usable padding: grow the file by inserting padding before the
        # string table and adjust every affected offset.
        data[stroff:stroff] = b"\x00" * shift
        struct.pack_into("<I", data, symtab_off + 16, stroff + shift)
        if codesig is not None:
            struct.pack_into("<I", data, codesig[0] + 8, codesig[1] + shift)
        if linkedit is not None:
            ld_off, _, ld_filesize, ld_vmsize = linkedit
            new_filesize = ld_filesize + shift
            struct.pack_into("<Q", data, ld_off + 48, new_filesize)
            if new_filesize > ld_vmsize:
                new_vmsize = ((new_filesize + PAGE_SIZE - 1) // PAGE_SIZE) * PAGE_SIZE
                struct.pack_into("<Q", data, ld_off + 32, new_vmsize)

    with open(path, "wb") as f:
        f.write(data)
    print(f"  [fixed] {path}: stroff 0x{stroff:x} -> 0x{stroff + shift:x} (+{shift} bytes)")
    return True


def iter_macho_files(path):
    if os.path.isdir(path):
        for root, _, files in os.walk(path):
            for name in files:
                full = os.path.join(root, name)
                if os.path.islink(full):
                    continue
                try:
                    with open(full, "rb") as f:
                        head = f.read(4)
                except OSError:
                    continue
                if len(head) < 4:
                    continue
                magic_le = struct.unpack_from("<I", head, 0)[0]
                magic_be = struct.unpack_from(">I", head, 0)[0]
                if magic_le == MH_MAGIC_64 or magic_be == FAT_MAGIC:
                    yield full
    else:
        yield path


def check_file(path):
    data = open(path, "rb").read()
    if len(data) < 8:
        raise ValueError("file too small")
    magic_be = struct.unpack_from(">I", data, 0)[0]
    ok = True
    slices = []
    if magic_be == FAT_MAGIC:
        nfat = struct.unpack_from(">I", data, 4)[0]
        for i in range(nfat):
            cputype, cpusubtype, offset, size, align = struct.unpack_from(">IIIII", data, 8 + i * 20)
            arch = CPU_NAMES.get(cputype, f"0x{cputype:x}")
            info = parse_thin(data, offset)
            stroff = info["symtab"][3]
            slices.append((arch, stroff))
    else:
        info = parse_thin(data)
        stroff = info["symtab"][3]
        slices.append(("thin", stroff))

    for arch, stroff in slices:
        status = "ok" if stroff % 8 == 0 else "MISALIGNED"
        print(f"  [{status}] {path} ({arch}): stroff=0x{stroff:x}")
        if stroff % 8 != 0:
            ok = False
    return ok


def main():
    if len(sys.argv) < 3:
        print(__doc__, file=sys.stderr)
        return 2
    mode = sys.argv[1]
    targets = sys.argv[2:]
    if mode == "fix":
        if len(targets) != 1:
            print("fix takes exactly one thin Mach-O file", file=sys.stderr)
            return 2
        fix_thin(targets[0])
        return 0
    if mode == "check":
        ok = True
        for target in targets:
            for path in iter_macho_files(target):
                try:
                    if not check_file(path):
                        ok = False
                except Exception as exc:
                    print(f"  [ERROR] {path}: {exc}", file=sys.stderr)
                    ok = False
        return 0 if ok else 1
    print(f"unknown mode: {mode}", file=sys.stderr)
    return 2


if __name__ == "__main__":
    sys.exit(main())
