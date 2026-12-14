#pragma once

typedef unsigned char      u8;
typedef unsigned short     u16;
typedef unsigned int       u32;
typedef unsigned long      u64;
typedef long               i64;
typedef unsigned long      usize;
typedef _Bool              bool;

#define true  1
#define false 0
#define NULL  ((void *)0)
#define PAGE_SIZE 4096UL
#define NORETURN __attribute__((noreturn))
#define PACKED __attribute__((packed))
#define UNUSED __attribute__((unused))

/* ---- freestanding runtime / interrupt state ---- */
void serial_init(void);
void serial_putc(char c);
void kprintf(const char *fmt, ...);
NORETURN void panic(const char *fmt, ...);
void *memset(void *d, int c, usize n);
void *memcpy(void *d, const void *s, usize n);
void *memmove(void *d, const void *s, usize n);
int memcmp(const void *a, const void *b, usize n);

static inline u64 irq_save(void) {
    u64 flags;
    __asm__ volatile("pushfq; popq %0; cli" : "=r"(flags) :: "memory");
    return flags;
}
static inline void irq_restore(u64 flags) {
    if (flags & (1ULL << 9))
        __asm__ volatile("sti" ::: "memory");
    else
        __asm__ volatile("" ::: "memory");
}
static inline void cpu_relax(void) { __asm__ volatile("pause" ::: "memory"); }

static inline void outb(u16 p, u8 v) { __asm__ volatile("outb %0,%1" :: "a"(v), "Nd"(p)); }
static inline u8 inb(u16 p) { u8 v; __asm__ volatile("inb %1,%0" : "=a"(v) : "Nd"(p)); return v; }
static inline void outl(u16 p, u32 v) { __asm__ volatile("outl %0,%1" :: "a"(v), "Nd"(p)); }
static inline u64 read_cr2(void) { u64 v; __asm__ volatile("mov %%cr2,%0" : "=r"(v)); return v; }
static inline u64 read_cr3(void) { u64 v; __asm__ volatile("mov %%cr3,%0" : "=r"(v)); return v; }
static inline u64 read_msr(u32 msr) {
    u32 lo, hi;
    __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return ((u64)hi << 32) | lo;
}
static inline void invlpg(u64 va) { __asm__ volatile("invlpg (%0)" :: "r"(va) : "memory"); }
NORETURN static inline void halt_forever(void) {
    for (;;) __asm__ volatile("cli; hlt" ::: "memory");
}

/* ---- normalized 64-bit interrupt frame (includes IRETQ RSP/SS slots) ---- */
typedef struct {
    u64 r15, r14, r13, r12, r11, r10, r9, r8;
    u64 rdi, rsi, rbp, rbx, rdx, rcx, rax;
    u64 vector, err;
    u64 rip, cs, rflags, rsp, ss;
} trapframe_t;
_Static_assert(sizeof(trapframe_t) == 22 * sizeof(u64), "trapframe layout mismatch");

void idt_init(void);
void tss_set_kernel_stack(u64 rsp0);
trapframe_t *trap_dispatch(trapframe_t *f);
bool cpu_tables_selftest(void);

/* ---- legacy PIC + PIT clock (100 Hz default) ---- */
void timer_init(u32 hz);
void timer_start(void);
void timer_stop(void);
void timer_ack(void);
u64 timer_ticks(void);
u32 timer_frequency(void);

/* ---- physical memory: bitmap allocator, first 1 GiB identity window ---- */
void pmm_init(u64 mbi);
u64  pmm_alloc(void);
void pmm_free(u64 pa);
u64  pmm_free_pages(void);
u64  pmm_total_pages(void);

/* ---- virtual memory: 4-level x86-64 page tables ---- */
#define VM_WRITE (1ULL << 0)
#define VM_USER  (1ULL << 1)
#define VM_EXEC  (1ULL << 2)

void vm_init(void);
bool vm_map(u64 va, u64 pa, u64 flags);
bool vm_unmap(u64 va, u64 *pa_out);
bool vm_protect(u64 va, u64 flags);
bool vm_translate(u64 va, u64 *pa_out, u64 *flags_out);
bool vm_nx_enabled(void);

/* ---- threads / interrupt-frame scheduler (single CPU, timer preemption) ---- */
typedef struct { u64 label; u64 w[4]; } msg_t;
typedef enum { T_READY, T_RUNNING, T_BLOCKED, T_DEAD } tstate_t;

typedef struct thread {
    trapframe_t *frame;         /* resumable complete interrupt frame */
    u32 id;
    tstate_t state;
    const char *name;
    struct thread *next_all;    /* circular thread registry */
    struct thread *ipc_next;   /* one wait queue at a time */
    msg_t msg;
    void (*fn)(void *);
    void *arg;
    u64 stack_pa;
} thread_t;

void sched_init(void);
thread_t *thread_create(const char *name, void (*fn)(void *), void *arg);
thread_t *current(void);
void yield(void);
void block(void);
void unblock(thread_t *t);
u32 sched_thread_count(void);
u64 sched_switch_count(void);
u64 sched_preempt_count(void);
trapframe_t *sched_reschedule(trapframe_t *frame);
trapframe_t *sched_timer_tick(trapframe_t *frame);

/* ---- IPC: synchronous rendezvous endpoints; initialize with ENDPOINT_INIT ---- */
typedef struct {
    thread_t *sh, *st;
    thread_t *rh, *rt;
    u32 sends, receives;
} endpoint_t;
#define ENDPOINT_INIT { NULL, NULL, NULL, NULL, 0, 0 }

void endpoint_init(endpoint_t *ep);
void ipc_send(endpoint_t *ep, const msg_t *m);
void ipc_recv(endpoint_t *ep, msg_t *m);
bool ipc_try_send(endpoint_t *ep, const msg_t *m);
bool ipc_try_recv(endpoint_t *ep, msg_t *m);

/* ---- self tests / platform ---- */
void kernel_selftest(void);
NORETURN void qemu_exit(u32 code);
