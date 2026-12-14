#include "ukern.h"

#define PIC1_CMD  0x20
#define PIC1_DATA 0x21
#define PIC2_CMD  0xa0
#define PIC2_DATA 0xa1
#define PIT_CMD   0x43
#define PIT_CH0   0x40
#define PIT_INPUT_HZ 1193182U

static volatile u64 ticks;
static volatile u64 spurious_count;
static u32 configured_hz;
static bool apic_timer;

static void io_wait(void) {
    outb(0x80, 0);
}

static void pic_remap(void) {
    u8 master_mask = inb(PIC1_DATA);
    u8 slave_mask = inb(PIC2_DATA);

    outb(PIC1_CMD, 0x11); io_wait();
    outb(PIC2_CMD, 0x11); io_wait();
    outb(PIC1_DATA, 0x20); io_wait();
    outb(PIC2_DATA, 0x28); io_wait();
    outb(PIC1_DATA, 0x04); io_wait();
    outb(PIC2_DATA, 0x02); io_wait();
    outb(PIC1_DATA, 0x01); io_wait();
    outb(PIC2_DATA, 0x01); io_wait();

    outb(PIC1_DATA, (u8)(master_mask | 0xff));
    outb(PIC2_DATA, (u8)(slave_mask | 0xff));
}

static void pic_mask_all(void) {
    outb(PIC1_DATA, 0xff);
    outb(PIC2_DATA, 0xff);
}

void timer_init(u32 hz) {
    if (hz < 19 || hz > 1000)
        panic("timer frequency out of supported range: %u", hz);

    __asm__ volatile("cli" ::: "memory");
    ticks = 0;
    spurious_count = 0;
    configured_hz = hz;
    apic_timer = false;

    /* Prefer the calibrated Local APIC clock; retain PIT/PIC as a fallback. */
    if (apic_timer_start(hz)) {
        apic_timer = true;
        pic_mask_all();
        kprintf("timer: Local APIC %s at %u Hz; legacy PIC fully masked\n",
                apic_mode_name(), configured_hz);
        return;
    }

    u32 divisor = PIT_INPUT_HZ / hz;
    if (!divisor || divisor > 0xffff)
        panic("invalid PIT divisor for %u Hz", hz);

    pic_remap();
    outb(PIT_CMD, 0x36);
    outb(PIT_CH0, (u8)(divisor & 0xff));
    outb(PIT_CH0, (u8)(divisor >> 8));

    configured_hz = PIT_INPUT_HZ / divisor;
    outb(PIC1_DATA, 0xfe);
    outb(PIC2_DATA, 0xff);
    kprintf("timer: fallback PIT %u Hz (divisor=%u), PIC vector base=0x20\n",
            configured_hz, divisor);
}

void timer_start(void) {
    __asm__ volatile("sti" ::: "memory");
}

void timer_stop(void) {
    __asm__ volatile("cli" ::: "memory");
    if (apic_timer)
        apic_timer_stop();
    else
        pic_mask_all();
}

void timer_ack(void) {
    ++ticks;
    if (apic_timer)
        apic_eoi();
    else
        outb(PIC1_CMD, 0x20);
}

void timer_spurious_ack(void) {
    ++spurious_count;
    /* APIC spurious-vector delivery must not receive an EOI. */
}

u64 timer_ticks(void) {
    return ticks;
}

u64 timer_spurious_count(void) {
    return spurious_count;
}

u32 timer_frequency(void) {
    return configured_hz;
}

const char *timer_source_name(void) {
    return apic_timer ? apic_mode_name() : "8259 PIC + PIT";
}

bool timer_uses_apic(void) {
    return apic_timer;
}
