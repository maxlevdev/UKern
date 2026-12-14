#pragma once
typedef unsigned char  u8;
typedef unsigned short u16;
typedef unsigned int   u32;
typedef unsigned long  u64;
typedef long           i64;
#define NULL ((void *)0)
#define PAGE_SIZE 4096UL
#define NORETURN __attribute__((noreturn))

/* ---- lib / serial ---- */
void serial_init(void);
void serial_putc(char c);
void kprintf(const char *fmt, ...);
NORETURN void panic(const char *fmt, ...);
void *memset(void *d, int c, u64 n);
void *memcpy(void *d, const void *s, u64 n);
void *memmove(void *d, const void *s, u64 n);

static inline void outb(u16 p, u8 v) { __asm__ volatile("outb %0,%1" :: "a"(v), "Nd"(p)); }
static inline u8   inb(u16 p)        { u8 v; __asm__ volatile("inb %1,%0" : "=a"(v) : "Nd"(p)); return v; }
static inline u64  read_cr2(void)    { u64 v; __asm__ volatile("mov %%cr2,%0" : "=r"(v)); return v; }
NORETURN static inline void halt_forever(void) { for (;;) __asm__ volatile("cli; hlt"); }

/* ---- traps ---- */
typedef struct {
    u64 r15, r14, r13, r12, r11, r10, r9, r8, rdi, rsi, rbp, rbx, rdx, rcx, rax;
    u64 vector, err;
    u64 rip, cs, rflags, rsp, ss;
} trapframe_t;
void idt_init(void);
void isr_dispatch(trapframe_t *f);

/* ---- physical memory (bitmap, identity-mapped first 1 GiB) ---- */
void pmm_init(u64 mbi);
u64  pmm_alloc(void);           /* returns phys addr of a zeroed page, 0 on OOM */
void pmm_free(u64 pa);
u64  pmm_free_pages(void);

/* ---- threads / scheduler (cooperative, single core for now) ---- */
typedef struct { u64 label; u64 w[4]; } msg_t;
typedef enum { T_READY, T_RUNNING, T_BLOCKED, T_DEAD } tstate_t;
typedef struct thread {
    u64 rsp;                    /* MUST stay first: ctx_switch relies on it */
    u32 id;
    tstate_t state;
    const char *name;
    struct thread *next_all;    /* circular run ring */
    struct thread *ipc_next;    /* endpoint wait queue link */
    msg_t msg;                  /* IPC message slot */
    void (*fn)(void *);
    void *arg;
} thread_t;
void ctx_switch(u64 *old_rsp, u64 new_rsp);
void sched_init(void);
thread_t *thread_create(const char *name, void (*fn)(void *), void *arg);
thread_t *current(void);
void yield(void);
void block(void);
void unblock(thread_t *t);

/* ---- IPC: synchronous rendezvous endpoints ---- */
typedef struct { thread_t *sh, *st, *rh, *rt; } endpoint_t;  /* send/recv queues */
void ipc_send(endpoint_t *ep, const msg_t *m);
void ipc_recv(endpoint_t *ep, msg_t *m);
