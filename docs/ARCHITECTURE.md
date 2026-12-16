# ukern architecture notes — M10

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
- 0xf0: DPL3 user syscall gate.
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

M6 adds typed endpoint capabilities for user-mode send/receive. Capability transfer as IPC metadata, timeouts, cancellation, priority inheritance and cross-core synchronization are not implemented.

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
- CPL3 task entry and exit, endpoint capability generation/attenuation/revocation, and table/slot capacity rejection.
- Capability-denied user receive, permitted user send, separate-capability receive, cross-page user-copy preflight and user message copyout.

The current QEMU test passes only when each profile prints `ALL M10 KERNEL SELF-TESTS PASSED` and exits through the debug-exit device.

## 11. Security and implementation limits

M4 initially verified distinct CR3 roots with CPL0 workers. M5 added CPL3 execution, M6 added typed endpoint capabilities and user-to-server IPC, and M7 added a bounded static ELF64 loader. M10 contains selected synchronous CPL3 exceptions, but this is not a safe general-purpose process boundary or a complete object-lifetime/device-capability model.

The kernel page-table root still carries the broad 1 GiB identity mapping; the implementation is single-core; PCID and SMP TLB shootdown are not implemented. Address-space and stack pools are fixed-size. GRUB ISO boot is not tested in the current Termux environment.


## M5: CPL3 execution

The scheduler enters user mode using CS=0x23 and SS=0x1b. User code and stack occupy distinct user pages (RX and RW/NX). The initial M5 user-mode smoke path used a DPL3 software-interrupt gate for `exit`. M6 replaces that early gate with dedicated vector `0xF0` and adds capability-checked endpoint send/receive. The scheduler still uses IRETQ frames and TSS.RSP0; there is no SYSCALL/SYSRET fast path, ELF64 loader, demand paging, or per-process user exception recovery.


## M5 verified user-mode path

The scheduler constructs an IRETQ frame with user CS=0x23 and SS=0x1b. Before
creating a user thread it verifies that the entry page is user-accessible and
executable, and that the stack top resolves to a user-writable, non-executable
page. TSS.RSP0 is set to the thread's guarded kernel stack before the return to
CPL3. IDT vector 0xF0 has DPL3 (type/attributes 0xee) and is reserved outside the
external device vector interval 0x50..0xEF. All external device interrupt
gates remain DPL0. The dispatcher checks saved CS.RPL=3 before syscall dispatch.

The initial M5 ABI had only `exit` (RAX=1, RDI=status). M6 extends it with
`endpoint_send` (RAX=2) and `endpoint_recv` (RAX=3). A send/receive may block; the
trap frame remains on the thread kernel stack and the thread resumes through the
normal scheduler. Exit marks the thread dead and never returns to the terminated
user stream. Stack reclamation is deferred until execution has moved to another
kernel stack; the address space is destroyed only after the thread reference is
gone. QEMU tests cover xAPIC, x2APIC and legacy PIC/PIT profiles.

At the M5 stage this was not a complete user process ABI: there was no ELF
loader, syscall fast path, per-process exception recovery, or SMP TLB shootdown.
M6 later added range- and permission-checked copyin/copyout helpers. M7 adds a
bounded static ELF64 loader, but a malformed user program can still panic the
kernel because per-process fault recovery remains absent.

## M6: capability-checked user IPC

### Capability representation

A capability table has 16 slots and the kernel has a fixed pool of 32 tables. Each handle encodes `(generation << 32) | slot`. A slot stores its object pointer, object type, rights, generation, and optional parent table/slot/generation. Generation increments on revoke and table destruction; a stale handle cannot resolve after reuse.

The implemented object type is `CAP_TYPE_ENDPOINT`. Rights are `SEND`, `RECV`, and `GRANT`. `cap_derive` requires `GRANT` on the source and rejects any requested right not present in the source. A derived slot records its direct parent. Lookup recursively validates the full ancestor chain, object identity, and rights attenuation. Revocation is therefore transitive at lookup time without eagerly scanning all tables. The implementation bounds ancestry traversal to 16 levels; longer or cyclic chains fail closed.

Capability tables are attached to user threads and destroyed during deferred thread reaping, after the thread is no longer current. Endpoint objects remain kernel-owned; capability revocation does not free the endpoint object itself.

### User syscall ABI

Vector `0xF0` is dedicated to syscalls and is outside the external device vector interval `0x50..0xEF`. The IDT gate is DPL3. The syscall dispatcher requires the saved CS RPL to be 3.

- `RAX=1`: exit; `RDI` is the status.
- `RAX=2`: endpoint send; `RDI` is a generation-bearing capability handle and `RSI` points to a user `msg_t`.
- `RAX=3`: endpoint receive; same argument convention, with the message copied out to the user buffer.

Denied capability lookup returns `-13`; invalid user memory returns `-14`; unknown syscall numbers return `-38`. A send or receive may block using the existing scheduler and zero-buffer rendezvous queue. The trap frame remains on the blocked thread's guarded kernel stack and resumes when that thread is scheduled again.

