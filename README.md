# ukern

**ukern** is an x86-64 microkernel research prototype. It explores physical and virtual memory management, CPU exceptions and interrupts, preemptive scheduling, CR3-based address spaces, CPL3 execution, typed capabilities, synchronous IPC, a bounded ELF64 loader, and a read-only initramfs file namespace. It is not a general-purpose operating system or a security-certified kernel.

> **Current milestone: M10.0.0 — contained CPL3 exceptions and fault-aware process reclamation.** The kernel, user application and archive are cross-built on ARM64 Termux for x86-64. The integrated QEMU matrix covers xAPIC, x2APIC and legacy PIC/PIT.

## Implemented subsystems

| Area | Implemented | Current limits |
|---|---|---|
| Boot | Multiboot2, long mode, CR0.WP, NXE, external type-3 modules | BIOS test loader fabricates Multiboot2; GRUB/UEFI boot not verified |
| CPU tables | GDT, TSS.RSP0, DF/NMI IST, CPL3 selectors | FPU/SIMD context switching not implemented |
| Interrupts | CPU exceptions, PIC, APIC timer, external IRQ registry | User faults are not isolated from kernel panic |
| ACPI/APIC | MADT, xAPIC, x2APIC, IOAPIC, PIC/PIT fallback | PCI/MSI/MSI-X discovery and drivers absent |
| Scheduler | Preemptive round-robin, CR3-aware switching, deferred reaping | Single CPU, 32 fixed thread slots |
| Physical memory | Bitmap allocator, zero-fill, double-free checks | Tracks first 1 GiB only |
| Virtual memory | Four-level paging, 4 KiB map/protect/unmap, 2 MiB split, W^X/NX, MMIO | No PCID or SMP TLB shootdown |
| Address spaces | Private user PML4, shared supervisor mappings, CR3 switching, reclamation | 16 fixed address-space slots |
| Kernel stacks | RW/NX stack page with unmapped guard pages | 32 fixed slots; NX required |
| User mode | IRETQ CPL3 entry, RX/RW-NX mappings, DPL3 syscall vector `0xF0`, bounded synchronous exception containment | No SYSCALL/SYSRET fast path, signal delivery or exception upcalls |
| Capabilities | Generation handles, endpoint type, SEND/RECV/GRANT, attenuation, lineage revocation | 32 tables × 16 slots; endpoint objects only |
| User IPC | Capability-checked send/receive and page-wise copyin/copyout | Synchronous rendezvous; no timeout/cancel or cross-core transport |
| ELF64 loader | Bounded static `ET_EXEC`, `PT_LOAD`, BSS zeroing, RX/R/RW-NX, argv/auxv stack | No `ET_DYN`, PIE, relocation, interpreter, TLS, or dynamic linker |
| Initramfs | Bounded CPIO `newc` parser, canonical-path lookup, external Multiboot2 module, PMM reservation | Read-only archive; no writable VFS, file handles or demand paging |
| Processes | Fixed process objects, address-space/main-thread ownership, normal exit/fault distinction, fault records and deferred address-space reaping | Single main thread per process; fixed 16 process slots; no fork/exec or restart policy |

## M9: external boot modules and process lifecycle

M9 removes the CPIO archive from the kernel image. The build creates `.build/user/user.elf`, packages it as `/bin/init` with `/etc/motd`, and passes the resulting archive as a separate Multiboot2 module. The kernel looks up the module by the command line `initramfs`, validates its bounded physical range against the Multiboot2 memory map, rejects overlaps with the kernel/MBI/other modules, and reserves every page that intersects it before PMM allocations begin. The CPIO parser remains read-only and allocation-free.

The process layer introduces a fixed process-object table with identity, lifecycle state, a main-thread reference, one owned address space and an exit status. Scheduler transitions update process state as its main thread becomes ready, running, blocked or exited. Exited processes are not destroyed from the user-exit syscall path: the scheduler first switches away and reclaims the dead thread's kernel stack and capability table; a later reaper verifies that no live thread references the address space, destroys its private page-table tree, detaches the thread and frees the process slot.

The current process model intentionally supports a single main user thread per process. It is an explicit ownership/reclamation foundation, not yet a multi-threaded POSIX process model.

## M8: read-only initramfs and path-based program loading

M8 replaced standalone user-ELF blob embedding with a deterministic CPIO `newc` archive containing `/bin/init` and `/etc/motd`. M9 retains the M8 parser but moves the archive to a separate boot module. The parser accepts `070701` only, uses no heap allocation, and bounds the archive to 4 MiB, the namespace to 64 entries, and paths to 255 bytes. It validates all hexadecimal header fields, filename termination, alignment, data bounds, supported regular-file/directory types, canonical relative paths, duplicate names, and the final `TRAILER!!!` record.

Lookup accepts canonical absolute or relative paths and returns read-only borrowed views of regular-file bytes. Symlinks, device nodes, sockets, FIFOs, hard-link semantics, `070702` CRC archives, archive mutation, directory enumeration and file descriptors remain unsupported.

## M7: ELF64 loading and process entry

M7 introduced the bounded static ELF64 loader. The supported format is little-endian ELF64, `EM_X86_64`, `ET_EXEC`. The loader validates ELF and program-header sizes, file bounds and arithmetic overflow, supported segment flags, virtual-address bounds, page alignment, entry-point containment in an executable segment, and non-overlapping page-rounded `PT_LOAD` regions. It rejects writable-executable segments, malformed/truncated files, `PT_INTERP`, `PT_DYNAMIC`, and `PT_TLS`.

