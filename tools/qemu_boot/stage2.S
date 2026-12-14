/* Test-only BIOS second stage: load kernel and independent initramfs module. */
#ifndef STAGE2_SECTORS
#error STAGE2_SECTORS is required
#endif
#ifndef KERNEL_BYTES
#error KERNEL_BYTES is required
#endif
#ifndef KERNEL_SECTORS
#error KERNEL_SECTORS is required
#endif
#ifndef KERNEL_ENTRY
#error KERNEL_ENTRY is required
#endif
#ifndef INITRAMFS_BYTES
#error INITRAMFS_BYTES is required
#endif
#ifndef INITRAMFS_SECTORS
#error INITRAMFS_SECTORS is required
#endif

.section .text
.code16
.global boot_start
boot_start:
    cli
    xorw %ax, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %ss
    movw $0x7c00, %sp
    movb %dl, boot_drive

    /* BIOS INT 13h extensions: stream the kernel into a contiguous staging
       window in chunks of at most 120 sectors (below the 64 KiB DMA boundary). */
    movb $0, read_phase
    movw $(KERNEL_SECTORS), sectors_remaining
    movw $0x1000, load_segment
    movw $(1 + STAGE2_SECTORS), current_lba
    movw $0, current_lba+2
    movw $0, current_lba+4
    movw $0, current_lba+6
read_next_chunk:
    cmpw $0, sectors_remaining
    jne have_sectors
    cmpb $0, read_phase
    jne reads_complete
    /* Load the initramfs immediately after the kernel in the low staging area. */
    movb $1, read_phase
    movw $(INITRAMFS_SECTORS), sectors_remaining
    movw $(0x1000 + KERNEL_SECTORS * 32), load_segment
    movl $(1 + STAGE2_SECTORS + KERNEL_SECTORS), current_lba
    movl $0, current_lba+4
    jmp read_next_chunk
have_sectors:
    /* Keep every EDD transfer inside one 64 KiB physical DMA window. */
    movw load_segment, %dx
    andw $0x0fff, %dx
    movw $0x1000, %cx
    subw %dx, %cx
    shrw $5, %cx                 /* sectors to the next 64 KiB boundary */
    movw sectors_remaining, %ax
    cmpw $120, %ax
    jbe use_remaining
    movw $120, %ax
use_remaining:
    cmpw %cx, %ax
    jbe use_chunk
    movw %cx, %ax
use_chunk:
    movw %ax, chunk_sectors
read_chunk:
    movw chunk_sectors, %ax
    movw %ax, disk_packet+2
    movw load_segment, %ax
    movw %ax, disk_packet+6
    movl current_lba, %eax
    movl %eax, disk_packet+8
    movl current_lba+4, %eax
    movl %eax, disk_packet+12
    movw $disk_packet, %si
    movb $0x42, %ah
    movb boot_drive, %dl
    int $0x13
    jc disk_error

    movw chunk_sectors, %ax
    subw %ax, sectors_remaining
    addw %ax, current_lba
    adcw $0, current_lba+2
    adcw $0, current_lba+4
    adcw $0, current_lba+6
    shlw $5, %ax                 /* sectors * 512 bytes / 16-byte paragraphs */
    addw %ax, load_segment
    jmp read_next_chunk
reads_complete:

    /* Enable A20 through the fast gate before copying to 1 MiB. */
    inb $0x92, %al
    orb $0x02, %al
    andb $0xfe, %al
    outb %al, $0x92

    cli
    lgdt gdt_descriptor
    movl %cr0, %eax
    orl $1, %eax
    movl %eax, %cr0
    ljmpl $0x08, $protected_mode

disk_error:
    movw $0x0e45, %ax
    movw $0x0007, %bx
    int $0x10
1:  hlt
    jmp 1b

.code32
protected_mode:
    movw $0x10, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %ss
    movl $0x90000, %esp
    cld

    movl $0x10000, %esi
    movl $0x100000, %edi
    movl $KERNEL_BYTES, %ecx
    rep movsb

    /* Copy the independently loaded initramfs to 2 MiB, outside the kernel image. */
    movl $(0x10000 + KERNEL_SECTORS * 512), %esi
    movl $0x00200000, %edi
    movl $INITRAMFS_BYTES, %ecx
    rep movsb

    /* Multiboot2 information: mmap + module(initramfs) + end tags. */
    movl $88, 0x6000
    movl $0,  0x6004
    movl $6,  0x6008
    movl $40, 0x600c
    movl $24, 0x6010
    movl $0,  0x6014
    movl $0x00100000, 0x6018
    movl $0,          0x601c
    movl $0x0ff00000, 0x6020
    movl $0,          0x6024
    movl $1,          0x6028
    movl $0,          0x602c

    /* type=3, size=26, module [2 MiB, 2 MiB + archive bytes), name="initramfs" */
    movl $3,  0x6030
    movl $26, 0x6034
    movl $0x00200000, 0x6038
    movl $(0x00200000 + INITRAMFS_BYTES), 0x603c
    movb $'i', 0x6040
    movb $'n', 0x6041
    movb $'i', 0x6042
    movb $'t', 0x6043
    movb $'r', 0x6044
    movb $'a', 0x6045
    movb $'m', 0x6046
    movb $'f', 0x6047
    movb $'s', 0x6048
    movb $0,   0x6049

    movl $0,  0x6050
    movl $8,  0x6054

    movl $0x36d76289, %eax
    movl $0x00006000, %ebx
    movl $KERNEL_ENTRY, %ecx
    jmp *%ecx

/* Temporary flat 32-bit GDT used only by this BIOS test sector. */
.balign 8
gdt:
    .quad 0
    .quad 0x00cf9a000000ffff
    .quad 0x00cf92000000ffff
gdt_end:
gdt_descriptor:
    .word gdt_end - gdt - 1
    .long gdt

.balign 4
boot_drive:
    .byte 0
.balign 2
sectors_remaining:
    .word 0
chunk_sectors:
    .word 0
read_phase:
    .byte 0
.balign 2
load_segment:
    .word 0
current_lba:
    .quad 0
.balign 4
disk_packet:
    .byte 0x10, 0
    .word KERNEL_SECTORS
    .word 0x0000
    .word 0x1000
    .quad 1


.section .note.GNU-stack,"",@progbits
