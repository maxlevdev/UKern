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
static inline void write_cr3(u64 v) { __asm__ volatile("mov %0,%%cr3" :: "r"(v) : "memory"); }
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
const char *timer_source_name(void);
bool timer_uses_apic(void);
u64 timer_spurious_count(void);
void timer_spurious_ack(void);

/* ---- physical memory: bitmap allocator, first 1 GiB identity window ---- */
#define BOOT_MODULE_MAX 8U
#define BOOT_MODULE_CMDLINE_MAX 64U
typedef struct {
    u64 start;
    u64 end;
    char command_line[BOOT_MODULE_CMDLINE_MAX];
} boot_module_t;
void pmm_init(u64 mbi);
bool boot_module_find(const char *command_line, boot_module_t *out);
u32 boot_module_count(void);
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
bool vm_map_mmio(u64 va, u64 pa);
bool vm_nx_enabled(void);

/* M4: isolated user address-space roots with a shared supervisor kernel map. */
typedef struct vm_space vm_space_t;
typedef struct cap_table cap_table_t;
#define VM_USER_BASE  0x0000008000000000ULL /* PML4 slot 1: 512 GiB */
#define VM_USER_LIMIT 0x0000010000000000ULL /* end of the private 512 GiB slot */
bool vm_space_create(vm_space_t **out);
bool vm_space_valid(const vm_space_t *space);
bool vm_space_switch(vm_space_t *space); /* NULL selects the kernel CR3 */
vm_space_t *vm_space_current(void);
u64 vm_space_switch_count(void);
bool vm_space_map_new(vm_space_t *space, u64 va, u64 flags, u64 *pa_out);
bool vm_space_unmap(vm_space_t *space, u64 va); /* unmaps and frees the owned frame */
bool vm_space_protect(vm_space_t *space, u64 va, u64 flags);
bool vm_space_translate(const vm_space_t *space, u64 va,
                        u64 *pa_out, u64 *flags_out);
bool vm_space_destroy(vm_space_t *space); /* reclaims user leaves and page tables */
bool vm_copy_from_user(const vm_space_t *space, void *dst, u64 src, usize n);
bool vm_copy_to_user(const vm_space_t *space, u64 dst, const void *src, usize n);
bool vm_kernel_stack_alloc(u64 *pa_out, u64 *va_out);
bool vm_kernel_stack_free(u64 pa, u64 va); /* caller must no longer execute on it */

/* ---- bounded ELF64 ET_EXEC loader and System V initial user stack ---- */
#define ELF64_MAX_ARGC 8U
#define ELF64_STACK_PAGES 4U
typedef struct {
    u64 entry;
    u64 stack_pointer;
    u64 image_low;
    u64 image_high;
    u32 load_segments;
    u32 image_pages;
    u32 stack_pages;
} user_image_t;
bool elf64_load(vm_space_t *space, const void *file, usize file_size,
                user_image_t *image);
bool elf64_build_stack(vm_space_t *space, user_image_t *image,
                       const char *const argv[], u32 argc);

/* ---- ACPI MADT and APIC platform description ---- */
#define ACPI_MAX_IOAPICS 4
#define ACPI_MAX_ISO 16
typedef struct {
    u8 id;
    u64 address;
    u32 gsi_base;
} acpi_ioapic_info_t;
typedef struct {
    u8 source;
    u32 gsi;
    bool active_low;
    bool level_triggered;
} acpi_iso_info_t;
typedef struct {
    u64 lapic_address;
    u32 flags;
    u32 ioapic_count;
    u32 override_count;
    acpi_ioapic_info_t ioapics[ACPI_MAX_IOAPICS];
    acpi_iso_info_t overrides[ACPI_MAX_ISO];
} acpi_madt_info_t;

bool acpi_madt_discover(acpi_madt_info_t *out);
bool ioapic_init(const acpi_madt_info_t *madt, u32 local_apic_id);
bool ioapic_route_gsi(u32 gsi, u8 vector, bool active_low,
                      bool level_triggered, bool masked);
bool ioapic_mask_gsi(u32 gsi, bool masked);
bool ioapic_route_isa_irq(const acpi_madt_info_t *madt, u8 irq,
                          u8 vector, bool masked);
