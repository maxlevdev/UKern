.section .rodata.user_app,"a",@progbits
.balign 16
.global user_app_elf_start
.global user_app_elf_end
user_app_elf_start:
    .incbin ".build/user/user.elf"
user_app_elf_end:
.section .note.GNU-stack,"",@progbits
