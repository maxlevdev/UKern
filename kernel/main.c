#include "ukern.h"

static endpoint_t ep_req, ep_rep;
static volatile int demo_done;

static void server(void *arg) {
    (void)arg;
    for (int i = 0; i < 3; i++) {
        msg_t m;
        ipc_recv(&ep_req, &m);
        kprintf("[server] got label=%lu w0=%lx\n", m.label, m.w[0]);
        m.label += 100; m.w[0] ^= 0xFFFF;
        ipc_send(&ep_rep, &m);
    }
}

static void client(void *arg) {
    (void)arg;
    for (u64 i = 0; i < 3; i++) {
        msg_t m = { .label = i, .w = { 0xA5A5 + i } };
        kprintf("[client] send label=%lu\n", i);
        ipc_send(&ep_req, &m);
        ipc_recv(&ep_rep, &m);
        kprintf("[client] reply label=%lu w0=%lx\n", m.label, m.w[0]);
    }
    demo_done = 1;
}

void kmain(u64 mbi) {
    serial_init();
    kprintf("ukern: booted in long mode\n");
    idt_init();
    pmm_init(mbi);
    kprintf("pmm: %lu free pages (%lu KiB)\n", pmm_free_pages(), pmm_free_pages() * 4);
    sched_init();
    thread_create("server", server, NULL);
    thread_create("client", client, NULL);
    while (!demo_done) yield();
    kprintf("ukern: IPC rendezvous demo OK\n");
    halt_forever();
}
