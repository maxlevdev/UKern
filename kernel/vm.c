#include "ukern.h"

/* x86-64 paging bits (4 KiB leaves; the boot map starts as 2 MiB leaves). */
#define PTE_P       (1ULL << 0)
#define PTE_W       (1ULL << 1)
#define PTE_U       (1ULL << 2)
#define PTE_PWT     (1ULL << 3)
#define PTE_PCD     (1ULL << 4)
#define PTE_A       (1ULL << 5)
#define PTE_D       (1ULL << 6)
#define PTE_PS      (1ULL << 7)
#define PTE_G       (1ULL << 8)
#define PTE_NX      (1ULL << 63)
#define PTE_ADDR    0x000ffffffffff000ULL
#define HUGE_2M     0x000fffffffe00000ULL
#define HUGE_1G     0x000fffffc0000000ULL
#define EFER_MSR    0xC0000080U
#define EFER_NXE    (1ULL << 11)

extern char _kernel_start[], _kernel_end[];
extern char _text_start[], _text_end[];
extern char _rodata_start[], _rodata_end[];
extern char _data_start[];

static bool nx_available;
static bool vm_ready;

static bool canonical(u64 va) {
    u64 upper = va >> 48;
    return (va & (1ULL << 47)) ? upper == 0xffff : upper == 0;
}

static u64 *root_table(void) {
    u64 pa = read_cr3() & PTE_ADDR;
    if (!pa || pa >= (1ULL << 30))
        panic("CR3 outside bootstrap identity map: %lx", pa);
    return (u64 *)pa;
}

static u64 *alloc_table(void) {
    u64 pa = pmm_alloc();
    if (!pa) return NULL;
    return (u64 *)pa;
}

static bool split_2m(u64 *pde) {
    u64 old = *pde;
    if (!(old & PTE_P) || !(old & PTE_PS)) return false;

    u64 *pt = alloc_table();
    if (!pt) return false;

    u64 base = old & HUGE_2M;
    u64 common = old & (PTE_P | PTE_W | PTE_U | PTE_PWT |
                        PTE_PCD | PTE_A | PTE_D | PTE_G | PTE_NX);
    common &= ~PTE_PS;

    for (u64 i = 0; i < 512; ++i)
        pt[i] = (base + i * PAGE_SIZE) | common;

    *pde = (u64)pt | PTE_P | PTE_W | (old & PTE_U);
    return true;
}

static bool get_leaf(u64 va, bool create, bool user, u64 **leaf_out) {
    u64 *pml4 = root_table();
    u64 i4 = (va >> 39) & 0x1ff;
    u64 i3 = (va >> 30) & 0x1ff;
    u64 i2 = (va >> 21) & 0x1ff;
    u64 i1 = (va >> 12) & 0x1ff;

    if (!(pml4[i4] & PTE_P)) {
        if (!create) return false;
        u64 *next = alloc_table();
        if (!next) return false;
        pml4[i4] = (u64)next | PTE_P | PTE_W | (user ? PTE_U : 0);
    } else if (user) {
        pml4[i4] |= PTE_U;
    }

    u64 *pdpt = (u64 *)(pml4[i4] & PTE_ADDR);
    if (pdpt[i3] & PTE_PS) return false; /* 1 GiB leaves are not split yet. */
    if (!(pdpt[i3] & PTE_P)) {
        if (!create) return false;
        u64 *next = alloc_table();
        if (!next) return false;
        pdpt[i3] = (u64)next | PTE_P | PTE_W | (user ? PTE_U : 0);
    } else if (user) {
        pdpt[i3] |= PTE_U;
    }

    u64 *pd = (u64 *)(pdpt[i3] & PTE_ADDR);
    if ((pd[i2] & (PTE_P | PTE_PS)) == (PTE_P | PTE_PS)) {
        if (!split_2m(&pd[i2])) return false;
        if (user) pd[i2] |= PTE_U;
    } else if (!(pd[i2] & PTE_P)) {
        if (!create) return false;
        u64 *next = alloc_table();
        if (!next) return false;
        pd[i2] = (u64)next | PTE_P | PTE_W | (user ? PTE_U : 0);
    } else if (user) {
        pd[i2] |= PTE_U;
    }

    u64 *pt = (u64 *)(pd[i2] & PTE_ADDR);
    *leaf_out = &pt[i1];
    return true;
}

static bool flags_valid(u64 flags) {
    if (flags & ~(VM_WRITE | VM_USER | VM_EXEC)) return false;
    if ((flags & VM_WRITE) && (flags & VM_EXEC)) return false; /* W^X */
    if (!nx_available && !(flags & VM_EXEC)) return false;
    return true;
}

static void protect_range(u64 start, u64 end, u64 flags) {
    for (u64 va = start; va < end; va += PAGE_SIZE) {
        if (!vm_protect(va, flags))
            panic("cannot protect kernel image page %lx (flags=%lx)", va, flags);
    }
}

static void protect_kernel_image(void) {
    /* The boot identity map begins RWX. Harden the kernel's own image after VM
       is available: header/rodata R+NX, text RX, and data/BSS RW+NX. */
    if (!nx_available) {
        protect_range((u64)_kernel_start, (u64)_text_start, VM_EXEC);
        protect_range((u64)_text_start, (u64)_text_end, VM_EXEC);
        protect_range((u64)_rodata_start, (u64)_rodata_end, VM_EXEC);
        kprintf("vm: NX unavailable; kernel text is read-only, data remains boot-mapped\n");
        return;
    }

    protect_range((u64)_kernel_start, (u64)_text_start, 0);
    protect_range((u64)_text_start, (u64)_text_end, VM_EXEC);
    protect_range((u64)_rodata_start, (u64)_rodata_end, 0);
    protect_range((u64)_data_start, (u64)_kernel_end, VM_WRITE);
    kprintf("vm: kernel image permissions: header R/NX, text RX, rodata R/NX, data RW/NX\n");
}

