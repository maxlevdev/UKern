#include "ukern.h"

#define ELFCLASS64 2U
#define ELFDATA2LSB 1U
#define EV_CURRENT 1U
#define ET_EXEC 2U
#define EM_X86_64 62U
#define PT_LOAD 1U
#define PT_DYNAMIC 2U
#define PT_INTERP 3U
#define PT_TLS 7U
#define PF_X 1U
#define PF_W 2U
#define PF_R 4U
#define AT_NULL 0U
#define AT_PAGESZ 6U
#define AT_ENTRY 9U
#define ELF_MAX_PHDRS 16U
#define ELF_MAX_IMAGE_PAGES 256U
#define ELF_MAX_ARG_BYTES 512U
#define ELF_MAX_ARG_LENGTH 128U

#define ELF_STACK_TOP VM_USER_LIMIT
#define ELF_STACK_SIZE ((u64)ELF64_STACK_PAGES * PAGE_SIZE)
#define ELF_STACK_BASE (ELF_STACK_TOP - ELF_STACK_SIZE)
#define ELF_IMAGE_LIMIT (ELF_STACK_BASE - PAGE_SIZE)
#define ELF_IMAGE_BASE (VM_USER_BASE + 0x10000ULL)

typedef struct PACKED {
    u8 ident[16];
    u16 type;
    u16 machine;
    u32 version;
    u64 entry;
    u64 phoff;
    u64 shoff;
    u32 flags;
    u16 ehsize;
    u16 phentsize;
    u16 phnum;
    u16 shentsize;
    u16 shnum;
    u16 shstrndx;
} elf64_ehdr_t;

_Static_assert(sizeof(elf64_ehdr_t) == 64, "ELF64 header layout mismatch");

typedef struct PACKED {
    u32 type;
    u32 flags;
    u64 offset;
    u64 vaddr;
    u64 paddr;
    u64 filesz;
    u64 memsz;
    u64 align;
} elf64_phdr_t;

_Static_assert(sizeof(elf64_phdr_t) == 56, "ELF64 program header layout mismatch");

typedef struct {
    elf64_phdr_t ph;
    u64 page_start;
    u64 page_end;
} load_segment_t;

static bool add_overflow(u64 a, u64 b, u64 *result) {
    if (!result || a > ~(u64)0 - b) return true;
    *result = a + b;
    return false;
}

static bool power_of_two(u64 value) {
    return value && !(value & (value - 1));
}

static void rollback_pages(vm_space_t *space, const u64 *pages, u32 count) {
    while (count) {
        --count;
        if (!vm_space_unmap(space, pages[count]))
            panic("ELF loader rollback failed at user page %lx", pages[count]);
    }
}

