#!/usr/bin/env python3
"""Generates valid D-Bus client reply/signal seeds for nordend-fuzz-dbus-clients.

    python3 -I tests/fuzz/make_dbus_client_seeds.py tests/data/dbus/clients
"""
import os
import struct
import sys

METHOD_RETURN = 2
SIGNAL = 4

FIELD_PATH = 1
FIELD_INTERFACE = 2
FIELD_MEMBER = 3
FIELD_REPLY_SERIAL = 5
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


def build_message(msg_type, serial, fields, body=b"", endian="<"):
    buf = Buffer(endian)
    buf.byte(ord("l") if endian == "<" else ord("B"))
    buf.byte(msg_type)
    buf.byte(0)
    buf.byte(1)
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


def make_udisks_body(endian="<"):
    b = Buffer(endian)

    def write_objects(o):
        # Block + Filesystem + Loop
        o.align(8)
        o.string("/org/freedesktop/UDisks2/block_devices/loop0")

        def write_ifaces(i):
            i.align(8)
            i.string("org.freedesktop.UDisks2.Block")

            def block_props(p):
                p.align(8)
                p.string("Device")
                p.variant("ay", lambda v: v.array(1, lambda a: a.data.extend(b"/dev/loop0\x00")))
                p.align(8)
                p.string("Size")
                p.variant("t", lambda v: v.uint64(700000000))
                p.align(8)
                p.string("IdUsage")
                p.variant("s", lambda v: v.string("filesystem"))
                p.align(8)
                p.string("IdLabel")
                p.variant("s", lambda v: v.string("LIVE_ISO"))
                p.align(8)
                p.string("Drive")
                p.variant("o", lambda v: v.string("/"))
                p.align(8)
                p.string("ReadOnly")
                p.variant("b", lambda v: v.boolean(True))

            i.array(8, block_props)

            i.align(8)
            i.string("org.freedesktop.UDisks2.Filesystem")

            def fs_props(p):
                p.align(8)
                p.string("MountPoints")
                p.variant(
                    "aay",
                    lambda v: v.array(
                        4,
                        lambda a: a.array(1, lambda raw: raw.data.extend(b"/run/media/u/ISO\x00")),
                    ),
                )

            i.array(8, fs_props)

            i.align(8)
            i.string("org.freedesktop.UDisks2.Loop")

            def loop_props(p):
                p.align(8)
                p.string("BackingFile")
                p.variant("ay", lambda v: v.array(1, lambda a: a.data.extend(b"/tmp/disk.iso\x00")))

            i.array(8, loop_props)

        o.array(8, write_ifaces)

        # Drive
        o.align(8)
        o.string("/org/freedesktop/UDisks2/drives/usb0")

        def drive_ifaces(i):
            i.align(8)
            i.string("org.freedesktop.UDisks2.Drive")

            def drive_props(p):
                p.align(8)
                p.string("Removable")
                p.variant("b", lambda v: v.boolean(True))
                p.align(8)
                p.string("CanPowerOff")
                p.variant("b", lambda v: v.boolean(True))
                p.align(8)
                p.string("ConnectionBus")
                p.variant("s", lambda v: v.string("usb"))

            i.array(8, drive_props)

        o.array(8, drive_ifaces)

    b.array(8, write_objects)
    return bytes(b.data)


def make_portal_read_all_body(endian="<"):
    b = Buffer(endian)

    def write_ns(n):
        n.align(8)
        n.string("org.freedesktop.appearance")

        def write_vals(p):
            p.align(8)
            p.string("color-scheme")
            p.variant("u", lambda v: v.uint32(1))
            p.align(8)
            p.string("accent-color")
            p.variant(
                "(ddd)",
                lambda v: (v.align(8), v.float64(0.2), v.float64(0.4), v.float64(0.8)),
            )

        n.array(8, write_vals)

    b.array(8, write_ns)
    return bytes(b.data)


def make_setting_changed_body(key, sig, writer_fn, endian="<"):
    b = Buffer(endian)
    b.string("org.freedesktop.appearance")
    b.string(key)
    b.variant(sig, writer_fn)
    return bytes(b.data)


def make_systemd_units_body(endian="<"):
    b = Buffer(endian)

    def write_units(u):
        for name, path in [
            ("mnt-nas.mount", "/org/freedesktop/systemd1/unit/mnt_2dnas_2emount"),
            ("mnt-nas.automount", "/org/freedesktop/systemd1/unit/mnt_2dnas_2eautomount"),
            ("mnt-backup.mount", "/org/freedesktop/systemd1/unit/mnt_2dbackup_2emount"),
        ]:
            u.align(8)
            u.string(name)
            u.string("Network mount")
            u.string("loaded")
            u.string("active")
            u.string("mounted")
            u.string("")
            u.string(path)
            u.uint32(0)
            u.string("")
            u.string("/")

    b.array(8, write_units)
    return bytes(b.data)


