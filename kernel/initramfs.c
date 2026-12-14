#include "initramfs.h"

#define CPIO_HEADER_SIZE 110UL
#define CPIO_MODE_TYPE   0170000U
#define CPIO_MODE_DIR    0040000U
#define CPIO_MODE_REG    0100000U

typedef struct {
    const char *name;
    u32 name_size;
    const u8 *data;
    u32 data_size;
    u32 mode;
    usize next;
    bool trailer;
} cpio_entry_t;

static bool add_size(usize a, usize b, usize *out) {
    if (!out || b > (usize)-1 - a) return false;
    *out = a + b;
    return true;
}

static bool align4(usize value, usize *out) {
    if (!out || value > (usize)-1 - 3) return false;
    *out = (value + 3) & ~(usize)3;
    return true;
}

static bool parse_hex8(const u8 *p, u32 *out) {
    if (!p || !out) return false;
    u32 value = 0;
    for (u32 i = 0; i < 8; ++i) {
        u8 c = p[i];
        u32 digit;
        if (c >= '0' && c <= '9') digit = (u32)(c - '0');
        else if (c >= 'a' && c <= 'f') digit = (u32)(c - 'a') + 10;
        else if (c >= 'A' && c <= 'F') digit = (u32)(c - 'A') + 10;
        else return false;
        value = (value << 4) | digit;
    }
    *out = value;
    return true;
}

static bool canonical_name(const char *name, u32 length) {
    if (!name || !length || length > INITRAMFS_MAX_PATH || name[0] == '/')
        return false;

    u32 component_start = 0;
    for (u32 i = 0; i <= length; ++i) {
        if (i < length) {
            u8 c = (u8)name[i];
            if (c < 0x20 || c == 0x7f || c == '\\') return false;
            if (c != '/') continue;
        }
        u32 component_length = i - component_start;
        if (!component_length ||
            (component_length == 1 && name[component_start] == '.') ||
            (component_length == 2 && name[component_start] == '.' &&
             name[component_start + 1] == '.'))
            return false;
        component_start = i + 1;
    }
    return true;
}

static bool parse_entry(const u8 *archive, usize size, usize offset,
                        cpio_entry_t *entry) {
    if (!archive || !entry || offset > size || size - offset < CPIO_HEADER_SIZE)
        return false;
    const u8 *h = archive + offset;
    if (memcmp(h, "070701", 6) != 0) return false;

    u32 fields[13];
    for (u32 i = 0; i < 13; ++i)
        if (!parse_hex8(h + 6 + i * 8, &fields[i])) return false;
    u32 mode = fields[1];
    u32 file_size = fields[6];
    u32 name_size = fields[11];
    if (fields[4] == 0 || fields[12] != 0 ||
        name_size < 2 || name_size > INITRAMFS_MAX_PATH + 1)
        return false;

    usize name_start, name_end, data_start, data_end, next;
    if (!add_size(offset, CPIO_HEADER_SIZE, &name_start) ||
        !add_size(name_start, name_size, &name_end) || name_end > size ||
        archive[name_end - 1] != 0 ||
        !align4(name_end, &data_start) || data_start > size ||
        !add_size(data_start, file_size, &data_end) || data_end > size ||
        !align4(data_end, &next) || next > size)
        return false;

    for (u32 i = 0; i + 1 < name_size; ++i)
        if (archive[name_start + i] == 0) return false;

    const char *name = (const char *)(archive + name_start);
    bool trailer = name_size == 11 && memcmp(name, "TRAILER!!!", 10) == 0;
    if (trailer) {
        if (file_size != 0) return false;
    } else {
        if (!canonical_name(name, name_size - 1)) return false;
        u32 kind = mode & CPIO_MODE_TYPE;
        if ((kind != CPIO_MODE_REG && kind != CPIO_MODE_DIR) ||
            (kind == CPIO_MODE_DIR && (file_size != 0 || fields[4] < 2)) ||
            (kind == CPIO_MODE_REG && fields[4] != 1))
            return false;
    }

    entry->name = name;
    entry->name_size = name_size - 1;
    entry->data = archive + data_start;
    entry->data_size = file_size;
    entry->mode = mode;
    entry->next = next;
    entry->trailer = trailer;
    return true;
}

static bool same_name(const cpio_entry_t *a, const cpio_entry_t *b) {
    return a->name_size == b->name_size &&
           memcmp(a->name, b->name, a->name_size) == 0;
}

bool initramfs_mount(initramfs_t *fs, const void *source, usize size) {
    if (!fs) return false;
    fs->data = NULL;
    fs->size = 0;
    fs->entries = 0;
    if (!source || size < CPIO_HEADER_SIZE + 11 || size > INITRAMFS_MAX_BYTES)
        return false;

    const u8 *archive = (const u8 *)source;
    usize offset = 0;
    u32 entries = 0;
    for (;;) {
        cpio_entry_t current;
        if (!parse_entry(archive, size, offset, &current)) return false;
        if (current.trailer) {
            if (size - current.next > 3) return false;
            for (usize i = current.next; i < size; ++i)
                if (archive[i] != 0) return false;
            fs->data = archive;
            fs->size = size;
            fs->entries = entries;
            return true;
        }
        if (++entries > INITRAMFS_MAX_ENTRIES) return false;

        /* A read-only archive must have one unambiguous name per object. */
        usize previous_offset = 0;
        while (previous_offset < offset) {
            cpio_entry_t previous;
            if (!parse_entry(archive, size, previous_offset, &previous) ||
                previous.trailer || same_name(&previous, &current))
                return false;
            previous_offset = previous.next;
        }
        if (previous_offset != offset) return false;
        if (current.next <= offset) return false;
        offset = current.next;
    }
}

static bool normalize_lookup_path(const char *path, const char **relative,
                                  usize *length) {
    if (!path || !relative || !length) return false;
    if (path[0] == '/') ++path;
    usize n = 0;
    while (n <= INITRAMFS_MAX_PATH && path[n]) ++n;
    if (!n || n > INITRAMFS_MAX_PATH) return false;
    if (!canonical_name(path, (u32)n)) return false;
    *relative = path;
    *length = n;
    return true;
}

bool initramfs_lookup(const initramfs_t *fs, const char *path,
                      initramfs_file_t *file) {
    if (!fs || !fs->data || !file || !fs->size) return false;
    const char *relative;
    usize length;
    if (!normalize_lookup_path(path, &relative, &length)) return false;

    usize offset = 0;
    while (offset < fs->size) {
        cpio_entry_t entry;
        if (!parse_entry(fs->data, fs->size, offset, &entry)) return false;
        if (entry.trailer) return false;
        if (entry.name_size == length &&
            memcmp(entry.name, relative, length) == 0) {
            if ((entry.mode & CPIO_MODE_TYPE) != CPIO_MODE_REG) return false;
            file->data = entry.data;
            file->size = entry.data_size;
            file->mode = entry.mode;
            return true;
        }
        offset = entry.next;
    }
    return false;
}
