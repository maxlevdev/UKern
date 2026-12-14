#include "ukern.h"

#define PIC1_CMD  0x20
#define PIC1_DATA 0x21
#define PIC2_CMD  0xa0
#define PIC2_DATA 0xa1
#define PIT_CMD   0x43
#define PIT_CH0   0x40
#define PIT_INPUT_HZ 1193182U

static volatile u64 ticks;
static u32 configured_hz;

static void io_wait(void) {
    outb(0x80, 0);
}

static void pic_remap(void) {
    u8 master_mask = inb(PIC1_DATA);
    u8 slave_mask = inb(PIC2_DATA);

    outb(PIC1_CMD, 0x11); io_wait();
    outb(PIC2_CMD, 0x11); io_wait();
    outb(PIC1_DATA, 0x20); io_wait(); /* IRQ0..7 => vectors 32..39 */
    outb(PIC2_DATA, 0x28); io_wait(); /* IRQ8..15 => vectors 40..47 */
    outb(PIC1_DATA, 0x04); io_wait();
    outb(PIC2_DATA, 0x02); io_wait();
    outb(PIC1_DATA, 0x01); io_wait();
    outb(PIC2_DATA, 0x01); io_wait();

    /* Keep all legacy IRQs masked until the PIT is configured. */
    outb(PIC1_DATA, (u8)(master_mask | 0xff));
    outb(PIC2_DATA, (u8)(slave_mask | 0xff));
}

void timer_init(u32 hz) {
    if (hz < 19 || hz > 1000)
        panic("PIT frequency out of supported range: %u", hz);

    u32 divisor = PIT_INPUT_HZ / hz;
    if (!divisor || divisor > 0xffff)
        panic("invalid PIT divisor for %u Hz", hz);

    __asm__ volatile("cli" ::: "memory");
    pic_remap();

    outb(PIT_CMD, 0x36); /* channel 0, lobyte/hibyte, square-wave mode */
    outb(PIT_CH0, (u8)(divisor & 0xff));
    outb(PIT_CH0, (u8)(divisor >> 8));

    ticks = 0;
    configured_hz = PIT_INPUT_HZ / divisor;

    /* Only IRQ0 is enabled; all other legacy IRQ lines remain masked. */
    outb(PIC1_DATA, 0xfe);
    outb(PIC2_DATA, 0xff);
    kprintf("timer: PIT %u Hz (divisor=%u), PIC vector base=0x20\n",
            configured_hz, divisor);
}

void timer_start(void) {
    __asm__ volatile("sti" ::: "memory");
}

void timer_stop(void) {
    __asm__ volatile("cli" ::: "memory");
    outb(PIC1_DATA, 0xff);
    outb(PIC2_DATA, 0xff);
}

void timer_ack(void) {
    ++ticks;
    outb(PIC1_CMD, 0x20); /* EOI for master PIC IRQ0 */
}

u64 timer_ticks(void) {
    return ticks;
}

u32 timer_frequency(void) {
    return configured_hz;
}
