#include "ukern.h"

#define MAX_THREADS 32
#define RESCHEDULE_VECTOR 48

extern u8 boot_stack_top[];

static thread_t threads[MAX_THREADS];
static u32 thread_count;
static thread_t *cur;
static u64 context_switches;
static u64 preempt_switches;
static thread_t *reap_pending;
static u64 user_exit_count, user_last_status, user_denied_count;
static u64 user_fault_count;

thread_t *current(void) {
    return cur;
}

u32 sched_thread_count(void) {
    return thread_count;
}

u64 sched_switch_count(void) {
    return context_switches;
}

u64 sched_preempt_count(void) {
    return preempt_switches;
}

void sched_init(void) {
    memset(threads, 0, sizeof(threads));
    thread_count = 1;
    context_switches = 0;
    preempt_switches = 0;
    reap_pending = NULL; user_exit_count = 0; user_last_status = 0;
    user_fault_count = 0; user_denied_count = 0;
    if (!vm_space_switch(NULL))
        panic("cannot activate kernel address space during scheduler init");

    cur = &threads[0];
    cur->id = 0;
    cur->name = "boot";
    cur->state = T_RUNNING;
    cur->next_all = cur;

    kprintf("sched: interrupt-frame round robin initialized (max=%u)\n",
            MAX_THREADS);
}

static thread_t *find_next_ready(thread_t *from) {
    thread_t *t = from->next_all;
    while (t != from) {
        if (t->state == T_READY) return t;
        t = t->next_all;
    }
    return from->state == T_READY ? from : NULL;
}

static void reap_thread_stack(thread_t *t) {
    if (!t || t == cur || t->state != T_DEAD || !t->stack_va)
        return;
    if (!vm_kernel_stack_free(t->stack_pa, t->stack_va))
        panic("cannot reclaim dead thread %u kernel stack", t->id);
    if (t->caps) {
        if (!cap_table_destroy(t->caps))
            panic("cannot reclaim dead thread %u capability table", t->id);
        t->caps = NULL;
    }
    t->stack_pa = 0;
    t->stack_va = 0;
    t->frame = NULL;
}

static trapframe_t *schedule_from_frame(trapframe_t *frame, bool timer_preempt) {
    if (!cur || !frame) panic("scheduler received invalid interrupt frame");

    /* A previous dead thread is no longer executing on its stack at this trap. */
    if (reap_pending && reap_pending != cur) {
        thread_t *old = reap_pending;
        reap_pending = NULL;
        reap_thread_stack(old);
    }

    thread_t *previous = cur;
    previous->frame = frame;

    if (timer_preempt && previous->state == T_RUNNING) {
        previous->state = T_READY;
        process_thread_ready(previous->process);
    }

    thread_t *next = find_next_ready(previous);
    if (!next)
        panic("scheduler deadlock: no runnable thread (from %s)", previous->name);

    next->state = T_RUNNING;
    process_thread_running(next->process);
    tss_set_kernel_stack(next->id == 0
        ? (u64)boot_stack_top
        : next->stack_va + PAGE_SIZE);

    if (next != previous) {
        ++context_switches;
        if (timer_preempt) ++preempt_switches;
        cur = next;
    }

    if (!vm_space_switch(next->space))
        panic("cannot switch to thread %u address space", next->id);

    if (previous->state == T_DEAD)
        reap_pending = previous;

    return next->frame;
}

trapframe_t *sched_reschedule(trapframe_t *frame) {
    return schedule_from_frame(frame, false);
}

trapframe_t *sched_timer_tick(trapframe_t *frame) {
    return schedule_from_frame(frame, true);
}

void yield(void) {
    if (!cur || cur->state != T_RUNNING)
        panic("yield from non-running thread");

    u64 flags = irq_save();
    cur->state = T_READY;
    process_thread_ready(cur->process);
    __asm__ volatile("int $48" ::: "memory");
    irq_restore(flags);
}

void block(void) {
    if (!cur || cur->state != T_RUNNING)
        panic("block from non-running thread");

    u64 flags = irq_save();
    cur->state = T_BLOCKED;
    process_thread_blocked(cur->process);
    __asm__ volatile("int $48" ::: "memory");
    irq_restore(flags);
}

void unblock(thread_t *t) {
    if (!t) panic("unblock with NULL thread");
    u64 flags = irq_save();
    if (t->state != T_BLOCKED)
        panic("invalid unblock operation for thread %u", t->id);
    t->state = T_READY;
    process_thread_ready(t->process);
    irq_restore(flags);
}

static NORETURN void thread_exit(void) {
    (void)irq_save();
    if (!cur || cur->state != T_RUNNING)
        panic("invalid thread exit state");
    cur->state = T_DEAD;
    __asm__ volatile("int $48" ::: "memory");
    panic("dead thread %u resumed", cur ? cur->id : 0xffffffffU);
}

