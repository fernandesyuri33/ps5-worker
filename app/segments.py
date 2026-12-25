#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Yuri Fernandes
"""segments.py FILE...: prints the segments of an app's program and fails when
one is laid out in a way the console may refuse: file offset and address that
differ within a 16 KiB page (seen: the console only says that it cannot start
the application), or more bytes in the file than in memory."""
import struct
import sys

LOADED = (1, 0x61000010)  # PT_LOAD and the console's read-only-after-start one
bad = 0
for path in sys.argv[1:]:
    data = open(path, "rb").read()
    elf = 0
    if data[:4] != b"\x7fELF":  # a signed container: the ELF comes after its table
        elf = 0x20 + 0x20 * struct.unpack_from("<H", data, 0x18)[0]
    if data[elf:elf + 4] != b"\x7fELF":
        sys.exit(path + ": no ELF inside")
    count = struct.unpack_from("<H", data, elf + 0x38)[0]
    table = elf + struct.unpack_from("<Q", data, elf + 0x20)[0]
    for i in range(count):
        kind, flags, offset, address, _, in_file, in_memory, align = \
            struct.unpack_from("<IIQQQQQQ", data, table + i * 56)
        wrong = ""
        if kind in LOADED + (2,) and in_file > in_memory:
            wrong += "  <-- more in the file than in memory"
        if kind in LOADED and (offset - address) % 0x4000:
            wrong += "  <-- offset and address do not match"
        bad += bool(wrong)
        print(f"{kind:#12x} flags {flags} offset {offset:#x} address {address:#x} "
              f"file {in_file:#x} memory {in_memory:#x} align {align:#x}{wrong}")
sys.exit(1 if bad else 0)
