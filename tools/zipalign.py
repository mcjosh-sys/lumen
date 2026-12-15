#!/usr/bin/env python3
"""Minimal zipalign: 4-byte align data of STORED entries (e.g. resources.arsc)."""
import struct
import sys
import zipfile

ALIGN = 4


def main(src, dst):
    zin = zipfile.ZipFile(src, "r")
    zout = zipfile.ZipFile(dst, "w", zipfile.ZIP_DEFLATED)
    running = 0
    for info in zin.infolist():
        data = zin.read(info.filename)
        out = zipfile.ZipInfo(info.filename, info.date_time)
        out.compress_type = info.compress_type
        out.external_attr = info.external_attr
        out.create_system = info.create_system
        extra = b""
        if info.compress_type == zipfile.ZIP_STORED:
            header_end = running + 30 + len(info.filename.encode("utf-8")) + len(extra)
            r = header_end % ALIGN
            if r:
                pad = (ALIGN - r) + ALIGN  # ensure room for 4-byte extra header
                extra = struct.pack("<HH", 0xD935, pad - 4) + b"\x00" * (pad - 4)
            out.extra = extra
        zout.writestr(out, data)
        running = (out.header_offset + 30 + len(out.filename.encode("utf-8"))
                   + len(out.extra) + out.compress_size)
    zout.close()
    zin.close()
    print("aligned", src, "->", dst)


if __name__ == "__main__":
    main(sys.argv[1], sys.argv[2])
