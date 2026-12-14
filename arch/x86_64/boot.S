/* Multiboot2 entry. Long mode uses a temporary 1 GiB identity map (2 MiB pages). */
.set MB2_MAGIC, 0xe85250d6
.set MB2_BOOT,  0x36d76289

.section .multiboot2, "a", @progbits
.balign 8
mb2_start:
    .long MB2_MAGIC
    .long 0
    .long mb2_end - mb2_start
    .long (0 - MB2_MAGIC - (mb2_end - mb2_start)) & 0xffffffff
    .short 0, 0
    .long 8
mb2_end:

.section .bss
.balign 4096
.global boot_pml4
boot_pml4: .skip 4096
boot_pdpt:  .skip 4096
boot_pd:    .skip 4096
.balign 16
boot_stack_bottom: .skip 16384
.global boot_stack_top
boot_stack_top:

.section .rodata
.balign 16
gdt64:
    .quad 0
    .quad 0x00af9a000000ffff
    .quad 0x00cf92000000ffff
    .quad 0x00cff2000000ffff
    .quad 0x00affa000000ffff
gdt64_end:
gdt64_ptr:
    .word gdt64_end - gdt64 - 1
    .quad gdt64

.section .text
.code32
.global _start
.type _start,@function
_start:
    cli
    cld                             /* kernel entry must not inherit DF=1 */
    mov  %eax, %esi                 /* retain Multiboot2 boot magic */
    mov  %ebx, %ebp                 /* retain Multiboot2 information pointer */

    /* Clear NOBITS explicitly; this also supports the disposable BIOS test loader. */
    mov  $_bss_start, %edi
    xor  %eax, %eax
    mov  $_bss_end, %ecx
    sub  %edi, %ecx
    shr  $2, %ecx
    rep  stosl

    mov  %ebp, %edi
    mov  $boot_stack_top, %esp
    cmp  $MB2_BOOT, %esi
    jne  .Lhang

    /* Verify long-mode support. CPUID does not clobber EDI/ESI/EBP. */
    mov  $0x80000000, %eax
    cpuid
    cmp  $0x80000001, %eax
    jb   .Lhang
    mov  $0x80000001, %eax
    cpuid
    test $(1 << 29), %edx
    jz   .Lhang

    /* PML4[0] -> PDPT[0] -> 512 x 2 MiB pages = first 1 GiB. */
    mov  $boot_pdpt, %eax
    or   $3, %eax
    mov  %eax, boot_pml4
    mov  $boot_pd, %eax
    or   $3, %eax
    mov  %eax, boot_pdpt
    xor  %ecx, %ecx
.Lmap:
    mov  %ecx, %eax
    shl  $21, %eax
    or   $0x83, %eax
    mov  %eax, boot_pd(,%ecx,8)
    inc  %ecx
    cmp  $512, %ecx
    jne  .Lmap

    mov  $boot_pml4, %eax
    mov  %eax, %cr3
    mov  %cr4, %eax
    or   $(1 << 5), %eax
    mov  %eax, %cr4

    /* Check CPUID.NX before RDMSR overwrites EDX with EFER[63:32]. */
    mov  $0x80000001, %eax
    cpuid
    test $(1 << 20), %edx
    jz   .Lno_nx
    mov  $0xC0000080, %ecx
    rdmsr
    or   $((1 << 8) | (1 << 11)), %eax
    wrmsr
    jmp  .Lefer_done
.Lno_nx:
    mov  $0xC0000080, %ecx
    rdmsr
    or   $(1 << 8), %eax
    wrmsr
.Lefer_done:

    mov  %cr0, %eax
    or   $0x80010001, %eax          /* PG | WP | PE */
    mov  %eax, %cr0
    lgdt gdt64_ptr
    ljmp $0x08, $long_mode

.Lhang:
    cli
    hlt
    jmp .Lhang

.code64
long_mode:
    mov  $0x10, %ax
    mov  %ax, %ds
    mov  %ax, %es
    mov  %ax, %ss
    xor  %eax, %eax
    mov  %ax, %fs
    mov  %ax, %gs
    mov  %edi, %edi
    mov  $boot_stack_top, %rsp
    xor  %ebp, %ebp
    call kmain
.Lreturned:
    cli
    hlt
    jmp .Lreturned

.size _start, .-_start
.section .note.GNU-stack,"",@progbits
