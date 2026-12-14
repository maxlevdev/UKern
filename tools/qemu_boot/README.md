# QEMU BIOS test loader

This directory contains a **test-only** 512-byte BIOS sector used by make test and make run.

It loads the flat kernel image written after LBA 0, enables A20, enters 32-bit protected mode, copies the payload to 1 MiB, creates a minimal Multiboot2 information block with one usable-memory range and jumps to the kernel's real _start entry point.

The production kernel still expects a Multiboot2-compliant bootloader such as GRUB. The test loader does not implement a general disk/filesystem loader, does not parse a real firmware memory map and is not intended for installation or real hardware.

M3's ACPI discovery, xAPIC/x2APIC timer paths, IOAPIC masking, legacy PIC/PIT fallback, and preemptive scheduler are exercised after the kernel has completed its normal Multiboot2 hand-off and entered long mode. The same disk image is booted three times with distinct QEMU CPU feature sets: xAPIC, x2APIC, and APIC disabled.