### User-memory copy rules

`vm_copy_from_user` and `vm_copy_to_user` validate the entire address interval against the configured user VA region, translate each covered page using the target address-space root, require effective U/S permission, and require W permission for copyout. Copies are split at page boundaries and reject physical addresses outside the current 1 GiB identity-mapped physical window. The implementation uses a local interrupt-disabled critical section; this is not an SMP-safe VM locking scheme.

### QEMU verification

The M6 user smoke task first attempts receive using a SEND-only endpoint capability and must receive `-EACCES`. It then sends a request to a kernel endpoint server. The server validates the request and sends a transformed reply. The user task receives that reply using a separate RECV-only capability, then exits with status `0x55`. The test verifies the reply was copied into user memory, the denied-call counter incremented once, the server observed the expected request, the capability lineage/revocation checks passed, and the user address space and CSpace are reclaimed.

The matrix runs with xAPIC, x2APIC, and legacy PIC/PIT. Success is marked by `ALL M10 KERNEL SELF-TESTS PASSED`.

### M6 baseline limits, updated by M7

Only endpoint capabilities are implemented; memory and IRQ capability types are not. Capability transfer is kernel-provisioned rather than carried as IPC metadata. No endpoint close/cancellation/timeout exists. The CSpace is per-thread rather than shared by a process group. M6 itself had no ELF loader; M7 adds static `ET_EXEC` only. Dynamic ELF loading, relocations, syscall fast entry, complete exception policy, signal delivery, process restart, SMP locks, and TLB shootdown remain future work. Unsupported user exceptions and kernel faults can still panic the kernel; this is not a production security boundary.


## M7: bounded static ELF64 user applications

### Supported ELF profile

The kernel accepts little-endian ELF64 `ET_EXEC` files for `EM_X86_64`. It bounds the program-header table to 16 entries, rejects truncated/out-of-range metadata and arithmetic overflow, and validates that each `PT_LOAD` has a nonzero memory size, `p_filesz <= p_memsz`, readable permissions, supported `PF_R/PF_W/PF_X` flags, matching page/segment alignment, a file-backed region inside the file, and a user virtual range inside the reserved application window. File-backed segment bytes may not overlap the ELF or program-header metadata. PT_LOAD page ranges may not overlap; shared-page segments are deliberately unsupported.

The entry point must lie inside a loadable executable segment. W+X is rejected. `PT_INTERP`, `PT_DYNAMIC`, and `PT_TLS` are rejected; unknown non-loadable program-header types are ignored. This is a static fixed-address loader, not a dynamic ELF runtime.

### PT_LOAD mapping and BSS

The loader creates one owned user mapping per page-rounded load segment. Effective permissions are taken from the ELF program-header flags: executable text is RX, read-only constants are R/NX, and writable state is RW/NX. The PMM returns zero-filled pages, so the `p_memsz - p_filesz` portion naturally forms a zero-initialized BSS tail. Segment file bytes are copied through the kernel's identity-mapped physical window. If mapping or copying fails after allocation, all pages created by the current load attempt are unmapped and returned to PMM.

The implementation caps the loaded image at 256 4 KiB pages. The user image base is above the low reserved region and the upper image boundary is kept separate from the user stack.

### Initial user stack and runtime entry

M7 maps four RW/NX user stack pages at the top of the user VA range and leaves the immediately lower page unmapped as a guard. The stack builder copies NUL-terminated argument strings and creates a System V-style initial stack containing `argc`, `argv[]`, its NULL terminator, an empty `envp`, and a minimal auxiliary vector (`AT_PAGESZ`, `AT_ENTRY`, `AT_NULL`). The resulting stack pointer is 16-byte aligned. It accepts at most eight arguments, each shorter than 128 bytes, with at most 512 total string bytes.

The bundled static user ELF is built from `user/start.S` and `user/main.c`. `_start` consumes `argc/argv`, invokes `user_main`, and uses syscall 1 to exit. The current test app receives generation-bearing SEND and RECV endpoint handles and a user result-buffer address through `argv`. It verifies its `.rodata`, initialized `.data`, and zero-initialized `.bss`, then runs the M6 capability-checked IPC round trip from CPL3.

### Loader and runtime verification

The QEMU integration test checks rejection of a truncated program image, bad ELF magic, a W+X load segment, and overlapping PT_LOAD pages. Each rejection must leave PMM free-page accounting unchanged. A valid image is then loaded and checked for RX, R/NX, and RW/NX mappings, BSS zeroing, user stack mapping, and unmapped guard pages. The actual ELF program is entered through the scheduler's IRETQ path, consumes its arguments, tests denied receive rights, sends and receives a kernel IPC message, writes the returned message to user memory, and exits with status `0x55`.

The test-only BIOS harness now reads the kernel image in chunks of at most 120 sectors into a 512 KiB staging window. It remains a QEMU-only loader and does not prove GRUB or UEFI boot.

### M7 limits

