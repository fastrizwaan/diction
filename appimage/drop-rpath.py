#!/usr/bin/env python3
"""Remove the built-in library search paths (DT_RPATH, DT_RUNPATH) from every
64-bit ELF file under a folder. They come before the AppImage's own libraries:
GTK's IBus module, for one, would load the computer's libraries from
/usr/lib/x86_64-linux-gnu where that folder exists (Debian, Ubuntu).

usage: drop-rpath.py FOLDER
"""
import os
import struct
import sys

PT_DYNAMIC, DT_NULL, DT_RPATH, DT_RUNPATH = 2, 0, 15, 29

for folder, _, names in os.walk(sys.argv[1]):
    for name in names:
        path = os.path.join(folder, name)
        if os.path.islink(path):
            continue
        with open(path, "rb") as file:
            data = bytearray(file.read())
        if data[:6] != b"\x7fELF\x02\x01":  # 64-bit, little endian
            continue
        table, = struct.unpack_from("<Q", data, 32)
        count, = struct.unpack_from("<H", data, 56)
        for i in range(count):
            header = struct.unpack_from("<IIQQQQQQ", data, table + i * 56)
            if header[0] != PT_DYNAMIC:
                continue
            start, size = header[2], header[5]
            entries = [struct.unpack_from("<QQ", data, start + j) for j in range(0, size, 16)]
            kept = [e for e in entries if e[0] not in (DT_RPATH, DT_RUNPATH)]
            if len(kept) == len(entries):
                continue
            kept += [(DT_NULL, 0)] * (len(entries) - len(kept))
            for j, entry in enumerate(kept):
                struct.pack_into("<QQ", data, start + j * 16, *entry)
            with open(path, "r+b") as file:
                file.write(data)
            print("Removed the library search path of", path)
