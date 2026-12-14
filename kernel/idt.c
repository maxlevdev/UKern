#include "ukern.h"

struct idt_entry { u16 lo; u16 sel; u8 ist; u8 attr; u16 mid; u32 hi; u32 zero; } __attribute__((packed));
struct idt_ptr   { u16 limit; u64 base; } __attribute__((packed));

static struct idt_entry idt[256];
extern u64 isr_table[32];

static const char *names[32] = {
    "#DE divide", "#DB debug", "NMI", "#BP breakpoint", "#OF overflow", "#BR bound",
    "#UD invalid opcode", "#NM no fpu", "#DF double fault", "coproc", "#TS invalid tss",
    "#NP segment not present", "#SS stack fault", "#GP general protection", "#PF page fault",
    "reserved", "#MF x87", "#AC alignment", "#MC machine check", "#XM simd", "#VE virt",
    "#CP control prot", "r", "r", "r", "r", "r", "r", "#HV", "#VC", "#SX", "r"
};

void idt_init(void) {
    for (int i = 0; i < 32; i++) {
        u64 a = isr_table[i];
        idt[i] = (struct idt_entry){ .lo = a & 0xffff, .sel = 0x08, .ist = 0, .attr = 0x8E,
                                     .mid = (a >> 16) & 0xffff, .hi = a >> 32, .zero = 0 };
    }
    struct idt_ptr p = { sizeof(idt) - 1, (u64)idt };
    __asm__ volatile("lidt %0" :: "m"(p));
}

void isr_dispatch(trapframe_t *f) {
    kprintf("\n!! exception %lu (%s) err=%lx\n", f->vector, f->vector < 32 ? names[f->vector] : "?", f->err);
    kprintf("   rip=%lx cs=%lx rflags=%lx rsp=%lx\n", f->rip, f->cs, f->rflags, f->rsp);
    if (f->vector == 14) kprintf("   cr2=%lx\n", read_cr2());
    panic("unhandled CPU exception");
}