def make_systemd_mount_props_body(endian="<"):
    b = Buffer(endian)

    def write_props(p):
        p.align(8)
        p.string("Where")
        p.variant("s", lambda v: v.string("/mnt/nas"))
        p.align(8)
        p.string("What")
        p.variant("s", lambda v: v.string("//nas/photos"))
        p.align(8)
        p.string("Type")
        p.variant("s", lambda v: v.string("cifs"))
        p.align(8)
        p.string("Options")
        p.variant("s", lambda v: v.string("ro,nofail"))

    b.array(8, write_props)
    return bytes(b.data)


def make_systemd_fragment_path_body(endian="<"):
    b = Buffer(endian)
    b.variant("s", lambda v: v.string("/etc/systemd/system/mnt-nas.mount"))
    return bytes(b.data)


def make_seeds():
    seeds = {}

    udisks_body = make_udisks_body("<")
    seeds["udisks_managed_objects.bin"] = build_message(
        METHOD_RETURN,
        1,
        [
            (FIELD_REPLY_SERIAL, "u", lambda b: b.uint32(1)),
            (FIELD_SIGNATURE, "g", lambda b: b.signature("a{oa{sa{sv}}}")),
        ],
        udisks_body,
    )
    # Selector byte: (0 << 2) | 0 -> udisks little-endian body
    seeds["udisks_body_le.bin"] = bytes([0x00]) + udisks_body
    # Selector byte: (0 << 2) | 1 -> udisks big-endian body
    seeds["udisks_body_be.bin"] = bytes([0x01]) + make_udisks_body(">")

    read_all_body = make_portal_read_all_body("<")
    seeds["portal_read_all.bin"] = build_message(
        METHOD_RETURN,
        2,
        [
            (FIELD_REPLY_SERIAL, "u", lambda b: b.uint32(2)),
            (FIELD_SIGNATURE, "g", lambda b: b.signature("a{sa{sv}}")),
        ],
        read_all_body,
    )
    # Selector byte: (1 << 2) | 0 -> portal ReadAll little-endian body
    seeds["portal_read_all_body_le.bin"] = bytes([0x04]) + read_all_body

    scheme_body = make_setting_changed_body("color-scheme", "u", lambda v: v.uint32(1))
    seeds["portal_setting_scheme.bin"] = build_message(
        SIGNAL,
        3,
        [
            (FIELD_PATH, "o", lambda b: b.string("/org/freedesktop/portal/desktop")),
            (FIELD_INTERFACE, "s", lambda b: b.string("org.freedesktop.portal.Settings")),
            (FIELD_MEMBER, "s", lambda b: b.string("SettingChanged")),
            (FIELD_SIGNATURE, "g", lambda b: b.signature("ssv")),
        ],
        scheme_body,
    )
    # Selector byte: (2 << 2) | 0 -> portal SettingChanged little-endian body
    seeds["portal_setting_accent_body_le.bin"] = bytes([0x08]) + make_setting_changed_body(
        "accent-color",
        "(ddd)",
        lambda v: (v.align(8), v.float64(0.1), v.float64(0.5), v.float64(0.9)),
    )
    seeds["portal_setting_wrong_type_body_le.bin"] = bytes([0x08]) + make_setting_changed_body(
        "color-scheme", "s", lambda v: v.string("dark")
    )

    systemd_units_body = make_systemd_units_body("<")
    seeds["systemd_units.bin"] = build_message(
        METHOD_RETURN,
        4,
        [
            (FIELD_REPLY_SERIAL, "u", lambda b: b.uint32(4)),
            (FIELD_SIGNATURE, "g", lambda b: b.signature("a(ssssssouso)")),
        ],
        systemd_units_body,
    )
    # Selector byte: (3 << 2) | 0 -> systemd ListUnitsByPatterns little-endian body
    seeds["systemd_units_body_le.bin"] = bytes([0x0C]) + systemd_units_body
    # Selector byte: (3 << 2) | 1 -> systemd ListUnitsByPatterns big-endian body
    seeds["systemd_units_body_be.bin"] = bytes([0x0D]) + make_systemd_units_body(">")

    systemd_props_body = make_systemd_mount_props_body("<")
    seeds["systemd_mount_props.bin"] = build_message(
        METHOD_RETURN,
        5,
        [
            (FIELD_REPLY_SERIAL, "u", lambda b: b.uint32(5)),
            (FIELD_SIGNATURE, "g", lambda b: b.signature("a{sv}")),
        ],
        systemd_props_body,
    )
    # Selector byte: (4 << 2) | 0 -> systemd Mount GetAll little-endian body
    seeds["systemd_mount_props_body_le.bin"] = bytes([0x10]) + systemd_props_body

    systemd_frag_body = make_systemd_fragment_path_body("<")
    seeds["systemd_fragment_path.bin"] = build_message(
        METHOD_RETURN,
        6,
        [
            (FIELD_REPLY_SERIAL, "u", lambda b: b.uint32(6)),
            (FIELD_SIGNATURE, "g", lambda b: b.signature("v")),
        ],
        systemd_frag_body,
    )
    # Selector byte: (5 << 2) | 0 -> systemd FragmentPath little-endian body
    seeds["systemd_fragment_path_body_le.bin"] = bytes([0x14]) + systemd_frag_body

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
