# ukern architecture notes — M2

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

The current tests inspect the TSS selector, RSP0, IST pointers, I/O-map limit and IDT IST assignments. They do not deliberately trigger a fatal Double Fault or NMI.

## 3. Long-mode interrupt frame and context switching

The ISR stubs normalize each vector to a frame consumed by trap_dispatch. The C structure contains:

    r15 ... r8
    rdi rsi rbp rbx rdx rcx rax
    vector
    error_code
    rip
    cs
    rflags
    rsp
    ss

The final RSP/SS pair is part of the 64-bit IRETQ frame. Keeping these fields is essential when restoring a saved frame for a different kernel thread. Initial thread frames synthesize the same layout, including a valid restored stack pointer and SS selector.

The common ISR saves all general-purpose registers, aligns the temporary C call stack, and calls trap_dispatch. The dispatcher returns the frame to restore. The assembly sets RSP to that frame, restores registers and executes iretq. Timer IRQ and software reschedule therefore use one context representation; the old callee-saved-only context switch is no longer used.

## 4. PIC and PIT timer

The 8259 PIC is remapped:
- Master IRQs: vectors 0x20–0x27.
- Slave IRQs: vectors 0x28–0x2f.

All legacy IRQ lines are masked except IRQ0. PIT channel 0 runs at 100 Hz (approximately a 10 ms scheduling quantum). IRQ0 increments the monotonic tick counter, acknowledges the master PIC and enters the scheduler.

This is an intentionally conservative M2 baseline. It demonstrates hardware-driven preemption, not the final interrupt design for a modern PC. Local APIC, IOAPIC, APIC timer calibration, MSI/MSI-X routing and SMP interrupt delivery are future work.

## 5. Preemptive scheduler

The scheduler uses:
- A fixed registry of 32 thread descriptors.
- A circular thread list.
- READY / RUNNING / BLOCKED / DEAD states.
- A full saved interrupt frame per thread.
- Round-robin selection on each PIT tick.
- Software vector 48 for voluntary yield, block and thread exit.

A thread that never calls yield() is still preempted by the timer. Two such CPU-bound workers run concurrently in the QEMU test. The tests verify both workers make progress and the scheduler records actual timer-driven switches.

The kernel remains single-core. Interrupts are disabled around scheduler/IPC queue mutations. UART output is also serialized by keeping interrupts disabled during kprintf.

Current limitations: no priorities, no dynamic thread allocation, no per-CPU run queues, no idle thread, no stack reclamation and no SMP locking.

## 6. IPC under preemption

Each endpoint owns FIFO sender and receiver queues. Messages are transferred directly between blocked thread slots with no endpoint buffer. Sender/receiver queue operations are wrapped in irq-save/restore critical sections so the timer cannot preempt a partially mutated queue.

A queued thread must be BLOCKED. Queue head and tail must either both be null or both be non-null. Dequeue clears the link before a thread can be queued elsewhere.

The API still lacks capability checks, timeout/cancellation, priority inheritance and cross-core synchronization.

## 7. Physical and virtual memory

The physical allocator tracks at most 1 << 18 pages (1 GiB), using used and allocator-owned bitmaps. It validates Multiboot2 tags and reserves low memory, the kernel image and the Multiboot2 information block. It returns zeroed pages and rejects invalid/double frees.

The virtual-memory layer walks four levels, handles 1 GiB / 2 MiB / 4 KiB translation, splits a 2 MiB leaf before 4 KiB changes, and rejects writable+executable mappings. Kernel image permissions are:
- Header/prefix: read-only, NX.
- .text: read-only, executable.
- .rodata: read-only, NX.
- .data and .bss: writable, NX.

Thread stacks allocated after VM initialization are also marked writable/NX when NX is available. The broad identity mapping outside the kernel image remains a bootstrap convenience. Page-table reclamation and address-space objects are not implemented.

## 8. QEMU integration validation

make test builds a test kernel with a debug-exit endpoint. The test-only BIOS sector loads the kernel image, fabricates a bounded Multiboot2 memory map and jumps to the real 32-bit kernel entry. QEMU validates the actual transition to long mode and runs the kernel.

The test suite includes:
- Freestanding memory routines.
- PMM allocation, zero-fill and accounting.
- 4-level mapping, translation, protection, W^X and 2 MiB splitting.
- Kernel image RX/R-NX/RW-NX permissions.
- GDT/TSS descriptor, TSS selector and IST configuration.
- Timer IRQs, repeated context switches and two CPU-bound workers that do not yield.
- Four synchronous IPC request/reply transactions under timer preemption.

The BIOS test shim is not a general-purpose bootloader and does not validate GRUB. The current Termux environment has not produced or booted a GRUB ISO.
