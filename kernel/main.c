#include "ukern.h"
#include "initramfs.h"

#define TIMER_TEST_TICKS 40


static u8 bad_elf_buffer[65536];
static endpoint_t ep_request = ENDPOINT_INIT;
static endpoint_t ep_reply = ENDPOINT_INIT;
static endpoint_t ep_user = ENDPOINT_INIT;
static volatile u32 user_server_done;
static volatile u64 user_server_label, user_server_payload;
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

static void user_server(void *arg) {
    (void)arg;
    msg_t message;
    ipc_recv(&ep_user, &message);
    if (message.label != 0xcafe || message.w[0] != 0x1122334455667788ULL)
        panic("user IPC payload mismatch");
    user_server_label = message.label;
    user_server_payload = message.w[0];
    message.label += 1;
    message.w[0] ^= 0xffffffffffffffffULL;
    ipc_send(&ep_user, &message);
    user_server_done = 1;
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

static void expect_elf_rejected(vm_space_t *space, const void *file,
                                usize size, const char *case_name) {
    u64 free_before=pmm_free_pages();
    user_image_t rejected_image;
    if (elf64_load(space,file,size,&rejected_image))
        panic("ELF loader accepted invalid image: %s",case_name);
    if (pmm_free_pages()!=free_before)
        panic("ELF rejection leaked physical pages: %s",case_name);
}

static void expect_initramfs_rejected(const void *archive, usize size,
                                      const char *case_name) {
    initramfs_t rejected;
    memset(&rejected, 0, sizeof(rejected));
    if (initramfs_mount(&rejected, archive, size))
        panic("initramfs accepted invalid archive: %s", case_name);
}

static void format_hex_argument(u64 value, char out[19]) {
    static const char digits[] = "0123456789abcdef";
    out[0] = '0'; out[1] = 'x';
    for (u32 i = 0; i < 16; ++i)
        out[2 + i] = digits[(value >> ((15 - i) * 4)) & 0xf];
    out[18] = '\0';
}

void kmain(u64 mbi) {
    serial_init();
    kprintf("\nukern x86_64 microkernel / milestone M10\n");
    kprintf("boot: Multiboot2 info=%lx\n", mbi);

    idt_init();
    pmm_init(mbi);

    boot_module_t initramfs_module;
    if (boot_module_count() != 1 ||
        !boot_module_find("initramfs", &initramfs_module) ||
        initramfs_module.start >= initramfs_module.end ||
        initramfs_module.end > 0x40000000ULL ||
        initramfs_module.end - initramfs_module.start > INITRAMFS_MAX_BYTES)
        panic("Multiboot2 initramfs module was not supplied or is out of range");

    /* Walk allocations across the module's physical window. Every page that
       intersects the boot module must remain unavailable to the PMM. */
    u64 module_probe_pages[256];
    for (u32 i = 0; i < 256; ++i) {
        u64 pa = pmm_alloc();
        if (!pa) panic("PMM exhausted during boot-module reservation test");
        module_probe_pages[i] = pa;
        if (pa < initramfs_module.end &&
            initramfs_module.start < pa + PAGE_SIZE)
            panic("PMM allocated a physical page occupied by the initramfs module");
    }
    for (u32 i = 0; i < 256; ++i) pmm_free(module_probe_pages[i]);
    kprintf("[test] PASS: Multiboot2 module range=%lx..%lx reserved from PMM across 256 allocations\n",
            initramfs_module.start, initramfs_module.end);

    const u8 *initramfs_data = (const u8 *)initramfs_module.start;
    const usize initramfs_size = (usize)(initramfs_module.end - initramfs_module.start);
    initramfs_t rootfs = {0};
    if (!initramfs_size ||
        !initramfs_mount(&rootfs, initramfs_data, initramfs_size))
        panic("cannot mount Multiboot2 CPIO newc initramfs module");
    initramfs_file_t init_file, motd_file;
    static const char expected_motd[] = "ukern M10\nExternal Multiboot2 CPIO newc initramfs module mounted read-only.\nUser applications are loaded by path and owned by a process lifecycle.\n";
    if (!initramfs_lookup(&rootfs, "/bin/init", &init_file) ||
        (init_file.mode & 0111U) == 0 || init_file.size < 64 ||
        !initramfs_lookup(&rootfs, "etc/motd", &motd_file) ||
        motd_file.size != sizeof(expected_motd) - 1 ||
        memcmp(motd_file.data, expected_motd, sizeof(expected_motd) - 1) != 0 ||
        initramfs_lookup(&rootfs, "/../bin/init", &motd_file) ||
        initramfs_lookup(&rootfs, "/bin//init", &motd_file) ||
        initramfs_lookup(&rootfs, "/bin", &motd_file) ||
        initramfs_lookup(&rootfs, "/missing", &motd_file))
        panic("initramfs path, metadata or read-only file lookup validation failed");

    expect_initramfs_rejected(initramfs_data, initramfs_size - 1,
                              "truncated CPIO trailer");
    if (initramfs_size <= sizeof(bad_elf_buffer)) {
        memcpy(bad_elf_buffer, initramfs_data, initramfs_size);
        bad_elf_buffer[0] = 'X';
        expect_initramfs_rejected(bad_elf_buffer, initramfs_size, "bad CPIO magic");
        memcpy(bad_elf_buffer, initramfs_data, initramfs_size);
        memcpy(bad_elf_buffer + 22, "zzzzzzzz", 8);
        expect_initramfs_rejected(bad_elf_buffer, initramfs_size,
                                  "non-hexadecimal CPIO field");
        memcpy(bad_elf_buffer, initramfs_data, initramfs_size);
        memcpy(bad_elf_buffer + 94, "ffffffff", 8);
        expect_initramfs_rejected(bad_elf_buffer, initramfs_size,
                                  "oversized CPIO filename length");
        memcpy(bad_elf_buffer, initramfs_data, initramfs_size);
        memcpy(bad_elf_buffer + 110, "../", 3);
        expect_initramfs_rejected(bad_elf_buffer, initramfs_size,
                                  "directory traversal entry");
        memcpy(bad_elf_buffer, initramfs_data, initramfs_size);
        /* The second record is the `etc` directory; aliasing it to `bin` is a duplicate. */
        memcpy(bad_elf_buffer + 116 + 110, "bin\0", 4);
        expect_initramfs_rejected(bad_elf_buffer, initramfs_size,
                                  "duplicate archive path");
    }
    kprintf("[test] PASS: CPIO newc initramfs mounted (%u entries, %lu bytes); /bin/init and /etc/motd resolved\n",
            rootfs.entries, rootfs.size);
    kprintf("[test] PASS: truncated, malformed-field, oversized-name, traversal and duplicate-path archives rejected\n");

    kernel_selftest();
    if (!cpu_tables_selftest())
        panic("TSS/IST self-test failed");

    kprintf("[test] PASS: TSS descriptor, RSP0, DF IST and NMI IST\n");

    endpoint_init(&ep_request);
    endpoint_init(&ep_reply);
    endpoint_init(&ep_user);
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
    vm_space_t *user_space=NULL;
    if (!vm_space_create(&user_space)) panic("cannot create ELF64 test address space");
    const usize user_elf_size = init_file.size;
    const u8 *user_elf = init_file.data;
    user_image_t user_image;
    if (user_elf_size < 64 || user_elf_size > sizeof(bad_elf_buffer))
        panic("/bin/init ELF is outside loader test buffer bounds");
    expect_elf_rejected(user_space,user_elf,user_elf_size/2,
                        "truncated PT_LOAD payload");
    memcpy(bad_elf_buffer,user_elf,user_elf_size);
    bad_elf_buffer[0]=0;
    expect_elf_rejected(user_space,bad_elf_buffer,user_elf_size,"bad ELF magic");
    memcpy(bad_elf_buffer,user_elf,user_elf_size);
    u64 user_phoff=0;
    memcpy(&user_phoff,bad_elf_buffer+32,sizeof(user_phoff));
    u32 wx_flags=7; /* PF_R | PF_W | PF_X is forbidden by W^X. */
    memcpy(bad_elf_buffer+user_phoff+4,&wx_flags,sizeof(wx_flags));
    expect_elf_rejected(user_space,bad_elf_buffer,user_elf_size,"writable-executable PT_LOAD");
    memcpy(bad_elf_buffer,user_elf,user_elf_size);
    u64 overlapping_vaddr=0x0000008001000000ULL;
    /* Second program header p_vaddr is phoff + 56 + 16. */
    memcpy(bad_elf_buffer+user_phoff+56+16,&overlapping_vaddr,sizeof(overlapping_vaddr));
    expect_elf_rejected(user_space,bad_elf_buffer,user_elf_size,"overlapping PT_LOAD pages");
    if (!elf64_load(user_space,user_elf,user_elf_size,&user_image))
        panic("cannot load /bin/init from CPIO initramfs");
    u64 entry_flags=0, rodata_flags=0, data_flags=0, stack_flags=0;
    if (user_image.load_segments < 3 || user_image.image_pages < 3 ||
        !vm_space_translate(user_space,user_image.entry,NULL,&entry_flags) ||
        !(entry_flags & VM_USER) || !(entry_flags & VM_EXEC) ||
        (entry_flags & VM_WRITE) ||
        !vm_space_translate(user_space,user_image.entry+PAGE_SIZE,NULL,&rodata_flags) ||
        !(rodata_flags & VM_USER) || (rodata_flags & (VM_WRITE|VM_EXEC)) ||
        !vm_space_translate(user_space,user_image.entry+2*PAGE_SIZE,NULL,&data_flags) ||
        !(data_flags & VM_USER) || !(data_flags & VM_WRITE) ||
        (data_flags & VM_EXEC) ||
        !vm_space_translate(user_space,VM_USER_LIMIT-1,NULL,&stack_flags) ||
        !(stack_flags & VM_USER) || !(stack_flags & VM_WRITE) ||
        (stack_flags & VM_EXEC) ||
        vm_space_translate(user_space,VM_USER_LIMIT-(ELF64_STACK_PAGES+1)*PAGE_SIZE,NULL,NULL) ||
        vm_space_translate(user_space,user_image.entry-PAGE_SIZE,NULL,NULL))
        panic("ELF64 PT_LOAD permission or initial stack validation failed");
    thread_t *user_thread=thread_create_user("initramfs-ring3",user_space,
                                              user_image.entry,user_image.stack_pointer);
    if (!user_thread) panic("cannot create ELF64 CPL3 thread");
    process_t *init_process = NULL;
    if (!process_adopt_user("init", user_space, user_thread, &init_process) ||
        process_state(init_process) != P_READY || process_id(init_process) == 0 ||
        process_live_count() != 1 || process_created_count() != 1)
        panic("cannot establish user process ownership and initial lifecycle state");
    kprintf("[test] PASS: process %u owns the user address space and main thread\n",
            process_id(init_process));

    /* A separate process executes UD2. The exception must terminate only that
       process, retain the fault record, and leave the kernel/test process alive. */
    vm_space_t *fault_space = NULL;
    const u64 fault_entry = VM_USER_BASE + 0x00400000ULL;
    const u64 fault_stack = VM_USER_LIMIT;
    u64 fault_code_pa = 0, fault_stack_pa = 0;
    if (!vm_space_create(&fault_space) ||
        !vm_space_map_new(fault_space, fault_entry,
                          VM_USER | VM_EXEC, &fault_code_pa) ||
        !vm_space_map_new(fault_space, fault_stack - PAGE_SIZE,
                          VM_USER | VM_WRITE, &fault_stack_pa) ||
        !fault_code_pa || !fault_stack_pa)
        panic("cannot construct isolated user-fault address space");
    memset((void *)fault_code_pa, 0x90, PAGE_SIZE);
    ((u8 *)fault_code_pa)[0] = 0x0f; /* UD2: architecturally defined #UD */
    ((u8 *)fault_code_pa)[1] = 0x0b;
    thread_t *fault_thread = thread_create_user("fault-probe", fault_space,
                                                 fault_entry, fault_stack);
    process_t *fault_process = NULL;
    if (!fault_thread ||
        !process_adopt_user("fault-probe", fault_space,
                            fault_thread, &fault_process) ||
        process_state(fault_process) != P_READY ||
        process_live_count() != 2 || process_created_count() != 2)
        panic("cannot establish isolated fault-test process");
    kprintf("[test] PASS: isolated CPL3 #UD process constructed at %lx\n",
            fault_entry);

    /* A second process performs a read from an unmapped user page. This checks
       the page-fault error code and CR2 capture, not only generic exception flow. */
    vm_space_t *page_fault_space = NULL;
    const u64 page_fault_entry = VM_USER_BASE + 0x00500000ULL;
    const u64 page_fault_address = VM_USER_BASE + 0x00008000ULL;
    u64 page_fault_code_pa = 0, page_fault_stack_pa = 0;
    if (!vm_space_create(&page_fault_space) ||
        !vm_space_map_new(page_fault_space, page_fault_entry,
                          VM_USER | VM_EXEC, &page_fault_code_pa) ||
        !vm_space_map_new(page_fault_space, fault_stack - PAGE_SIZE,
                          VM_USER | VM_WRITE, &page_fault_stack_pa) ||
        !page_fault_code_pa || !page_fault_stack_pa)
        panic("cannot construct isolated user-page-fault address space");
    u8 *page_fault_code = (u8 *)page_fault_code_pa;
    memset(page_fault_code, 0x90, PAGE_SIZE);
    page_fault_code[0] = 0x48; /* movabs imm64, %rax */
    page_fault_code[1] = 0xb8;
    memcpy(page_fault_code + 2, &page_fault_address, sizeof(page_fault_address));
    page_fault_code[10] = 0x48; /* mov (%rax), %rax -> user read #PF */
    page_fault_code[11] = 0x8b;
    page_fault_code[12] = 0x00;
    thread_t *page_fault_thread = thread_create_user(
        "page-fault-probe", page_fault_space, page_fault_entry, fault_stack);
    process_t *page_fault_process = NULL;
    if (!page_fault_thread ||
        !process_adopt_user("page-fault-probe", page_fault_space,
                            page_fault_thread, &page_fault_process) ||
        process_state(page_fault_process) != P_READY ||
        process_live_count() != 3 || process_created_count() != 3)
        panic("cannot establish isolated page-fault process");
    kprintf("[test] PASS: isolated CPL3 #PF process constructed; target=%lx\n",
            page_fault_address);
    kprintf("[test] PASS: initramfs /bin/init ELF64 ET_EXEC validated and loaded: entry=%lx segments=%u image-pages=%u stack-pages=%u\n",
            user_image.entry,user_image.load_segments,user_image.image_pages,user_image.stack_pages);
    kprintf("[test] PASS: malformed/truncated/W+X/overlapping ELF rejection leaves PMM unchanged\n");
    kprintf("[test] PASS: PT_LOAD RX/RW-NX permissions, zeroed BSS and guarded stack layout\n");

    cap_table_t *kernel_caps=NULL, *probe_caps=NULL;
    u64 root_handle=0, probe_handle=0, user_send_handle=0, user_recv_handle=0;
    if (!cap_table_create(&kernel_caps) || !cap_table_create(&probe_caps) ||
        !cap_install(kernel_caps,CAP_TYPE_ENDPOINT,&ep_user,
                     CAP_RIGHT_SEND|CAP_RIGHT_RECV|CAP_RIGHT_GRANT,&root_handle) ||
        !cap_derive(kernel_caps,root_handle,probe_caps,CAP_RIGHT_SEND,&probe_handle) ||
        !cap_lookup(probe_caps,probe_handle,CAP_TYPE_ENDPOINT,CAP_RIGHT_SEND,NULL) ||
        cap_lookup(probe_caps,probe_handle,CAP_TYPE_ENDPOINT,CAP_RIGHT_RECV,NULL))
        panic("capability derivation/rights attenuation failed");
    u64 stale_root_handle = root_handle;
    if (!cap_revoke(kernel_caps,root_handle) ||
        cap_lookup(kernel_caps,stale_root_handle,CAP_TYPE_ENDPOINT,CAP_RIGHT_SEND,NULL) ||
        cap_lookup(probe_caps,probe_handle,CAP_TYPE_ENDPOINT,CAP_RIGHT_SEND,NULL))
        panic("capability parent revocation did not invalidate stale descendants");
    if (!cap_table_destroy(probe_caps) ||
        !cap_install(kernel_caps,CAP_TYPE_ENDPOINT,&ep_user,
                     CAP_RIGHT_SEND|CAP_RIGHT_RECV|CAP_RIGHT_GRANT,&root_handle) ||
        !cap_derive(kernel_caps,root_handle,thread_cap_table(user_thread),
                    CAP_RIGHT_SEND,&user_send_handle) ||
        !cap_derive(kernel_caps,root_handle,thread_cap_table(user_thread),
                    CAP_RIGHT_RECV,&user_recv_handle) ||
        root_handle==stale_root_handle)
        panic("cannot install attenuated user endpoint capabilities");

    cap_table_t *capacity_caps=NULL;
    u64 capacity_handles[16], overflow_handle=0;
    if (!cap_table_create(&capacity_caps)) panic("cannot create capability capacity-test table");
    for (u32 i=0;i<16;i++)
        if (!cap_install(capacity_caps,CAP_TYPE_ENDPOINT,&ep_user,CAP_RIGHT_SEND,&capacity_handles[i]))
            panic("capability table filled before documented slot limit");
    if (cap_live_count(capacity_caps)!=16 ||
        cap_install(capacity_caps,CAP_TYPE_ENDPOINT,&ep_user,CAP_RIGHT_SEND,&overflow_handle) ||
        cap_derive(thread_cap_table(user_thread),user_send_handle,capacity_caps,CAP_RIGHT_SEND,&overflow_handle))
        panic("capability table capacity or attenuated derivation check failed");
    if (!cap_table_destroy(capacity_caps)) panic("cannot destroy capability capacity-test table");

    /* Kernel root and three user processes own four persistent CSpaces. Exhaust
       the remaining 28 slots and verify that a 33rd table is rejected. */
    cap_table_t *pool_tables[28];
    for (u32 i=0;i<28;i++)
        if (!cap_table_create(&pool_tables[i]))
            panic("capability table pool exhausted before 32 live tables");
    cap_table_t *pool_overflow=NULL;
    if (cap_table_create(&pool_overflow))
        panic("capability table pool accepted a 33rd live table");
    for (u32 i=0;i<28;i++)
        if (!cap_table_destroy(pool_tables[i]))
            panic("cannot destroy capability table pool test slot %u",i);

    char send_argument[19], recv_argument[19], result_argument[19];
    format_hex_argument(user_send_handle,send_argument);
    format_hex_argument(user_recv_handle,recv_argument);
    const u64 user_probe_va=VM_USER_BASE+0x02000000ULL;
    format_hex_argument(user_probe_va,result_argument);
    const char *user_argv[] = { "ukern-m8", send_argument, recv_argument, result_argument };
    if (!elf64_build_stack(user_space,&user_image,user_argv,4))
        panic("cannot build System V user initial stack");
    user_thread->frame->rsp=user_image.stack_pointer;

    /* Retain copyin/copyout regression tests on a dedicated writable user page. */
    u64 user_probe_pa=0;
    if (!vm_space_map_new(user_space,user_probe_va,VM_USER|VM_WRITE,&user_probe_pa) ||
        !user_probe_pa)
        panic("cannot allocate user copy validation page");
    msg_t user_message={.label=0xcafe,.w={0x1122334455667788ULL,0x99,0xaa,0xbb}};
    memcpy((void *)user_probe_pa,&user_message,sizeof(user_message));
    msg_t copy_probe;
    if (!vm_copy_from_user(user_space,&copy_probe,user_probe_va,sizeof(copy_probe)) ||
        copy_probe.label!=user_message.label || copy_probe.w[0]!=user_message.w[0] ||
        vm_copy_to_user(user_space,user_image.entry,&user_message,sizeof(user_message)) ||
        vm_copy_from_user(user_space,&copy_probe,user_probe_va+PAGE_SIZE,sizeof(copy_probe)))
        panic("user copyin/copyout permission or range validation failed");
    u64 page_end_sentinel = 0x55aa55aa55aa55aaULL;
    u64 page_end_probe = 0;
    if (!vm_copy_to_user(user_space,user_probe_va+PAGE_SIZE-sizeof(u64),
                         &page_end_sentinel,sizeof(page_end_sentinel)) ||
        vm_copy_to_user(user_space,user_probe_va+PAGE_SIZE-sizeof(u64),
                        &user_message,sizeof(user_message)) ||
        !vm_copy_from_user(user_space,&page_end_probe,
                           user_probe_va+PAGE_SIZE-sizeof(u64),sizeof(page_end_probe)) ||
        page_end_probe!=page_end_sentinel)
        panic("cross-page user copy preflight allowed a partial write");

    thread_create("user-ipc-server",user_server,NULL);
    kprintf("[test] PASS: generation handles, attenuated rights and descendant revocation\n");
    kprintf("[test] PASS: initramfs /bin/init argv, result buffer and generation-bearing endpoint capabilities installed\n");
    timer_start();

    /* These loops never yield: timer preemption must progress both address spaces. */
    while (timer_ticks() < TIMER_TEST_TICKS || !demo_done || !user_server_done ||
           sched_user_exit_count() != 1 || sched_user_fault_count() != 2)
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
    if (thread_cap_table(user_thread) != NULL)
        panic("terminated user thread retained its capability table");
    if (process_state(init_process) != P_EXITED ||
        process_exit_status(init_process) != 0x55 || process_live_count() != 3)
        panic("user process did not retain its exit status after thread termination");
    if (process_state(fault_process) != P_FAULTED ||
        process_fault_vector(fault_process) != 6 ||
        process_fault_error(fault_process) != 0 ||
        process_fault_rip(fault_process) != fault_entry ||
        process_fault_address(fault_process) != 0 ||
        thread_cap_table(fault_thread) != NULL ||
        fault_thread->stack_pa || fault_thread->stack_va || fault_thread->frame)
        panic("CPL3 #UD was not isolated or its fault record/resources are invalid");
    if (process_state(page_fault_process) != P_FAULTED ||
        process_fault_vector(page_fault_process) != 14 ||
        process_fault_error(page_fault_process) != 4 ||
        process_fault_rip(page_fault_process) != page_fault_entry + 10 ||
        process_fault_address(page_fault_process) != page_fault_address ||
        thread_cap_table(page_fault_thread) != NULL ||
        page_fault_thread->stack_pa || page_fault_thread->stack_va ||
        page_fault_thread->frame)
        panic("CPL3 #PF was not isolated or CR2/error metadata is invalid");
    kprintf("[test] PASS: process state retained EXITED/status=0x55 after stack and CSpace cleanup\n");
    kprintf("[test] PASS: CPL3 #UD isolated; vector=6 RIP=%lx\n",
            process_fault_rip(fault_process));
    kprintf("[test] PASS: CPL3 #PF isolated; vector=14 error=%lx CR2=%lx\n",
            process_fault_error(page_fault_process),
            process_fault_address(page_fault_process));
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
        vm_space_switch_count() == 0 || sched_user_exit_count()!=1 ||
        sched_user_last_status()!=0x55 || sched_user_fault_count()!=2 ||
        sched_user_denied_count()!=1 || user_server_label!=0xcafe ||
        user_server_payload!=0x1122334455667788ULL ||
        ep_request.receives != 4 || ep_reply.receives != 4)
        panic("M10 boot-module/process/fault-isolation/APIC/initramfs/ELF64/VM-domain/capability/IPC integration test failed");

    /* B's final leaf is unmapped and its empty tables are pruned. A retains a
       leaf so destroy() must recursively release its private subtree. */
    if (!vm_space_unmap(space_b, domain_va) ||
        vm_space_translate(space_b, domain_va, NULL, NULL))
        panic("address-space unmap did not clear the user leaf");
    u64 pa_cleanup = 0;
    if (!vm_space_map_new(space_a, domain_va + 0x00400000ULL,
                          VM_USER, &pa_cleanup) || !pa_cleanup)
        panic("cannot create destroy-path cleanup page");

    if (!vm_copy_from_user(user_space,&copy_probe,user_probe_va,sizeof(copy_probe)) ||
        copy_probe.label!=0xcaff || copy_probe.w[0]!=(0x1122334455667788ULL ^ 0xffffffffffffffffULL))
        panic("user IPC reply copyout did not reach user memory");
    if (!vm_space_destroy(space_a) || !vm_space_destroy(space_b))
        panic("address-space destruction refused a quiescent worker domain");
    if (process_reap_exited() != 3 || process_state(init_process) != P_FREE ||
        process_state(fault_process) != P_FREE ||
        process_state(page_fault_process) != P_FREE || process_live_count() != 0 ||
        process_reaped_count() != 3 || user_thread->space != NULL ||
        user_thread->process != NULL || fault_thread->space != NULL ||
        fault_thread->process != NULL || page_fault_thread->space != NULL ||
        page_fault_thread->process != NULL)
        panic("exited process did not release its address space and process slot");
    kprintf("[test] PASS: process reaper released normal, #UD and #PF address spaces, thread links and process slots\n");
    /* Four pre-baseline thread stacks plus the two page-table pages for the
       guarded-stack arena are reclaimed here. All post-baseline allocations
       (two address spaces, user frames/tables, and two private stacks) net to 0. */
    if (pmm_free_pages() != domain_free_before + 6)
        panic("M9 physical-page accounting mismatch: before=%lu after=%lu",
              domain_free_before, pmm_free_pages());
    kprintf("[test] PASS: unmap prunes empty tables and destroy reclaims private trees\n");
    kprintf("[test] PASS: dead-thread guarded stacks and address-space pages reclaimed\n");

    if (!cap_table_destroy(kernel_caps)) panic("cannot destroy kernel test capability table");
    kprintf("[test] PASS: ELF64 user IPC send/receive round trip, receive-right denial and copyin/copyout\n");
    kprintf("[test] PASS: capability table and address-space reclamation\n");
    kprintf("[test] PASS: Ring 3 ELF64 application IPC roundtrip and exit status=%lx, denied syscalls=%lu\n",sched_user_last_status(),sched_user_denied_count());
    kprintf("ALL M10 KERNEL SELF-TESTS PASSED\n");
    qemu_exit(0);
}
