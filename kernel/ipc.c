#include "ukern.h"

/* Synchronous, zero-buffer rendezvous IPC. One thread may wait on one endpoint. */

static void queue_check(thread_t *head, thread_t *tail) {
    if ((!head && tail) || (head && !tail))
        panic("IPC queue head/tail invariant violated");
}

static void enqueue(thread_t **head, thread_t **tail, thread_t *t) {
    if (!t || t->ipc_next) panic("invalid IPC enqueue");
    queue_check(*head, *tail);
    t->ipc_next = NULL;
    if (*tail) (*tail)->ipc_next = t;
    else *head = t;
    *tail = t;
}

static thread_t *dequeue(thread_t **head, thread_t **tail) {
    queue_check(*head, *tail);
    thread_t *t = *head;
    if (!t) return NULL;

    *head = t->ipc_next;
    if (!*head) *tail = NULL;
    t->ipc_next = NULL;
    return t;
}

void endpoint_init(endpoint_t *ep) {
    if (!ep) panic("endpoint_init with NULL endpoint");
    u64 flags = irq_save();
    memset(ep, 0, sizeof(*ep));
    irq_restore(flags);
}

void ipc_send(endpoint_t *ep, const msg_t *m) {
    if (!ep || !m || !current()) panic("invalid ipc_send arguments");

    u64 flags = irq_save();
    thread_t *receiver = dequeue(&ep->rh, &ep->rt);
    if (receiver) {
        if (receiver->state != T_BLOCKED)
            panic("receiver queue contains runnable thread");
        receiver->msg = *m;
        ++ep->sends;
        unblock(receiver);
        irq_restore(flags);
        return;
    }

    thread_t *sender = current();
    if (sender->state != T_RUNNING) panic("IPC sender is not running");
    sender->msg = *m;
    enqueue(&ep->sh, &ep->st, sender);
    ++ep->sends;
    block();
    irq_restore(flags);
}

void ipc_recv(endpoint_t *ep, msg_t *m) {
    if (!ep || !m || !current()) panic("invalid ipc_recv arguments");

    u64 flags = irq_save();
    thread_t *sender = dequeue(&ep->sh, &ep->st);
    if (sender) {
        if (sender->state != T_BLOCKED)
            panic("sender queue contains runnable thread");
        *m = sender->msg;
        ++ep->receives;
        unblock(sender);
        irq_restore(flags);
        return;
    }

    thread_t *receiver = current();
    if (receiver->state != T_RUNNING)
        panic("IPC receiver is not running");
    enqueue(&ep->rh, &ep->rt, receiver);
    block();
    *m = receiver->msg;
    ++ep->receives;
    irq_restore(flags);
}

bool ipc_try_send(endpoint_t *ep, const msg_t *m) {
    if (!ep || !m) return false;
    u64 flags = irq_save();

    thread_t *receiver = dequeue(&ep->rh, &ep->rt);
    if (!receiver) {
        irq_restore(flags);
        return false;
    }
    if (receiver->state != T_BLOCKED)
        panic("try_send found non-blocked receiver");

    receiver->msg = *m;
    ++ep->sends;
    unblock(receiver);
    irq_restore(flags);
    return true;
}

bool ipc_try_recv(endpoint_t *ep, msg_t *m) {
    if (!ep || !m) return false;
    u64 flags = irq_save();

    thread_t *sender = dequeue(&ep->sh, &ep->st);
    if (!sender) {
        irq_restore(flags);
        return false;
    }
    if (sender->state != T_BLOCKED)
        panic("try_recv found non-blocked sender");

    *m = sender->msg;
    ++ep->receives;
    unblock(sender);
    irq_restore(flags);
    return true;
}