static NORETURN void thread_trampoline(void) {
    thread_t *self = current();
    if (!self || !self->fn) panic("invalid thread trampoline");
    self->fn(self->arg);
    thread_exit();
}

thread_t *thread_create_in_space(const char *name, void (*fn)(void *),
                                 void *arg, vm_space_t *space) {
    if (!cur || !fn || !name)
        panic("invalid thread_create_in_space arguments");

    u64 flags = irq_save();
    if (space && !vm_space_valid(space))
        panic("thread references an invalid address space");
    if (thread_count >= MAX_THREADS)
        panic("thread table exhausted");

    u64 stack_pa = 0, stack_va = 0;
    if (!vm_kernel_stack_alloc(&stack_pa, &stack_va))
        panic("cannot allocate guarded kernel stack");

    thread_t *t = &threads[thread_count];
    memset(t, 0, sizeof(*t));
    t->id = thread_count++;
    t->name = name;
    t->fn = fn;
    t->arg = arg;
    t->stack_pa = stack_pa;
    t->stack_va = stack_va;
    t->space = space;
    t->state = T_READY;

    /* Build the IRETQ frame on the dedicated virtual stack, with an unmapped
       guard page on either side. Its backing frame remains allocator-owned. */
    u64 stack_top = stack_va + PAGE_SIZE;
    u64 *sp = (u64 *)stack_top;
    *--sp = 0;                    /* fake return address */
    *--sp = 0x10;                 /* SS */
    *--sp = stack_top - sizeof(u64);
    *--sp = 0x202;                /* RFLAGS: reserved bit + IF */
    *--sp = 0x08;                 /* kernel CS */
    *--sp = (u64)thread_trampoline;
    *--sp = 0;                    /* synthetic error code */
    *--sp = RESCHEDULE_VECTOR;
    *--sp = 0;                    /* RAX */
    *--sp = 0;                    /* RCX */
    *--sp = 0;                    /* RDX */
    *--sp = 0;                    /* RBX */
    *--sp = 0;                    /* RBP */
    *--sp = 0;                    /* RSI */
    *--sp = 0;                    /* RDI */
    *--sp = 0;                    /* R8 */
    *--sp = 0;                    /* R9 */
    *--sp = 0;                    /* R10 */
    *--sp = 0;                    /* R11 */
    *--sp = 0;                    /* R12 */
    *--sp = 0;                    /* R13 */
    *--sp = 0;                    /* R14 */
    *--sp = 0;                    /* R15 */
    t->frame = (trapframe_t *)sp;

    t->next_all = cur->next_all;
    cur->next_all = t;

    if (t->frame->rip != (u64)thread_trampoline ||
        t->frame->cs != 0x08 || t->frame->ss != 0x10 ||
        t->frame->rsp != stack_top - sizeof(u64))
        panic("invalid initial IRETQ frame for thread %u", t->id);

    kprintf("sched: created thread %u (%s), stack=%lx va=%lx space=%s\n",
            t->id, t->name, t->stack_pa, t->stack_va,
            space ? "private" : "kernel");
    irq_restore(flags);
    return t;
}

thread_t *thread_create_user(const char *name, vm_space_t *space,
                             u64 entry, u64 user_stack) {
    u64 entry_flags = 0, stack_flags = 0;
    if (!cur || !name || !space || !vm_space_valid(space) ||
        entry < VM_USER_BASE || entry >= VM_USER_LIMIT ||
        user_stack <= VM_USER_BASE || user_stack > VM_USER_LIMIT ||
        (user_stack & 0xf) ||
        !vm_space_translate(space, entry, NULL, &entry_flags) ||
        !(entry_flags & VM_USER) || !(entry_flags & VM_EXEC) ||
        !vm_space_translate(space, user_stack - 1, NULL, &stack_flags) ||
        !(stack_flags & VM_USER) || !(stack_flags & VM_WRITE) ||
        (stack_flags & VM_EXEC))
        return NULL;

    u64 flags = irq_save();
    if (thread_count >= MAX_THREADS) {
        irq_restore(flags);
        return NULL;
    }

    u64 stack_pa = 0, stack_va = 0;
    if (!vm_kernel_stack_alloc(&stack_pa, &stack_va)) {
        irq_restore(flags);
        return NULL;
    }

    thread_t *t = &threads[thread_count];
    memset(t, 0, sizeof(*t));
    t->id = thread_count++;
    t->name = name;
    t->stack_pa = stack_pa;
    t->stack_va = stack_va;
    t->space = space;
    t->state = T_READY;
    if (!cap_table_create(&t->caps)) {
        t->state = T_DEAD;
        (void)vm_kernel_stack_free(stack_pa, stack_va);
        --thread_count;
        irq_restore(flags);
        return NULL;
    }

    u64 *sp = (u64 *)(stack_va + PAGE_SIZE);
    *--sp = 0x1b;                 /* user SS (GDT user data | RPL3) */
    *--sp = user_stack;
    *--sp = 0x202;                /* IF, reserved bit */
    *--sp = 0x23;                 /* user CS (GDT user code | RPL3) */
    *--sp = entry;
    *--sp = 0;                    /* synthetic error code */
    *--sp = RESCHEDULE_VECTOR;
    for (u32 i = 0; i < 15; ++i) *--sp = 0;
    t->frame = (trapframe_t *)sp;
    t->next_all = cur->next_all;
    cur->next_all = t;

    if (t->frame->rip != entry || t->frame->cs != 0x23 ||
        t->frame->ss != 0x1b || t->frame->rsp != user_stack)
        panic("invalid initial CPL3 frame for thread %u", t->id);

    kprintf("sched: created CPL3 thread %u (%s), entry=%lx rsp=%lx\n",
            t->id, name, entry, user_stack);
    irq_restore(flags);
    return t;
}

