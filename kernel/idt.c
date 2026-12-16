#include "ukern.h"

struct idt_entry {
    u16 lo;
    u16 sel;
    u8  ist;
    u8  attr;
    u16 mid;
    u32 hi;
    u32 zero;
} PACKED;

struct idt_ptr { u16 limit; u64 base; } PACKED;

struct tss64 {
    u32 reserved0;
    u64 rsp0, rsp1, rsp2;
    u64 reserved1;
    u64 ist1, ist2, ist3, ist4, ist5, ist6, ist7;
    u64 reserved2;
    u16 reserved3;
    u16 iomap_base;
} PACKED;

static struct idt_entry idt[256];
static u64 gdt[7] __attribute__((aligned(16))) = {
    0,
    0x00af9a000000ffffULL, /* 0x08 kernel code */
    0x00cf92000000ffffULL, /* 0x10 kernel data */
    0x00cff2000000ffffULL, /* 0x18 user data */
    0x00affa000000ffffULL, /* 0x20 user code */
    0, 0
};

static struct tss64 tss;
static u8 double_fault_stack[PAGE_SIZE * 2] __attribute__((aligned(16)));
static u8 nmi_stack[PAGE_SIZE * 2] __attribute__((aligned(16)));

extern u64 isr_table[50];
extern u64 external_isr_table[160];
extern void isr240(void);
extern void isr255(void);
extern u8 boot_stack_top[];

static const char *const exception_names[32] = {
    "#DE divide error", "#DB debug", "NMI", "#BP breakpoint",
    "#OF overflow", "#BR bound range", "#UD invalid opcode",
    "#NM device unavailable", "#DF double fault", "coprocessor segment overrun",
    "#TS invalid TSS", "#NP segment not present", "#SS stack-segment fault",
    "#GP general protection", "#PF page fault", "reserved",
    "#MF x87 FP", "#AC alignment check", "#MC machine check",
    "#XM SIMD FP", "#VE virtualization", "#CP control protection",
    "reserved", "reserved", "reserved", "reserved", "reserved",
    "reserved", "hypervisor injection", "#VC VMM communication",
    "#SX security", "reserved"
};

static void idt_set_gate(u32 vector, u64 address, u8 ist, u8 attr) {
    idt[vector] = (struct idt_entry){
        .lo = (u16)(address & 0xffff),
        .sel = 0x08,
        .ist = ist & 7,
        .attr = attr,
        .mid = (u16)((address >> 16) & 0xffff),
        .hi = (u32)(address >> 32),
        .zero = 0
    };
}

static void tss_init(void) {
    memset(&tss, 0, sizeof(tss));
    tss.rsp0 = (u64)boot_stack_top;
    tss.ist1 = (u64)(double_fault_stack + sizeof(double_fault_stack));
    tss.ist2 = (u64)(nmi_stack + sizeof(nmi_stack));
    tss.iomap_base = sizeof(tss);

    u64 base = (u64)&tss;
    u64 limit = sizeof(tss) - 1;
    gdt[5] = (limit & 0xffffULL)
           | ((base & 0xffffffULL) << 16)
           | (0x89ULL << 40)                /* present, available 64-bit TSS */
           | (((limit >> 16) & 0xfULL) << 48)
           | (((base >> 24) & 0xffULL) << 56);
    gdt[6] = base >> 32;

    struct idt_ptr gdtr = {
        .limit = (u16)(sizeof(gdt) - 1),
        .base = (u64)gdt
    };
    __asm__ volatile("lgdt %0" :: "m"(gdtr) : "memory");
    u16 selector = 0x28;
    __asm__ volatile("ltr %0" :: "r"(selector) : "memory");
}

void tss_set_kernel_stack(u64 rsp0) {
    if (!rsp0 || (rsp0 & 0xf))
        panic("invalid TSS RSP0: %lx", rsp0);
    tss.rsp0 = rsp0;
}

