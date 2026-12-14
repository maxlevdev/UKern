#include "ukern.h"

#define MAX_PAGES (1UL << 18)               /* 1 GiB: all we identity-map for now */
extern char _kernel_start[], _kernel_end[];

static u64 bm[MAX_PAGES / 64];              /* 1 = used */
static u64 nfree, hint;

static int  is_used(u64 i) { return (bm[i / 64] >> (i % 64)) & 1; }
static void set_used(u64 i) { if (!is_used(i)) { bm[i / 64] |= 1UL << (i % 64); nfree--; } }
static void set_free(u64 i) { if (is_used(i))  { bm[i / 64] &= ~(1UL << (i % 64)); nfree++; } }

static void range_free(u64 a, u64 len) {
    for (u64 p = (a + 4095) & ~4095UL; p + 4096 <= a + len && (p >> 12) < MAX_PAGES; p += 4096) set_free(p >> 12);
}
static void range_used(u64 a, u64 len) {
    for (u64 p = a & ~4095UL; p < a + len && (p >> 12) < MAX_PAGES; p += 4096) set_used(p >> 12);
}

void pmm_init(u64 mbi) {
    memset(bm, 0xFF, sizeof(bm));
    nfree = 0;
    u32 total = *(u32 *)mbi;
    for (u64 p = mbi + 8; ; ) {
        u32 type = *(u32 *)p, size = *(u32 *)(p + 4);
        if (type == 0) break;
        if (type == 6) {                    /* memory map */
            u32 esz = *(u32 *)(p + 8);
            for (u64 e = p + 16; e < p + size; e += esz) {
                u64 addr = *(u64 *)e, len = *(u64 *)(e + 8); u32 t = *(u32 *)(e + 16);
                if (t == 1) range_free(addr, len);
            }
        }
        p += (size + 7) & ~7UL;
    }
    range_used(0, 0x100000);
    range_used((u64)_kernel_start, (u64)(_kernel_end - _kernel_start));
    range_used(mbi, total);
    hint = 0;
}

u64 pmm_alloc(void) {
    for (u64 n = 0; n < MAX_PAGES; n++) {
        u64 i = (hint + n) % MAX_PAGES;
        if (!is_used(i)) { set_used(i); hint = i + 1; memset((void *)(i << 12), 0, PAGE_SIZE); return i << 12; }
    }
    return 0;
}
void pmm_free(u64 pa) { set_free(pa >> 12); }
u64  pmm_free_pages(void) { return nfree; }
