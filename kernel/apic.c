#include "ukern.h"

#define CPUID_LEAF_FEATURES 1U
#define CPUID_APIC           (1U << 9)
#define CPUID_X2APIC         (1U << 21)

#define IA32_APIC_BASE       0x1bU
#define APIC_BASE_X2          (1ULL << 10)
#define APIC_BASE_ENABLE      (1ULL << 11)
#define APIC_BASE_ADDRESS     0x000ffffffffff000ULL

#define LAPIC_MMIO_VA         0xffff8000fee00000ULL
#define LAPIC_ID              0x020
#define LAPIC_VERSION         0x030
#define LAPIC_TPR             0x080
#define LAPIC_EOI             0x0b0
#define LAPIC_SVR             0x0f0
#define LAPIC_ESR             0x280
#define LAPIC_LVT_TIMER       0x320
#define LAPIC_LVT_THERMAL     0x330
#define LAPIC_LVT_PERF        0x340
#define LAPIC_LVT_LINT0       0x350
#define LAPIC_LVT_LINT1       0x360
#define LAPIC_LVT_ERROR       0x370
#define LAPIC_INITIAL_COUNT   0x380
#define LAPIC_CURRENT_COUNT   0x390
#define LAPIC_DIVIDE_CONFIG   0x3e0

#define APIC_TIMER_VECTOR     0x31
#define APIC_LVT_MASKED       (1U << 16)
#define APIC_LVT_PERIODIC     (1U << 17)
#define APIC_DIVIDE_BY_16      0x3U
#define PIT_CHANNEL2_COMMAND  0xb0
#define PIT_CHANNEL2_DATA     0x42
#define PIT_COMMAND           0x43
#define PIT_GATE_SPEAKER      0x61
#define PIT_INPUT_HZ          1193182U
#define CALIBRATION_HZ        100U
#define CALIBRATION_SPINS     50000000ULL

static bool apic_live;
static bool x2apic_mode;
static volatile u32 *lapic_mmio;
static u32 local_id;
static u32 local_version;

static void cpuid(u32 leaf, u32 subleaf, u32 *a, u32 *b, u32 *c, u32 *d) {
    __asm__ volatile("cpuid"
        : "=a"(*a), "=b"(*b), "=c"(*c), "=d"(*d)
        : "a"(leaf), "c"(subleaf));
}

static u32 lapic_read(u32 reg) {
    if (x2apic_mode)
        return (u32)read_msr(0x800U + (reg >> 4));
    __asm__ volatile("mfence" ::: "memory");
    u32 value = lapic_mmio[reg / sizeof(u32)];
    __asm__ volatile("mfence" ::: "memory");
    return value;
}

static void lapic_write(u32 reg, u32 value) {
    if (x2apic_mode) {
        u64 v = value;
        u32 msr = 0x800U + (reg >> 4);
        u32 lo = (u32)v, hi = (u32)(v >> 32);
        __asm__ volatile("wrmsr" :: "c"(msr), "a"(lo), "d"(hi) : "memory");
        return;
    }
    __asm__ volatile("mfence" ::: "memory");
    lapic_mmio[reg / sizeof(u32)] = value;
    __asm__ volatile("mfence" ::: "memory");
}

static bool pit2_wait_calibration_window(void) {
    u32 count = PIT_INPUT_HZ / CALIBRATION_HZ;
    if (!count || count > 0xffff) return false;

    u8 saved = inb(PIT_GATE_SPEAKER);
    outb(PIT_GATE_SPEAKER, (u8)(saved & ~0x03U));
    outb(PIT_COMMAND, PIT_CHANNEL2_COMMAND);
    outb(PIT_CHANNEL2_DATA, (u8)(count & 0xff));
    outb(PIT_CHANNEL2_DATA, (u8)(count >> 8));
    outb(PIT_GATE_SPEAKER, (u8)((saved & ~0x03U) | 0x01U));

    bool done = false;
    for (u64 i = 0; i < CALIBRATION_SPINS; ++i) {
        if (inb(PIT_GATE_SPEAKER) & 0x20U) {
            done = true;
            break;
        }
        cpu_relax();
    }
    outb(PIT_GATE_SPEAKER, saved);
    return done;
}

