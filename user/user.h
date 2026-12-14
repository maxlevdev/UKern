#pragma once

typedef unsigned long u64;
typedef long i64;
typedef unsigned long usize;
typedef unsigned int u32;

typedef struct {
    u64 label;
    u64 w[4];
} user_msg_t;

static inline i64 user_syscall2(u64 number, u64 arg0, u64 arg1) {
    register u64 rax __asm__("rax") = number;
    register u64 rdi __asm__("rdi") = arg0;
    register u64 rsi __asm__("rsi") = arg1;
    __asm__ volatile("int $0xf0"
                     : "+a"(rax)
                     : "D"(rdi), "S"(rsi)
                     : "rcx", "r11", "memory", "cc");
    return (i64)rax;
}

static inline i64 endpoint_send(u64 capability, const user_msg_t *message) {
    return user_syscall2(2, capability, (u64)message);
}

static inline i64 endpoint_recv(u64 capability, user_msg_t *message) {
    return user_syscall2(3, capability, (u64)message);
}
