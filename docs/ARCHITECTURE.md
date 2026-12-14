# ukern architecture notes — M5

## 1. Boot and shared kernel map

The production entry point follows Multiboot2. The 32-bit entry preserves the Multiboot2 magic and information pointer, clears BSS, checks long-mode support, builds a four-level root, enables PAE/LME/NXE when available, then enters long mode.

Bootstrap paging identity-maps the first 1 GiB using 2 MiB leaves. M4 retains this map as a shared supervisor-only kernel mapping. The physical allocator also tracks at most 1 GiB. Removing the bootstrap identity map and building a higher-half direct map are future work.

`vm_init()` records the kernel CR3 and PML4 root. Every address-space root is a copy of this root, except PML4 slot 1, which is reserved for that address space's private user mapping subtree. The existing APIC, IOAPIC, kernel image, kernel stacks, and bootstrap identity mappings remain supervisor mappings shared through the lower-level page-table branches.

## 2. GDT, TSS, IST and guarded kernel stacks

The GDT selectors remain:
- 0x08 kernel code
- 0x10 kernel data
- 0x18 user data
- 0x20 user code
- 0x28 64-bit TSS descriptor

The TSS is loaded with `ltr 0x28`. The scheduler changes RSP0 to the selected thread's kernel-stack top before returning the interrupt frame. IST1 is reserved for Double Fault and IST2 for NMI.

Each normal thread receives one physical stack page mapped in a shared supervisor virtual stack arena. The arena uses three-page slots: an unmapped lower guard page, one RW/NX stack page, and an unmapped upper guard page. The first stack page is mapped at `0x40001000`; subsequent slots are separated by three pages. The physical backing page is tracked separately from its virtual address.

When a thread becomes DEAD, its stack is not freed while executing on it. The scheduler switches to another thread first, then reclaims the old stack at a subsequent trap. At the end of the integration test, the kernel reaps all dead non-current stacks and checks physical-page accounting.

This implementation has 32 fixed stack slots. NX is required for the guarded stack allocator in M4; a CPU without NX cannot use this path yet.

## 3. Long-mode interrupt frame and vectors

The normalized ISR frame contains all general registers plus vector, error code, RIP, CS, RFLAGS, RSP and SS. The common stub calls `trap_dispatch`, restores the selected frame and returns with `iretq`.

Assigned vectors:
- 0–31: architectural CPU exceptions.
- 0x20–0x2f: legacy PIC vectors.
- 0x30: software reschedule.
- 0x31: Local APIC periodic timer.
- 0x50–0xef: external interrupt vectors.
- 0xff: Local APIC spurious vector.

M4 retains all M3 ACPI/APIC handling. External device inputs remain masked by default; a handler must be registered before an IOAPIC route may be unmasked.

## 4. ACPI platform discovery

Firmware discovery searches the EBDA and legacy BIOS window for the RSDP, validates checksums, follows RSDT/XSDT and selects the MADT. It extracts the Local APIC address, IOAPIC descriptors and ISA interrupt source overrides.

Physical table access is bounded to the first 1 GiB identity map. The RSDP is not obtained from UEFI configuration tables. This is a minimal platform discovery implementation, not a full ACPI subsystem.

## 5. Local APIC, IOAPIC and timer

The Local APIC driver selects xAPIC MMIO or x2APIC MSR access according to CPUID. In xAPIC mode the Local APIC page and IOAPIC pages are mapped uncached. The timer is calibrated with PIT channel 2 and runs at 100 Hz in tests. If APIC is hidden, the existing 8259 PIC/PIT path is used.

IOAPIC redirection entries start masked. Generic GSI routing checks the vector range and handler registry before unmasking. The selector/window pair and redirection high/low writes are protected from local interrupt preemption. Device drivers, MSI/MSI-X and user-server IRQ delivery remain future work.

## 6. Address-space layout and ownership

### User virtual range

M4 reserves exactly one PML4 slot for private user mappings:

    VM_USER_BASE  = 0x0000008000000000
    VM_USER_LIMIT = 0x0000010000000000

