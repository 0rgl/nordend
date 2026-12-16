#!/usr/bin/env python3
"""Generates small valid D-Bus messages as seed inputs for nordend-fuzz-dbus and unit tests.

    python3 -I tests/fuzz/make_dbus_seeds.py tests/data/dbus
"""
import os
import struct
import sys

METHOD_CALL = 1
METHOD_RETURN = 2
ERROR = 3
SIGNAL = 4

FIELD_PATH = 1
FIELD_INTERFACE = 2
FIELD_MEMBER = 3
FIELD_ERROR_NAME = 4
FIELD_REPLY_SERIAL = 5
FIELD_DESTINATION = 6
FIELD_SENDER = 7
FIELD_SIGNATURE = 8
FIELD_UNIX_FDS = 9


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

    def int16(self, v):
        self.pack("h", v, 2)

    def uint16(self, v):
        self.pack("H", v, 2)

    def int32(self, v):
        self.pack("i", v, 4)

    def uint32(self, v):
        self.pack("I", v, 4)

    def int64(self, v):
        self.pack("q", v, 8)

    def uint64(self, v):
        self.pack("Q", v, 8)

    def float64(self, v):
        self.pack("d", v, 8)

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


def build_message(msg_type, serial, fields, body=b"", flags=0, endian="<"):
    buf = Buffer(endian)
    buf.byte(ord("l") if endian == "<" else ord("B"))
    buf.byte(msg_type)
    buf.byte(flags)
    buf.byte(1)  # protocol version
    buf.uint32(len(body))
    buf.uint32(serial)

    def write_fields(b):
        for code, sig, fn in fields:
            b.align(8)
            b.byte(code)
            b.variant(sig, fn)

    buf.array(8, write_fields)
    buf.align(8)
    buf.data += body
    return bytes(buf.data)


