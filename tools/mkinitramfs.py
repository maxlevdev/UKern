#!/usr/bin/env python3
"""Build a deterministic, bounded CPIO newc initramfs from path=source inputs."""
from __future__ import annotations

import pathlib
import sys


def align4(blob: bytearray) -> None:
    blob.extend(b"\0" * ((-len(blob)) & 3))


def append_entry(blob: bytearray, inode: int, name: str, mode: int, data: bytes) -> None:
    encoded = name.encode("utf-8") + b"\0"
    raw_name = encoded[:-1]
    if (not name or name.startswith("/") or len(raw_name) > 255 or
            any(byte < 0x20 or byte == 0x7f or byte == 0x5c for byte in raw_name)):
        raise SystemExit(f"invalid archive path: {name!r}")
    parts = name.split("/")
    if any(part in ("", ".", "..") for part in parts):
        raise SystemExit(f"non-canonical archive path: {name!r}")
    if len(data) > 0xFFFFFFFF:
        raise SystemExit(f"file too large: {name}")

    fields = (
        inode, mode, 0, 0, 2 if mode & 0o170000 == 0o040000 else 1,
        0, len(data), 0, 0, 0, 0, len(encoded), 0,
    )
    header = b"070701" + b"".join(f"{value:08x}".encode("ascii") for value in fields)
    if len(header) != 110:
        raise SystemExit("internal newc header-size error")
    blob.extend(header)
    blob.extend(encoded)
    align4(blob)
    blob.extend(data)
    align4(blob)


def main() -> None:
    if len(sys.argv) < 3:
        raise SystemExit("usage: mkinitramfs.py OUTPUT path=source [path=source ...]")

    output = pathlib.Path(sys.argv[1])
    files: dict[str, bytes] = {}
    for item in sys.argv[2:]:
        if "=" not in item:
            raise SystemExit(f"expected path=source, got {item!r}")
        name, source = item.split("=", 1)
        if name in files:
            raise SystemExit(f"duplicate archive path: {name}")
        files[name] = pathlib.Path(source).read_bytes()

    entries: dict[str, tuple[int, bytes]] = {}
    directory_names: set[str] = set()
    for name in files:
        parts = name.split("/")
        for i in range(1, len(parts)):
            directory_names.add("/".join(parts[:i]))
    conflicts = directory_names.intersection(files)
    if conflicts:
        raise SystemExit(f"file/directory path conflict: {sorted(conflicts)[0]}")

    for directory in directory_names:
        entries[directory] = (0o040755, b"")
    for name, data in files.items():
        entries[name] = (0o100000 | (0o755 if name.startswith("bin/") else 0o644), data)

    blob = bytearray()
    inode = 1
    for name in sorted(entries, key=lambda p: (p.count("/"), p)):
        mode, data = entries[name]
        append_entry(blob, inode, name, mode, data)
        inode += 1
    append_entry(blob, inode, "TRAILER!!!", 0, b"")

    if len(blob) > 4 * 1024 * 1024 or len(entries) > 64:
        raise SystemExit("archive exceeds kernel limits (4 MiB, 64 entries)")
    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_bytes(blob)
    print(f"initramfs-build: {output} ({len(blob)} bytes, {len(entries)} entries)")


if __name__ == "__main__":
    main()