static void apic_restore_pic_virtual_wire(void) {
    if (!apic_live) return;
    /* ExtINT delivery on LINT0 carries the legacy PIC through the LAPIC. */
    lapic_write(LAPIC_LVT_LINT0, 7U << 8);
    lapic_write(LAPIC_LVT_LINT1, APIC_LVT_MASKED);
}

static bool apic_platform_init(void) {
    u32 a = 0, b = 0, c = 0, d = 0;
    cpuid(CPUID_LEAF_FEATURES, 0, &a, &b, &c, &d);
    if (!(d & CPUID_APIC)) {
        kprintf("apic: CPU does not advertise the local APIC\n");
        return false;
    }

    bool x2_supported = (c & CPUID_X2APIC) != 0;
    u64 base = read_msr(IA32_APIC_BASE);
    if (base & APIC_BASE_X2) {
        x2apic_mode = true;
    } else if (x2_supported) {
        /* Preserve global APIC enable while setting the x2APIC mode bit. */
        base |= APIC_BASE_X2 | APIC_BASE_ENABLE;
        u32 lo = (u32)base, hi = (u32)(base >> 32);
        __asm__ volatile("wrmsr" :: "c"(IA32_APIC_BASE), "a"(lo), "d"(hi)
                         : "memory");
        if (!(read_msr(IA32_APIC_BASE) & APIC_BASE_X2)) {
            kprintf("apic: x2APIC mode could not be enabled\n");
            return false;
        }
        x2apic_mode = true;
    } else {
        x2apic_mode = false;
        base &= ~APIC_BASE_X2;
        base |= APIC_BASE_ENABLE;
    }

    acpi_madt_info_t madt;
    bool have_madt = acpi_madt_discover(&madt);

    if (x2apic_mode) {
        if (!(read_msr(IA32_APIC_BASE) & APIC_BASE_ENABLE)) {
            kprintf("apic: x2APIC global enable bit is clear\n");
            return false;
        }
    } else {
        if (have_madt && madt.lapic_address)
            base = (base & ~APIC_BASE_ADDRESS) |
                   (madt.lapic_address & APIC_BASE_ADDRESS);
        base |= APIC_BASE_ENABLE;
        u32 lo = (u32)base, hi = (u32)(base >> 32);
        __asm__ volatile("wrmsr" :: "c"(IA32_APIC_BASE), "a"(lo), "d"(hi)
                         : "memory");

        u64 phys = read_msr(IA32_APIC_BASE) & APIC_BASE_ADDRESS;
        if (!phys || (phys & (PAGE_SIZE - 1)) ||
            !vm_map_mmio(LAPIC_MMIO_VA, phys)) {
            kprintf("apic: cannot create uncached LAPIC mapping for %lx\n", phys);
            return false;
        }
        lapic_mmio = (volatile u32 *)LAPIC_MMIO_VA;
    }

    local_version = lapic_read(LAPIC_VERSION);
    local_id = x2apic_mode ? lapic_read(LAPIC_ID) : (lapic_read(LAPIC_ID) >> 24);
    if ((local_version & 0xff) == 0 || (local_version & 0xff) == 0xff) {
        kprintf("apic: invalid local APIC version %08x\n", local_version);
        return false;
    }

    /* Mask local interrupt sources until an owning subsystem installs a route. */
    lapic_write(LAPIC_TPR, 0);
    lapic_write(LAPIC_LVT_TIMER, APIC_TIMER_VECTOR | APIC_LVT_MASKED);
    if (((local_version >> 16) & 0xff) >= 1)
        lapic_write(LAPIC_LVT_THERMAL, APIC_LVT_MASKED);
    if (((local_version >> 16) & 0xff) >= 2)
        lapic_write(LAPIC_LVT_PERF, APIC_LVT_MASKED);
    if (((local_version >> 16) & 0xff) >= 3) {
        lapic_write(LAPIC_LVT_LINT0, APIC_LVT_MASKED);
        lapic_write(LAPIC_LVT_LINT1, APIC_LVT_MASKED);
    }
    if (((local_version >> 16) & 0xff) >= 4)
        lapic_write(LAPIC_LVT_ERROR, APIC_LVT_MASKED);
    lapic_write(LAPIC_ESR, 0);
    (void)lapic_read(LAPIC_ESR);
    lapic_write(LAPIC_SVR, 0x100U | 0xffU); /* enable APIC, spurious vector 0xff */
    apic_live = true;

    kprintf("apic: %s id=%u version=%u, SVR=0x1ff, TPR=0\n",
            x2apic_mode ? "x2APIC" : "xAPIC", local_id,
            local_version & 0xff);

    if (have_madt && madt.ioapic_count) {
        if (ioapic_init(&madt, local_id)) {
            bool route = ioapic_route_isa_irq(&madt, 1, 0x51, true);
            bool test = route && ioapic_selftest();
            kprintf("ioapic: controllers=%u, masked ISA IRQ1 route=%s\n",
                    ioapic_count(), test ? "PASS" : "FAIL");
        } else {
            kprintf("ioapic: MADT found but no usable IOAPIC could be mapped\n");
        }
    } else {
        kprintf("ioapic: no MADT I/O APIC entries; local APIC timer remains usable\n");
    }
    return true;
}

