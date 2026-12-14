# QEMU test boot harness

The local test path uses a tiny 512-byte BIOS sector only as a QEMU harness. It creates a test Multiboot2 information block and transfers control to the kernel's normal `_start` entry point. This is not a replacement for GRUB and does not verify GRUB or UEFI boot.

`make test` boots the same kernel three times: xAPIC, x2APIC, and APIC-disabled legacy PIC/PIT. M6 exercises the previous paging, scheduler, address-space, interrupt and kernel IPC paths, then executes a CPL3 smoke program. That program checks denied endpoint rights, sends a message to a kernel endpoint server, receives the reply with a separate capability, validates the user-buffer copyin/copyout path, and exits through the dedicated DPL3 syscall vector 0xF0.

The test confirms capability handle generation, attenuated rights, parent revocation, table capacity, stale-handle rejection, and resource reclamation. It is still a kernel bring-up test: no general ELF loader, per-process fault recovery, memory/IRQ capabilities, production syscall fast path, SMP support, or real-hardware validation is included.
