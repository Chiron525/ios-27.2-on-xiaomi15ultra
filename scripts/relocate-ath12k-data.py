#!/usr/bin/env python3
"""Move __DATA,{__data,__bss,__common,__const} of the Ath12kWifi objects into __KLDDATA.

The 24A446 prelink layout only has a fixed free run for the native kernel's __DATA; the Wi-Fi
module's ~28 KiB of writable/const data pushed __DATA over it ("Native __DATA overlaps a retained
segment"). __KLDDATA is allocated dynamically by the layout, and the Wi-Fi code only runs late
(A830Probe tick 8), so its data can live there like the GPU driver archive objects.

Usage: relocate-ath12k-data.py OBJ [OBJ ...]   (rewrites objects in place)
"""
import struct
import sys
from pathlib import Path

NEW_SEG = b"__KLDDATA"
MOVE = (b"__data", b"__bss", b"__common", b"__const")


def relocate(path):
    path = Path(path)
    data = bytearray(path.read_bytes())
    magic = struct.unpack_from("<I", data, 0)[0]
    if magic != 0xFEEDFACF:
        return 0
    ncmds = struct.unpack_from("<I", data, 16)[0]
    pos = 32
    renamed = 0
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from("<II", data, pos)
        if cmd == 0x19:
            nsects = struct.unpack_from("<I", data, pos + 64)[0]
            for k in range(nsects):
                so = pos + 72 + k * 80
                sect = data[so:so + 16].split(b"\x00", 1)[0]
                seg = data[so + 16:so + 32].split(b"\x00", 1)[0]
                if seg == b"__DATA" and sect in MOVE:
                    data[so + 16:so + 32] = NEW_SEG + b"\x00" * (16 - len(NEW_SEG))
                    renamed += 1
        pos += cmdsize
    if renamed:
        path.write_bytes(bytes(data))
    return renamed


if __name__ == "__main__":
    total = 0
    for name in sys.argv[1:]:
        total += relocate(name)
    print(f"relocate-ath12k-data: moved {total} __DATA section(s) to __KLDDATA in {len(sys.argv) - 1} objects")
