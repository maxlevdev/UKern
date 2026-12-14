#pragma once
#include "ukern.h"

#define INITRAMFS_MAX_ENTRIES 64U
#define INITRAMFS_MAX_PATH 255U
#define INITRAMFS_MAX_BYTES (4UL * 1024UL * 1024UL)

typedef struct {
    const u8 *data;
    usize size;
    u32 entries;
} initramfs_t;

typedef struct {
    const u8 *data;
    usize size;
    u32 mode;
} initramfs_file_t;

/* Read-only, bounded CPIO newc archive. Mount validates the complete archive. */
bool initramfs_mount(initramfs_t *fs, const void *archive, usize size);
bool initramfs_lookup(const initramfs_t *fs, const char *path,
                      initramfs_file_t *file);
