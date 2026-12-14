.section .rodata
.balign 16
.global user_test_blob_start
.global user_test_blob_end
.global user_test_handle_imm
.global user_test_message_imm
.global user_test_send_handle_imm
.global user_test_send_message_imm
.global user_test_recv_handle_imm
.global user_test_recv_message_imm
user_test_blob_start:
    /* syscall 3 recv: intentionally denied by SEND-only capability. */
    .byte 0x48,0xc7,0xc0,0x03,0x00,0x00,0x00
    .byte 0x48,0xbf
user_test_handle_imm: .quad 0
    .byte 0x48,0xbe
user_test_message_imm: .quad 0
    .byte 0xcd,0xf0
    /* syscall 2 send: same capability is permitted. */
    .byte 0x48,0xc7,0xc0,0x02,0x00,0x00,0x00
    .byte 0x48,0xbf
user_test_send_handle_imm: .quad 0
    .byte 0x48,0xbe
user_test_send_message_imm: .quad 0
    .byte 0xcd,0xf0
    /* syscall 3 recv with a separate RECV-only capability; response copyout. */
    .byte 0x48,0xc7,0xc0,0x03,0x00,0x00,0x00
    .byte 0x48,0xbf
user_test_recv_handle_imm: .quad 0
    .byte 0x48,0xbe
user_test_recv_message_imm: .quad 0
    .byte 0xcd,0xf0
    /* syscall 1 exit(0x55). */
    .byte 0x48,0xc7,0xc0,0x01,0x00,0x00,0x00
    .byte 0x48,0xc7,0xc7,0x55,0x00,0x00,0x00
    .byte 0xcd,0xf0
    .byte 0x0f,0x0b
user_test_blob_end:
.section .note.GNU-stack,"",@progbits
