# ukern

**ukern** is an x86-64 microkernel research prototype. It explores physical and virtual memory management, CPU exceptions and interrupts, preemptive scheduling, CR3-based address spaces, CPL3 execution, typed capabilities, synchronous IPC, and a bounded ELF64 application loader. It is not a general-purpose operating system or a security-certified kernel.

> **Current milestone: M7.0.0 — static ELF64 user applications.** The kernel and user application are cross-built on ARM64 Termux for x86-64. The integrated QEMU matrix covers xAPIC, x2APIC, and legacy PIC/PIT.

## Implemented subsystems

| Area | Implemented | Current limits |
|---|---|---|
| Boot | Multiboot2, long mode, CR0.WP, NXE | BIOS harness fabricates Multiboot2; GRUB/UEFI boot not verified |
| CPU tables | GDT, TSS.RSP0, DF/NMI IST, CPL3 selectors | FPU/SIMD context switching not implemented |
| Interrupts | CPU exceptions, PIC, APIC timer, external IRQ registry | User faults are not isolated from kernel panic |
| ACPI/APIC | MADT, xAPIC, x2APIC, IOAPIC, PIC/PIT fallback | PCI/MSI/MSI-X discovery and drivers absent |
| Scheduler | Preemptive round-robin, CR3-aware switching, deferred reaping | Single CPU, 32 fixed thread slots |
| Physical memory | Bitmap allocator, zero-fill, double-free checks | Tracks first 1 GiB only |
| Virtual memory | Four-level paging, 4 KiB map/protect/unmap, 2 MiB split, W^X/NX, MMIO | No PCID or SMP TLB shootdown |
| Address spaces | Private user PML4, shared supervisor mappings, CR3 switching, reclamation | 16 fixed address-space slots |
| Kernel stacks | RW/NX stack page with unmapped guard pages | 32 fixed slots; NX required |
| User mode | IRETQ CPL3 entry, RX/RW-NX mappings, DPL3 syscall vector `0xF0` | No SYSCALL/SYSRET fast path or per-process fault recovery |
| Capabilities | Generation handles, endpoint type, SEND/RECV/GRANT, attenuation, lineage revocation | 32 tables × 16 slots; endpoint objects only |
| User IPC | Capability-checked send/receive and page-wise copyin/copyout | Synchronous rendezvous; no timeout/cancel or cross-core transport |
| ELF64 loader | Bounded static `ET_EXEC`, `PT_LOAD`, BSS zeroing, RX/R/RW-NX, argv/auxv stack | No `ET_DYN`, PIE, relocation, interpreter, TLS, or dynamic linker |

## M7: ELF64 loading and process entry

The user application is built separately as `.build/user/user.elf` and embedded into the kernel as a read-only test image. The kernel loader consumes the same ELF bytes as a file-backed application; it does not execute a hard-coded machine-code test blob.

The supported format is little-endian ELF64, `EM_X86_64`, `ET_EXEC`. The loader validates the ELF and program-header sizes, file bounds and arithmetic overflow, supported segment flags, virtual-address bounds, page alignment, entry-point containment in an executable segment, and non-overlapping page-rounded `PT_LOAD` regions. It rejects writable-executable segments, malformed/truncated files, `PT_INTERP`, `PT_DYNAMIC`, and `PT_TLS`.

Each `PT_LOAD` segment receives its own user pages with permissions derived from `p_flags`. The M7 application demonstrates three separate regions: RX text, read-only/NX data, and RW/NX data/BSS. PMM supplies zero-filled pages, so the `p_memsz - p_filesz` BSS tail starts at zero. Failed mappings are rolled back.

The initial user stack is four pages with an unmapped lower guard page. The stack builder writes NUL-terminated argument strings, `argc`, `argv[]`, the `argv` terminator, an empty `envp`, and a minimal auxiliary vector containing `AT_PAGESZ`, `AT_ENTRY`, and `AT_NULL`. The initial stack pointer is 16-byte aligned. The argument limit is eight strings and 512 total string bytes, with each string shorter than 128 bytes.

