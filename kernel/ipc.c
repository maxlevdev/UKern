#include "ukern.h"
/* Synchronous rendezvous IPC (L4/seL4 style). Messages are copied through the
 * thread's own slot; no kernel buffering. Single core, so no locks yet. */

static void enq(thread_t **h, thread_t **t, thread_t *x) {
    x->ipc_next = NULL;
    if (*t) (*t)->ipc_next = x; else *h = x;
    *t = x;
}
static thread_t *deq(thread_t **h, thread_t **t) {
    thread_t *x = *h;
    if (!x) return NULL;
    *h = x->ipc_next;
    if (!*h) *t = NULL;
    x->ipc_next = NULL;
    return x;
}

void ipc_send(endpoint_t *ep, const msg_t *m) {
    thread_t *r = deq(&ep->rh, &ep->rt);
    if (r) { r->msg = *m; unblock(r); return; }       /* receiver waiting: hand over */
    thread_t *me = current();
    me->msg = *m;
    enq(&ep->sh, &ep->st, me);                         /* else wait for a receiver */
    block();
}

void ipc_recv(endpoint_t *ep, msg_t *m) {
    thread_t *s = deq(&ep->sh, &ep->st);
    if (s) { *m = s->msg; unblock(s); return; }        /* sender waiting: take it */
    thread_t *me = current();
    enq(&ep->rh, &ep->rt, me);
    block();
    *m = me->msg;
}
