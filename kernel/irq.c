#include "ukern.h"

#define IRQ_VECTOR_FIRST 0x50
#define IRQ_VECTOR_LAST  0xef
#define IRQ_VECTOR_COUNT (IRQ_VECTOR_LAST - IRQ_VECTOR_FIRST + 1)

typedef struct {
    irq_handler_t handler;
    void *context;
    u64 deliveries;
} irq_slot_t;

static irq_slot_t slots[IRQ_VECTOR_COUNT];
static volatile u64 unhandled_interrupts;

bool irq_register_handler(u8 vector, irq_handler_t handler, void *context) {
    if (vector < IRQ_VECTOR_FIRST || vector > IRQ_VECTOR_LAST || !handler)
        return false;

    u64 flags = irq_save();
    irq_slot_t *slot = &slots[vector - IRQ_VECTOR_FIRST];
    if (slot->handler) {
        irq_restore(flags);
        return false;
    }
    slot->context = context;
    slot->deliveries = 0;
    __asm__ volatile("" ::: "memory");
    slot->handler = handler;
    irq_restore(flags);
    return true;
}

bool irq_handler_registered(u8 vector) {
    if (vector < IRQ_VECTOR_FIRST || vector > IRQ_VECTOR_LAST)
        return false;
    return slots[vector - IRQ_VECTOR_FIRST].handler != NULL;
}

u64 irq_delivery_count(u8 vector) {
    if (vector < IRQ_VECTOR_FIRST || vector > IRQ_VECTOR_LAST)
        return 0;
    return slots[vector - IRQ_VECTOR_FIRST].deliveries;
}

u64 irq_unhandled_count(void) {
    return unhandled_interrupts;
}

void irq_dispatch(u8 vector) {
    if (vector < IRQ_VECTOR_FIRST || vector > IRQ_VECTOR_LAST)
        panic("invalid external APIC vector: %u", vector);

    irq_slot_t *slot = &slots[vector - IRQ_VECTOR_FIRST];
    irq_handler_t handler = slot->handler;
    void *context = slot->context;

    if (handler) {
        ++slot->deliveries;
        handler(vector, context);
    } else {
        ++unhandled_interrupts;
    }

    /* A level-triggered device handler must clear its source before this EOI. */
    apic_eoi();
}