Each `PT_LOAD` segment receives its own user pages with permissions derived from `p_flags`. The application demonstrates three separate regions: RX text, read-only/NX data, and RW/NX data/BSS. PMM supplies zero-filled pages, so the `p_memsz - p_filesz` BSS tail starts at zero. Failed mappings are rolled back.

The initial user stack is four pages with an unmapped lower guard page. The stack builder writes NUL-terminated argument strings, `argc`, `argv[]`, the `argv` terminator, an empty `envp`, and a minimal auxiliary vector containing `AT_PAGESZ`, `AT_ENTRY`, and `AT_NULL`. The initial stack pointer is 16-byte aligned. It accepts at most eight arguments, each shorter than 128 bytes, with at most 512 total string bytes.

The bundled user runtime consists of `user/start.S`, `user/main.c`, and `user/user.h`. `_start` reads `argc` and `argv` from the initial stack, calls `user_main`, then terminates through syscall 1. M8 now obtains those same ELF bytes through `/bin/init` in the initramfs instead of linking a standalone ELF blob.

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
make user       # optional: build the freestanding user ELF
make initramfs  # build and independently validate the CPIO archive
make -j2        # builds the user ELF, initramfs and kernel
make check
make test
```

`make test` boots three QEMU profiles:

- xAPIC: `qemu64,+nx,+apic,-x2apic`
- x2APIC: `qemu64,+nx,+apic,+x2apic`
- legacy: `qemu64,+nx,-apic`

Each profile must print `ALL M10 KERNEL SELF-TESTS PASSED` and exit through the QEMU debug-exit device. M10 adds a second CPL3 process that executes UD2. The kernel records vector/error/RIP/fault address, terminates only that process, defers stack and CSpace cleanup until after the context switch, and later reclaims its address space and process slot. The normal CPL3 IPC process must still complete with its original exit status. The suite retains external-module reservation, CPIO/ELF negative cases, and the M3–M9 VM, scheduler, APIC, capability and IPC regressions.

The test-only BIOS harness uses a 512-byte boot sector plus a four-sector second stage. It fabricates a Multiboot2 memory-map and module handoff, placing the kernel at 1 MiB and the archive at 2 MiB. This exercises the kernel's module interface but does not verify a real GRUB loader, UEFI, firmware memory-map variants or physical hardware. The `make iso` target writes a GRUB `module2` configuration; it could not be exercised here because `grub-mkrescue` is not installed.

## M10: user exception containment and fault-aware reaping

The trap dispatcher now distinguishes recoverable exceptions originating at CPL3 from kernel-origin exceptions. A bounded allowlist covers ordinary synchronous user faults such as #UD, #GP and #PF. NMI, double fault, machine check, reserved vectors, and exceptions without a supported user policy remain fatal rather than being misclassified as process-local failures.

For a contained user fault, the scheduler validates that the current thread belongs to a process, records the exception vector, architectural error code, saved RIP and (for #PF) CR2, marks the process `P_FAULTED`, marks its thread dead, and switches to another runnable context. The faulting kernel stack and capability table are reclaimed only after switching away. The process reaper then destroys the now-unreferenced address space and releases the process slot. Normal `P_EXITED` status remains distinct from `P_FAULTED` metadata.

The QEMU integration creates two private faulting processes: one executes UD2 and another reads an unmapped user page. It verifies #UD metadata and the #PF error code/CR2 address, reclaims both faulting CSpaces and kernel stacks, confirms the ordinary user IPC process continues and exits normally, and eventually destroys all three process address spaces. This is fault containment for the implemented single-core prototype, not a complete security boundary.

## Known limitations — not claimed as complete

M10 verifies bounded external boot-module handoff, normal process exit, and containment of selected synchronous CPL3 exceptions. It is still not a general-purpose or production-safe process environment.

1. No `ET_DYN`, PIE, relocations, dynamic linker, shared libraries, interpreter, TLS, or demand paging.
2. Initramfs is an external read-only Multiboot2 module; no writable filesystem, general VFS, file descriptors, or file-backed demand paging exist. Module contents are not cryptographically authenticated.
3. The parser supports `070701` regular files and directories only; no CRC variant, symlinks, device nodes, or archive mutation.
4. Kernel-origin exceptions and unsupported user vectors remain fatal. Only the documented synchronous CPL3 exception allowlist is contained; there is no signal delivery, exception upcall or restart policy.
5. Capability objects are endpoint-only; memory/IRQ capabilities and capability transfer through IPC are not implemented.
6. No timeout, cancellation, endpoint close protocol, or asynchronous IPC queues.
7. The scheduler is single-core; no SMP locks, AP bring-up, per-CPU run queues, or TLB shootdown.
8. PMM and physical translation cover the first 1 GiB; the kernel retains the broad identity map.
9. No PCI enumeration, MSI/MSI-X, real device drivers, or network stack.
10. The BIOS QEMU harness has been validated; GRUB ISO boot, UEFI and real-hardware execution have not been validated.
11. The process table is fixed at 16 objects and currently owns exactly one main user thread per process; no child process, multi-thread process, fork/exec, reparenting, or robust concurrent exit protocol exists.

The kernel remains a bring-up and architecture research project. Do not treat it as suitable for untrusted workloads or production use; test only in an isolated virtual machine.

## Architecture documentation

- `docs/ARCHITECTURE.md` — boot, paging, scheduling, capabilities, IPC, ELF loader, initramfs and limits.
- `tools/qemu_boot/README.md` — test BIOS loader and QEMU integration profiles.
