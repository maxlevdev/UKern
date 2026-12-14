#include "ukern.h"

void *memset(void *d, int c, usize n) {
    u8 *p = (u8 *)d;
    while (n--) *p++ = (u8)c;
    return d;
}

void *memcpy(void *d, const void *s, usize n) {
    u8 *a = (u8 *)d;
    const u8 *b = (const u8 *)s;
    while (n--) *a++ = *b++;
    return d;
}

void *memmove(void *d, const void *s, usize n) {
    u8 *a = (u8 *)d;
    const u8 *b = (const u8 *)s;
    if ((u64)a <= (u64)b) {
        while (n--) *a++ = *b++;
    } else {
        a += n;
        b += n;
        while (n--) *--a = *--b;
    }
    return d;
}

int memcmp(const void *a, const void *b, usize n) {
    const u8 *x = (const u8 *)a;
    const u8 *y = (const u8 *)b;
    for (usize i = 0; i < n; ++i) {
        if (x[i] != y[i]) return x[i] < y[i] ? -1 : 1;
    }
    return 0;
}

static void put_num(u64 value, u32 base, bool negative) {
    static const char digits[] = "0123456789abcdef";
    char buf[32];
    u32 n = 0;

    if (value == 0) buf[n++] = '0';
    while (value && n < sizeof(buf)) {
        buf[n++] = digits[value % base];
        value /= base;
    }
    if (negative) serial_putc('-');
    while (n) serial_putc(buf[--n]);
}

static void vkprintf(const char *fmt, __builtin_va_list ap) {
    if (!fmt) return;

    while (*fmt) {
        if (*fmt != '%') {
            serial_putc(*fmt++);
            continue;
        }

        ++fmt;
        if (!*fmt) {
            serial_putc('%');
            break;
        }

        bool is_long = false;
        if (*fmt == 'l') {
            is_long = true;
            ++fmt;
        }

        switch (*fmt++) {
        case 's': {
            const char *s = __builtin_va_arg(ap, const char *);
            if (!s) s = "(null)";
            while (*s) serial_putc(*s++);
            break;
        }
        case 'c':
            serial_putc((char)__builtin_va_arg(ap, int));
            break;
        case 'd': {
            i64 v = is_long ? __builtin_va_arg(ap, i64)
                            : (i64)__builtin_va_arg(ap, int);
            bool neg = v < 0;
            u64 mag = neg ? (u64)(-(v + 1)) + 1 : (u64)v;
            put_num(mag, 10, neg);
            break;
        }
        case 'u':
            put_num(is_long ? __builtin_va_arg(ap, u64)
                            : (u64)__builtin_va_arg(ap, u32), 10, false);
            break;
        case 'x':
            put_num(is_long ? __builtin_va_arg(ap, u64)
                            : (u64)__builtin_va_arg(ap, u32), 16, false);
            break;
        case 'p':
            serial_putc('0');
            serial_putc('x');
            put_num((u64)__builtin_va_arg(ap, void *), 16, false);
            break;
        case '%':
            serial_putc('%');
            break;
        default:
            serial_putc('%');
            serial_putc(fmt[-1]);
            break;
        }
    }
}

void kprintf(const char *fmt, ...) {
    /* UART output must be atomic with respect to timer-driven thread switches. */
    u64 flags = irq_save();
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    vkprintf(fmt, ap);
    __builtin_va_end(ap);
    irq_restore(flags);
}

NORETURN void panic(const char *fmt, ...) {
    __asm__ volatile("cli" ::: "memory");
    kprintf("\n\n*** UKERN PANIC: ");
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    vkprintf(fmt, ap);
    __builtin_va_end(ap);
    kprintf(" ***\n");
    halt_forever();
}

NORETURN void qemu_exit(u32 code) {
#ifdef UKERN_QEMU_TEST
    outl(0x00f4, code == 0 ? 0x10 : 0x11);
#else
    (void)code;
#endif
    halt_forever();
}
