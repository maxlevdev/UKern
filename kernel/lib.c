#include "ukern.h"

void *memset(void *d, int c, u64 n) { u8 *p = d; while (n--) *p++ = (u8)c; return d; }
void *memcpy(void *d, const void *s, u64 n) { u8 *a = d; const u8 *b = s; while (n--) *a++ = *b++; return d; }
void *memmove(void *d, const void *s, u64 n) {
    u8 *a = d; const u8 *b = s;
    if (a < b) while (n--) *a++ = *b++;
    else { a += n; b += n; while (n--) *--a = *--b; }
    return d;
}

static void put_num(u64 v, u32 base, int neg) {
    char b[24]; int i = 0;
    if (!v) b[i++] = '0';
    while (v) { b[i++] = "0123456789abcdef"[v % base]; v /= base; }
    if (neg) serial_putc('-');
    while (i) serial_putc(b[--i]);
}

static void vkprintf(const char *f, __builtin_va_list ap) {
    for (; *f; f++) {
        if (*f != '%') { serial_putc(*f); continue; }
        f++;
        int l = 0;
        if (*f == 'l') { l = 1; f++; }
        switch (*f) {
        case 's': { const char *s = __builtin_va_arg(ap, const char *); if (!s) s = "(null)"; while (*s) serial_putc(*s++); break; }
        case 'c': serial_putc((char)__builtin_va_arg(ap, int)); break;
        case 'd': { i64 v = l ? __builtin_va_arg(ap, i64) : __builtin_va_arg(ap, int);
                    if (v < 0) put_num((u64)-v, 10, 1); else put_num((u64)v, 10, 0); break; }
        case 'u': put_num(l ? __builtin_va_arg(ap, u64) : __builtin_va_arg(ap, u32), 10, 0); break;
        case 'x': put_num(l ? __builtin_va_arg(ap, u64) : __builtin_va_arg(ap, u32), 16, 0); break;
        case 'p': serial_putc('0'); serial_putc('x'); put_num(__builtin_va_arg(ap, u64), 16, 0); break;
        case '%': serial_putc('%'); break;
        default:  serial_putc('%'); serial_putc(*f); break;
        }
    }
}
void kprintf(const char *fmt, ...) {
    __builtin_va_list ap; __builtin_va_start(ap, fmt); vkprintf(fmt, ap); __builtin_va_end(ap);
}
NORETURN void panic(const char *fmt, ...) {
    __builtin_va_list ap;
    kprintf("\n*** KERNEL PANIC: ");
    __builtin_va_start(ap, fmt); vkprintf(fmt, ap); __builtin_va_end(ap);
    kprintf("\n");
    halt_forever();
}
