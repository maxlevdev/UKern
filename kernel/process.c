#include "ukern.h"

#define PROCESS_MAX 16U

struct process {
    u32 id;
    process_state_t state;
    const char *name;
    vm_space_t *space;
    thread_t *main_thread;
    u64 exit_status;
    u32 fault_vector;
    u64 fault_error;
    u64 fault_rip;
    u64 fault_address;
    bool used;
};

static struct process processes[PROCESS_MAX];
static u32 next_process_id = 1;
static u32 created_total;
static u32 reaped_total;

static bool process_valid(const process_t *process) {
    if (!process) return false;
    for (u32 i = 0; i < PROCESS_MAX; ++i)
        if (process == &processes[i]) return process->used;
    return false;
}

bool process_adopt_user(const char *name, vm_space_t *space,
                        thread_t *main_thread, process_t **out) {
    if (out) *out = NULL;
    if (!name || !space || !main_thread || !out) return false;

    u64 flags = irq_save();
    if (!vm_space_valid(space) || main_thread->space != space ||
        main_thread->state != T_READY || !main_thread->caps ||
        !main_thread->frame || (main_thread->frame->cs & 3) != 3 ||
        main_thread->process || sched_space_references(space) != 1) {
        irq_restore(flags);
        return false;
    }
    for (u32 i = 0; i < PROCESS_MAX; ++i) {
        struct process *process = &processes[i];
        if (process->used && process->space == space) {
            irq_restore(flags);
            return false;
        }
        if (process->used) continue;
        memset(process, 0, sizeof(*process));
        process->id = next_process_id++;
        if (!next_process_id) ++next_process_id;
        process->state = P_READY;
        process->name = name;
        process->space = space;
        process->main_thread = main_thread;
        process->used = true;
        main_thread->process = process;
        ++created_total;
        *out = process;
        kprintf("proc: adopted process %u (%s), thread=%u space=%p\n",
                process->id, process->name, main_thread->id, (void *)space);
        irq_restore(flags);
        return true;
    }
    irq_restore(flags);
    return false;
}

process_state_t process_state(const process_t *process) {
    u64 flags = irq_save();
    process_state_t state = process_valid(process) ? process->state : P_FREE;
    irq_restore(flags);
    return state;
}

u32 process_id(const process_t *process) {
    u64 flags = irq_save();
    u32 id = process_valid(process) ? process->id : 0;
    irq_restore(flags);
    return id;
}

u64 process_exit_status(const process_t *process) {
    u64 flags = irq_save();
    u64 status = process_valid(process) ? process->exit_status : 0;
    irq_restore(flags);
    return status;
}

void process_thread_ready(process_t *process) {
    if (!process) return;
    u64 flags = irq_save();
    if (process_valid(process) &&
        (process->state == P_RUNNING || process->state == P_BLOCKED))
        process->state = P_READY;
    irq_restore(flags);
}

void process_thread_running(process_t *process) {
    if (!process) return;
    u64 flags = irq_save();
    if (process_valid(process) &&
        (process->state == P_READY || process->state == P_BLOCKED))
        process->state = P_RUNNING;
    irq_restore(flags);
}

void process_thread_blocked(process_t *process) {
    if (!process) return;
    u64 flags = irq_save();
    if (process_valid(process) && process->state == P_RUNNING)
        process->state = P_BLOCKED;
    irq_restore(flags);
}

void process_thread_exited(process_t *process, u64 status) {
    if (!process) return;
    u64 flags = irq_save();
    if (process_valid(process) && process->state != P_EXITED &&
        process->state != P_FAULTED) {
        process->exit_status = status;
        process->state = P_EXITED;
    }
    irq_restore(flags);
}

void process_thread_faulted(process_t *process, u32 vector, u64 error,
                            u64 rip, u64 address) {
    if (!process) return;
    u64 flags = irq_save();
    if (process_valid(process) && process->state != P_EXITED &&
        process->state != P_FAULTED) {
        process->fault_vector = vector;
        process->fault_error = error;
        process->fault_rip = rip;
        process->fault_address = address;
        process->state = P_FAULTED;
    }
    irq_restore(flags);
}

u32 process_fault_vector(const process_t *process) {
    u64 flags = irq_save();
    u32 value = process_valid(process) && process->state == P_FAULTED
        ? process->fault_vector : 0xffffffffU;
    irq_restore(flags);
    return value;
}

u64 process_fault_error(const process_t *process) {
    u64 flags = irq_save();
    u64 value = process_valid(process) && process->state == P_FAULTED
        ? process->fault_error : 0;
    irq_restore(flags);
    return value;
}

u64 process_fault_rip(const process_t *process) {
    u64 flags = irq_save();
    u64 value = process_valid(process) && process->state == P_FAULTED
        ? process->fault_rip : 0;
    irq_restore(flags);
    return value;
}

u64 process_fault_address(const process_t *process) {
    u64 flags = irq_save();
    u64 value = process_valid(process) && process->state == P_FAULTED
        ? process->fault_address : 0;
    irq_restore(flags);
    return value;
}

u32 process_live_count(void) {
    u64 flags = irq_save();
    u32 count = 0;
    for (u32 i = 0; i < PROCESS_MAX; ++i)
        if (processes[i].used) ++count;
    irq_restore(flags);
    return count;
}

u32 process_created_count(void) { return created_total; }
u32 process_reaped_count(void) { return reaped_total; }

u32 process_reap_exited(void) {
    u32 reaped = 0;
    u64 flags = irq_save();
    for (u32 i = 0; i < PROCESS_MAX; ++i) {
        struct process *process = &processes[i];
        if (!process->used ||
            (process->state != P_EXITED && process->state != P_FAULTED))
            continue;
        thread_t *thread = process->main_thread;
        if (!thread || thread->process != process || thread == current() ||
            thread->state != T_DEAD || thread->stack_va || thread->stack_pa ||
            thread->frame || thread->caps)
            continue;
        if (sched_space_references(process->space) != 0 ||
            vm_space_current() == process->space ||
            !vm_space_destroy(process->space))
            continue;
        thread->space = NULL;
        thread->process = NULL;
        if (process->state == P_FAULTED)
            kprintf("proc: reaped faulted process %u (%s), vector=%u rip=%lx\n",
                    process->id, process->name, process->fault_vector,
                    process->fault_rip);
        else
            kprintf("proc: reaped process %u (%s), exit=%lx\n",
                    process->id, process->name, process->exit_status);
        memset(process, 0, sizeof(*process));
        ++reaped_total;
        ++reaped;
    }
    irq_restore(flags);
    return reaped;
}
