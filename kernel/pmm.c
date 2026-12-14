#include "ukern.h"

#define MAX_PAGES       (1UL << 18) /* 262144 pages = 1 GiB */
#define PHYS_LIMIT      (MAX_PAGES * PAGE_SIZE)
#define BITMAP_WORDS    (MAX_PAGES / 64)
#define MBI_MAX_BYTES   (1UL << 20)

extern char _kernel_start[], _kernel_end[];

static u64 used_map[BITMAP_WORDS];
static u64 alloc_map[BITMAP_WORDS];
static u64 free_count;
static u64 alloc_hint;
static bool initialized;

static bool bit_test(const u64 *map, u64 page) {
    return (map[page / 64] & (1UL << (page % 64))) != 0;
}

static void mark_used(u64 page) {
    u64 mask = 1UL << (page % 64);
    u64 *word = &used_map[page / 64];
    if (!(*word & mask)) {
        *word |= mask;
        if (free_count) --free_count;
    }
}

static void mark_free(u64 page) {
    u64 mask = 1UL << (page % 64);
    u64 *word = &used_map[page / 64];
    if (*word & mask) {
        *word &= ~mask;
        ++free_count;
    }
}

static u64 clamp_end(u64 start, u64 length) {
    if (start >= PHYS_LIMIT || length == 0) return start;
    if (length > PHYS_LIMIT - start) return PHYS_LIMIT;
    return start + length;
}

static void mark_range_free(u64 start, u64 length) {
    if (!length || start >= PHYS_LIMIT) return;
    u64 end = clamp_end(start, length);
    if (start > PHYS_LIMIT - (PAGE_SIZE - 1)) return;
    u64 first = (start + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    end &= ~(PAGE_SIZE - 1);
    for (u64 p = first; p < end; p += PAGE_SIZE)
        mark_free(p / PAGE_SIZE);
}

static void mark_range_used(u64 start, u64 length) {
    if (!length || start >= PHYS_LIMIT) return;
    u64 end = clamp_end(start, length);
    u64 first = start & ~(PAGE_SIZE - 1);
    for (u64 p = first; p < end; p += PAGE_SIZE)
        mark_used(p / PAGE_SIZE);
}

void pmm_init(u64 mbi) {
    if (!mbi || mbi >= PHYS_LIMIT - 8)
        panic("invalid Multiboot2 information pointer: %lx", mbi);

    u32 total_size = *(volatile u32 *)mbi;
    if (total_size < 16 || total_size > MBI_MAX_BYTES ||
        (u64)total_size > PHYS_LIMIT - mbi)
        panic("invalid Multiboot2 information size: %u", total_size);

    memset(used_map, 0xff, sizeof(used_map));
    memset(alloc_map, 0, sizeof(alloc_map));
    free_count = 0;
    alloc_hint = 0;
    initialized = false;

    u64 end = mbi + total_size;
    u64 p = mbi + 8;
    bool found_mmap = false;
    bool found_end = false;

    while (p <= end && end - p >= 8) {
        u32 type = *(volatile u32 *)p;
        u32 size = *(volatile u32 *)(p + 4);
        if (size < 8 || (u64)size > end - p)
            panic("malformed Multiboot2 tag at %lx", p);

        if (type == 0) {
            if (size != 8) panic("invalid Multiboot2 end tag");
            found_end = true;
            break;
        }

        if (type == 6) { /* memory map */
            if (size < 16) panic("short Multiboot2 memory-map tag");
            u32 entry_size = *(volatile u32 *)(p + 8);
            if (entry_size < 24 || (size - 16) % entry_size != 0)
                panic("invalid Multiboot2 memory-map entry size");

            for (u64 e = p + 16; e + entry_size <= p + size; e += entry_size) {
                u64 base = *(volatile u64 *)e;
                u64 length = *(volatile u64 *)(e + 8);
                u32 kind = *(volatile u32 *)(e + 16);
                if (kind == 1) mark_range_free(base, length);
            }
            found_mmap = true;
        }

        u64 advance = ((u64)size + 7) & ~7UL;
        if (advance > end - p) panic("Multiboot2 tag alignment overflow");
        p += advance;
    }

    if (!found_end) panic("Multiboot2 end tag not found");
    if (!found_mmap) panic("Multiboot2 memory map not found");

    /* Reserve low firmware memory, the complete kernel image, and boot data. */
    mark_range_used(0, 0x100000);
    mark_range_used((u64)_kernel_start, (u64)(_kernel_end - _kernel_start));
    mark_range_used(mbi, total_size);

    initialized = true;
    kprintf("pmm: %lu free pages (tracked physical window=%lu MiB)\n",
            free_count, PHYS_LIMIT / (1024 * 1024));
}

u64 pmm_alloc(void) {
    if (!initialized) panic("pmm_alloc before pmm_init");

    for (u64 checked = 0; checked < MAX_PAGES; ++checked) {
        u64 page = (alloc_hint + checked) % MAX_PAGES;
        if (!bit_test(used_map, page)) {
            used_map[page / 64] |= 1UL << (page % 64);
            alloc_map[page / 64] |= 1UL << (page % 64);
            --free_count;
            alloc_hint = (page + 1) % MAX_PAGES;
            u64 pa = page * PAGE_SIZE;
            memset((void *)pa, 0, PAGE_SIZE);
            return pa;
        }
    }
    return 0;
}

void pmm_free(u64 pa) {
    if (!initialized) panic("pmm_free before pmm_init");
    if (!pa || (pa & (PAGE_SIZE - 1)) || pa >= PHYS_LIMIT)
        panic("invalid physical page free: %lx", pa);

    u64 page = pa / PAGE_SIZE;
    if (!bit_test(alloc_map, page))
        panic("double free or non-allocator page: %lx", pa);

    alloc_map[page / 64] &= ~(1UL << (page % 64));
    mark_free(page);
    if (page < alloc_hint) alloc_hint = page;
}

u64 pmm_free_pages(void) {
    return initialized ? free_count : 0;
}

u64 pmm_total_pages(void) {
    return MAX_PAGES;
}
