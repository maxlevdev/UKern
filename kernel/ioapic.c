#include "ukern.h"

#define IOAPIC_REG_ID       0x00
#define IOAPIC_REG_VERSION  0x01
#define IOAPIC_REG_REDIR    0x10
#define IOAPIC_REDIR_MASK   (1U << 16)
#define IOAPIC_VA_BASE      0xffff8000fec00000ULL

typedef struct {
    bool valid;
    u8 id;
    u32 gsi_base;
    u32 max_redir;
    volatile u32 *mmio;
} ioapic_t;

static ioapic_t controllers[ACPI_MAX_IOAPICS];
static u32 controller_count;
static u32 destination_apic_id;

static u32 ioapic_read_reg(ioapic_t *io, u8 reg) {
    u64 flags = irq_save();
    io->mmio[0] = reg;
    __asm__ volatile("mfence" ::: "memory");
    u32 value = io->mmio[4];
    __asm__ volatile("mfence" ::: "memory");
    irq_restore(flags);
    return value;
}

static void ioapic_write_reg(ioapic_t *io, u8 reg, u32 value) {
    u64 flags = irq_save();
    io->mmio[0] = reg;
    __asm__ volatile("mfence" ::: "memory");
    io->mmio[4] = value;
    __asm__ volatile("mfence" ::: "memory");
    irq_restore(flags);
}

static ioapic_t *find_controller(u32 gsi, u32 *pin_out) {
    for (u32 i = 0; i < controller_count; ++i) {
        ioapic_t *io = &controllers[i];
        u64 end = (u64)io->gsi_base + io->max_redir;
        if (gsi >= io->gsi_base && gsi <= end) {
            *pin_out = gsi - io->gsi_base;
            return io;
        }
    }
    return NULL;
}

bool ioapic_init(const acpi_madt_info_t *madt, u32 local_apic_id) {
    if (!madt || !madt->ioapic_count ||
        madt->ioapic_count > ACPI_MAX_IOAPICS)
        return false;

    memset(controllers, 0, sizeof(controllers));
    controller_count = 0;
    destination_apic_id = local_apic_id;

    for (u32 i = 0; i < madt->ioapic_count; ++i) {
        const acpi_ioapic_info_t *desc = &madt->ioapics[i];
        if (!desc->address || (desc->address & (PAGE_SIZE - 1)) ||
            desc->address >= (1ULL << 52))
            continue;

        u64 va = IOAPIC_VA_BASE + (u64)i * PAGE_SIZE;
        if (!vm_map_mmio(va, desc->address)) {
            kprintf("ioapic: cannot map controller %u at %lx\n",
                    i, desc->address);
            continue;
        }

        ioapic_t *io = &controllers[controller_count];
        io->mmio = (volatile u32 *)va;
        u32 version = ioapic_read_reg(io, IOAPIC_REG_VERSION);
        u32 max_redir = (version >> 16) & 0xff;
        if ((version & 0xff) == 0 || (version & 0xff) == 0xff ||
            max_redir > 119) {
            kprintf("ioapic: invalid version register %08x\n", version);
            continue;
        }

        io->id = (u8)((ioapic_read_reg(io, IOAPIC_REG_ID) >> 24) & 0x0f);
        io->gsi_base = desc->gsi_base;
        io->max_redir = max_redir;
        io->valid = true;
        ++controller_count;

        /* Keep every external input masked until a device driver owns it. */
        for (u32 pin = 0; pin <= io->max_redir; ++pin) {
            u8 low_reg = (u8)(IOAPIC_REG_REDIR + pin * 2);
            u32 low = ioapic_read_reg(io, low_reg);
            ioapic_write_reg(io, low_reg, low | IOAPIC_REDIR_MASK);
        }

        kprintf("ioapic: id=%u version=%u gsi=%u..%u; all inputs masked\n",
                io->id, version & 0xff, io->gsi_base,
                io->gsi_base + io->max_redir);
    }

    return controller_count != 0;
}

