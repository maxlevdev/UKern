#!/usr/bin/env python3
"""Build a disposable raw BIOS disk for QEMU integration testing."""
from __future__ import annotations

import pathlib
import sys

SECTOR = 512
IMAGE_BYTES = 8 * 1024 * 1024


def main() -> None:
    if len(sys.argv) != 6:
        raise SystemExit("usage: build_test_disk.py boot.bin stage2.bin kernel.bin initramfs.cpio output.img")

    boot_path, stage2_path, kernel_path, module_path, image_path = map(pathlib.Path, sys.argv[1:])
    boot = boot_path.read_bytes()
    stage2 = stage2_path.read_bytes()
    kernel = kernel_path.read_bytes()
    module = module_path.read_bytes()

    if len(boot) != SECTOR:
        raise SystemExit(f"boot sector must be exactly {SECTOR} bytes (got {len(boot)})")
    if boot[510:512] != b"\x55\xaa":
        raise SystemExit("boot sector signature is missing")
    # The 512-byte boot sector loads a fixed four-sector second stage to 0x8000.
    # Stage two stages the kernel and module in 0x10000..0x90000.
    if not stage2 or len(stage2) > 4 * SECTOR:
        raise SystemExit("second-stage loader must fit in four sectors (2048 bytes)")
    if not kernel or len(kernel) > 512 * 1024:
        raise SystemExit("kernel payload must fit the 512 KiB staging window")
    if not module or len(module) > 4 * 1024 * 1024:
        raise SystemExit("initramfs payload must be between 1 byte and 4 MiB")

    kernel_sectors = (len(kernel) + SECTOR - 1) // SECTOR
    module_sectors = (len(module) + SECTOR - 1) // SECTOR
    if kernel_sectors + module_sectors > 1024:
        raise SystemExit("kernel plus initramfs exceeds the 512 KiB BIOS staging window")

    stage2_sectors = 4
    image = bytearray(IMAGE_BYTES)
    image[:SECTOR] = boot
    stage2_start = SECTOR
    image[stage2_start : stage2_start + len(stage2)] = stage2
    kernel_start = (1 + stage2_sectors) * SECTOR
    image[kernel_start : kernel_start + len(kernel)] = kernel
    module_start = (1 + stage2_sectors + kernel_sectors) * SECTOR
    image[module_start : module_start + len(module)] = module
    image_path.parent.mkdir(parents=True, exist_ok=True)
    image_path.write_bytes(image)
    print(
        f"qemu-disk: {image_path} (stage2={len(stage2)} bytes/{stage2_sectors} sectors, "
        f"kernel={len(kernel)} bytes/{kernel_sectors} sectors, "
        f"initramfs={len(module)} bytes/{module_sectors} sectors, "
        f"total={stage2_sectors + kernel_sectors + module_sectors} sectors, "
        f"256 MiB guest RAM expected)"
    )


if __name__ == "__main__":
    main()