This is the 512 GiB range covered by PML4 index 1. A mapping request outside this range, not page-aligned, lacking `VM_USER`, or requesting writable+executable permissions is rejected.

### Root creation and shared mappings

`vm_space_create()` allocates a root page, copies the kernel PML4, and clears slot 1. Thus each space gets independent lower page tables under slot 1, but keeps the kernel's supervisor entries. This design makes interrupt handlers, kernel text/data, APIC mappings and guarded kernel stacks accessible after CR3 changes while preserving supervisor-only access from CPL3. New supervisor PML4 branches are created in the master kernel root and propagated to every live address-space root; pruning an empty shared branch clears it in all roots before its tables are freed.

The root pool holds 16 spaces. `vm_space_switch(space)` writes the selected root to CR3; `vm_space_switch(NULL)` restores the kernel root. PCID is disabled, so CR3 writes flush non-global TLB entries. A switch counter is maintained for tests.

### User page lifecycle

- `vm_space_map_new()` allocates a zeroed physical page, builds missing private page-table levels, and installs a user leaf with requested RW/NX/execute flags.
- `vm_space_protect()` changes a present user leaf and retains the W^X rule.
- `vm_space_translate()` walks the specified root without switching CR3. Reported permissions are the effective permissions: writable and user bits are ANDed across all paging levels, while NX is effective if any level has NX set.
- `vm_space_unmap()` clears the user leaf, invalidates the translation if the space is active, frees its physical page and prunes empty PT/PD/PDPT levels.
- `vm_space_destroy()` refuses to destroy the active space or a space still referenced by a non-DEAD scheduler thread. It reclaims all remaining user frames, private page tables and the root.

Public VM mapping, protection, unmapping, address-space lifecycle and CR3-switch operations are wrapped in nested-safe irq-save/restore critical sections. This prevents the local preemptive timer from observing a half-mutated page-table tree or an inconsistent `active_space`/CR3 pair. If a page-table walk fails after allocating only part of a hierarchy, empty PT/PD/PDPT levels are pruned before returning. This is local-CPU interrupt exclusion, not an SMP lock.

The current allocator tracks page ownership and rejects double frees. M4's QEMU self-test checks that the free-page count returns to the expected baseline after space destruction and stack reaping.

## 7. Scheduler and address-space switching

Thread descriptors now contain:
- physical kernel-stack backing page and virtual stack address;
- an optional `vm_space_t *` owner (`NULL` means the kernel root);
- the complete saved interrupt frame and normal scheduler state.

Before returning an interrupt frame, the scheduler updates TSS.RSP0 and switches to the next thread's CR3. Two CPU-bound workers remain in the kernel space. Two additional test workers use different address spaces but read the same user virtual address. Their expected 64-bit values are stored in different physical frames; both loops deliberately avoid `yield()`. If CR3 is not switched on timer preemption, one worker observes the other worker's value and panics.

Dead thread stacks are reclaimed only after the scheduler has moved to a different stack. Address spaces count live scheduler references; destroy is rejected until all referencing threads are DEAD.

The scheduler remains single-core and uses a fixed registry of 32 threads. There are no priorities, per-CPU queues, idle task or SMP locks. The VM irq-save critical sections protect only against local interrupt preemption; they do not provide cross-core mutual exclusion.

## 8. IPC under preemption

IPC remains synchronous, zero-buffer rendezvous with FIFO sender/receiver wait queues. Queue mutation uses irq-save/restore protection. The M4 test retains four request/reply exchanges while the APIC timer preempts normal and address-space workers.

Capabilities, timeouts, cancellation, priority inheritance and cross-core synchronization are not implemented.

## 9. Physical and virtual memory

The PMM uses used and allocator-owned bitmaps over the first 1 GiB. It reserves low memory, the kernel image and the Multiboot2 information block, zeroes new pages and rejects invalid/double frees.

The VM layer supports four-level walks, 1 GiB/2 MiB/4 KiB translation, 2 MiB split, W^X, NX and uncached MMIO leaves. The kernel image has RX text, read-only/NX header and rodata, and RW/NX data/BSS. Private user mappings are restricted to PML4 slot 1. Kernel mappings remain supervisor-only in every address-space root.

