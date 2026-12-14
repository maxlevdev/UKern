# QEMU BIOS test loader

This directory contains a **test-only** 512-byte BIOS sector used by `make test` and `make run`.

It loads the flat kernel image written after LBA 0, enables A20, enters 32-bit protected mode, copies the payload to 1 MiB, creates a minimal Multiboot2 information block with one usable-memory range and jumps to the kernel's real `_start` entry point.

The production kernel still expects a Multiboot2-compliant bootloader such as GRUB. The test loader does not implement a general disk/filesystem loader, does not parse a real firmware memory map and is not intended for installation or real hardware.

M5 tests run after the normal kernel Multiboot2 hand-off and long-mode entry. `make test` boots the same disk three times: xAPIC, x2APIC, and APIC-disabled legacy PIC/PIT. Each run exercises private CR3 address spaces, shared supervisor mappings, per-thread guarded kernel stacks, timer-driven address-space switching, page-table reclamation, interrupt-safe local VM mutation, and the existing interrupt/scheduler/IPC tests.

M5 additionally executes a small CPL3 machine-code smoke task. It verifies IRETQ entry, a DPL3 int 0x80 exit syscall, and post-exit address-space reclamation. It does not load ELF applications or provide a safe general-purpose untrusted-process boundary.
