#!/usr/bin/env python3
"""Validate the Multiboot2 header location, checksum, and terminating tag."""
import pathlib
import struct
import sys

MAGIC = 0xE85250D6
SEARCH_LIMIT = 32768


def fail(message: str) -> None:
    print(f"multiboot-check: FAIL: {message}", file=sys.stderr)
    raise SystemExit(1)


def main() -> None:
    if len(sys.argv) != 2:
        fail("usage: check_multiboot.py kernel.elf")

    path = pathlib.Path(sys.argv[1])
    blob = path.read_bytes()
    offset = blob.find(struct.pack("<I", MAGIC), 0, min(len(blob), SEARCH_LIMIT))
    if offset < 0:
        fail("header magic not found in first 32 KiB")
    if offset % 8:
        fail(f"header is not 8-byte aligned (file offset {offset})")
    if offset + 16 > len(blob):
        fail("truncated header")

    magic, arch, length, checksum = struct.unpack_from("<IIII", blob, offset)
    if magic != MAGIC:
        fail("bad magic")
    if arch != 0:
        fail(f"unsupported architecture field {arch}")
    if length < 24 or offset + length > len(blob):
        fail(f"invalid header length {length}")
    if (magic + arch + length + checksum) & 0xFFFFFFFF:
        fail("header checksum mismatch")

    cursor = offset + 16
    end = offset + length
    found_end = False
    while cursor + 8 <= end:
        tag_type, flags, size = struct.unpack_from("<HHI", blob, cursor)
        if size < 8 or cursor + size > end:
            fail(f"malformed header tag at offset {cursor}")
        if tag_type == 0:
            if flags != 0 or size != 8:
                fail("invalid end tag")
            found_end = True
            break
        cursor = (cursor + size + 7) & ~7

    if not found_end:
        fail("header end tag missing")

    print(
        f"multiboot-check: PASS: offset={offset}, length={length}, "
        f"checksum=0x{checksum:08x}"
    )


if __name__ == "__main__":
    main()