def make_seeds():
    seeds = {}

    # 1. Hello method call (little endian, empty body)
    hello_fields = [
        (FIELD_PATH, "o", lambda b: b.string("/org/freedesktop/DBus")),
        (FIELD_INTERFACE, "s", lambda b: b.string("org.freedesktop.DBus")),
        (FIELD_MEMBER, "s", lambda b: b.string("Hello")),
        (FIELD_DESTINATION, "s", lambda b: b.string("org.freedesktop.DBus")),
    ]
    seeds["hello.bin"] = build_message(METHOD_CALL, 1, hello_fields)

    # 2. Hello method call (big endian)
    seeds["hello_be.bin"] = build_message(METHOD_CALL, 1, hello_fields, endian=">")

    # 3. Method return with a unique bus name string
    body = Buffer()
    body.string(":1.42")
    seeds["reply_string.bin"] = build_message(
        METHOD_RETURN,
        2,
        [
            (FIELD_REPLY_SERIAL, "u", lambda b: b.uint32(1)),
            (FIELD_DESTINATION, "s", lambda b: b.string(":1.42")),
            (FIELD_SENDER, "s", lambda b: b.string("org.freedesktop.DBus")),
            (FIELD_SIGNATURE, "g", lambda b: b.signature("s")),
        ],
        bytes(body.data),
    )

    # 4. Error reply
    body = Buffer()
    body.string("Permission denied")
    seeds["error_reply.bin"] = build_message(
        ERROR,
        3,
        [
            (FIELD_ERROR_NAME, "s", lambda b: b.string("org.freedesktop.DBus.Error.AccessDenied")),
            (FIELD_REPLY_SERIAL, "u", lambda b: b.uint32(1)),
            (FIELD_SIGNATURE, "g", lambda b: b.signature("s")),
        ],
        bytes(body.data),
    )

    # 5. PropertiesChanged signal with sa{sv}as
    body = Buffer()
    body.string("org.freedesktop.UDisks2.Filesystem")

    def write_props(b):
        b.align(8)
        b.string("ReadOnly")
        b.variant("b", lambda v: v.boolean(True))
        b.align(8)
        b.string("Size")
        b.variant("t", lambda v: v.uint64(1048576))
        b.align(8)
        b.string("MountPoints")

        def write_mp(v):
            v.array(4, lambda a: a.array(1, lambda raw: raw.data.extend(b"/mnt/usb\x00")))

        b.variant("aay", write_mp)

    body.array(8, write_props)
    body.array(4, lambda b: None)  # empty invalidated properties list
    seeds["signal_props.bin"] = build_message(
        SIGNAL,
        4,
        [
            (FIELD_PATH, "o", lambda b: b.string("/org/freedesktop/UDisks2/block_devices/sda1")),
            (FIELD_INTERFACE, "s", lambda b: b.string("org.freedesktop.DBus.Properties")),
            (FIELD_MEMBER, "s", lambda b: b.string("PropertiesChanged")),
            (FIELD_SENDER, "s", lambda b: b.string(":1.5")),
            (FIELD_SIGNATURE, "g", lambda b: b.signature("sa{sv}as")),
        ],
        bytes(body.data),
    )

    # 6 & 7. All basic types (except h) in little and big endian
    for suffix, endian in [("", "<"), ("_be", ">")]:
        b = Buffer(endian)
        b.byte(0xAB)
        b.boolean(True)
        b.int16(-1234)
        b.uint16(56789)
        b.int32(-100000)
        b.uint32(3000000000)
        b.int64(-9000000000000)
        b.uint64(18000000000000000000)
        b.float64(3.141592653589793)
        b.string("zażółć gęślą jaźń ☃")
        b.string("/a/b_2/c")
        b.signature("a{sv}(iu)")
        seeds[f"all_basics{suffix}.bin"] = build_message(
            METHOD_CALL,
            5,
            [
                (FIELD_PATH, "o", lambda x: x.string("/")),
                (FIELD_MEMBER, "s", lambda x: x.string("AllBasics")),
                (FIELD_SIGNATURE, "g", lambda x: x.signature("ybnqiuxtdsog")),
            ],
            bytes(b.data),
            endian=endian,
        )

    # 8. Method call with UNIX_FD (LoopSetup shape: ha{sv})
    body = Buffer()
    body.uint32(0)  # fd index 0

    def write_loop_opts(b):
        b.align(8)
        b.string("read-only")
        b.variant("b", lambda v: v.boolean(True))

    body.array(8, write_loop_opts)
    seeds["unix_fd.bin"] = build_message(
        METHOD_CALL,
        6,
        [
            (FIELD_PATH, "o", lambda b: b.string("/org/freedesktop/UDisks2/Manager")),
            (FIELD_INTERFACE, "s", lambda b: b.string("org.freedesktop.UDisks2.Manager")),
            (FIELD_MEMBER, "s", lambda b: b.string("LoopSetup")),
            (FIELD_DESTINATION, "s", lambda b: b.string("org.freedesktop.UDisks2")),
            (FIELD_SIGNATURE, "g", lambda b: b.signature("ha{sv}")),
            (FIELD_UNIX_FDS, "u", lambda b: b.uint32(1)),
        ],
        bytes(body.data),
    )

    # 9. GetManagedObjects shape: a{oa{sa{sv}}}
    body = Buffer()

    def write_managed(b):
        b.align(8)
        b.string("/org/freedesktop/UDisks2/drives/disk0")

        def write_ifaces(b2):
            b2.align(8)
            b2.string("org.freedesktop.UDisks2.Drive")

            def write_drive_props(b3):
                b3.align(8)
                b3.string("Model")
                b3.variant("s", lambda v: v.string("NVMe"))
                b3.align(8)
                b3.string("Removable")
                b3.variant("b", lambda v: v.boolean(False))

            b2.array(8, write_drive_props)

        b.array(8, write_ifaces)

    body.array(8, write_managed)
    seeds["managed_objects.bin"] = build_message(
        METHOD_RETURN,
        7,
        [
            (FIELD_REPLY_SERIAL, "u", lambda b: b.uint32(6)),
            (FIELD_SIGNATURE, "g", lambda b: b.signature("a{oa{sa{sv}}}")),
        ],
        bytes(body.data),
    )

    # 10. Struct arrays (with unpadded trailing element and empty 8-byte aligned array)
    body = Buffer()

    def write_iy_array(b):
        b.align(8)
        b.int32(10)
        b.byte(1)
        b.align(8)
        b.int32(20)
        b.byte(2)

    body.array(8, write_iy_array)
    body.array(8, lambda b: None)  # empty a(ii)
    body.array(4, lambda b: b.array(8, lambda d: None))  # aa{su} with one empty dict
    seeds["structs_and_arrays.bin"] = build_message(
        METHOD_CALL,
        8,
        [
            (FIELD_PATH, "o", lambda b: b.string("/test")),
            (FIELD_MEMBER, "s", lambda b: b.string("Structs")),
            (FIELD_SIGNATURE, "g", lambda b: b.signature("a(iy)a(ii)aa{su}")),
        ],
        bytes(body.data),
    )

    # 11. Nested variants and byte array
    body = Buffer()
    body.variant(
        "v",
        lambda v1: v1.variant(
            "(us)",
            lambda v2: (v2.align(8), v2.uint32(99), v2.string("deep")),
        ),
    )
    body.variant("ay", lambda v: v.array(1, lambda a: a.data.extend(b"\x00\x01\x02\xfe\xff")))
    seeds["nested_variants.bin"] = build_message(
        SIGNAL,
        9,
        [
            (FIELD_PATH, "o", lambda b: b.string("/v")),
            (FIELD_INTERFACE, "s", lambda b: b.string("org.example.Test")),
            (FIELD_MEMBER, "s", lambda b: b.string("Changed")),
            (FIELD_SIGNATURE, "g", lambda b: b.signature("vv")),
        ],
        bytes(body.data),
    )

    # 12. Unknown header field (code 99) and unknown flag bit (0x80)
    seeds["unknown_header_field.bin"] = build_message(
        METHOD_CALL,
        10,
        [
            (FIELD_PATH, "o", lambda b: b.string("/")),
            (FIELD_MEMBER, "s", lambda b: b.string("Ping")),
            (99, "u", lambda b: b.uint32(0x12345678)),
        ],
        flags=0x81,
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
