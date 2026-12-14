#include "ukern.h"

#define MAX_THREADS 16
static thread_t threads[MAX_THREADS];
static u32 nthreads;
static thread_t *cur;

thread_t *current(void) { return cur; }

void sched_init(void) {
    thread_t *t = &threads[nthreads];
    t->id = nthreads++; t->name = "boot"; t->state = T_RUNNING; t->next_all = t;
    cur = t;
}

static void schedule(void) {
    thread_t *prev = cur, *n = prev;
    do { n = n->next_all; } while (n->state != T_READY && n != prev);
    if (n->state != T_READY) panic("deadlock: no runnable thread (last: %s)", prev->name);
    n->state = T_RUNNING;
    if (n == prev) return;
    cur = n;
    ctx_switch(&prev->rsp, n->rsp);
}

void yield(void)            { cur->state = T_READY;   schedule(); }
void block(void)            { cur->state = T_BLOCKED; schedule(); }
void unblock(thread_t *t)   { t->state = T_READY; }

static void thread_exit(void) { cur->state = T_DEAD; schedule(); panic("dead thread resumed"); }
static void thread_tramp(void) { cur->fn(cur->arg); thread_exit(); }

thread_t *thread_create(const char *name, void (*fn)(void *), void *arg) {
    if (nthreads >= MAX_THREADS) panic("thread table full");
    u64 stack = pmm_alloc();
    if (!stack) panic("OOM for thread stack");
    thread_t *t = &threads[nthreads];
    t->id = nthreads++; t->name = name; t->fn = fn; t->arg = arg; t->state = T_READY;
    /* frame: [r15 r14 r13 r12 rbx rbp][ret=tramp][fake ret]; rsp%16==8 after 'ret' */
    u64 *sp = (u64 *)(stack + PAGE_SIZE);
    *--sp = 0;
    *--sp = (u64)thread_tramp;
    for (int i = 0; i < 6; i++) *--sp = 0;
    t->rsp = (u64)sp;
    t->next_all = cur->next_all;            /* splice into the ring */
    cur->next_all = t;
    return t;
}
