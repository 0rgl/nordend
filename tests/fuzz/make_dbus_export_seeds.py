#!/usr/bin/env python3
"""Generates valid D-Bus method-call seeds for nordend-fuzz-dbus-export.

    python3 -I tests/fuzz/make_dbus_export_seeds.py tests/data/dbus/export
"""
import os
import struct
import sys

METHOD_CALL = 1

FIELD_PATH = 1
FIELD_INTERFACE = 2
FIELD_MEMBER = 3
FIELD_SENDER = 7
FIELD_SIGNATURE = 8


class Buffer:
    def __init__(self, endian="<"):
        self.endian = endian
        self.data = bytearray()

    def align(self, boundary):
        rem = len(self.data) % boundary
        if rem:
            self.data += b"\x00" * (boundary - rem)

    def pack(self, fmt, value, boundary):
        self.align(boundary)
        self.data += struct.pack(self.endian + fmt, value)

    def byte(self, v):
        self.data.append(v & 0xFF)

    def boolean(self, v):
        self.pack("I", 1 if v else 0, 4)

    def uint32(self, v):
        self.pack("I", v, 4)

    def string(self, s):
        raw = s.encode("utf-8")
        self.uint32(len(raw))
        self.data += raw + b"\x00"

    def signature(self, s):
        raw = s.encode("ascii")
        self.byte(len(raw))
        self.data += raw + b"\x00"

    def variant(self, sig, fn):
        self.signature(sig)
        fn(self)

    def array(self, elem_align, fn):
        self.align(4)
        len_pos = len(self.data)
        self.data += b"\x00\x00\x00\x00"
        self.align(elem_align)
        start = len(self.data)
        fn(self)
        length = len(self.data) - start
        struct.pack_into(self.endian + "I", self.data, len_pos, length)


def build_message(serial, path, interface, member, sig="", body=b"", flags=0, endian="<"):
    buf = Buffer(endian)
    buf.byte(ord("l") if endian == "<" else ord("B"))
    buf.byte(METHOD_CALL)
    buf.byte(flags)
    buf.byte(1)
    buf.uint32(len(body))
    buf.uint32(serial)

    fields = [
        (FIELD_PATH, "o", lambda b: b.string(path)),
        (FIELD_MEMBER, "s", lambda b: b.string(member)),
        (FIELD_SENDER, "s", lambda b: b.string(":1.42")),
    ]
    if interface:
        fields.append((FIELD_INTERFACE, "s", lambda b: b.string(interface)))
    if sig:
        fields.append((FIELD_SIGNATURE, "g", lambda b: b.signature(sig)))

    def write_fields(b):
        for code, fsig, fn in fields:
            b.align(8)
            b.byte(code)
            b.variant(fsig, fn)

    buf.array(8, write_fields)
    buf.align(8)
    buf.data += body
    return bytes(buf.data)


def write_filter(b, label, rules):
    b.align(8)
    b.string(label)

    def write_rules(r):
        for kind, pat in rules:
            r.align(8)
            r.uint32(kind)
            r.string(pat)

    b.array(8, write_rules)


def make_open_file_body(endian="<"):
    b = Buffer(endian)
    b.string("/org/freedesktop/portal/desktop/request/1_42/t1")
    b.string("org.example.App")
    b.string("wayland:abc123")
    b.string("Open Photo")

    def write_opts(o):
        o.align(8)
        o.string("multiple")
        o.variant("b", lambda v: v.boolean(True))

        o.align(8)
        o.string("accept_label")
        o.variant("s", lambda v: v.string("_Open"))

        o.align(8)
        o.string("current_folder")
        o.variant("ay", lambda v: v.array(1, lambda a: a.data.extend(b"/tmp\x00")))

        o.align(8)
        o.string("filters")
        o.variant(
            "a(sa(us))",
            lambda v: v.array(
                8,
                lambda a: (
                    write_filter(a, "Images", [(0, "*.jpg"), (1, "image/*")]),
                    write_filter(a, "Text", [(1, "text/plain")]),
                ),
            ),
        )

        o.align(8)
        o.string("current_filter")
        o.variant("(sa(us))", lambda v: write_filter(v, "Text", [(1, "text/plain")]))

    b.array(8, write_opts)
    return bytes(b.data)


