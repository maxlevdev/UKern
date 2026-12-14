/* Multiboot2 -> x86-64 long mode. Identity maps the first 1 GiB with 2 MiB pages. */
.set MB2_MAGIC, 0xe85250d6
.set MB2_BOOT,  0x36d76289

.section .multiboot2, "a"
.align 8
mb2_start:
    .long MB2_MAGIC
    .long 0                                   /* arch: i386 */
    .long mb2_end - mb2_start
    .long (0 - MB2_MAGIC - (mb2_end - mb2_start)) & 0xffffffff
    .align 8
    .short 0, 0                               /* end tag */
    .long 8
mb2_end:

.section .bss
.align 4096
pml4: .skip 4096
pdpt: .skip 4096
pd:   .skip 4096
.align 16
stack_bottom: .skip 16384
stack_top:

.section .rodata
.align 16
gdt64:
    .quad 0
    .quad 0x00af9a000000ffff                  /* 0x08 kernel code */
    .quad 0x00cf92000000ffff                  /* 0x10 kernel data */
    .quad 0x00cff2000000ffff                  /* 0x18 user data   (STAR sysret SS) */
    .quad 0x00affa000000ffff                  /* 0x20 user code   (STAR sysret CS) */
gdt64_end:
gdt64_ptr:
    .word gdt64_end - gdt64 - 1
    .quad gdt64

.section .text
.code32
.global _start
_start:
    cli
    mov  %ebx, %edi                           /* keep multiboot info ptr (cpuid clobbers ebx) */
    mov  $stack_top, %esp
    cmp  $MB2_BOOT, %eax
    jne  .Lhang
    /* long mode available? */
    mov  $0x80000000, %eax
    cpuid
    cmp  $0x80000001, %eax
    jb   .Lhang
    mov  $0x80000001, %eax
    cpuid
    test $(1 << 29), %edx
    jz   .Lhang

    mov  $pdpt, %eax
    or   $3, %eax
    mov  %eax, pml4
    mov  $pd, %eax
    or   $3, %eax
    mov  %eax, pdpt
    xor  %ecx, %ecx
1:  mov  %ecx, %eax
    shl  $21, %eax
    or   $0x83, %eax                          /* present|rw|PS */
    mov  %eax, pd(,%ecx,8)
    inc  %ecx
    cmp  $512, %ecx
    jne  1b

    mov  $pml4, %eax
    mov  %eax, %cr3
    mov  %cr4, %eax
    or   $(1 << 5), %eax                      /* PAE */
    mov  %eax, %cr4
    mov  $0xC0000080, %ecx                    /* EFER */
    rdmsr
    or   $(1 << 8), %eax                      /* LME */
    wrmsr
    mov  %cr0, %eax
    or   $0x80000001, %eax                    /* PG | PE */
    mov  %eax, %cr0
    lgdt gdt64_ptr
    ljmp $0x08, $long_mode
.Lhang:
    hlt
    jmp  .Lhang

.code64
long_mode:
    mov  $0x10, %ax
    mov  %ax, %ds
    mov  %ax, %es
    mov  %ax, %ss
    xor  %eax, %eax
    mov  %ax, %fs
    mov  %ax, %gs
    mov  %edi, %edi                           /* zero-extend mbi ptr */
    mov  $stack_top, %rsp
    xor  %ebp, %ebp
    call kmain
1:  cli
    hlt
    jmp  1b

.section .note.GNU-stack,"",@progbits