trapframe_t *sched_user_fault(trapframe_t *frame, u32 vector,
                              u64 error, u64 address) {
    if (!frame || (frame->cs & 3) != 3 || !cur ||
        cur->state != T_RUNNING || !cur->process)
        panic("unowned or invalid CPL3 exception (vector=%u)", vector);

    ++user_fault_count;
    process_thread_faulted(cur->process, vector, error, frame->rip, address);
    kprintf("fault: contained CPL3 exception thread=%u process=%u vector=%u "
            "rip=%lx error=%lx address=%lx\n",
            cur->id, process_id(cur->process), vector, frame->rip,
            error, address);
    cur->state = T_DEAD;
    return schedule_from_frame(frame, false);
}

trapframe_t *sched_user_syscall(trapframe_t *frame) {
    if (!frame || (frame->cs & 3) != 3 || !cur || cur->state != T_RUNNING)
        panic("invalid user syscall origin");

    /* ABI: 1=exit(status), 2=endpoint_send(handle, user_msg),
       3=endpoint_recv(handle, user_msg). Errors are negative errno values. */
    if (frame->rax == 1) {
        user_last_status = frame->rdi;
        ++user_exit_count;
        process_thread_exited(cur->process, frame->rdi);
        cur->state = T_DEAD;
        return schedule_from_frame(frame, false);
    }

    if (frame->rax == 2 || frame->rax == 3) {
        u32 required = frame->rax == 2 ? CAP_RIGHT_SEND : CAP_RIGHT_RECV;
        void *object = NULL;
        if (!cur->caps || !cap_lookup(cur->caps, frame->rdi,
                                      CAP_TYPE_ENDPOINT, required, &object)) {
            ++user_denied_count;
            frame->rax = (u64)-13; /* EACCES */
            return frame;
        }
        msg_t message;
        if (frame->rax == 2) {
            if (!vm_copy_from_user(cur->space, &message, frame->rsi,
                                   sizeof(message))) {
                frame->rax = (u64)-14; /* EFAULT */
                return frame;
            }
            ipc_send((endpoint_t *)object, &message);
            frame->rax = 0;
            return frame;
        }
        ipc_recv((endpoint_t *)object, &message);
        if (!vm_copy_to_user(cur->space, frame->rsi, &message,
                             sizeof(message))) {
            frame->rax = (u64)-14; /* EFAULT */
            return frame;
        }
        frame->rax = 0;
        return frame;
    }

    frame->rax = (u64)-38; /* ENOSYS */
    return frame;
}

u64 sched_user_fault_count(void) { return user_fault_count; }
u64 sched_user_exit_count(void) { return user_exit_count; }
u64 sched_user_last_status(void) { return user_last_status; }
u64 sched_user_denied_count(void) { return user_denied_count; }
cap_table_t *thread_cap_table(thread_t *thread) { return thread ? thread->caps : NULL; }

thread_t *thread_create(const char *name, void (*fn)(void *), void *arg) {
    return thread_create_in_space(name, fn, arg, NULL);
}

u32 sched_live_non_kernel_threads(void) {
    u32 live = 0;
    for (u32 i = 1; i < thread_count; ++i)
        if (threads[i].state != T_DEAD) ++live;
    return live;
}

u32 sched_space_references(const vm_space_t *space) {
    if (!space) return 0;
    u32 refs = 0;
    for (u32 i = 0; i < thread_count; ++i)
        if (threads[i].state != T_DEAD && threads[i].space == space)
            ++refs;
    return refs;
}

void sched_reap_dead(void) {
    for (u32 i = 1; i < thread_count; ++i)
        if (&threads[i] != cur && threads[i].state == T_DEAD)
            reap_thread_stack(&threads[i]);
    reap_pending = NULL;
}