The current implementation does not remove the first-1-GiB identity map. It does not implement per-process physical-memory accounting, page sharing/COW, swap, lazy demand paging, user guard-page growth or general-purpose VMAs.

## 10. QEMU integration validation

`make test` boots the same test disk in three CPU profiles:
- `qemu64,+nx,+apic,-x2apic`: xAPIC MMIO.
- `qemu64,+nx,+apic,+x2apic`: x2APIC MSR.
- `qemu64,+nx,-apic`: legacy 8259 PIC + PIT fallback.

The test-only BIOS loader fabricates a minimal Multiboot2 information block and jumps to the real 32-bit kernel entry. It does not validate GRUB or a real firmware memory map.

The suite covers:
- Multiboot2 header, ELF64 x86-64 layout and freestanding memory primitives.
- PMM allocation/zeroing/accounting and existing kernel image page protections.
- Existing APIC/IOAPIC, external IRQ registration, EOI, timer preemption and PIC/PIT fallback.
- Guarded kernel stacks, TSS.RSP0 and stack physical/virtual translation.
- Independent CR3 roots with the same user VA mapped to different frames.
- Effective U/RW/NX permission checks, W^X and private user-range validation.
- Shared supervisor mapping visibility across roots, including a new PML4 branch created after cloning and a branch removal propagated to every root.
- Timer-driven switching between two address-space workers, plus CR3 switch count.
- Live-thread address-space destroy rejection, empty page-table pruning, recursive space teardown, stack reclamation and PMM free-page accounting.
- Four synchronous IPC request/reply transactions.

The QEMU test passes only when each profile prints `ALL M5 KERNEL SELF-TESTS PASSED` and exits through the debug-exit device.

## 11. Security and implementation limits

M4 initially verified distinct CR3 roots with CPL0 workers. M5 adds a real CPL3 smoke task and one exit syscall, but this still does not constitute a safe general-purpose process boundary: there is no ELF loader, validated user-pointer copying, per-process fault recovery, or capability-controlled IPC.

The kernel page-table root still carries the broad 1 GiB identity mapping; the implementation is single-core; PCID and SMP TLB shootdown are not implemented. Address-space and stack pools are fixed-size. GRUB ISO boot is not tested in the current Termux environment.


## M5: CPL3 execution

The scheduler enters user mode using CS=0x23 and SS=0x1b. User code and stack occupy distinct user pages (RX and RW/NX). IDT vector 0x80 is DPL3 (0xee); the handler verifies saved CS RPL=3. The only syscall is exit: RAX=1, RDI=status. It marks the task dead and schedules a kernel context before reclaiming its address space. Limitations: no SYSCALL/SYSRET fast path, ELF64 loader, demand paging, copyin/copyout, user exception recovery, SMP or TLB shootdown. The test payload is a fixed position-independent machine-code smoke test.


## M5 verified user-mode path

The scheduler constructs an IRETQ frame with user CS=0x23 and SS=0x1b. Before
creating a user thread it verifies that the entry page is user-accessible and
executable, and that the stack top resolves to a user-writable, non-executable
page. TSS.RSP0 is set to the thread's guarded kernel stack before the return to
CPL3. IDT vector 0x80 has DPL3 (type/attributes 0xee); all other external device
interrupt gates remain DPL0. The dispatcher handles 0x80 before the generic
external-vector range and checks saved CS.RPL=3.

The current syscall ABI is intentionally tiny: RAX=1 means exit and RDI carries
the status. The syscall marks the current thread dead and returns through the
normal scheduler, never back to the terminated user instruction stream. Stack
reclamation is deferred until execution has moved to another kernel stack; the
address space is destroyed only after the thread reference is gone. QEMU tests
run this path in xAPIC, x2APIC and legacy PIC/PIT profiles.

This is not a complete user process ABI. There is no ELF loader, syscall fast
path, validated user-pointer copying, per-process exception recovery, capability
model, or SMP TLB shootdown. A malformed user program can still panic the kernel.