bool ioapic_route_gsi(u32 gsi, u8 vector, bool active_low,
                      bool level_triggered, bool masked) {
    if (vector < 0x50 || vector > 0xef || destination_apic_id > 0xff)
        return false;
    if (!masked && !irq_handler_registered(vector))
        return false;

    u32 pin = 0;
    ioapic_t *io = find_controller(gsi, &pin);
    if (!io) return false;

    u8 low_reg = (u8)(IOAPIC_REG_REDIR + pin * 2);
    u8 high_reg = (u8)(low_reg + 1);
    u32 low = vector;
    if (active_low) low |= 1U << 13;
    if (level_triggered) low |= 1U << 15;
    if (masked) low |= IOAPIC_REDIR_MASK;

    /* Keep the selector/window pair and both redirection halves indivisible. */
    u64 flags = irq_save();
    ioapic_write_reg(io, high_reg, destination_apic_id << 24);
    ioapic_write_reg(io, low_reg, low);
    irq_restore(flags);
    return true;
}

bool ioapic_mask_gsi(u32 gsi, bool masked) {
    u32 pin = 0;
    ioapic_t *io = find_controller(gsi, &pin);
    if (!io) return false;
    u8 low_reg = (u8)(IOAPIC_REG_REDIR + pin * 2);
    u64 flags = irq_save();
    u32 low = ioapic_read_reg(io, low_reg);
    u8 vector = (u8)(low & 0xff);
    if (!masked && (destination_apic_id > 0xff ||
                    !irq_handler_registered(vector))) {
        irq_restore(flags);
        return false;
    }
    if (masked) low |= IOAPIC_REDIR_MASK;
    else low &= ~IOAPIC_REDIR_MASK;
    ioapic_write_reg(io, low_reg, low);
    irq_restore(flags);
    return true;
}

bool ioapic_route_isa_irq(const acpi_madt_info_t *madt, u8 irq,
                          u8 vector, bool masked) {
    if (!madt) return false;
    u32 gsi = irq;
    bool active_low = false;
    bool level = false;

    for (u32 i = 0; i < madt->override_count; ++i) {
        const acpi_iso_info_t *iso = &madt->overrides[i];
        if (iso->source == irq) {
            gsi = iso->gsi;
            active_low = iso->active_low;
            level = iso->level_triggered;
            break;
        }
    }
    return ioapic_route_gsi(gsi, vector, active_low, level, masked);
}

bool ioapic_selftest(void) {
    if (!controller_count) return false;

    /* IRQ1 is installed as a masked route; no device interrupt is enabled. */
    bool route_ok = false;
    for (u32 i = 0; i < controller_count; ++i) {
        ioapic_t *io = &controllers[i];
        for (u32 pin = 0; pin <= io->max_redir; ++pin) {
            u8 low_reg = (u8)(IOAPIC_REG_REDIR + pin * 2);
            if (!(ioapic_read_reg(io, low_reg) & IOAPIC_REDIR_MASK))
                return false;
        }
    }

    /* A caller must not unmask an input without a registered ISR handler. */
    ioapic_t *first = &controllers[0];
    if (irq_handler_registered(0x52) ||
        ioapic_route_gsi(first->gsi_base, 0x52, false, false, false) ||
        ioapic_mask_gsi(first->gsi_base, false))
        return false;

    /* Locate vector 0x51 (the masked ISA IRQ1 test route). */
    for (u32 i = 0; i < controller_count; ++i) {
        ioapic_t *io = &controllers[i];
        for (u32 pin = 0; pin <= io->max_redir; ++pin) {
            u8 low_reg = (u8)(IOAPIC_REG_REDIR + pin * 2);
            u32 low = ioapic_read_reg(io, low_reg);
            if ((low & 0xff) == 0x51 && (low & IOAPIC_REDIR_MASK))
                route_ok = true;
        }
    }
    return route_ok;
}

u32 ioapic_count(void) {
    return controller_count;
}
