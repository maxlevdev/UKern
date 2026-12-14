/* Minimal BIOS boot sector: load four fixed sectors of second-stage code. */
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

    movw $4, disk_packet+2
    movw $0, disk_packet+4
    movw $0x0800, disk_packet+6
    movl $1, disk_packet+8
    movl $0, disk_packet+12
    movw $disk_packet, %si
    movb $0x42, %ah
    movb boot_drive, %dl
    int $0x13
    jc disk_error
    ljmp $0x0000, $0x8000

disk_error:
    movw $0x0e45, %ax
    movw $0x0007, %bx
    int $0x10
1:  hlt
    jmp 1b

.balign 4
boot_drive:
    .byte 0
.balign 4
disk_packet:
    .byte 0x10, 0
    .word 4
    .word 0x0000
    .word 0x0800
    .quad 1

.org 0x1fe
.word 0xaa55
.section .note.GNU-stack,"",@progbits
