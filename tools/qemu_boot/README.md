# QEMU test boot harness — M9

The QEMU integration path uses a 512-byte BIOS boot sector and a fixed four-sector second-stage loader. The first sector loads the second stage at physical `0x8000`; stage two reads the kernel and initramfs from consecutive disk regions using BIOS EDD reads that do not cross a 64 KiB DMA boundary. It stages the kernel below 1 MiB, copies the kernel to 1 MiB, and copies the independent CPIO archive to 2 MiB.

Stage two fabricates a Multiboot2 information block at `0x6000` containing a type-6 memory-map tag, a type-3 module tag named `initramfs`, and an end tag. The kernel receives the ordinary Multiboot2 magic and information pointer. It validates the module command line and physical range, checks that the range is in usable RAM and does not overlap the kernel, MBI or another module, then reserves its pages before the allocator starts.

`make test` boots three QEMU CPU profiles: xAPIC, x2APIC and APIC-disabled legacy PIC/PIT. It verifies module discovery and PMM reservation, mounts the external read-only `newc` archive, loads `/bin/init` as a static ELF64 program, runs it at CPL3, checks capability IPC, and reaps the exited process and its address space.

This BIOS code is a disposable test harness, not a replacement for GRUB. `make iso` writes a GRUB configuration that passes `/boot/initramfs.cpio` with `module2 ... initramfs`; the ISO/GRUB path is not confirmed in this environment because `grub-mkrescue` is unavailable. UEFI and physical-hardware boot remain unverified.