void idt_init(void) {
    memset(idt, 0, sizeof(idt));
    tss_init();

    for (u32 i = 0; i < 50; ++i) {
        u8 ist = 0;
        if (i == 8) ist = 1;   /* dedicated double-fault stack */
        if (i == 2) ist = 2;   /* dedicated NMI stack */
        idt_set_gate(i, isr_table[i], ist, 0x8e);
    }

    for (u32 i = 0; i < 160; ++i)
        idt_set_gate(0x50 + i, external_isr_table[i], 0, 0x8e);

    idt_set_gate(0xf0, (u64)isr240, 0, 0xee); /* dedicated CPL3 syscall gate */
    idt_set_gate(255, (u64)isr255, 0, 0x8e); /* APIC spurious vector */
    struct idt_ptr idtr = {
        .limit = (u16)(sizeof(idt) - 1),
        .base = (u64)idt
    };
    __asm__ volatile("lidt %0" :: "m"(idtr) : "memory");
    kprintf("cpu: GDT/TSS loaded (TR=0x28), IST1=#DF, IST2=NMI\n");
    kprintf("idt: exceptions 0-31, legacy IRQ 32-47, reschedule 48, "
            "APIC timer 49, device IRQ 0x50-0xef, syscall 0xf0, spurious 255\n");
}

bool cpu_tables_selftest(void) {
    u16 tr = 0;
    __asm__ volatile("str %0" : "=r"(tr));
    thread_t *running = current();
    u64 expected_rsp0 = (!running || running->id == 0)
        ? (u64)boot_stack_top
        : running->stack_va + PAGE_SIZE;

    return tr == 0x28 && tss.rsp0 == expected_rsp0 &&
           tss.ist1 != 0 && tss.ist2 != 0 &&
           tss.iomap_base == sizeof(tss) &&
           idt[8].ist == 1 && idt[2].ist == 2 &&
           idt[32].attr == 0x8e && idt[48].attr == 0x8e &&
           idt[49].attr == 0x8e && idt[0x50].attr == 0x8e &&
           idt[0xef].attr == 0x8e && idt[0x80].attr == 0x8e &&
           idt[0xf0].attr == 0xee && idt[255].attr == 0x8e;
}

static bool exception_is_containable_user_fault(u64 vector) {
    switch (vector) {
    case 0:  /* #DE */
    case 1:  /* #DB */
    case 3:  /* #BP */
    case 4:  /* #OF */
    case 5:  /* #BR */
    case 6:  /* #UD */
    case 7:  /* #NM */
    case 10: /* #TS */
    case 11: /* #NP */
    case 12: /* #SS */
    case 13: /* #GP */
    case 14: /* #PF */
    case 16: /* #MF */
    case 17: /* #AC */
    case 19: /* #XM */
    case 21: /* #CP */
        return true;
    default:
        return false;
    }
}

trapframe_t *trap_dispatch(trapframe_t *f) {
    if (!f) panic("invalid trap frame");

    if (f->vector < 32) {
        if ((f->cs & 3) == 3 &&
            exception_is_containable_user_fault(f->vector)) {
            u64 address = f->vector == 14 ? read_cr2() : 0;
            return sched_user_fault(f, (u32)f->vector, f->err, address);
        }
        const char *name = exception_names[f->vector];
        kprintf("\n!! exception %lu (%s), error=%lx\n",
                f->vector, name, f->err);
        kprintf("   rip=%lx cs=%lx rflags=%lx\n", f->rip, f->cs, f->rflags);
        if (f->vector == 14)
            kprintf("   cr2=%lx (page-fault address)\n", read_cr2());
        panic("unhandled CPU exception");
    }

    if (f->vector == 32 || f->vector == 49) {
        timer_ack();
        return sched_timer_tick(f);
    }

    if (f->vector == 255) {
        timer_spurious_ack();
        return f; /* APIC spurious vectors are not acknowledged with EOI. */
    }

    if (f->vector == 0xf0)
        return sched_user_syscall(f);

    if (f->vector >= 0x50 && f->vector <= 0xef) {
        irq_dispatch((u8)f->vector);
        return f;
    }

    if (f->vector >= 33 && f->vector <= 47) {
        u32 irq = (u32)(f->vector - 32);
        if (irq >= 8) outb(0xa0, 0x20);
        outb(0x20, 0x20);
        return f;
    }

    if (f->vector == 48)
        return sched_reschedule(f);

    panic("unexpected interrupt vector %lu", f->vector);
}