bool apic_timer_start(u32 hz) {
    if (hz < 19 || hz > 1000) return false;
    if (!apic_platform_init()) return false;

    lapic_write(LAPIC_DIVIDE_CONFIG, APIC_DIVIDE_BY_16);
    lapic_write(LAPIC_LVT_TIMER, APIC_TIMER_VECTOR | APIC_LVT_MASKED);
    lapic_write(LAPIC_INITIAL_COUNT, 0xffffffffU);

    bool calibrated = pit2_wait_calibration_window();
    u32 remaining = lapic_read(LAPIC_CURRENT_COUNT);
    lapic_write(LAPIC_INITIAL_COUNT, 0);

    if (!calibrated || remaining == 0xffffffffU || remaining == 0) {
        kprintf("apic: PIT channel-2 calibration failed (remaining=%u)\n",
                remaining);
        apic_restore_pic_virtual_wire();
        return false;
    }

    u32 elapsed = 0xffffffffU - remaining;
    u64 scaled = ((u64)elapsed * CALIBRATION_HZ) / hz;
    if (scaled < 16 || scaled > 0xffffffffULL) {
        kprintf("apic: calibrated timer count out of range: %lu\n", scaled);
        apic_restore_pic_virtual_wire();
        return false;
    }

    lapic_write(LAPIC_DIVIDE_CONFIG, APIC_DIVIDE_BY_16);
    lapic_write(LAPIC_LVT_TIMER, APIC_TIMER_VECTOR | APIC_LVT_PERIODIC);
    lapic_write(LAPIC_INITIAL_COUNT, (u32)scaled);

    kprintf("apic: periodic timer vector=0x31, %u Hz, divide=16, initial=%u "
            "(10ms sample=%u)\n", hz, (u32)scaled, elapsed);
    return true;
}

void apic_timer_stop(void) {
    if (!apic_live) return;
    lapic_write(LAPIC_LVT_TIMER, APIC_TIMER_VECTOR | APIC_LVT_MASKED);
    lapic_write(LAPIC_INITIAL_COUNT, 0);
}

void apic_eoi(void) {
    if (apic_live) lapic_write(LAPIC_EOI, 0);
}

const char *apic_mode_name(void) {
    return x2apic_mode ? "x2APIC" : "xAPIC";
}

u32 apic_local_id(void) {
    return local_id;
}
