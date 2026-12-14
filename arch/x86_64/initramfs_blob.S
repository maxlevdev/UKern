.section .rodata.initramfs,"a",@progbits
.balign 16
.global initramfs_start
.global initramfs_end
initramfs_start:
    .incbin ".build/initramfs.cpio"
initramfs_end:
.section .note.GNU-stack,"",@progbits
