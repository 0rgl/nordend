#!/usr/bin/env python3
"""Writes small .kra, .krz and .ora seeds for nordend-fuzz-layered into the folder given:
each seed is prefixed with one selector byte choosing the target size (0, 64, 256, 1024).

    python3 -I tests/fuzz/make_layered_seeds.py build-fuzz/fuzz/seeds-layered
"""
import io
import os
import struct
import sys
import zipfile
import zlib


def png_chunk(kind, payload):
    body = kind + payload
    return struct.pack(">I", len(payload)) + body + struct.pack(">I", zlib.crc32(body) & 0xFFFFFFFF)


def make_png(width, height, rgba, depth=8):
    sig = b"\x89PNG\r\n\x1a\n"
    ihdr = struct.pack(">IIBBBBB", width, height, depth, 6, 0, 0, 0)
    rows = bytearray()
    for _ in range(height):
        rows.append(0)
        for _ in range(width):
            if depth == 16:
                rows += struct.pack(">4H", *(c * 257 for c in rgba))
            else:
                rows += bytes(rgba)
    idat = zlib.compress(bytes(rows), 1)
    return sig + png_chunk(b"IHDR", ihdr) + png_chunk(b"IDAT", idat) + png_chunk(b"IEND", b"")


def make_zip(entries):
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w") as zf:
        for name, data, compress in entries:
            mode = zipfile.ZIP_DEFLATED if compress else zipfile.ZIP_STORED
            zf.writestr(name, data, compress_type=mode)
    return buf.getvalue()


def main():
    out = sys.argv[1]
    os.makedirs(out, exist_ok=True)
    small = make_png(16, 12, (220, 30, 30, 255))
    full = make_png(48, 36, (30, 60, 220, 255))
    full16 = make_png(16, 12, (180, 90, 40, 200), depth=16)

    seeds = {
        "ora-both-thumb": bytes([1]) + make_zip([
            ("mimetype", b"image/openraster", False),
            ("Thumbnails/thumbnail.png", small, True),
            ("mergedimage.png", full, True),
        ]),
        "ora-both-ql": bytes([3]) + make_zip([
            ("mimetype", b"image/openraster", False),
            ("Thumbnails/thumbnail.png", small, True),
            ("mergedimage.png", full, True),
        ]),
        "ora-16bit": bytes([0]) + make_zip([
            ("mimetype", b"image/openraster", False),
            ("mergedimage.png", full16, True),
        ]),
        "kra-both": bytes([2]) + make_zip([
            ("mimetype", b"application/x-krita", False),
            ("preview.png", small, True),
            ("mergedimage.png", full, True),
        ]),
        "krz-small-only": bytes([3]) + make_zip([
            ("mimetype", b"application/x-krita-archive", False),
            ("preview.png", small, True),
        ]),
        "kra-none": bytes([1]) + make_zip([
            ("mimetype", b"application/x-krita", False),
            ("maindoc.xml", b"<DOC/>", True),
        ]),
        "kra-not-png": bytes([3]) + make_zip([
            ("mimetype", b"application/x-krita", False),
            ("mergedimage.png", b"not a png", False),
        ]),
    }
    for name, data in seeds.items():
        with open(os.path.join(out, name + ".bin"), "wb") as f:
            f.write(data)
    print("%d seeds in %s" % (len(seeds), out))


if __name__ == "__main__":
    main()
