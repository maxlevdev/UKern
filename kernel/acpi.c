#include "ukern.h"

#define ACPI_PHYS_LIMIT (1ULL << 30)
#define ACPI_MAX_TABLE  (1U << 20)

typedef struct PACKED {
    char signature[8];
    u8 checksum;
    char oem_id[6];
    u8 revision;
    u32 rsdt_address;
} rsdp_v1_t;

typedef struct PACKED {
    rsdp_v1_t v1;
    u32 length;
    u64 xsdt_address;
    u8 extended_checksum;
    u8 reserved[3];
} rsdp_v2_t;

typedef struct PACKED {
    char signature[4];
    u32 length;
    u8 revision;
    u8 checksum;
    char oem_id[6];
    char oem_table_id[8];
    u32 oem_revision;
    u32 creator_id;
    u32 creator_revision;
} acpi_sdt_t;

static bool checksum_ok(const volatile u8 *p, u32 length) {
    u8 sum = 0;
    for (u32 i = 0; i < length; ++i)
        sum = (u8)(sum + p[i]);
    return sum == 0;
}

static bool signature_is(const volatile char *p, const char *sig, u32 n) {
    for (u32 i = 0; i < n; ++i)
        if (p[i] != sig[i]) return false;
    return true;
}

static u64 find_rsdp_range(u64 start, u64 end) {
    start = (start + 15) & ~15ULL;
    if (end > ACPI_PHYS_LIMIT) end = ACPI_PHYS_LIMIT;
    for (u64 p = start; p <= end && end - p >= sizeof(rsdp_v1_t); p += 16) {
        const volatile rsdp_v1_t *r = (const volatile rsdp_v1_t *)p;
        if (!signature_is(r->signature, "RSD PTR ", 8)) continue;
        if (!checksum_ok((const volatile u8 *)r, sizeof(rsdp_v1_t))) continue;
        if (r->revision >= 2) {
            const volatile rsdp_v2_t *r2 = (const volatile rsdp_v2_t *)p;
            u32 length = r2->length;
            if (length < sizeof(rsdp_v2_t) || length > 4096 ||
                p >= ACPI_PHYS_LIMIT - length)
                continue;
            if (!checksum_ok((const volatile u8 *)r2, length)) continue;
        }
        return p;
    }
    return 0;
}

static u64 find_rsdp(void) {
    u16 ebda_segment = *(volatile u16 *)0x40e;
    u64 ebda = (u64)ebda_segment << 4;
    if (ebda >= 0x400 && ebda < 0xa0000) {
        u64 found = find_rsdp_range(ebda, ebda + 1024);
        if (found) return found;
    }
    return find_rsdp_range(0xe0000, 0x100000);
}

static bool valid_sdt(u64 pa, const volatile acpi_sdt_t **out) {
    if (!pa || pa >= ACPI_PHYS_LIMIT ||
        pa > ACPI_PHYS_LIMIT - sizeof(acpi_sdt_t))
        return false;
    const volatile acpi_sdt_t *h = (const volatile acpi_sdt_t *)pa;
    u32 length = h->length;
    if (length < sizeof(acpi_sdt_t) || length > ACPI_MAX_TABLE ||
        length > ACPI_PHYS_LIMIT - pa)
        return false;
    if (!checksum_ok((const volatile u8 *)h, length))
        return false;
    *out = h;
    return true;
}

static bool parse_madt(const volatile acpi_sdt_t *h, acpi_madt_info_t *out) {
    if (h->length < 44) return false;

    const volatile u8 *bytes = (const volatile u8 *)h;
    out->lapic_address = *(const volatile u32 *)(bytes + 36);
    out->flags = *(const volatile u32 *)(bytes + 40);
    out->ioapic_count = 0;
    out->override_count = 0;

    u32 offset = 44;
    while (offset < h->length) {
        if (h->length - offset < 2) return false;
        u8 type = bytes[offset];
        u8 length = bytes[offset + 1];
        if (length < 2 || length > h->length - offset)
            return false;

        const volatile u8 *entry = bytes + offset;
        if (type == 1 && length >= 12) { /* I/O APIC */
            if (out->ioapic_count < ACPI_MAX_IOAPICS) {
                acpi_ioapic_info_t *io =
                    &out->ioapics[out->ioapic_count++];
                io->id = entry[2];
                io->address = *(const volatile u32 *)(entry + 4);
                io->gsi_base = *(const volatile u32 *)(entry + 8);
            }
        } else if (type == 2 && length >= 10 && entry[2] == 0) {
            /* ISA interrupt source override. Conforms default to high/edge. */
            if (out->override_count < ACPI_MAX_ISO) {
                u16 flags = *(const volatile u16 *)(entry + 8);
                u8 polarity = flags & 3;
                u8 trigger = (flags >> 2) & 3;
                acpi_iso_info_t *iso =
                    &out->overrides[out->override_count++];
                iso->source = entry[3];
                iso->gsi = *(const volatile u32 *)(entry + 4);
                iso->active_low = polarity == 3;
                iso->level_triggered = trigger == 3;
            }
        } else if (type == 5 && length >= 12) {
            /* 64-bit Local APIC address override. */
            out->lapic_address = *(const volatile u64 *)(entry + 4);
        }

        offset += length;
    }

    return out->lapic_address != 0;
}

bool acpi_madt_discover(acpi_madt_info_t *out) {
    if (!out) return false;
    memset(out, 0, sizeof(*out));

    u64 rsdp_pa = find_rsdp();
    if (!rsdp_pa) {
        kprintf("acpi: RSDP not found in legacy firmware window\n");
        return false;
    }

    const volatile rsdp_v1_t *r1 = (const volatile rsdp_v1_t *)rsdp_pa;
    u64 root_pa = r1->rsdt_address;
    u32 entry_width = 4;

    if (r1->revision >= 2) {
        const volatile rsdp_v2_t *r2 = (const volatile rsdp_v2_t *)rsdp_pa;
        if (r2->xsdt_address) {
            root_pa = r2->xsdt_address;
            entry_width = 8;
        }
    }

    const volatile acpi_sdt_t *root = NULL;
    if (!valid_sdt(root_pa, &root)) {
        kprintf("acpi: invalid RSDT/XSDT at %lx\n", root_pa);
        return false;
    }
    if ((entry_width == 8 && !signature_is(root->signature, "XSDT", 4)) ||
        (entry_width == 4 && !signature_is(root->signature, "RSDT", 4))) {
        kprintf("acpi: root table signature mismatch\n");
        return false;
    }

    u32 entries_bytes = root->length - sizeof(acpi_sdt_t);
    if (entries_bytes % entry_width) return false;
    const volatile u8 *entries = (const volatile u8 *)root + sizeof(acpi_sdt_t);
    u32 count = entries_bytes / entry_width;

    for (u32 i = 0; i < count; ++i) {
        u64 pa = entry_width == 8
            ? *(const volatile u64 *)(entries + (u64)i * entry_width)
            : *(const volatile u32 *)(entries + (u64)i * entry_width);
        const volatile acpi_sdt_t *table = NULL;
        if (!valid_sdt(pa, &table)) continue;
        if (signature_is(table->signature, "APIC", 4)) {
            if (!parse_madt(table, out)) {
                kprintf("acpi: malformed MADT at %lx\n", pa);
                return false;
            }
            kprintf("acpi: MADT lapic=%lx, IOAPICs=%u, ISA overrides=%u\n",
                    out->lapic_address, out->ioapic_count,
                    out->override_count);
            return true;
        }
    }

    kprintf("acpi: MADT not present in root table\n");
    return false;
}
