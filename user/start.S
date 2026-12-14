.section .text.start,"ax",@progbits
.global _start
.type _start,@function
.extern user_main
_start:
    xorq %rbp, %rbp
    movq (%rsp), %rdi
    leaq 8(%rsp), %rsi
    call user_main
    movq %rax, %rdi
    movq $1, %rax
    int $0xf0
    ud2
.size _start, .-_start
.section .note.GNU-stack,"",@progbits
