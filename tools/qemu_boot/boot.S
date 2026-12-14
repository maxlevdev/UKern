/* Test-only BIOS boot sector. Reads raw kernel bytes from LBA 1 onward. */
#ifndef KERNEL_BYTES
#error KERNEL_BYTES is required
#endif
#ifndef KERNEL_SECTORS
#error KERNEL_SECTORS is required
#endif
#ifndef KERNEL_ENTRY
#error KERNEL_ENTRY is required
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
    movw $(KERNEL_SECTORS), sectors_remaining
    movw $0x1000, load_segment
    movw $1, current_lba
    movw $0, current_lba+2
    movw $0, current_lba+4
    movw $0, current_lba+6
read_next_chunk:
    cmpw $0, sectors_remaining
    je reads_complete
    movw sectors_remaining, %ax
    cmpw $120, %ax
    jbe short_chunk
    movw $120, chunk_sectors
    jmp read_chunk
short_chunk:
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

    /* Multiboot2 information: total=56; mmap tag (one RAM range) + end tag. */
    movl $56, 0x8000
    movl $0,  0x8004
    movl $6,  0x8008
    movl $40, 0x800c
    movl $24, 0x8010
    movl $0,  0x8014
    movl $0x00100000, 0x8018
    movl $0,          0x801c
    movl $0x0ff00000, 0x8020
    movl $0,          0x8024
    movl $1,          0x8028
    movl $0,          0x802c
    movl $0,  0x8030
    movl $8,  0x8034

    movl $0x36d76289, %eax
    movl $0x00008000, %ebx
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

.org 0x1fe
.word 0xaa55

.section .note.GNU-stack,"",@progbits
