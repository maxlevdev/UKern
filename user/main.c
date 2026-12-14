#include "user.h"

static const char expected_app_name[] __attribute__((used)) = "ukern-m8";
volatile u64 initialized_probe = 0x6d385f454c463634ULL;
volatile u64 zero_initialized_probe;

static u64 parse_hex(const char *text) {
    u64 value = 0;
    if (!text) return 0;
    if (text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) text += 2;
    if (!*text) return 0;
    for (; *text; ++text) {
        u32 digit;
        if (*text >= '0' && *text <= '9') digit = (u32)(*text - '0');
        else if (*text >= 'a' && *text <= 'f') digit = (u32)(*text - 'a') + 10;
        else if (*text >= 'A' && *text <= 'F') digit = (u32)(*text - 'A') + 10;
        else return 0;
        value = (value << 4) | digit;
    }
    return value;
}

u64 user_main(u64 argc, char **argv) {
    if (argc != 4 || !argv) return 0xe1;
    for (u32 i = 0; expected_app_name[i]; ++i)
        if (argv[0][i] != expected_app_name[i]) return 0xe7;
    if (argv[0][sizeof(expected_app_name) - 1] != '\0') return 0xe9;
    if (initialized_probe != 0x6d385f454c463634ULL || zero_initialized_probe != 0)
        return 0xe8;
    zero_initialized_probe = 1;
    u64 send_cap = parse_hex(argv[1]);
    u64 recv_cap = parse_hex(argv[2]);
    u64 result_address = parse_hex(argv[3]);
    if (!send_cap || !recv_cap || send_cap == recv_cap || !result_address) return 0xe2;

    user_msg_t message = {
        .label = 0xcafe,
        .w = { 0x1122334455667788ULL, 0x99, 0xaa, 0xbb }
    };
    user_msg_t reply = {0};

    /* A SEND-only capability must not grant receive authority. */
    if (endpoint_recv(send_cap, &reply) != -13) return 0xe3;
    if (endpoint_send(send_cap, &message) != 0) return 0xe4;
    if (endpoint_recv(recv_cap, &reply) != 0) return 0xe5;

    if (reply.label != 0xcaff ||
        reply.w[0] != (0x1122334455667788ULL ^ 0xffffffffffffffffULL))
        return 0xe6;

    *(volatile user_msg_t *)result_address = reply;
    return 0x55;
}