static bool validate_elf(const void *file, usize file_size,
                         elf64_ehdr_t *header,
                         load_segment_t segments[ELF_MAX_PHDRS],
                         u32 *segment_count, u32 *total_pages,
                         u64 *image_low, u64 *image_high) {
    if (!file || file_size < sizeof(elf64_ehdr_t) || !header ||
        !segment_count || !total_pages || !image_low || !image_high)
        return false;

    memcpy(header, file, sizeof(*header));
    if (memcmp(header->ident, "\x7f" "ELF", 4) != 0 ||
        header->ident[4] != ELFCLASS64 || header->ident[5] != ELFDATA2LSB ||
        header->ident[6] != EV_CURRENT || header->type != ET_EXEC ||
        header->machine != EM_X86_64 || header->version != EV_CURRENT ||
        header->ehsize != sizeof(elf64_ehdr_t) ||
        header->phoff < header->ehsize ||
        header->phentsize != sizeof(elf64_phdr_t) ||
        !header->phnum || header->phnum > ELF_MAX_PHDRS)
        return false;

    u64 ph_bytes = (u64)header->phnum * sizeof(elf64_phdr_t);
    u64 ph_end = 0;
    if (add_overflow(header->phoff, ph_bytes, &ph_end) || ph_end > file_size)
        return false;

    *segment_count = 0;
    *total_pages = 0;
    *image_low = ~(u64)0;
    *image_high = 0;
    bool entry_executable = false;

    for (u32 i = 0; i < header->phnum; ++i) {
        elf64_phdr_t ph;
        memcpy(&ph, (const u8 *)file + header->phoff +
                     (u64)i * sizeof(elf64_phdr_t), sizeof(ph));

        if (ph.type == PT_INTERP || ph.type == PT_DYNAMIC || ph.type == PT_TLS)
            return false; /* static ET_EXEC only; no interpreter/relocations/TLS */
        if (ph.type != PT_LOAD) continue;
        if (*segment_count >= ELF_MAX_PHDRS || !ph.memsz ||
            ph.filesz > ph.memsz || !(ph.flags & PF_R) ||
            (ph.flags & ~(PF_R | PF_W | PF_X)) ||
            ((ph.flags & (PF_W | PF_X)) == (PF_W | PF_X)))
            return false;

        u64 file_end = 0, memory_end = 0;
        if ((ph.filesz && ph.offset < header->ehsize) ||
            add_overflow(ph.offset, ph.filesz, &file_end) ||
            (ph.filesz && file_end > file_size) ||
            add_overflow(ph.vaddr, ph.memsz, &memory_end))
            return false;
        if (ph.filesz && ph.offset < ph_end && header->phoff < file_end)
            return false; /* file bytes may not alias the ELF/program headers */

        if (ph.align > 1 &&
            (!power_of_two(ph.align) ||
             (ph.vaddr & (ph.align - 1)) != (ph.offset & (ph.align - 1))))
            return false;
        if ((ph.vaddr & (PAGE_SIZE - 1)) != (ph.offset & (PAGE_SIZE - 1)))
            return false;

        u64 page_start = ph.vaddr & ~(PAGE_SIZE - 1);
        u64 page_end_input = 0;
        if (add_overflow(memory_end, PAGE_SIZE - 1, &page_end_input))
            return false;
        u64 page_end = page_end_input & ~(PAGE_SIZE - 1);
        if (page_start < ELF_IMAGE_BASE || page_end > ELF_IMAGE_LIMIT ||
            page_end <= page_start)
            return false;

        for (u32 j = 0; j < *segment_count; ++j) {
            if (page_start < segments[j].page_end &&
                segments[j].page_start < page_end)
                return false; /* PT_LOAD page sharing is deliberately unsupported */
        }

        u64 pages = (page_end - page_start) / PAGE_SIZE;
        if (pages > ELF_MAX_IMAGE_PAGES - *total_pages)
            return false;
        *total_pages += (u32)pages;
        segments[*segment_count] = (load_segment_t){
            .ph = ph, .page_start = page_start, .page_end = page_end
        };
        ++*segment_count;
        if (page_start < *image_low) *image_low = page_start;
        if (page_end > *image_high) *image_high = page_end;
        if ((ph.flags & PF_X) && header->entry >= ph.vaddr &&
            header->entry < memory_end)
            entry_executable = true;
    }

    return *segment_count > 0 && entry_executable &&
           *total_pages <= ELF_MAX_IMAGE_PAGES;
}

