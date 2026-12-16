#!/usr/bin/env python3
"""Independently validate the emitted CPIO newc archive and required files."""
from __future__ import annotations

import pathlib
import sys

HEADER = 110
MAX_ENTRIES = 64


def fail(message: str) -> None:
    raise SystemExit(f"initramfs-check: FAIL: {message}")


def hex8(data: bytes, offset: int) -> int:
    field = data[offset : offset + 8]
    if len(field) != 8:
        fail("truncated hexadecimal field")
    try:
        return int(field, 16)
    except ValueError:
        fail("invalid hexadecimal field")


def main() -> None:
    if len(sys.argv) != 2:
        fail("usage: check_initramfs.py archive.cpio")
    blob = pathlib.Path(sys.argv[1]).read_bytes()
    if len(blob) > 4 * 1024 * 1024:
        fail("archive exceeds 4 MiB kernel limit")
    offset = 0
    names: set[str] = set()
    files: dict[str, bytes] = {}
    entries = 0
    trailer = False

    while offset < len(blob):
        if len(blob) - offset < HEADER or blob[offset : offset + 6] != b"070701":
            fail(f"bad or truncated header at offset {offset}")
        fields = [hex8(blob, offset + 6 + i * 8) for i in range(13)]
        mode, size, namesize = fields[1], fields[6], fields[11]
        if fields[4] == 0 or fields[12] or not 2 <= namesize <= 256:
            fail("invalid newc field")
        name_start = offset + HEADER
        name_end = name_start + namesize
        data_start = (name_end + 3) & ~3
        data_end = data_start + size
        next_offset = (data_end + 3) & ~3
        if name_end > len(blob) or data_end > len(blob) or next_offset > len(blob):
            fail("entry extends beyond archive")
        raw_name = blob[name_start:name_end]
        if raw_name[-1:] != b"\0" or b"\0" in raw_name[:-1]:
            fail("invalid NUL-terminated filename")
        try:
            name = raw_name[:-1].decode("utf-8")
        except UnicodeDecodeError:
            fail("filename is not UTF-8")
        if name == "TRAILER!!!":
            if size:
                fail("trailer has a payload")
            if len(blob) - next_offset > 3 or any(blob[next_offset:]):
                fail("unexpected data after trailer")
            trailer = True
            offset = next_offset
            break
        raw_name = raw_name[:-1]
        if (not name or name.startswith("/") or len(raw_name) > 255 or
                any(byte < 0x20 or byte == 0x7f or byte == 0x5c for byte in raw_name) or
                any(p in ("", ".", "..") for p in name.split("/"))):
            fail(f"unsafe path: {name!r}")
        if name in names:
            fail(f"duplicate path: {name}")
        names.add(name)
        kind = mode & 0o170000
        payload = blob[data_start:data_end]
        if kind == 0o100000:
            if fields[4] != 1:
                fail(f"unsupported hard-link count: {name}")
            files[name] = payload
        elif kind == 0o040000:
            if size or fields[4] < 2:
                fail(f"invalid directory entry: {name}")
        else:
            fail(f"unsupported file type: {name}")
        entries += 1
        if entries > MAX_ENTRIES:
            fail("entry limit exceeded")
        offset = next_offset

    if not trailer or offset != len(blob):
        fail("missing trailer or trailing data")
    app = files.get("bin/init")
    motd = files.get("etc/motd")
    if not app or app[:4] != b"\x7fELF":
        fail("/bin/init is missing or is not ELF")
    if not motd or b"ukern M10" not in motd:
        fail("/etc/motd is missing or unexpected")
    print(
        f"initramfs-check: PASS: newc entries={entries}, files={len(files)}, "
        f"/bin/init={len(app)} bytes, archive={len(blob)} bytes"
    )


if __name__ == "__main__":
    main()
