#include "ukern.h"

#define MAX_THREADS 32
#define RESCHEDULE_VECTOR 48

extern u8 boot_stack_top[];

static thread_t threads[MAX_THREADS];
static u32 thread_count;
static thread_t *cur;
static u64 context_switches;
static u64 preempt_switches;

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

static trapframe_t *schedule_from_frame(trapframe_t *frame, bool timer_preempt) {
    if (!cur || !frame) panic("scheduler received invalid interrupt frame");

    thread_t *previous = cur;
    previous->frame = frame;

    if (timer_preempt && previous->state == T_RUNNING)
        previous->state = T_READY;

    thread_t *next = find_next_ready(previous);
    if (!next)
        panic("scheduler deadlock: no runnable thread (from %s)", previous->name);

    next->state = T_RUNNING;
    tss_set_kernel_stack(next->id == 0
        ? (u64)boot_stack_top
        : next->stack_pa + PAGE_SIZE);
    if (next != previous) {
        ++context_switches;
        if (timer_preempt) ++preempt_switches;
        cur = next;
    }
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
    __asm__ volatile("int $48" ::: "memory");
    irq_restore(flags);
}

void block(void) {
    if (!cur || cur->state != T_RUNNING)
        panic("block from non-running thread");

    u64 flags = irq_save();
    cur->state = T_BLOCKED;
    __asm__ volatile("int $48" ::: "memory");
    irq_restore(flags);
}

void unblock(thread_t *t) {
    if (!t) panic("unblock with NULL thread");
    u64 flags = irq_save();
    if (t->state != T_BLOCKED)
        panic("invalid unblock operation for thread %u", t->id);
    t->state = T_READY;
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

thread_t *thread_create(const char *name, void (*fn)(void *), void *arg) {
    if (!cur || !fn || !name) panic("invalid thread_create arguments");

    u64 flags = irq_save();
    if (thread_count >= MAX_THREADS)
        panic("thread table exhausted");

    u64 stack = pmm_alloc();
    if (!stack) panic("out of memory creating thread stack");

    if (vm_nx_enabled() && !vm_protect(stack, VM_WRITE))
        panic("cannot mark thread stack NX: %lx", stack);

    thread_t *t = &threads[thread_count];
    memset(t, 0, sizeof(*t));
    t->id = thread_count++;
    t->name = name;
    t->fn = fn;
    t->arg = arg;
    t->stack_pa = stack;
    t->state = T_READY;

    /* Build the exact interrupt frame consumed by isr_common + IRETQ.
       The fake return word gives a SysV-compatible RSP (8 mod 16) at entry. */
    u64 stack_top = stack + PAGE_SIZE;
    u64 *sp = (u64 *)stack_top;
    *--sp = 0;                    /* fake return address at restored RSP */
    *--sp = 0x10;                 /* SS (long-mode IRETQ frame) */
    *--sp = stack_top - sizeof(u64); /* RSP to use after IRETQ */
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

    kprintf("sched: created thread %u (%s), stack=%lx\n",
            t->id, t->name, t->stack_pa);
    irq_restore(flags);
    return t;
}