The loader supports only fixed-address static `ET_EXEC`. It does not process relocations, `ET_DYN`, PIE, dynamic interpreters, TLS, or shared libraries. There is no VFS or file-backed demand paging; the sample ELF is embedded in the kernel image for the integration test. Unexpected user exceptions/page faults still panic the kernel. M7 is a verified loader and execution milestone, not a complete process environment or production security boundary.


## 12. M8/M9 read-only CPIO initramfs and external Multiboot2 module

### Archive build and parser contract

The cross-build produces `.build/user/user.elf`. `tools/mkinitramfs.py` packages it as `bin/init` with `etc/motd` and required parent directories in deterministic CPIO `newc` format. `tools/check_initramfs.py` independently validates the archive. The kernel parser accepts `070701` only and validates the 110-byte header, all thirteen hexadecimal fields, zero `c_check`, filename termination, 4-byte alignment, payload bounds, entry types, canonical relative paths, duplicate names, entry limit and `TRAILER!!!` termination.

The parser is read-only and allocation-free. Its limits are 4 MiB per archive, 64 non-trailer entries and 255 bytes per path. Regular files and directories are supported; symlinks, hard-link semantics, devices, sockets, FIFOs, `070702` CRC archives, archive mutation, directory enumeration and file descriptors are not. `initramfs_lookup()` accepts canonical absolute or relative paths and returns a borrowed pointer into the mounted archive for regular files.

### External module handoff

M9 removes `arch/x86_64/initramfs_blob.S` and all archive bytes from the kernel's `.rodata`. The Multiboot2 bootloader supplies a type-3 module tag whose command line is exactly `initramfs`. `pmm_init()` bounds the tag and name, rejects empty/reversed/out-of-window ranges, verifies that the complete module lies in a usable type-1 memory-map region, rejects overlap with the kernel image, the MBI, or another module, and reserves every physical page intersecting the module before `pmm_alloc()` is enabled. The implementation stores at most eight modules and 63 command-line bytes per module.

The kernel then mounts the archive by its physical start/end range, looks up `/etc/motd` and `/bin/init`, checks the expected metadata and contents, and passes the ELF bytes to the existing M7 loader. The archive remains physically resident and read-only for the lifetime of this prototype. There is no unmount or module release path.

### QEMU test boot chain

The local BIOS test uses a 512-byte first-stage sector and a fixed four-sector second stage loaded at `0x8000`. Stage two reads the kernel and archive from separate disk extents, using EDD transfers bounded by both the 120-sector request cap and the next 64 KiB DMA boundary. It copies the kernel to 1 MiB and the archive to 2 MiB, then builds a Multiboot2 information block at `0x6000` containing a memory-map tag, the `initramfs` module tag and an end tag. The kernel receives the standard Multiboot2 magic and MBI pointer.

This harness proves kernel-side module parsing and reservation using a synthetic memory map. It is not GRUB and does not validate firmware-provided memory-map edge cases. The `make iso` target now includes `module2 /boot/initramfs.cpio initramfs`; GRUB ISO boot remains unverified because `grub-mkrescue` is unavailable in the current environment. UEFI and physical hardware remain unverified.

## 13. M9 user-process ownership and reclamation

### Process model

The fixed process table contains up to sixteen process objects. Each object has a monotonic identifier, name, state (`READY`, `RUNNING`, `BLOCKED`, `EXITED`), one owned `vm_space_t`, one main-thread pointer and an exit status. `process_adopt_user()` accepts only a ready CPL3 thread whose address space matches the supplied valid VM space and whose per-thread capability table exists. The process is attached to that thread; the scheduler updates its lifecycle state as the thread is scheduled or blocked.

The process layer is intentionally one-main-thread-only. There is no thread group, parent/child relationship, process creation syscall, fork/exec, wait, signals, file descriptors, shared VM, or multi-thread termination accounting. Thread slots remain the scheduler's own fixed registry; reaping a process slot does not recycle a thread registry slot.

### Exit and deferred destruction

The user exit syscall records the status and marks the process `EXITED`, then marks the thread dead and enters the scheduler. It does not free the active kernel stack or page tables. After switching to another thread, the scheduler reclaims the dead thread's guarded kernel stack and capability table. `process_reap_exited()` then verifies that the main thread is not current, is dead, has no stack/frame/capability table remaining, no live thread references the address space, and that the address space is not active. Only then does it destroy the user page-table tree, detach the thread and clear the process slot.

The QEMU test checks ownership at creation, retained `EXITED`/status `0x55` after stack and CSpace cleanup, and final reaping with the address-space root and process slot released. This is a bounded lifecycle demonstrator, not a hardened concurrent process manager.

### M9 limits, updated by M10

The kernel still uses fixed-size static tables and runs on one CPU. M10 contains a bounded set of synchronous CPL3 exceptions for process-owned threads; it does not recover kernel faults, NMI, double fault, machine check, reserved vectors, or unsupported virtualization exceptions. There is no signal delivery, core dump, restart policy, exception upcall, SMP synchronization, or complete security boundary. The boot module has no cryptographic authenticity check. Physical tracking and identity mapping are limited to the first 1 GiB. The BIOS test does not replace GRUB/UEFI validation.
