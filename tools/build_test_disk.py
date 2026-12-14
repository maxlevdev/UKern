#!/usr/bin/env python3
"""Build a disposable raw BIOS disk for QEMU integration testing."""
from __future__ import annotations

import pathlib
import sys

SECTOR = 512
IMAGE_BYTES = 8 * 1024 * 1024


def main() -> None:
    if len(sys.argv) != 4:
        raise SystemExit("usage: build_test_disk.py boot.bin kernel.bin output.img")

    boot_path, kernel_path, image_path = map(pathlib.Path, sys.argv[1:])
    boot = boot_path.read_bytes()
    kernel = kernel_path.read_bytes()

    if len(boot) != SECTOR:
        raise SystemExit(f"boot sector must be exactly {SECTOR} bytes (got {len(boot)})")
    if boot[510:512] != b"\x55\xaa":
        raise SystemExit("boot sector signature is missing")
    # The test BIOS loader streams at most 120 sectors per request into the
    # 0x10000..0x90000 staging window before copying the image to 1 MiB.
    if not kernel or len(kernel) > 512 * 1024:
        raise SystemExit("test loader supports kernel payloads from 1 to 524288 bytes")

    sectors = (len(kernel) + SECTOR - 1) // SECTOR
    if sectors > 1024:
        raise SystemExit("kernel payload exceeds the 512 KiB staging window")

    image = bytearray(IMAGE_BYTES)
    image[:SECTOR] = boot
    start = SECTOR
    image[start : start + len(kernel)] = kernel
    image_path.parent.mkdir(parents=True, exist_ok=True)
    image_path.write_bytes(image)
    print(
        f"qemu-disk: {image_path} ({len(kernel)} kernel bytes, "
        f"{sectors} sectors, 256 MiB guest RAM expected)"
    )


if __name__ == "__main__":
    main()
