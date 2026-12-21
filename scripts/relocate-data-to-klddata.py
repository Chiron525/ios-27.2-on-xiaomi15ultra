#!/usr/bin/env python3
"""bh-270c: relocate __DATA sections of the GPU objects into __KLDDATA.

The 24A446 prelink layout has only a 1.95 MiB free run for the native kernel's __DATA inside
the collection __DATA root; the GPU driver's static state (Adreno830Start 203 KiB bss,
NativeAdrenoMemory 128 KiB, A830Probe 142 KiB) overflows it. __KLDDATA is allocated
dynamically by the layout, so moving the GPU-only writable data there keeps __DATA small.

Usage: relocate-data-to-klddata.py OBJ [OBJ ...]   (rewrites objects in place)
Also importable: relocate(path).
"""
import struct
import sys
from pathlib import Path

NEW_SEG = b"__KLDDATA"


def relocate(path):
    path = Path(path)
    data = bytearray(path.read_bytes())
    magic, cpu, sub, ftype, ncmds, sizeofcmds, flags, _ = struct.unpack_from("<8I", data, 0)
    if magic != 0xFEEDFACF:
        return 0
    pos = 32
    renamed = 0
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from("<II", data, pos)
        if cmd == 0x19:  # LC_SEGMENT_64
            segname = data[pos + 8:pos + 24].split(b"\x00", 1)[0]
            nsects = struct.unpack_from("<I", data, pos + 64)[0]
            for k in range(nsects):
                so = pos + 72 + k * 80
                sect = data[so:so + 16].split(b"\x00", 1)[0]
                seg = data[so + 16:so + 32].split(b"\x00", 1)[0]
                if seg == b"__DATA" and sect in (b"__data", b"__bss", b"__common"):
                    data[so + 16:so + 32] = NEW_SEG + b"\x00" * (16 - len(NEW_SEG))
                    renamed += 1
        pos += cmdsize
    if renamed:
        path.write_bytes(bytes(data))
    return renamed


if __name__ == "__main__":
    total = 0
    for name in sys.argv[1:]:
        n = relocate(name)
        total += n
        if n:
            print(f"  {name}: moved {n} __DATA section(s) to __KLDDATA")
    print(f"total sections moved: {total}")
