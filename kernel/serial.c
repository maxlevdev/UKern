#include "ukern.h"

#define COM1 0x3F8

void serial_init(void) {
    outb(COM1 + 1, 0x00); /* disable UART interrupts */
    outb(COM1 + 3, 0x80); /* divisor latch */
    outb(COM1 + 0, 0x01); /* 115200 baud */
    outb(COM1 + 1, 0x00);
    outb(COM1 + 3, 0x03); /* 8N1 */
    outb(COM1 + 2, 0xC7); /* FIFO */
    outb(COM1 + 4, 0x03); /* DTR + RTS */
}

void serial_putc(char c) {
    if (c == '\n') serial_putc('\r');
    u32 spins = 1000000;
    while (!(inb(COM1 + 5) & 0x20) && --spins) { }
    if (spins) outb(COM1, (u8)c);
}
