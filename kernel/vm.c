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

#define USER_PML4_INDEX 1U
#define VM_SPACE_SLOTS 16U
#define KSTACK_SLOTS 32U
#define KSTACK_BASE 0x40000000ULL
#define KSTACK_STRIDE (3ULL * PAGE_SIZE)

struct vm_space {
    u64 cr3;
    u64 id;
    bool used;
};

static bool nx_available;
static bool vm_ready;
static u64 kernel_cr3;
static u64 *kernel_pml4;
static vm_space_t spaces[VM_SPACE_SLOTS];
static bool kstack_used[KSTACK_SLOTS];
static vm_space_t *active_space;
static u64 next_space_id = 1;
static u64 cr3_switches;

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

static void sync_kernel_pml4_entry(u32 index) {
    if (!kernel_pml4 || index >= 512 || index == USER_PML4_INDEX)
        return;
    u64 entry = kernel_pml4[index];
    for (u32 i = 0; i < VM_SPACE_SLOTS; ++i) {
        if (!spaces[i].used) continue;
        u64 *root = (u64 *)(spaces[i].cr3 & PTE_ADDR);
        root[index] = entry;
    }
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

static bool get_leaf_from_root(u64 *pml4, u64 va, bool create,
                               bool user, u64 **leaf_out) {
    u64 i4 = (va >> 39) & 0x1ff;
    u64 i3 = (va >> 30) & 0x1ff;
    u64 i2 = (va >> 21) & 0x1ff;
    u64 i1 = (va >> 12) & 0x1ff;

    if (!(pml4[i4] & PTE_P)) {
        if (!create) return false;
        u64 *next = alloc_table();
        if (!next) return false;
        pml4[i4] = (u64)next | PTE_P | PTE_W | (user ? PTE_U : 0);
    } else if (user && create) {
        pml4[i4] |= PTE_U;
    }

    u64 *pdpt = (u64 *)(pml4[i4] & PTE_ADDR);
    if (pdpt[i3] & PTE_PS) return false;
    if (!(pdpt[i3] & PTE_P)) {
        if (!create) return false;
        u64 *next = alloc_table();
        if (!next) return false;
        pdpt[i3] = (u64)next | PTE_P | PTE_W | (user ? PTE_U : 0);
    } else if (user && create) {
        pdpt[i3] |= PTE_U;
    }

    u64 *pd = (u64 *)(pdpt[i3] & PTE_ADDR);
    if ((pd[i2] & (PTE_P | PTE_PS)) == (PTE_P | PTE_PS)) {
        if (!split_2m(&pd[i2])) return false;
        if (user && create) pd[i2] |= PTE_U;
    } else if (!(pd[i2] & PTE_P)) {
        if (!create) return false;
        u64 *next = alloc_table();
        if (!next) return false;
        pd[i2] = (u64)next | PTE_P | PTE_W | (user ? PTE_U : 0);
    } else if (user && create) {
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
    kernel_cr3 = read_cr3() & PTE_ADDR;
    if (!kernel_cr3 || kernel_cr3 >= (1ULL << 30))
        panic("kernel CR3 outside tracked physical window: %lx", kernel_cr3);
    kernel_pml4 = (u64 *)kernel_cr3;
    vm_ready = true;
    protect_kernel_image();
    kprintf("vm: CR3=%lx, NX=%s, 4-level paging active\n",
            read_cr3(), nx_available ? "enabled" : "unavailable");
}

bool vm_nx_enabled(void) {
    return nx_available;
}

static void prune_empty_tables(u64 *root, u64 va);

static bool vm_map_unlocked(u64 va, u64 pa, u64 flags) {
    if (!vm_ready || !canonical(va) ||
        (va & (PAGE_SIZE - 1)) || (pa & (PAGE_SIZE - 1)) ||
        (pa & ~PTE_ADDR) || !flags_valid(flags) || (flags & VM_USER) ||
        !kernel_pml4 || ((va >> 39) & 0x1ff) == USER_PML4_INDEX)
        return false;

    u64 *pte = NULL;
    if (!get_leaf_from_root(kernel_pml4, va, true, false, &pte)) {
        prune_empty_tables(kernel_pml4, va);
        return false;
    }
    if (*pte & PTE_P) return false;

    u64 entry = (pa & PTE_ADDR) | PTE_P;
    if (flags & VM_WRITE) entry |= PTE_W;
    if (flags & VM_USER) entry |= PTE_U;
    if (!(flags & VM_EXEC)) entry |= PTE_NX;
    *pte = entry;
    sync_kernel_pml4_entry((u32)((va >> 39) & 0x1ff));
    __asm__ volatile("mfence" ::: "memory");
    invlpg(va);
    return true;
}

bool vm_map(u64 va, u64 pa, u64 flags) {
    u64 irq_state = irq_save();
    bool result = vm_map_unlocked(va, pa, flags);
    irq_restore(irq_state);
    return result;
}

static bool vm_map_mmio_unlocked(u64 va, u64 pa) {
    if (!vm_ready || !canonical(va) ||
        (va & (PAGE_SIZE - 1)) || (pa & (PAGE_SIZE - 1)) ||
        (pa & ~PTE_ADDR))
        return false;

    u32 root_index = (u32)((va >> 39) & 0x1ff);
    if (root_index == USER_PML4_INDEX || !kernel_pml4)
        return false;
    u64 *pte = NULL;
    if (!get_leaf_from_root(kernel_pml4, va, true, false, &pte)) {
        prune_empty_tables(kernel_pml4, va);
        return false;
    }
    if (*pte & PTE_P) return false;

    /* Device registers must not be cached or combined with normal RAM accesses. */
    *pte = (pa & PTE_ADDR) | PTE_P | PTE_W | PTE_PCD | PTE_PWT | PTE_NX;
    sync_kernel_pml4_entry(root_index);
    __asm__ volatile("mfence" ::: "memory");
    invlpg(va);
    return true;
}

bool vm_map_mmio(u64 va, u64 pa) {
    u64 irq_state = irq_save();
    bool result = vm_map_mmio_unlocked(va, pa);
    irq_restore(irq_state);
    return result;
}

static bool table_empty(const u64 *table);

static void prune_empty_tables(u64 *root, u64 va) {
    u32 i4 = (va >> 39) & 0x1ff;
    u32 i3 = (va >> 30) & 0x1ff;
    u32 i2 = (va >> 21) & 0x1ff;
    if (!(root[i4] & PTE_P)) return;

    u64 *pdpt = (u64 *)(root[i4] & PTE_ADDR);
    if (pdpt[i3] & PTE_PS) return;
    if (!(pdpt[i3] & PTE_P)) {
        if (table_empty(pdpt)) {
            root[i4] = 0;
            if (root == kernel_pml4)
                sync_kernel_pml4_entry(i4);
            pmm_free((u64)pdpt);
        }
        return;
    }

    u64 *pd = (u64 *)(pdpt[i3] & PTE_ADDR);
    if (pd[i2] & PTE_PS) return;
    if (!(pd[i2] & PTE_P)) {
        if (table_empty(pd)) {
            pdpt[i3] = 0;
            pmm_free((u64)pd);
            if (table_empty(pdpt)) {
                root[i4] = 0;
                if (root == kernel_pml4)
                    sync_kernel_pml4_entry(i4);
                pmm_free((u64)pdpt);
            }
        }
        return;
    }

    u64 *pt = (u64 *)(pd[i2] & PTE_ADDR);
    if (!table_empty(pt)) return;
    pd[i2] = 0;
    pmm_free((u64)pt);
    if (!table_empty(pd)) return;
    pdpt[i3] = 0;
    pmm_free((u64)pd);
    if (!table_empty(pdpt)) return;
    root[i4] = 0;
    if (root == kernel_pml4)
        sync_kernel_pml4_entry(i4);
    pmm_free((u64)pdpt);
}

static bool vm_unmap_unlocked(u64 va, u64 *pa_out) {
    if (!vm_ready || !canonical(va) || (va & (PAGE_SIZE - 1)) ||
        !kernel_pml4 || ((va >> 39) & 0x1ff) == USER_PML4_INDEX)
        return false;

    u64 *pte = NULL;
    if (!get_leaf_from_root(kernel_pml4, va, false, false, &pte) ||
        !(*pte & PTE_P) || (*pte & PTE_U))
        return false;

    u64 old = *pte;
    *pte = 0;
    __asm__ volatile("mfence" ::: "memory");
    invlpg(va);
    if (pa_out) *pa_out = old & PTE_ADDR;
    prune_empty_tables(kernel_pml4, va);
    return true;
}

bool vm_unmap(u64 va, u64 *pa_out) {
    u64 irq_state = irq_save();
    bool result = vm_unmap_unlocked(va, pa_out);
    irq_restore(irq_state);
    return result;
}

static bool vm_protect_unlocked(u64 va, u64 flags) {
    if (!vm_ready || !canonical(va) ||
        (va & (PAGE_SIZE - 1)) || (flags & VM_USER) || !flags_valid(flags) ||
        !kernel_pml4 || ((va >> 39) & 0x1ff) == USER_PML4_INDEX)
        return false;

    u64 *pte = NULL;
    if (!get_leaf_from_root(kernel_pml4, va, false, false, &pte) ||
        !(*pte & PTE_P) || (*pte & PTE_U))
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

bool vm_protect(u64 va, u64 flags) {
    u64 irq_state = irq_save();
    bool result = vm_protect_unlocked(va, flags);
    irq_restore(irq_state);
    return result;
}

static bool vm_translate_unlocked(u64 va, u64 *pa_out, u64 *flags_out) {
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

bool vm_translate(u64 va, u64 *pa_out, u64 *flags_out) {
    u64 irq_state = irq_save();
    bool result = vm_translate_unlocked(va, pa_out, flags_out);
    irq_restore(irq_state);
    return result;
}

/* ---- M4 address spaces -------------------------------------------------- */

static bool user_va_valid(u64 va) {
    return canonical(va) && va >= VM_USER_BASE && va < VM_USER_LIMIT &&
           ((va >> 39) & 0x1ff) == USER_PML4_INDEX;
}

static u64 *space_root(const vm_space_t *space) {
    return vm_space_valid(space) ? (u64 *)(space->cr3 & PTE_ADDR) : NULL;
}

bool vm_space_valid(const vm_space_t *space) {
    if (!space) return false;
    for (u32 i = 0; i < VM_SPACE_SLOTS; ++i)
        if (space == &spaces[i]) return spaces[i].used;
    return false;
}

static bool vm_space_create_unlocked(vm_space_t **out) {
    if (!vm_ready || !out || !kernel_pml4) return false;
    *out = NULL;
    u32 slot = VM_SPACE_SLOTS;
    for (u32 i = 0; i < VM_SPACE_SLOTS; ++i)
        if (!spaces[i].used) { slot = i; break; }
    if (slot == VM_SPACE_SLOTS || (kernel_pml4[USER_PML4_INDEX] & PTE_P))
        return false;

    u64 root_pa = pmm_alloc();
    if (!root_pa) return false;
    u64 *root = (u64 *)root_pa;
    memcpy(root, kernel_pml4, PAGE_SIZE);
    root[USER_PML4_INDEX] = 0;

    vm_space_t *space = &spaces[slot];
    space->cr3 = root_pa;
    space->id = next_space_id++;
    space->used = true;
    *out = space;
    kprintf("vm: created address space id=%lu cr3=%lx (shared supervisor map)\n",
            space->id, space->cr3);
    return true;
}

bool vm_space_create(vm_space_t **out) {
    u64 irq_state = irq_save();
    bool result = vm_space_create_unlocked(out);
    irq_restore(irq_state);
    return result;
}

vm_space_t *vm_space_current(void) { return active_space; }
u64 vm_space_switch_count(void) { return cr3_switches; }

static bool vm_space_switch_unlocked(vm_space_t *space) {
    if (!vm_ready || (space && !vm_space_valid(space))) return false;
    u64 target = space ? space->cr3 : kernel_cr3;
    if ((read_cr3() & PTE_ADDR) != target) {
        write_cr3(target); /* PCID disabled: flush non-global TLB translations. */
        ++cr3_switches;
    }
    active_space = space;
    return true;
}

bool vm_space_switch(vm_space_t *space) {
    u64 irq_state = irq_save();
    bool result = vm_space_switch_unlocked(space);
    irq_restore(irq_state);
    return result;
}

static u64 effective_permissions(u64 e4, u64 e3, u64 e2, u64 e1) {
    u64 flags = 0;
    if ((e4 & PTE_W) && (e3 & PTE_W) &&
        (!e2 || (e2 & PTE_W)) && (!e1 || (e1 & PTE_W)))
        flags |= VM_WRITE;
    if ((e4 & PTE_U) && (e3 & PTE_U) &&
        (!e2 || (e2 & PTE_U)) && (!e1 || (e1 & PTE_U)))
        flags |= VM_USER;
    if (!((e4 | e3 | e2 | e1) & PTE_NX))
        flags |= VM_EXEC;
    return flags;
}

static bool translate_from_root(u64 *root, u64 va,
                                u64 *pa_out, u64 *flags_out) {
    if (!root || !canonical(va)) return false;
    u64 e4 = root[(va >> 39) & 0x1ff];
    if (!(e4 & PTE_P)) return false;
    u64 *pdpt = (u64 *)(e4 & PTE_ADDR);
    u64 e3 = pdpt[(va >> 30) & 0x1ff];
    if (!(e3 & PTE_P)) return false;
    if (e3 & PTE_PS) {
        if (pa_out) *pa_out = (e3 & HUGE_1G) | (va & ((1ULL << 30) - 1));
        if (flags_out) *flags_out = effective_permissions(e4, e3, 0, 0);
        return true;
    }
    u64 *pd = (u64 *)(e3 & PTE_ADDR);
    u64 e2 = pd[(va >> 21) & 0x1ff];
    if (!(e2 & PTE_P)) return false;
    if (e2 & PTE_PS) {
        if (pa_out) *pa_out = (e2 & HUGE_2M) | (va & ((1ULL << 21) - 1));
        if (flags_out) *flags_out = effective_permissions(e4, e3, e2, 0);
        return true;
    }
    u64 *pt = (u64 *)(e2 & PTE_ADDR);
    u64 e1 = pt[(va >> 12) & 0x1ff];
    if (!(e1 & PTE_P)) return false;
    if (pa_out) *pa_out = (e1 & PTE_ADDR) | (va & (PAGE_SIZE - 1));
    if (flags_out) *flags_out = effective_permissions(e4, e3, e2, e1);
    return true;
}

static bool vm_space_translate_unlocked(const vm_space_t *space, u64 va,
                        u64 *pa_out, u64 *flags_out) {
    return translate_from_root(space_root(space), va, pa_out, flags_out);
}

bool vm_space_translate(const vm_space_t *space, u64 va,
                        u64 *pa_out, u64 *flags_out) {
    u64 irq_state = irq_save();
    bool result = vm_space_translate_unlocked(space, va, pa_out, flags_out);
    irq_restore(irq_state);
    return result;
}

static bool vm_user_copy(const vm_space_t *space, u64 user_va,
                         void *kernel_buffer, usize length, bool to_user) {
    if ((!kernel_buffer && length) || !vm_space_valid(space)) return false;
    if (!length) return true;
    if (user_va < VM_USER_BASE || user_va >= VM_USER_LIMIT ||
        length > (usize)(VM_USER_LIMIT - user_va)) return false;

    u64 irq_state = irq_save();

    /* Preflight every page before copying any byte. This avoids partial
       copyout when a later page is unmapped or lacks the required rights. */
    usize checked = 0;
    while (checked < length) {
        u64 va = user_va + checked;
        u64 pa = 0, permissions = 0;
        if (!translate_from_root(space_root(space), va, &pa, &permissions) ||
            !(permissions & VM_USER) || (to_user && !(permissions & VM_WRITE)) ||
            pa >= (1ULL << 30)) {
            irq_restore(irq_state);
            return false;
        }
        usize chunk = (usize)(PAGE_SIZE - (va & (PAGE_SIZE - 1)));
        if (chunk > length - checked) chunk = length - checked;
        if (pa + chunk > (1ULL << 30)) {
            irq_restore(irq_state);
            return false;
        }
        checked += chunk;
    }

    usize copied = 0;
    while (copied < length) {
        u64 va = user_va + copied;
        u64 pa = 0;
        if (!translate_from_root(space_root(space), va, &pa, NULL)) {
            /* IRQ exclusion keeps this address space stable on this CPU. */
            irq_restore(irq_state);
            return false;
        }
        usize chunk = (usize)(PAGE_SIZE - (va & (PAGE_SIZE - 1)));
        if (chunk > length - copied) chunk = length - copied;
        if (to_user)
            memcpy((void *)pa, (const u8 *)kernel_buffer + copied, chunk);
        else
            memcpy((u8 *)kernel_buffer + copied, (const void *)pa, chunk);
        copied += chunk;
    }

    irq_restore(irq_state);
    return true;
}

bool vm_copy_from_user(const vm_space_t *space, void *dst, u64 src, usize n) {
    return vm_user_copy(space, src, dst, n, false);
}

bool vm_copy_to_user(const vm_space_t *space, u64 dst, const void *src, usize n) {
    return vm_user_copy(space, dst, (void *)src, n, true);
}

static bool vm_space_map_new_unlocked(vm_space_t *space, u64 va, u64 flags, u64 *pa_out) {
    if (pa_out) *pa_out = 0;
    if (!vm_space_valid(space) || !user_va_valid(va) ||
        (va & (PAGE_SIZE - 1)) || !(flags & VM_USER) || !flags_valid(flags))
        return false;
    u64 frame = pmm_alloc();
    if (!frame) return false;
    u64 *pte = NULL;
    u64 *root = space_root(space);
    if (!get_leaf_from_root(root, va, true, true, &pte) ||
        (*pte & PTE_P)) {
        pmm_free(frame);
        prune_empty_tables(root, va);
        return false;
    }
    u64 entry = frame | PTE_P | PTE_U;
    if (flags & VM_WRITE) entry |= PTE_W;
    if (!(flags & VM_EXEC)) entry |= PTE_NX;
    *pte = entry;
    __asm__ volatile("mfence" ::: "memory");
    if (active_space == space) invlpg(va);
    if (pa_out) *pa_out = frame;
    return true;
}

bool vm_space_map_new(vm_space_t *space, u64 va, u64 flags, u64 *pa_out) {
    u64 irq_state = irq_save();
    bool result = vm_space_map_new_unlocked(space, va, flags, pa_out);
    irq_restore(irq_state);
    return result;
}

static bool vm_space_protect_unlocked(vm_space_t *space, u64 va, u64 flags) {
    if (!vm_space_valid(space) || !user_va_valid(va) ||
        (va & (PAGE_SIZE - 1)) || !(flags & VM_USER) || !flags_valid(flags))
        return false;
    u64 *pte = NULL;
    if (!get_leaf_from_root(space_root(space), va, false, true, &pte) ||
        !(*pte & PTE_P) || !(*pte & PTE_U))
        return false;
    u64 entry = (*pte & PTE_ADDR) | PTE_P | PTE_U;
    if (flags & VM_WRITE) entry |= PTE_W;
    if (!(flags & VM_EXEC)) entry |= PTE_NX;
    *pte = entry;
    __asm__ volatile("mfence" ::: "memory");
    if (active_space == space) invlpg(va);
    return true;
}

bool vm_space_protect(vm_space_t *space, u64 va, u64 flags) {
    u64 irq_state = irq_save();
    bool result = vm_space_protect_unlocked(space, va, flags);
    irq_restore(irq_state);
    return result;
}

static bool table_empty(const u64 *table) {
    for (u32 i = 0; i < 512; ++i)
        if (table[i] & PTE_P) return false;
    return true;
}

static bool vm_space_unmap_unlocked(vm_space_t *space, u64 va) {
    if (!vm_space_valid(space) || !user_va_valid(va) ||
        (va & (PAGE_SIZE - 1))) return false;
    u64 *root = space_root(space);
    u32 i4 = (va >> 39) & 0x1ff, i3 = (va >> 30) & 0x1ff;
    u32 i2 = (va >> 21) & 0x1ff, i1 = (va >> 12) & 0x1ff;
    if (!(root[i4] & PTE_P)) return false;
    u64 *pdpt = (u64 *)(root[i4] & PTE_ADDR);
    if (!(pdpt[i3] & PTE_P) || (pdpt[i3] & PTE_PS)) return false;
    u64 *pd = (u64 *)(pdpt[i3] & PTE_ADDR);
    if (!(pd[i2] & PTE_P) || (pd[i2] & PTE_PS)) return false;
    u64 *pt = (u64 *)(pd[i2] & PTE_ADDR);
    u64 old = pt[i1];
    if (!(old & PTE_P) || !(old & PTE_U)) return false;

    pt[i1] = 0;
    __asm__ volatile("mfence" ::: "memory");
    if (active_space == space) invlpg(va);
    pmm_free(old & PTE_ADDR);

    prune_empty_tables(root, va);
    return true;
}

bool vm_space_unmap(vm_space_t *space, u64 va) {
    u64 irq_state = irq_save();
    bool result = vm_space_unmap_unlocked(space, va);
    irq_restore(irq_state);
    return result;
}

static void destroy_user_branch(u64 *root) {
    u64 e4 = root[USER_PML4_INDEX];
    if (!(e4 & PTE_P)) return;
    u64 *pdpt = (u64 *)(e4 & PTE_ADDR);
    for (u32 i3 = 0; i3 < 512; ++i3) {
        if (!(pdpt[i3] & PTE_P)) continue;
        if (pdpt[i3] & PTE_PS) panic("unexpected 1 GiB user leaf");
        u64 *pd = (u64 *)(pdpt[i3] & PTE_ADDR);
        for (u32 i2 = 0; i2 < 512; ++i2) {
            if (!(pd[i2] & PTE_P)) continue;
            if (pd[i2] & PTE_PS) panic("unexpected 2 MiB user leaf");
            u64 *pt = (u64 *)(pd[i2] & PTE_ADDR);
            for (u32 i1 = 0; i1 < 512; ++i1) {
                if (pt[i1] & PTE_P) {
                    if (!(pt[i1] & PTE_U))
                        panic("supervisor leaf in private user address space");
                    pmm_free(pt[i1] & PTE_ADDR);
                    pt[i1] = 0;
                }
            }
            pd[i2] = 0;
            pmm_free((u64)pt);
        }
        pdpt[i3] = 0;
        pmm_free((u64)pd);
    }
    root[USER_PML4_INDEX] = 0;
    pmm_free((u64)pdpt);
}

static bool vm_space_destroy_unlocked(vm_space_t *space) {
    if (!vm_space_valid(space) || space == active_space ||
        sched_space_references(space) != 0) return false;
    u64 root_pa = space->cr3 & PTE_ADDR;
    u64 *root = (u64 *)root_pa;
    destroy_user_branch(root);
    pmm_free(root_pa);
    space->cr3 = 0;
    space->id = 0;
    space->used = false;
    return true;
}

bool vm_space_destroy(vm_space_t *space) {
    u64 irq_state = irq_save();
    bool result = vm_space_destroy_unlocked(space);
    irq_restore(irq_state);
    return result;
}

bool vm_kernel_stack_alloc(u64 *pa_out, u64 *va_out) {
    if (!vm_ready || !pa_out || !va_out || !nx_available) return false;
    *pa_out = 0;
    *va_out = 0;
    u64 flags = irq_save();
    u32 slot = KSTACK_SLOTS;
    for (u32 i = 0; i < KSTACK_SLOTS; ++i)
        if (!kstack_used[i]) { slot = i; break; }
    if (slot == KSTACK_SLOTS) { irq_restore(flags); return false; }

    u64 frame = pmm_alloc();
    if (!frame) { irq_restore(flags); return false; }
    u64 va = KSTACK_BASE + (u64)slot * KSTACK_STRIDE + PAGE_SIZE;
    if (!vm_map(va, frame, VM_WRITE)) {
        pmm_free(frame);
        irq_restore(flags);
        return false;
    }
    kstack_used[slot] = true;
    *pa_out = frame;
    *va_out = va;
    irq_restore(flags);
    return true;
}

static bool vm_kernel_stack_free_unlocked(u64 pa, u64 va) {
    if (!vm_ready || !pa || (pa & (PAGE_SIZE - 1)) ||
        (va & (PAGE_SIZE - 1)) || va < KSTACK_BASE + PAGE_SIZE)
        return false;
    u64 offset = va - (KSTACK_BASE + PAGE_SIZE);
    if (offset % KSTACK_STRIDE) return false;
    u64 slot = offset / KSTACK_STRIDE;
    if (slot >= KSTACK_SLOTS || !kstack_used[slot]) return false;
    u64 unmapped = 0;
    if (!vm_unmap(va, &unmapped) || unmapped != pa) return false;
    pmm_free(pa);
    kstack_used[slot] = false;
    return true;
}
bool vm_kernel_stack_free(u64 pa, u64 va) {
    u64 irq_state = irq_save();
    bool result = vm_kernel_stack_free_unlocked(pa, va);
    irq_restore(irq_state);
    return result;
}