void vm_init(void) {
    nx_available = (read_msr(EFER_MSR) & EFER_NXE) != 0;
    vm_ready = true;
    protect_kernel_image();
    kprintf("vm: CR3=%lx, NX=%s, 4-level paging active\n",
            read_cr3(), nx_available ? "enabled" : "unavailable");
}

bool vm_nx_enabled(void) {
    return nx_available;
}

bool vm_map(u64 va, u64 pa, u64 flags) {
    if (!vm_ready || !canonical(va) ||
        (va & (PAGE_SIZE - 1)) || (pa & (PAGE_SIZE - 1)) ||
        (pa & ~PTE_ADDR) || !flags_valid(flags))
        return false;

    u64 *pte = NULL;
    if (!get_leaf(va, true, (flags & VM_USER) != 0, &pte))
        return false;
    if (*pte & PTE_P) return false;

    u64 entry = (pa & PTE_ADDR) | PTE_P;
    if (flags & VM_WRITE) entry |= PTE_W;
    if (flags & VM_USER) entry |= PTE_U;
    if (!(flags & VM_EXEC)) entry |= PTE_NX;
    *pte = entry;
    __asm__ volatile("mfence" ::: "memory");
    invlpg(va);
    return true;
}

bool vm_map_mmio(u64 va, u64 pa) {
    if (!vm_ready || !canonical(va) ||
        (va & (PAGE_SIZE - 1)) || (pa & (PAGE_SIZE - 1)) ||
        (pa & ~PTE_ADDR))
        return false;

    u64 *pte = NULL;
    if (!get_leaf(va, true, false, &pte) || (*pte & PTE_P))
        return false;

    /* Device registers must not be cached or combined with normal RAM accesses. */
    *pte = (pa & PTE_ADDR) | PTE_P | PTE_W | PTE_PCD | PTE_PWT | PTE_NX;
    __asm__ volatile("mfence" ::: "memory");
    invlpg(va);
    return true;
}

bool vm_unmap(u64 va, u64 *pa_out) {
    if (!vm_ready || !canonical(va) || (va & (PAGE_SIZE - 1)))
        return false;

    u64 *pte = NULL;
    if (!get_leaf(va, false, false, &pte) || !(*pte & PTE_P))
        return false;

    u64 old = *pte;
    *pte = 0;
    __asm__ volatile("mfence" ::: "memory");
    invlpg(va);
    if (pa_out) *pa_out = old & PTE_ADDR;
    return true;
}

bool vm_protect(u64 va, u64 flags) {
    if (!vm_ready || !canonical(va) ||
        (va & (PAGE_SIZE - 1)) || !flags_valid(flags))
        return false;

    u64 *pte = NULL;
    if (!get_leaf(va, false, (flags & VM_USER) != 0, &pte) || !(*pte & PTE_P))
        return false;

    u64 entry = *pte & PTE_ADDR;
    entry |= PTE_P;
    if (flags & VM_WRITE) entry |= PTE_W;
    if (flags & VM_USER) entry |= PTE_U;
    if (!(flags & VM_EXEC)) entry |= PTE_NX;
    *pte = entry;
    __asm__ volatile("mfence" ::: "memory");
    invlpg(va);
    return true;
}

bool vm_translate(u64 va, u64 *pa_out, u64 *flags_out) {
    if (!vm_ready || !canonical(va)) return false;

    u64 *pml4 = root_table();
    u64 e4 = pml4[(va >> 39) & 0x1ff];
    if (!(e4 & PTE_P)) return false;

    u64 *pdpt = (u64 *)(e4 & PTE_ADDR);
    u64 e3 = pdpt[(va >> 30) & 0x1ff];
    if (!(e3 & PTE_P)) return false;
    if (e3 & PTE_PS) {
        if (pa_out) *pa_out = (e3 & HUGE_1G) | (va & ((1ULL << 30) - 1));
        if (flags_out) {
            *flags_out = ((e3 & PTE_W) ? VM_WRITE : 0) |
                         ((e3 & PTE_U) ? VM_USER : 0) |
                         ((e3 & PTE_NX) ? 0 : VM_EXEC);
        }
        return true;
    }

    u64 *pd = (u64 *)(e3 & PTE_ADDR);
    u64 e2 = pd[(va >> 21) & 0x1ff];
    if (!(e2 & PTE_P)) return false;
    if (e2 & PTE_PS) {
        if (pa_out) *pa_out = (e2 & HUGE_2M) | (va & ((1ULL << 21) - 1));
        if (flags_out) {
            *flags_out = ((e2 & PTE_W) ? VM_WRITE : 0) |
                         ((e2 & PTE_U) ? VM_USER : 0) |
                         ((e2 & PTE_NX) ? 0 : VM_EXEC);
        }
        return true;
    }

    u64 *pt = (u64 *)(e2 & PTE_ADDR);
    u64 e1 = pt[(va >> 12) & 0x1ff];
    if (!(e1 & PTE_P)) return false;

    if (pa_out) *pa_out = (e1 & PTE_ADDR) | (va & (PAGE_SIZE - 1));
    if (flags_out) {
        *flags_out = ((e1 & PTE_W) ? VM_WRITE : 0) |
                     ((e1 & PTE_U) ? VM_USER : 0) |
                     ((e1 & PTE_NX) ? 0 : VM_EXEC);
    }
    return true;
}
