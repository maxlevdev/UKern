#include "ukern.h"

static void require(bool condition, const char *what) {
    if (!condition) panic("self-test failed: %s", what);
    kprintf("[test] PASS: %s\n", what);
}

void kernel_selftest(void) {
    char a[32], b[32];
    memset(a, 0, sizeof(a));
    memcpy(a, "ukern-runtime", 14);
    require(memcmp(a, "ukern-runtime", 14) == 0, "freestanding memcpy/memset/memcmp");

    memmove(a + 2, a, 12);
    require(memcmp(a + 2, "ukern-runtime", 12) == 0, "overlapping memmove");
    memcpy(b, a + 2, 12);
    require(memcmp(b, "ukern-runtime", 12) == 0, "runtime copy after overlap");

    endpoint_t empty_ep = ENDPOINT_INIT;
    msg_t empty_msg = { .label = 0x55 };
    require(!ipc_try_send(&empty_ep, &empty_msg) &&
            !ipc_try_recv(&empty_ep, &empty_msg),
            "nonblocking IPC reports an empty endpoint without blocking");

    u64 before = pmm_free_pages();
    u64 p1 = pmm_alloc();
    u64 p2 = pmm_alloc();
    require(p1 && p2 && p1 != p2, "PMM allocates distinct physical pages");
    require(pmm_free_pages() + 2 == before, "PMM free-page accounting on allocate");
    require(*(volatile u64 *)p1 == 0 && *(volatile u64 *)p2 == 0,
            "PMM returns zeroed pages");
    pmm_free(p2);
    pmm_free(p1);
    require(pmm_free_pages() == before, "PMM free restores accounting");

    vm_init();
    extern char _text_start[], _rodata_start[], _data_start[];
    u64 image_pa = 0, image_flags = 0;
    require(vm_translate((u64)_text_start, &image_pa, &image_flags) &&
            (image_flags & VM_EXEC) && !(image_flags & VM_WRITE),
            "kernel text is executable and read-only (RX)");
    if (vm_nx_enabled()) {
        require(vm_translate((u64)_rodata_start, &image_pa, &image_flags) &&
                !(image_flags & VM_EXEC) && !(image_flags & VM_WRITE),
                "kernel rodata is read-only and non-executable (R/NX)");
        require(vm_translate((u64)_data_start, &image_pa, &image_flags) &&
                (image_flags & VM_WRITE) && !(image_flags & VM_EXEC),
                "kernel data is writable and non-executable (RW/NX)");
    }

    u64 pa = pmm_alloc();
    require(pa != 0, "PMM supplies a page for virtual-memory test");

    const u64 high_va = 0xffff800000001000ULL;
    require(!vm_map(high_va + 1, pa, VM_EXEC),
            "VM rejects unaligned virtual addresses");
    require(!vm_map(high_va, pa, VM_WRITE | VM_EXEC),
            "VM enforces write-xor-execute policy");
    require(vm_map(high_va, pa, VM_EXEC), "4-level VM map into a fresh PML4 branch");

    u64 translated = 0, flags = 0;
    require(vm_translate(high_va + 37, &translated, &flags) &&
            translated == pa + 37 && (flags & VM_EXEC),
            "virtual-to-physical translation and leaf permission decode");

    require(vm_protect(high_va, 0), "VM protect read-only, non-executable page");
    require(vm_translate(high_va, &translated, &flags) &&
            translated == pa && !(flags & VM_WRITE) && !(flags & VM_EXEC),
            "NX and read-only permission are reflected by translation");

    u64 unmapped = 0;
    require(vm_unmap(high_va, &unmapped) && unmapped == pa,
            "VM unmap returns the physical frame");
    pmm_free(pa);

    /* Exercise a 2 MiB boot huge-page split without leaving the identity map altered. */
    const u64 split_va = 0x3ff00000ULL;
    u64 original_pa = 0;
    require(vm_translate(split_va, &original_pa, NULL) &&
            original_pa == split_va,
            "bootstrap 2 MiB identity mapping is present");
    require(vm_unmap(split_va, &unmapped) && unmapped == original_pa,
            "VM splits a 2 MiB mapping for a 4 KiB unmap");

    u64 split_page = pmm_alloc();
    require(split_page != 0, "allocate frame for split-page remap");
    require(vm_map(split_va, split_page, VM_WRITE),
            "map a 4 KiB page inside the split huge-page region");
    require(vm_translate(split_va + 123, &translated, &flags) &&
            translated == split_page + 123 && (flags & VM_WRITE) &&
            !(flags & VM_EXEC),
            "split-page translation and W^X permission");
    require(vm_unmap(split_va, &unmapped) && unmapped == split_page,
            "unmap split-page replacement");
    require(vm_map(split_va, original_pa, VM_WRITE),
            "restore the bootstrap identity mapping as writable/NX");
    pmm_free(split_page);

    require(pmm_free_pages() > 0, "PMM retains available memory after VM tests");
    kprintf("[test] memory and paging tests complete\n");
}
