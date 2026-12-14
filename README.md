# ukern

**ukern** is an x86-64 microkernel research prototype. It explores physical and virtual memory management, CPU exception/interrupt handling, preemptive scheduling, CR3-based address spaces, CPL3 execution, typed capabilities, and synchronous IPC. It is not a general-purpose operating system or a security-certified kernel.

> **Current milestone: M6.0.0 — capability-checked user IPC.** The kernel is cross-built on ARM64 Termux for x86-64 and integration-tested in QEMU with xAPIC, x2APIC, and legacy PIC/PIT configurations.

## Implemented subsystems

| Area | Implemented | Current limits |
|---|---|---|
| Boot | Multiboot2, Long Mode, CR0.WP, NXE | Local BIOS test loader fabricates Multiboot2 handoff; GRUB/UEFI boot not yet verified |
| CPU tables | GDT, TSS.RSP0, DF/NMI IST, CPL3 selectors | FPU/SIMD context switching not implemented |
| Interrupts | CPU exceptions, PIC, APIC timer, external IRQ handler registry | Per-process exception recovery and IRQ-to-user-server delivery not implemented |
| ACPI/APIC | MADT, xAPIC, x2APIC, IOAPIC, PIC/PIT fallback | PCI/MSI/MSI-X enumeration and drivers not implemented |
| Scheduler | Preemptive round-robin, CR3-aware context switching, deferred stack reaping | Single CPU, fixed 32-thread registry |
| Physical memory | Multiboot2 map-based bitmap allocator, zero-fill, double-free checks | Tracks first 1 GiB only |
| Virtual memory | 4-level paging, 4 KiB map/unmap/protect, 2 MiB split, W^X/NX, MMIO | No PCID or SMP TLB shootdown |
| Address spaces | Private user PML4 branch, shared supervisor mappings, CR3 switching, page-table reclamation | Fixed 16 address-space slots |
| Kernel stacks | Per-thread RW/NX stack page with unmapped guard pages on both sides | 32 fixed slots; NX required |
| User mode | IRETQ CPL3 entry, separate RX code and RW/NX stack, DPL3 software interrupt gate | Test payload only; no general ELF loader |
| Capabilities | Generation-bearing handles, typed endpoint caps, SEND/RECV/GRANT rights, attenuation, lineage-based revocation | Endpoint type only; 32 tables × 16 slots; fixed-pool allocator |
| User IPC | Capability-checked endpoint send/receive, page-wise copyin/copyout, synchronous rendezvous | No timeout, async queue, shared-memory transfer or cross-core IPC |

## M6 capability and syscall ABI

Each user thread owns a fixed CSpace. A capability handle is a 64-bit value: the low 32 bits identify a slot and the high 32 bits carry its generation. Stale handles therefore do not become valid when a slot is reused.

M6 currently defines endpoint capabilities with three independent rights:

- `CAP_RIGHT_SEND`: send a message to the endpoint.
- `CAP_RIGHT_RECV`: receive a message from the endpoint.
- `CAP_RIGHT_GRANT`: derive a less-privileged capability into another table.

Derived capabilities can only retain a subset of the source rights. Each derived slot records its parent table, slot, and generation. Revoking or destroying an ancestor invalidates descendant handles when they are resolved. Revocation is checked lazily during lookup; it does not walk and rewrite every descendant slot.

The user syscall ABI is intentionally small. The dedicated syscall vector is `0xF0`, outside the external device IRQ vector range `0x50..0xEF`.

| RAX | Operation | Arguments | Result |
|---:|---|---|---|
| 1 | `exit` | `RDI=status` | Terminates the current user thread |
| 2 | `endpoint_send` | `RDI=capability`, `RSI=user_message_pointer` | `0` or negative errno |
| 3 | `endpoint_recv` | `RDI=capability`, `RSI=user_message_pointer` | `0` or negative errno |

Current error values include `-13` (`EACCES`), `-14` (`EFAULT`), and `-38` (`ENOSYS`). User buffers are copied page by page only after the kernel confirms user accessibility and, for copyout, write permission. The endpoint operations remain synchronous rendezvous IPC.

## Build and test

```sh
cd ~/pipeline/sandbox/mnemo/ukern
make clean
make -j2
make check
make test
```

`make test` boots three QEMU profiles:

- xAPIC: `qemu64,+nx,+apic,-x2apic`
- x2APIC: `qemu64,+nx,+apic,+x2apic`
- legacy: `qemu64,+nx,-apic`

Each profile must print `ALL M6 KERNEL SELF-TESTS PASSED` and exit through the QEMU debug-exit device. The integrated tests preserve the prior M3–M5 checks and additionally verify:

1. Capability slot allocation, generation changes, stale-handle rejection, rights attenuation, parent revocation, and fixed-slot exhaustion.
2. User receive denial using a SEND-only capability.
3. User-to-server message send through a granted SEND capability.
4. Server-to-user reply through a separately granted RECV capability.
5. Copyin/copyout permissions, invalid pointer rejection, and the returned user message contents.
6. CPL3 exit, deferred kernel-stack reclamation, capability table destruction, and address-space reclamation.

The QEMU harness uses a test-only 512-byte BIOS loader to fabricate the Multiboot2 handoff and enter the kernel's normal `_start`. This does not verify GRUB itself.

## Architecture documentation

- `docs/ARCHITECTURE.md` — paging, scheduling, privilege boundaries, capabilities, IPC, and reclamation.
- `tools/qemu_boot/README.md` — test BIOS loader and QEMU integration profiles.

## Known limitations — not claimed as complete

M6 proves the first end-to-end user-to-server capability IPC path. It is still not a safe general-purpose process environment. Remaining engineering work includes:

1. ELF64 loading, relocations, argv/envp construction, init task, and a minimal userspace runtime.
2. SYSCALL/SYSRET fast entry, validated syscall entry trampoline, and richer ABI conventions.
3. Per-process user exception/page-fault recovery; currently unexpected user faults still panic the kernel.
4. Memory and IRQ capability types, capability-aware mapping/IRQ routing, and a reviewed object lifetime model.
5. Capability transfer through IPC, revocation notifications, endpoint closure, timeouts, and cancellation.
6. User-mode serial/timer/device servers, VFS, filesystem, and network stack.
7. SMP AP bring-up, per-CPU run queues, lock discipline, inter-core IPC, and TLB shootdown.
8. PCI enumeration, MSI/MSI-X, real device drivers, HPET/TSC-deadline timers, and UEFI ACPI handoff.
9. VM/IPC property tests, syscall fuzzing, GDB fault injection, and real-hardware validation.

The CSpace and scheduler pools are intentionally fixed-size. User tasks in this milestone are small test payloads, not loaded applications. Do not treat this build as suitable for untrusted workloads or production use; test only in an isolated virtual machine.
