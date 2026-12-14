#include "ukern.h"

#define TIMER_TEST_TICKS 40
extern const u8 user_test_blob_start[], user_test_blob_end[];

static endpoint_t ep_request = ENDPOINT_INIT;
static endpoint_t ep_reply = ENDPOINT_INIT;
static volatile u32 demo_done;
static volatile u32 stop_workers;
static volatile u32 workers_done;
static volatile u64 worker_counts[2];
static volatile u64 external_irq_probe;
static volatile u32 stop_domain_workers;
static volatile u32 domain_workers_done;
static volatile u64 domain_progress[2];
typedef struct { volatile u64 *address; u64 expected; u32 slot; } domain_worker_arg_t;
static domain_worker_arg_t domain_args[2];

static void address_space_worker(void *arg) {
    domain_worker_arg_t *cfg = (domain_worker_arg_t *)arg;
    if (!cfg || cfg->slot > 1 || !cfg->address)
        panic("invalid address-space worker argument");
    while (!stop_domain_workers) {
        u64 actual = *cfg->address;
        if (actual != cfg->expected)
            panic("address-space isolation failure: slot=%u got=%lx expected=%lx",
                  cfg->slot, actual, cfg->expected);
        ++domain_progress[cfg->slot];
    }
    ++domain_workers_done;
}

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
    kprintf("\nukern x86_64 microkernel / milestone M5\n");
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

    thread_t *server_thread = thread_create("ipc-server", server, NULL);
    thread_create("ipc-client", client, NULL);
    thread_create("cpu-bound-A", cpu_bound_worker, (void *)0);
    thread_create("cpu-bound-B", cpu_bound_worker, (void *)1);

    u64 stack_translation = 0;
    if (!vm_translate(server_thread->stack_va, &stack_translation, NULL) ||
        stack_translation != server_thread->stack_pa ||
        vm_translate(server_thread->stack_va - PAGE_SIZE, NULL, NULL) ||
        vm_translate(server_thread->stack_va + PAGE_SIZE, NULL, NULL))
        panic("guarded kernel stack mapping/self-test failed");
    kprintf("[test] PASS: kernel stack has a mapped page and two guard pages\n");

    timer_init(100);
    if (timer_uses_apic()) {
        if (ioapic_count() && !ioapic_selftest())
            panic("M4 IOAPIC masked-route self-test failed");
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
    /* Create two roots: the same user VA must resolve to different frames. */
    u64 domain_free_before = pmm_free_pages();
    vm_space_t *space_a = NULL, *space_b = NULL;
    if (!vm_space_create(&space_a) || !vm_space_create(&space_b))
        panic("cannot create isolated address spaces");

    const u64 domain_va = VM_USER_BASE + 0x00200000ULL;
    const u64 token_a = 0x4141414141414141ULL;
    const u64 token_b = 0x4242424242424242ULL;
    u64 domain_pa_a = 0, domain_pa_b = 0;
    u64 rejected_pa = 0;
    if (vm_space_map_new(space_a, domain_va, VM_USER | VM_WRITE | VM_EXEC,
                         &rejected_pa) ||
        vm_space_map_new(space_a, VM_USER_LIMIT, VM_USER, &rejected_pa))
        panic("user W^X or address-range validation failed");

    if (!vm_space_map_new(space_a, domain_va, VM_USER | VM_WRITE, &domain_pa_a) ||
        !vm_space_map_new(space_b, domain_va, VM_USER | VM_WRITE, &domain_pa_b) ||
        !domain_pa_a || !domain_pa_b || domain_pa_a == domain_pa_b)
        panic("cannot allocate private user pages");
    *(volatile u64 *)domain_pa_a = token_a;
    *(volatile u64 *)domain_pa_b = token_b;
    if (!vm_space_protect(space_a, domain_va, VM_USER) ||
        !vm_space_protect(space_b, domain_va, VM_USER))
        panic("cannot apply read-only NX user-page permissions");

    u64 tr_a = 0, tr_b = 0, user_flags = 0;
    if (!vm_space_translate(space_a, domain_va, &tr_a, &user_flags) ||
        tr_a != domain_pa_a || !(user_flags & VM_USER) ||
        (user_flags & (VM_WRITE | VM_EXEC)))
        panic("space A user mapping or permissions invalid");
    if (!vm_space_translate(space_b, domain_va, &tr_b, &user_flags) ||
        tr_b != domain_pa_b || !(user_flags & VM_USER) ||
        (user_flags & (VM_WRITE | VM_EXEC)))
        panic("space B user mapping or permissions invalid");
    if (vm_space_translate(space_a, domain_va - PAGE_SIZE, NULL, NULL))
        panic("unmapped user page unexpectedly translated");

    u64 kernel_pa = 0, space_kernel_pa = 0;
    if (!vm_translate((u64)kmain, &kernel_pa, NULL) ||
        !vm_space_translate(space_a, (u64)kmain, &space_kernel_pa, &user_flags) ||
        kernel_pa != space_kernel_pa || (user_flags & VM_USER))
        panic("supervisor kernel mapping was not shared safely");

    /* Add and remove a fresh supervisor PML4 branch after spaces already
       exist. Root entries must propagate to every clone and be revoked in all
       of them before the shared page-table branch can be reclaimed. */
    const u64 shared_test_va = 0xffff900000001000ULL;
    u64 shared_test_pa = pmm_alloc(), shared_seen_a = 0, shared_seen_b = 0;
    if (!shared_test_pa || !vm_map(shared_test_va, shared_test_pa, VM_WRITE) ||
        !vm_space_translate(space_a, shared_test_va, &shared_seen_a, &user_flags) ||
        !vm_space_translate(space_b, shared_test_va, &shared_seen_b, &user_flags) ||
        shared_seen_a != shared_test_pa || shared_seen_b != shared_test_pa ||
        (user_flags & VM_USER))
        panic("new kernel PML4 branch did not propagate to every address space");

    u64 unmapped_shared = 0;
    if (!vm_unmap(shared_test_va, &unmapped_shared) ||
        unmapped_shared != shared_test_pa ||
        vm_space_translate(space_a, shared_test_va, NULL, NULL) ||
        vm_space_translate(space_b, shared_test_va, NULL, NULL))
        panic("shared kernel PML4 branch was not revoked from every address space");
    pmm_free(shared_test_pa);
    kprintf("[test] PASS: dynamic supervisor PML4 branches propagate and revoke across roots\n");

    if (!vm_space_switch(space_a) || *(volatile u64 *)domain_va != token_a ||
        !vm_space_switch(space_b) || *(volatile u64 *)domain_va != token_b ||
        !vm_space_switch(NULL))
        panic("CR3 switch did not isolate identical user virtual addresses");
    kprintf("[test] PASS: private CR3 roots isolate the same user VA\n");
    kprintf("[test] PASS: supervisor kernel mappings are shared, not user-accessible\n");

    domain_args[0] = (domain_worker_arg_t){
        .address = (volatile u64 *)domain_va, .expected = token_a, .slot = 0
    };
    domain_args[1] = (domain_worker_arg_t){
        .address = (volatile u64 *)domain_va, .expected = token_b, .slot = 1
    };
    stop_domain_workers = 0;
    domain_workers_done = 0;
    domain_progress[0] = domain_progress[1] = 0;
    thread_create_in_space("address-space-A", address_space_worker,
                           &domain_args[0], space_a);
    thread_create_in_space("address-space-B", address_space_worker,
                           &domain_args[1], space_b);
    if (vm_space_destroy(space_a) || vm_space_destroy(space_b)) panic("address space destroyed while live threads still reference it");
    kprintf("[test] PASS: address-space destroy rejects live thread references\n");
    vm_space_t *user_space=NULL; if (!vm_space_create(&user_space)) panic("cannot create CPL3 test space");
    const u64 user_code_va=VM_USER_BASE+0x01000000ULL, user_stack_va=VM_USER_BASE+0x01002000ULL;
    u64 code_pa=0, stack_pa=0; usize blob=(usize)(user_test_blob_end-user_test_blob_start);
    if (!blob || blob>PAGE_SIZE || !vm_space_map_new(user_space,user_code_va,VM_USER|VM_EXEC,&code_pa) || !vm_space_map_new(user_space,user_stack_va,VM_USER|VM_WRITE,&stack_pa)) panic("cannot map CPL3 code/stack");
    memcpy((void *)code_pa,user_test_blob_start,blob);
    if (!thread_create_user("ring3-smoke",user_space,user_code_va,user_stack_va+PAGE_SIZE-16)) panic("cannot create CPL3 thread");
    kprintf("[test] PASS: CPL3 task prepared with RX code and RW/NX stack\n");
    timer_start();

    /* These loops never yield: timer preemption must progress both address spaces. */
    while (timer_ticks() < TIMER_TEST_TICKS || !demo_done || sched_user_exit_count()!=1)
        cpu_relax();

    stop_workers = 1;
    stop_domain_workers = 1;
    while (workers_done != 2 || domain_workers_done != 2 ||
           sched_live_non_kernel_threads() != 0)
        cpu_relax();

    timer_stop();
    sched_reap_dead();
    if (vm_space_current() != NULL)
        panic("scheduler did not return to the kernel CR3");
    if (!cpu_tables_selftest())
        panic("TSS RSP0 did not follow scheduler-selected kernel stack");
    kprintf("[test] PASS: TSS RSP0 tracks the running thread stack\n");

    kprintf("[test] %s ticks=%lu Hz=%u\n", timer_source_name(), timer_ticks(), timer_frequency());
    kprintf("[test] preemptions=%lu context-switches=%lu\n",
            sched_preempt_count(), sched_switch_count());
    kprintf("[test] CPU-bound progress: A=%lu B=%lu\n",
            worker_counts[0], worker_counts[1]);
    kprintf("[test] address-space progress: A=%lu B=%lu; CR3 switches=%lu\n",
            domain_progress[0], domain_progress[1], vm_space_switch_count());
    kprintf("[test] IPC transactions: request=%u reply=%u\n",
            ep_request.receives, ep_reply.receives);

    if (timer_ticks() < TIMER_TEST_TICKS ||
        sched_preempt_count() == 0 ||
        worker_counts[0] == 0 || worker_counts[1] == 0 ||
        workers_done != 2 || domain_workers_done != 2 ||
        domain_progress[0] == 0 || domain_progress[1] == 0 ||
        vm_space_switch_count() == 0 || sched_user_exit_count()!=1 || sched_user_last_status()!=0x55 ||
        ep_request.receives != 4 || ep_reply.receives != 4)
        panic("M4 scheduler/APIC/VM-domain/IPC integration test failed");

    /* B's final leaf is unmapped and its empty tables are pruned. A retains a
       leaf so destroy() must recursively release its private subtree. */
    if (!vm_space_unmap(space_b, domain_va) ||
        vm_space_translate(space_b, domain_va, NULL, NULL))
        panic("address-space unmap did not clear the user leaf");
    u64 pa_cleanup = 0;
    if (!vm_space_map_new(space_a, domain_va + 0x00400000ULL,
                          VM_USER, &pa_cleanup) || !pa_cleanup)
        panic("cannot create destroy-path cleanup page");

    if (!vm_space_destroy(space_a) || !vm_space_destroy(space_b) || !vm_space_destroy(user_space))
        panic("address-space destruction refused a quiescent process");
    /* Four pre-baseline thread stacks plus the two page-table pages for the
       guarded-stack arena are reclaimed here. All post-baseline allocations
       (two address spaces, user frames/tables, and two private stacks) net to 0. */
    if (pmm_free_pages() != domain_free_before + 6)
        panic("M4 physical-page accounting mismatch: before=%lu after=%lu",
              domain_free_before, pmm_free_pages());
    kprintf("[test] PASS: unmap prunes empty tables and destroy reclaims private trees\n");
    kprintf("[test] PASS: dead-thread guarded stacks and address-space pages reclaimed\n");

    kprintf("[test] PASS: Ring 3 IRETQ entry, DPL3 int 0x80 exit, status=%lx\n",sched_user_last_status());
    kprintf("ALL M5 KERNEL SELF-TESTS PASSED\n");
    qemu_exit(0);
}