bool ioapic_selftest(void);
u32 ioapic_count(void);

/* External APIC vectors require an installed handler before an input is unmasked. */
typedef void (*irq_handler_t)(u8 vector, void *context);
bool irq_register_handler(u8 vector, irq_handler_t handler, void *context);
bool irq_handler_registered(u8 vector);
u64 irq_delivery_count(u8 vector);
u64 irq_unhandled_count(void);
void irq_dispatch(u8 vector);
bool apic_timer_start(u32 hz);
void apic_timer_stop(void);
void apic_eoi(void);
const char *apic_mode_name(void);
u32 apic_local_id(void);

/* ---- threads / interrupt-frame scheduler (single CPU, timer preemption) ---- */
typedef struct process process_t;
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
    u64 stack_pa;               /* physical backing page */
    u64 stack_va;               /* guarded virtual kernel stack page */
    vm_space_t *space;           /* NULL for the kernel address space */
    cap_table_t *caps;           /* per-thread capability table; user tasks only */
    process_t *process;          /* optional user-process owner */
} thread_t;

void sched_init(void);
thread_t *thread_create(const char *name, void (*fn)(void *), void *arg);
thread_t *thread_create_in_space(const char *name, void (*fn)(void *),
                                 void *arg, vm_space_t *space);
thread_t *thread_create_user(const char *name, vm_space_t *space, u64 entry, u64 user_stack);
trapframe_t *sched_user_syscall(trapframe_t *frame);
trapframe_t *sched_user_fault(trapframe_t *frame, u32 vector,
                              u64 error, u64 address);
u64 sched_user_fault_count(void);
u64 sched_user_exit_count(void);
u64 sched_user_last_status(void);
u64 sched_user_denied_count(void);
cap_table_t *thread_cap_table(thread_t *thread);
u32 sched_space_references(const vm_space_t *space);
u32 sched_live_non_kernel_threads(void);
void sched_reap_dead(void);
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

/* ---- capability tables: typed, rights-attenuated, revocable handles ---- */
typedef enum { CAP_TYPE_NONE = 0, CAP_TYPE_ENDPOINT = 1 } cap_type_t;
#define CAP_RIGHT_SEND  (1U << 0)
#define CAP_RIGHT_RECV  (1U << 1)
#define CAP_RIGHT_GRANT (1U << 2)
bool cap_table_create(cap_table_t **out);
bool cap_table_destroy(cap_table_t *table);
bool cap_install(cap_table_t *table, cap_type_t type, void *object,
                 u32 rights, u64 *handle_out);
bool cap_derive(cap_table_t *source, u64 source_handle,
                cap_table_t *destination, u32 rights, u64 *handle_out);
bool cap_revoke(cap_table_t *table, u64 handle);
bool cap_lookup(cap_table_t *table, u64 handle, cap_type_t type,
                u32 required_rights, void **object_out);
u32 cap_live_count(const cap_table_t *table);

/* ---- process ownership and deferred user-process reclamation ---- */
typedef enum { P_FREE, P_READY, P_RUNNING, P_BLOCKED, P_EXITED, P_FAULTED } process_state_t;
bool process_adopt_user(const char *name, vm_space_t *space,
                        thread_t *main_thread, process_t **out);
process_state_t process_state(const process_t *process);
u32 process_id(const process_t *process);
u64 process_exit_status(const process_t *process);
u32 process_fault_vector(const process_t *process);
u64 process_fault_error(const process_t *process);
u64 process_fault_rip(const process_t *process);
u64 process_fault_address(const process_t *process);
u32 process_live_count(void);
u32 process_created_count(void);
u32 process_reaped_count(void);
u32 process_reap_exited(void);
void process_thread_ready(process_t *process);
void process_thread_running(process_t *process);
void process_thread_blocked(process_t *process);
void process_thread_exited(process_t *process, u64 status);
void process_thread_faulted(process_t *process, u32 vector, u64 error,
                            u64 rip, u64 address);

/* ---- self tests / platform ---- */
void kernel_selftest(void);
NORETURN void qemu_exit(u32 code);
