# QEMU test boot harness

The local test path uses a tiny 512-byte BIOS sector only as a QEMU harness. It reads the kernel payload from the test disk in chunks of at most 120 sectors into a 512 KiB staging window, then copies it to 1 MiB. The loader fabricates a Multiboot2 information block and transfers control to the kernel's normal `_start`. It is not a replacement for GRUB and does not verify GRUB or UEFI boot.

`make test` boots the same kernel three times: xAPIC, x2APIC, and APIC-disabled legacy PIC/PIT. M7 executes a separately compiled static ELF64 `ET_EXEC` application at CPL3. The kernel validates the ELF header and program-header table, rejects malformed/truncated, overlapping and W+X PT_LOAD segments, maps RX/R/RW-NX pages, zeroes BSS through PMM allocation, and constructs the initial argv/auxv stack. The app then tests M6 endpoint capabilities, sends a message to a kernel server, receives its reply, writes the result to user memory and exits through DPL3 syscall vector 0xF0.

The integration test retains the previous memory, scheduler, APIC, address-space, capability and IPC checks. It is a kernel bring-up test: there is no dynamic ELF linker, relocations, per-process user fault recovery, memory/IRQ capabilities, production syscall fast path, SMP support, or real-hardware validation.