def make_save_file_body(endian="<"):
    b = Buffer(endian)
    b.string("/org/freedesktop/portal/desktop/request/1_42/s1")
    b.string("org.example.Editor")
    b.string("")
    b.string("Save Document")

    def write_opts(o):
        o.align(8)
        o.string("current_name")
        o.variant("s", lambda v: v.string("notes.txt"))

        o.align(8)
        o.string("current_file")
        o.variant("ay", lambda v: v.array(1, lambda a: a.data.extend(b"/tmp/notes.txt\x00")))

        o.align(8)
        o.string("choices")

        def write_choices(c):
            c.align(8)
            c.string("enc")
            c.string("Encoding")

            def write_choice_opts(co):
                co.align(8)
                co.string("utf8")
                co.string("UTF-8")
                co.align(8)
                co.string("latin1")
                co.string("Latin-1")

            c.array(8, write_choice_opts)
            c.string("utf8")

        o.variant("a(ssa(ss)s)", lambda v: v.array(8, write_choices))

    b.array(8, write_opts)
    return bytes(b.data)


def make_save_files_body(endian="<"):
    b = Buffer(endian)
    b.string("/org/freedesktop/portal/desktop/request/1_42/sf1")
    b.string("org.example.Export")
    b.string("")
    b.string("Save All")

    def write_opts(o):
        o.align(8)
        o.string("files")
        o.variant(
            "aay",
            lambda v: v.array(
                4,
                lambda a: (
                    a.array(1, lambda raw: raw.data.extend(b"a.jpg\x00")),
                    a.array(1, lambda raw: raw.data.extend(b"/x/b.jpg\x00")),
                ),
            ),
        )

    b.array(8, write_opts)
    return bytes(b.data)


def make_show_items_body(endian="<"):
    b = Buffer(endian)
    b.array(
        4,
        lambda a: (
            a.string("file:///tmp/a%20b.zip"),
            a.string("file://localhost/tmp/c.txt"),
        ),
    )
    b.string("TOKEN-1")
    return bytes(b.data)


def make_seeds():
    seeds = {}

    open_body = make_open_file_body("<")
    seeds["open_file_call.bin"] = build_message(
        1,
        "/org/freedesktop/portal/desktop",
        "org.freedesktop.impl.portal.FileChooser",
        "OpenFile",
        "osssa{sv}",
        open_body,
    )
    seeds["open_file_body_le.bin"] = bytes([0x00]) + open_body
    seeds["open_file_body_be.bin"] = bytes([0x01]) + make_open_file_body(">")

    save_body = make_save_file_body("<")
    seeds["save_file_call.bin"] = build_message(
        2,
        "/org/freedesktop/portal/desktop",
        "org.freedesktop.impl.portal.FileChooser",
        "SaveFile",
        "osssa{sv}",
        save_body,
    )
    seeds["save_file_body_le.bin"] = bytes([0x04]) + save_body

    save_files_body = make_save_files_body("<")
    seeds["save_files_call.bin"] = build_message(
        3,
        "/org/freedesktop/portal/desktop",
        "org.freedesktop.impl.portal.FileChooser",
        "SaveFiles",
        "osssa{sv}",
        save_files_body,
    )
    seeds["save_files_body_le.bin"] = bytes([0x08]) + save_files_body

    show_body = make_show_items_body("<")
    seeds["file_manager_show_items.bin"] = build_message(
        4,
        "/org/freedesktop/FileManager1",
        "org.freedesktop.FileManager1",
        "ShowItems",
        "ass",
        show_body,
    )
    seeds["file_manager_body_le.bin"] = bytes([0x0C]) + show_body

    seeds["request_close.bin"] = build_message(
        5,
        "/org/freedesktop/portal/desktop/request/1_1/t1",
        "org.freedesktop.impl.portal.Request",
        "Close",
    )
    seeds["introspect_portal.bin"] = build_message(
        6,
        "/org/freedesktop/portal/desktop",
        "org.freedesktop.DBus.Introspectable",
        "Introspect",
    )
    seeds["peer_ping.bin"] = build_message(
        7,
        "/",
        "org.freedesktop.DBus.Peer",
        "Ping",
    )
    seeds["peer_machine_id.bin"] = build_message(
        8,
        "/",
        "org.freedesktop.DBus.Peer",
        "GetMachineId",
    )
    return seeds


def main():
    if len(sys.argv) != 2:
        sys.exit(f"usage: {sys.argv[0]} OUTPUT_DIR")
    out_dir = sys.argv[1]
    os.makedirs(out_dir, exist_ok=True)
    for name, payload in sorted(make_seeds().items()):
        with open(os.path.join(out_dir, name), "wb") as f:
            f.write(payload)


if __name__ == "__main__":
    main()
