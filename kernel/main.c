#include "ukern.h"

#define TIMER_TEST_TICKS 40

static endpoint_t ep_request = ENDPOINT_INIT;
static endpoint_t ep_reply = ENDPOINT_INIT;
static volatile u32 demo_done;
static volatile u32 stop_workers;
static volatile u32 workers_done;
static volatile u64 worker_counts[2];
static volatile u64 external_irq_probe;

static void test_external_irq_handler(u8 vector, void *context) {
    if (vector != 0x50 || context != (void *)0x1234)
        panic("external IRQ handler received invalid arguments");
    ++external_irq_probe;
}

static void server(void *arg) {
    (void)arg;
    for (u64 i = 0; i < 4; ++i) {
        msg_t m;
        ipc_recv(&ep_request, &m);
        kprintf("[server] request label=%lu payload=%lx\n", m.label, m.w[0]);
        m.label += 100;
        m.w[0] ^= 0xffff;
        ipc_send(&ep_reply, &m);
    }
}

static void client(void *arg) {
    (void)arg;
    for (u64 i = 0; i < 4; ++i) {
        msg_t m = { .label = i, .w = { 0xa5a5 + i, 0, 0, 0 } };
        ipc_send(&ep_request, &m);
        ipc_recv(&ep_reply, &m);

        u64 expected = (0xa5a5 + i) ^ 0xffff;
        if (m.label != i + 100 || m.w[0] != expected)
            panic("IPC response mismatch at transaction %lu", i);

        kprintf("[client] reply label=%lu payload=%lx OK\n", m.label, m.w[0]);
    }
    demo_done = 1;
}

static void cpu_bound_worker(void *arg) {
    u32 slot = (u32)(u64)arg;
    if (slot > 1) panic("invalid CPU worker slot");

    /* Deliberately never yield: only timer IRQs can let the peer progress. */
    while (!stop_workers)
        ++worker_counts[slot];

    ++workers_done;
}

void kmain(u64 mbi) {
    serial_init();
    kprintf("\nukern x86_64 microkernel / milestone M3\n");
    kprintf("boot: Multiboot2 info=%lx\n", mbi);

    idt_init();
    pmm_init(mbi);
    kernel_selftest();
    if (!cpu_tables_selftest())
        panic("TSS/IST self-test failed");

    kprintf("[test] PASS: TSS descriptor, RSP0, DF IST and NMI IST\n");

    endpoint_init(&ep_request);
    endpoint_init(&ep_reply);
    sched_init();

    thread_create("ipc-server", server, NULL);
    thread_create("ipc-client", client, NULL);
    thread_create("cpu-bound-A", cpu_bound_worker, (void *)0);
    thread_create("cpu-bound-B", cpu_bound_worker, (void *)1);

    timer_init(100);
    if (timer_uses_apic()) {
        if (ioapic_count() && !ioapic_selftest())
            panic("M3 IOAPIC masked-route self-test failed");
        kprintf("[test] PASS: %s timer, local APIC id=%u, IOAPICs=%u\n",
                timer_source_name(), apic_local_id(), ioapic_count());
    } else {
        kprintf("[test] PASS: legacy PIC/PIT fallback path selected\n");
    }

    if (!irq_register_handler(0x50, test_external_irq_handler,
                              (void *)0x1234))
        panic("cannot register test external IRQ handler");
    __asm__ volatile("int $0x50" ::: "memory");
    if (external_irq_probe != 1 || irq_delivery_count(0x50) != 1 ||
        irq_unhandled_count() != 0)
        panic("external IRQ handler dispatch self-test failed");
    kprintf("[test] PASS: external vector dispatch and handler registration\n");

    /* Exercise IDT[255]; an APIC spurious vector is returned without EOI. */
    u64 spurious_before = timer_spurious_count();
    __asm__ volatile("int $255" ::: "memory");
    if (timer_spurious_count() != spurious_before + 1)
        panic("APIC spurious-vector dispatch self-test failed");
    kprintf("[test] PASS: spurious vector 255 dispatches without EOI\n");
    timer_start();

    /* Main thread and both CPU-bound workers execute concurrently. Since workers
       never call yield(), both counters progressing proves timer preemption. */
    while (timer_ticks() < TIMER_TEST_TICKS || !demo_done)
        cpu_relax();

    stop_workers = 1;
    while (workers_done != 2)
        cpu_relax();

    timer_stop();
    if (!cpu_tables_selftest())
        panic("TSS RSP0 did not follow scheduler-selected kernel stack");
    kprintf("[test] PASS: TSS RSP0 tracks the running thread stack\n");

    kprintf("[test] %s ticks=%lu Hz=%u\n", timer_source_name(), timer_ticks(), timer_frequency());
    kprintf("[test] preemptions=%lu context-switches=%lu\n",
            sched_preempt_count(), sched_switch_count());
    kprintf("[test] CPU-bound progress: A=%lu B=%lu\n",
            worker_counts[0], worker_counts[1]);
    kprintf("[test] IPC transactions: request=%u reply=%u\n",
            ep_request.receives, ep_reply.receives);

    if (timer_ticks() < TIMER_TEST_TICKS ||
        sched_preempt_count() == 0 ||
        worker_counts[0] == 0 || worker_counts[1] == 0 ||
        workers_done != 2 ||
        ep_request.receives != 4 || ep_reply.receives != 4)
        panic("M3 scheduler/APIC/IOAPIC/IPC integration test failed");

    kprintf("ALL M3 KERNEL SELF-TESTS PASSED\n");
    qemu_exit(0);
}