bool elf64_load(vm_space_t *space, const void *file, usize file_size,
                user_image_t *image) {
    if (!space || !vm_space_valid(space) || !file || !image) return false;

    elf64_ehdr_t header;
    load_segment_t segments[ELF_MAX_PHDRS];
    u32 segment_count = 0, image_pages = 0;
    u64 image_low = 0, image_high = 0;
    if (!validate_elf(file, file_size, &header, segments, &segment_count,
                      &image_pages, &image_low, &image_high))
        return false;

    u64 mapped[ELF_MAX_IMAGE_PAGES + ELF64_STACK_PAGES];
    u32 mapped_count = 0;

    for (u32 i = 0; i < segment_count; ++i) {
        u64 flags = VM_USER;
        if (segments[i].ph.flags & PF_W) flags |= VM_WRITE;
        if (segments[i].ph.flags & PF_X) flags |= VM_EXEC;

        for (u64 va = segments[i].page_start;
             va < segments[i].page_end; va += PAGE_SIZE) {
            u64 pa = 0;
            if (!vm_space_map_new(space, va, flags, &pa) || !pa) {
                rollback_pages(space, mapped, mapped_count);
                return false;
            }
            mapped[mapped_count++] = va;
        }
    }

    /* Pages arrive zero-filled from PMM, so bytes in p_memsz - p_filesz form
       the required BSS tail without any extra mapping or clearing pass. */
    for (u32 i = 0; i < segment_count; ++i) {
        const elf64_phdr_t *ph = &segments[i].ph;
        u64 copied = 0;
        while (copied < ph->filesz) {
            u64 va = ph->vaddr + copied, pa = 0;
            if (!vm_space_translate(space, va, &pa, NULL) ||
                pa >= (1ULL << 30)) {
                rollback_pages(space, mapped, mapped_count);
                return false;
            }
            usize chunk = (usize)(PAGE_SIZE - (va & (PAGE_SIZE - 1)));
            if ((u64)chunk > ph->filesz - copied)
                chunk = (usize)(ph->filesz - copied);
            if (pa + chunk > (1ULL << 30)) {
                rollback_pages(space, mapped, mapped_count);
                return false;
            }
            memcpy((void *)pa, (const u8 *)file + ph->offset + copied, chunk);
            copied += chunk;
        }
    }

    for (u32 i = 0; i < ELF64_STACK_PAGES; ++i) {
        u64 va = ELF_STACK_BASE + (u64)i * PAGE_SIZE;
        u64 pa = 0;
        if (!vm_space_map_new(space, va, VM_USER | VM_WRITE, &pa) || !pa) {
            rollback_pages(space, mapped, mapped_count);
            return false;
        }
        mapped[mapped_count++] = va;
    }

    *image = (user_image_t){
        .entry = header.entry,
        .stack_pointer = ELF_STACK_TOP,
        .image_low = image_low,
        .image_high = image_high,
        .load_segments = segment_count,
        .image_pages = image_pages,
        .stack_pages = ELF64_STACK_PAGES
    };
    return true;
}

bool elf64_build_stack(vm_space_t *space, user_image_t *image,
                       const char *const argv[], u32 argc) {
    if (!space || !image || !vm_space_valid(space) || !argv ||
        !argc || argc > ELF64_MAX_ARGC)
        return false;

    u64 stack_base = ELF_STACK_BASE;
    u64 sp = ELF_STACK_TOP;
    u64 argv_address[ELF64_MAX_ARGC];
    u32 total_arg_bytes = 0;

    for (u32 i = argc; i > 0; --i) {
        const char *arg = argv[i - 1];
        if (!arg) return false;
        usize length = 0;
        while (length < ELF_MAX_ARG_LENGTH && arg[length]) ++length;
        if (!length || length == ELF_MAX_ARG_LENGTH) return false;
        usize bytes = length + 1; /* include the terminating NUL byte */
        if (total_arg_bytes > ELF_MAX_ARG_BYTES - (u32)bytes) return false;
        total_arg_bytes += (u32)bytes;
        if (sp < stack_base + bytes) return false;
        sp -= bytes;
        if (!vm_copy_to_user(space, sp, arg, bytes)) return false;
        argv_address[i - 1] = sp;
    }

    u64 words[ELF64_MAX_ARGC + 9];
    u32 count = 0;
    words[count++] = argc;
    for (u32 i = 0; i < argc; ++i) words[count++] = argv_address[i];
    words[count++] = 0; /* argv terminator */
    words[count++] = 0; /* empty envp */
    words[count++] = AT_PAGESZ;
    words[count++] = PAGE_SIZE;
    words[count++] = AT_ENTRY;
    words[count++] = image->entry;
    words[count++] = AT_NULL;
    words[count++] = 0;

    u64 bytes = (u64)count * sizeof(u64);
    if (sp < stack_base + bytes) return false;
    sp = (sp - bytes) & ~0xfULL;
    if (sp < stack_base || !vm_copy_to_user(space, sp, words, (usize)bytes))
        return false;

    image->stack_pointer = sp;
    return true;
}
