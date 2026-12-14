# ukern architecture notes — M3

## 1. Boot and CPU mode

The production entry point follows Multiboot2:
- EAX carries the Multiboot2 boot magic and EBX points to the information block.
- The 32-bit entry preserves both values, clears BSS, and checks long-mode support.
- Bootstrap paging maps the first 1 GiB through PML4 → PDPT → PD using 512 2 MiB leaves.
- The entry enables CR4.PAE, EFER.LME, EFER.NXE when supported, CR0.PG and CR0.WP, then far-jumps to 64-bit code.

The initial identity map is intentionally temporary. It is not the final kernel virtual-memory layout.

## 2. GDT, TSS and IST

The active GDT preserves the selector layout:
- 0x08 kernel code
- 0x10 kernel data
- 0x18 user data
- 0x20 user code
- 0x28 64-bit TSS descriptor (two GDT slots)

The TSS is loaded with ltr 0x28. Its RSP0 field starts at the boot stack and is updated by the scheduler to the selected thread's kernel stack top. This prepares the stack pointer needed for a future ring-3 to ring-0 transition; ring 3 itself is not implemented.

Two dedicated interrupt stacks are installed:
- IST1: Double Fault (#DF), independent of the current thread stack.
- IST2: NMI.

The tests inspect the TSS selector, RSP0, IST pointers, I/O-map limit and IDT gate assignments. They do not deliberately trigger a fatal Double Fault or NMI.

## 3. Long-mode interrupt frame and vectors

The normalized ISR frame contains:

    r15 ... r8
    rdi rsi rbp rbx rdx rcx rax
    vector
    error_code
    rip
    cs
    rflags
    rsp
    ss

The final RSP/SS pair is part of the 64-bit IRETQ frame. The common ISR saves all general-purpose registers, aligns the temporary C call stack, and calls trap_dispatch. The dispatcher returns the frame to restore; assembly restores it and executes iretq.

Assigned vectors:
- 0–31: architectural CPU exceptions.
- 0x20–0x2f: legacy 8259 PIC vectors, retained for fallback.
- 0x30: kernel software reschedule (yield/block/exit).
- 0x31: Local APIC periodic timer.
- 0x50–0xef: external device interrupt vectors, each with a dedicated normalized ISR stub.
- 0xff: Local APIC spurious vector.

The spurious-vector handler returns without writing the APIC EOI register, as required for a spurious interrupt. A software interrupt at vector 255 validates the IDT/dispatch path but is not a hardware-generated APIC spurious event.

## 4. ACPI platform discovery

The firmware discovery code:
1. Reads the EBDA segment pointer from the BIOS data area and searches its first KiB on 16-byte boundaries.
2. Searches the legacy BIOS range 0xe0000–0xfffff if EBDA did not contain the RSDP.
3. Validates the RSDP v1 checksum and, for revision 2+, the extended checksum and length.
4. Follows RSDT or XSDT, validates each candidate SDT's length and checksum, then selects the MADT ("APIC") table.
5. Parses the Local APIC address, IOAPIC entries, ISA interrupt source overrides and 64-bit Local APIC address override.

Physical table access is bounded to the first 1 GiB identity map. This implementation does not receive the RSDP through a UEFI configuration table and is not a complete ACPI subsystem.

## 5. Local APIC and IOAPIC

### Local APIC

The driver checks CPUID.1:EDX[9] (APIC) and CPUID.1:ECX[21] (x2APIC). If x2APIC is advertised, it enables x2APIC mode and uses the architectural MSR interface (0x800 + register/16). Otherwise it uses xAPIC MMIO.

The xAPIC page is mapped at 0xffff8000fee00000 through a dedicated 4 KiB mapping with PCD and PWT set (uncached device access). The physical address comes from IA32_APIC_BASE, adjusted by the MADT Local APIC address override when present.

Initialization sets TPR to zero, enables the spurious vector register at vector 0xff, masks local timer/thermal/performance/LINT/error sources until explicitly configured, and clears the error status register. The Local APIC EOI is written for timer interrupts. The legacy PIC is fully masked after APIC timer startup.

### IOAPIC

The ACPI MADT supplies each IOAPIC's MMIO address and GSI base. Each IOAPIC page is mapped uncached. The driver reads its version and redirection count, then masks every redirection entry. The ISA interrupt source override table is used by ioapic_route_isa_irq; generic GSI routing supports vector, polarity, trigger mode, destination APIC ID and initial masked state.

M3 configures a masked IRQ1 route to vector 0x51 as a register-level test. The IDT has stubs for vectors 0x50–0xef and a fixed handler registry. A driver registers its handler before it may request an unmasked GSI route; the IOAPIC APIs reject both route-time and mask-operation unmask requests for an unregistered vector. Selector/window accesses and redirection high/low programming are protected from local timer preemption. Dispatch calls the registered handler with interrupts disabled, then issues LAPIC EOI; a level-triggered device handler must clear its device source before returning. No external device line is unmasked in the current self-test. PCI routing, MSI/MSI-X, device drivers, and IRQ-to-user-server delivery are not implemented.

## 6. Calibrated APIC timer

The driver programs the Local APIC timer divider to 16 and starts a masked one-shot measurement with initial count 0xffffffff. PIT channel 2 is configured in mode 0 for approximately 10 ms (1193182 / 100 input clocks). The current APIC count is sampled after PIT channel 2 signals terminal count:

    elapsed = 0xffffffff - current_count
    periodic_initial_count = elapsed * 100 / requested_hz

For the 100 Hz test, the periodic timer uses the measured 10 ms count directly. The timer LVT uses vector 0x31 and periodic mode. Calibration is bounded by a polling limit. If the Local APIC is unavailable or calibration fails, the timer subsystem restores PIC virtual-wire delivery and falls back to the existing 8259/PIT channel-0 path.

## 7. Preemptive scheduler

The scheduler uses:
- A fixed registry of 32 thread descriptors.
- A circular thread list.
- READY / RUNNING / BLOCKED / DEAD states.
- A full saved interrupt frame per thread.
- Round-robin selection on each timer tick.
- Software vector 0x30 for voluntary yield, block and thread exit.

A thread that never calls yield() is still preempted by the APIC timer. Two such CPU-bound workers run concurrently in QEMU. The kernel remains single-core; interrupt disabling protects scheduler/IPC mutation from local interrupt re-entry, not from another CPU.

Current limitations: no priorities, no dynamic thread allocation, no per-CPU run queues, no idle thread, no stack reclamation and no SMP locking.

## 8. IPC under preemption

Each endpoint owns FIFO sender and receiver queues. Messages are transferred directly between blocked thread slots with no endpoint buffer. Sender/receiver queue operations are wrapped in irq-save/restore critical sections so the timer cannot preempt a partially mutated queue.

A queued thread must be BLOCKED. Queue head and tail must either both be null or both be non-null. Dequeue clears the link before a thread can be queued elsewhere.

The API still lacks capability checks, timeout/cancellation, priority inheritance and cross-core synchronization.

## 9. Physical and virtual memory

The physical allocator tracks at most 1 << 18 pages (1 GiB), using used and allocator-owned bitmaps. It validates Multiboot2 tags and reserves low memory, the kernel image and the Multiboot2 information block. It returns zeroed pages and rejects invalid/double frees.

The virtual-memory layer walks four levels, handles 1 GiB / 2 MiB / 4 KiB translation, splits a 2 MiB leaf before 4 KiB changes, and rejects writable+executable mappings. Kernel image permissions are:
- Header/prefix: read-only, NX.
- .text: read-only, executable.
- .rodata: read-only, NX.
- .data and .bss: writable, NX.

MMIO mappings use a dedicated helper that sets writable, PCD, PWT and NX at the 4 KiB leaf. Thread stacks allocated after VM initialization are also marked writable/NX when NX is available. The broad identity mapping outside the kernel image remains a bootstrap convenience. Page-table reclamation and address-space objects are not implemented.

## 10. QEMU integration validation

make test builds a test kernel with a debug-exit endpoint, then boots the same disk image in three CPU configurations:
- qemu64,+nx,+apic,-x2apic: xAPIC MMIO path.
- qemu64,+nx,+apic,+x2apic: x2APIC MSR path.
- qemu64,+nx,-apic: legacy 8259 PIC + PIT fallback.

The test-only BIOS sector loads the kernel image, fabricates a bounded Multiboot2 memory map and jumps to the real 32-bit kernel entry. QEMU validates the actual transition to long mode and runs the kernel.

The suite covers:
- Freestanding memory routines.
- PMM allocation, zero-fill and accounting.
- 4-level mapping, translation, protection, W^X and 2 MiB splitting.
- Kernel image RX/R-NX/RW-NX permissions.
- GDT/TSS descriptor, TSS selector, IST and APIC IDT vectors.
- ACPI MADT discovery and IOAPIC masking/ISA route programming.
- xAPIC and x2APIC timer calibration, periodic ticks and EOI path; plus PIC/PIT fallback timer ticks when CPUID hides APIC.
- External interrupt vector stub dispatch, handler registration/context, delivery accounting, and IOAPIC unmask guard.
- Spurious vector IDT dispatch without EOI.
- Timer-driven preemption and two non-yielding CPU-bound workers.
- Four synchronous IPC request/reply transactions.

The BIOS test shim is not a general-purpose bootloader and does not validate GRUB. The current Termux environment has not produced or booted a GRUB ISO.
