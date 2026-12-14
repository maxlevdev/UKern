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
static boot_module_t boot_modules[BOOT_MODULE_MAX];
static u32 boot_module_total;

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

static bool module_is_in_usable_memory(u64 mbi, u32 total_size,
                                       u64 module_start, u64 module_end) {
    u64 end = mbi + total_size;
    for (u64 p = mbi + 8; p <= end && end - p >= 8;) {
        u32 type = *(volatile u32 *)p;
        u32 size = *(volatile u32 *)(p + 4);
        if (type == 0) break;
        if (type == 6) {
            if (size < 16) return false;
            u32 entry_size = *(volatile u32 *)(p + 8);
            if (entry_size < 24 || (size - 16) % entry_size) return false;
            for (u64 e = p + 16; e + entry_size <= p + size; e += entry_size) {
                u64 base = *(volatile u64 *)e;
                u64 length = *(volatile u64 *)(e + 8);
                u32 kind = *(volatile u32 *)(e + 16);
                if (kind != 1 || base >= PHYS_LIMIT || !length) continue;
                u64 usable_end = clamp_end(base, length);
                if (module_start >= base && module_end <= usable_end)
                    return true;
            }
        }
        u64 advance = ((u64)size + 7) & ~7UL;
        if (advance > end - p) return false;
        p += advance;
    }
    return false;
}

static bool ranges_overlap(u64 a_start, u64 a_end,
                           u64 b_start, u64 b_end) {
    return a_start < b_end && b_start < a_end;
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
    memset(boot_modules, 0, sizeof(boot_modules));
    boot_module_total = 0;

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
        if (type == 3) { /* Multiboot2 module */
            if (size < 17 || boot_module_total >= BOOT_MODULE_MAX)
                panic("invalid or excessive Multiboot2 module tag");
            u64 module_start = *(volatile u32 *)(p + 8);
            u64 module_end = *(volatile u32 *)(p + 12);
            if (module_start >= module_end || module_end > PHYS_LIMIT)
                panic("Multiboot2 module outside tracked physical window");

            const char *command_line = (const char *)(p + 16);
            u32 command_length = 0;
            while (command_length < size - 16 && command_line[command_length])
                ++command_length;
            if (!command_length || command_length >= BOOT_MODULE_CMDLINE_MAX ||
                command_length == size - 16)
                panic("invalid Multiboot2 module command line");
            for (u32 i = 0; i < boot_module_total; ++i)
                if (memcmp(boot_modules[i].command_line, command_line,
                           command_length + 1) == 0)
                    panic("duplicate Multiboot2 module name: %s", command_line);

            boot_module_t *module = &boot_modules[boot_module_total++];
            module->start = module_start;
            module->end = module_end;
            memcpy(module->command_line, command_line, command_length);
            module->command_line[command_length] = '\0';
        }

        u64 advance = ((u64)size + 7) & ~7UL;
        if (advance > end - p) panic("Multiboot2 tag alignment overflow");
        p += advance;
    }

    if (!found_end) panic("Multiboot2 end tag not found");
    if (!found_mmap) panic("Multiboot2 memory map not found");

    /* Validate boot modules before reserving them from the physical allocator. */
    u64 kernel_start = (u64)_kernel_start;
    u64 kernel_end = (u64)_kernel_end;
    u64 mbi_end = mbi + total_size;
    for (u32 i = 0; i < boot_module_total; ++i) {
        boot_module_t *module = &boot_modules[i];
        if (module->start < 0x100000 ||
            !module_is_in_usable_memory(mbi, total_size,
                                        module->start, module->end) ||
            ranges_overlap(module->start, module->end, kernel_start, kernel_end) ||
            ranges_overlap(module->start, module->end, mbi, mbi_end))
            panic("Multiboot2 module %s overlaps reserved memory or is not usable RAM",
                  module->command_line);
        for (u32 j = 0; j < i; ++j)
            if (ranges_overlap(module->start, module->end,
                               boot_modules[j].start, boot_modules[j].end))
                panic("overlapping Multiboot2 modules");
    }

    /* Reserve low firmware memory, the complete kernel image, boot data and modules. */
    mark_range_used(0, 0x100000);
    mark_range_used(kernel_start, kernel_end - kernel_start);
    mark_range_used(mbi, total_size);
    for (u32 i = 0; i < boot_module_total; ++i)
        mark_range_used(boot_modules[i].start,
                        boot_modules[i].end - boot_modules[i].start);

    initialized = true;
    kprintf("pmm: %lu free pages (tracked physical window=%lu MiB), boot modules=%u\n",
            free_count, PHYS_LIMIT / (1024 * 1024), boot_module_total);
}

bool boot_module_find(const char *command_line, boot_module_t *out) {
    if (!command_line || !out) return false;
    for (u32 i = 0; i < boot_module_total; ++i) {
        usize length = 0;
        while (command_line[length] && length < BOOT_MODULE_CMDLINE_MAX)
            ++length;
        if (length == BOOT_MODULE_CMDLINE_MAX) return false;
        if (memcmp(boot_modules[i].command_line, command_line, length + 1) == 0) {
            *out = boot_modules[i];
            return true;
        }
    }
    return false;
}

u32 boot_module_count(void) { return boot_module_total; }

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