The bundled user runtime consists of `user/start.S`, `user/main.c`, and `user/user.h`. `_start` reads `argc` and `argv` from the initial stack, calls `user_main`, then terminates through syscall 1. The sample app receives SEND and RECV endpoint handles as arguments and exercises the M6 capability-checked IPC path from CPL3.

## M6 capability and syscall ABI retained

Each user thread owns a fixed CSpace. A capability handle is a 64-bit value: low 32 bits identify a slot and high 32 bits carry its generation. Stale handles do not become valid when a slot is reused.

The implemented endpoint rights are `CAP_RIGHT_SEND`, `CAP_RIGHT_RECV`, and `CAP_RIGHT_GRANT`. Derived capabilities can only retain a subset of their source rights. Each derived slot records its parent table, slot, and generation. Revoking or destroying an ancestor invalidates descendants during lookup.

The dedicated syscall vector is `0xF0`, outside the external device IRQ range `0x50..0xEF`.

| RAX | Operation | Arguments | Result |
|---:|---|---|---|
| 1 | `exit` | `RDI=status` | Terminates the current user thread |
| 2 | `endpoint_send` | `RDI=capability`, `RSI=user_message_pointer` | `0` or negative errno |
| 3 | `endpoint_recv` | `RDI=capability`, `RSI=user_message_pointer` | `0` or negative errno |

Denied capability lookup returns `-13` (`EACCES`); invalid user memory returns `-14` (`EFAULT`); unknown syscalls return `-38` (`ENOSYS`). IPC remains synchronous rendezvous.

## Build and test

```sh
cd ~/pipeline/sandbox/mnemo/ukern
make clean
make user       # optional: build the user ELF separately
make -j2        # builds the user ELF, embeds it, and builds the kernel
make check
make test
```

`make test` boots three QEMU profiles:

- xAPIC: `qemu64,+nx,+apic,-x2apic`
- x2APIC: `qemu64,+nx,+apic,+x2apic`
- legacy: `qemu64,+nx,-apic`

Each profile must print `ALL M7 KERNEL SELF-TESTS PASSED` and exit through the QEMU debug-exit device. The integration suite preserves previous VM, scheduler, APIC, capability and IPC checks. M7 adds truncated/bad-magic/W+X/overlapping-PT_LOAD rejection with PMM accounting, PT_LOAD permission checks, BSS-zero verification, stack/guard validation, argv parsing, and execution of the embedded ELF application in Ring 3.

The QEMU BIOS harness is test-only. It reads the 82 KiB kernel image in chunks of at most 120 sectors into a 512 KiB staging window, fabricates a Multiboot2 handoff, and jumps to the kernel's normal entry point. This does not verify GRUB, UEFI, or a real firmware memory map.

## Known limitations — not claimed as complete

M7 proves one static ELF64 application can be validated, mapped, entered at CPL3, communicate through capabilities, and exit. It is still not a general-purpose or production-safe process environment.

1. No `ET_DYN`, PIE, relocations, dynamic linker, shared libraries, interpreter, TLS, demand paging, or file system.
2. User exceptions and page faults still panic the kernel; there is no per-process fault recovery.
3. Capability objects are endpoint-only; memory/IRQ capabilities and capability transfer through IPC are not implemented.
4. No timeout, cancellation, endpoint close protocol, or asynchronous IPC queues.
5. The scheduler is single-core; no SMP locks, AP bring-up, per-CPU run queues, or TLB shootdown.
6. PMM and physical translation cover the first 1 GiB; the kernel retains the broad identity map.
7. No PCI enumeration, MSI/MSI-X, real device drivers, VFS, file system, or network stack.
8. GRUB/UEFI boot and real-hardware execution have not been validated.

The kernel remains a bring-up and architecture research project. Do not treat it as suitable for untrusted workloads or production use; test only in an isolated virtual machine.

## Architecture documentation

- `docs/ARCHITECTURE.md` — boot, paging, scheduling, capabilities, IPC, ELF loader and limits.
- `tools/qemu_boot/README.md` — test BIOS loader and QEMU integration profiles.
