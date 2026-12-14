#include "ukern.h"

#define CAP_TABLE_MAX 32U
#define CAP_SLOT_MAX 16U
#define CAP_DEPTH_MAX 16U

struct cap_slot {
    void *object;
    cap_type_t type;
    u32 rights;
    u32 generation;
    bool used;
    cap_table_t *parent_table;
    u32 parent_slot;
    u32 parent_generation;
};

struct cap_table {
    u32 id;
    bool used;
    struct cap_slot slots[CAP_SLOT_MAX];
};

static cap_table_t tables[CAP_TABLE_MAX];
static u32 next_table_id = 1;
static const u32 valid_endpoint_rights =
    CAP_RIGHT_SEND | CAP_RIGHT_RECV | CAP_RIGHT_GRANT;

static u64 make_handle(u32 slot, u32 generation) {
    return ((u64)generation << 32) | slot;
}

static bool table_valid(const cap_table_t *table) {
    if (!table) return false;
    for (u32 i = 0; i < CAP_TABLE_MAX; ++i)
        if (table == &tables[i]) return table->used;
    return false;
}

static bool resolve_inner(cap_table_t *table, u64 handle,
                          cap_type_t *type_out, u32 *rights_out,
                          void **object_out, u32 depth) {
    if (!table_valid(table) || depth >= CAP_DEPTH_MAX) return false;
    u32 slot_index = (u32)handle;
    u32 generation = (u32)(handle >> 32);
    if (slot_index >= CAP_SLOT_MAX || !generation) return false;

    struct cap_slot *slot = &table->slots[slot_index];
    if (!slot->used || slot->generation != generation || !slot->object)
        return false;

    if (slot->parent_table) {
        cap_type_t parent_type = CAP_TYPE_NONE;
        u32 parent_rights = 0;
        void *parent_object = NULL;
        u64 parent_handle = make_handle(slot->parent_slot,
                                        slot->parent_generation);
        if (!resolve_inner(slot->parent_table, parent_handle,
                           &parent_type, &parent_rights, &parent_object,
                           depth + 1) ||
            parent_type != slot->type || parent_object != slot->object ||
            (slot->rights & ~parent_rights))
            return false;
    }

    if (type_out) *type_out = slot->type;
    if (rights_out) *rights_out = slot->rights;
    if (object_out) *object_out = slot->object;
    return true;
}

static bool find_free_slot(cap_table_t *table, u32 *index_out) {
    if (!table_valid(table) || !index_out) return false;
    for (u32 i = 0; i < CAP_SLOT_MAX; ++i) {
        if (!table->slots[i].used) {
            if (!table->slots[i].generation)
                table->slots[i].generation = 1;
            *index_out = i;
            return true;
        }
    }
    return false;
}

bool cap_table_create(cap_table_t **out) {
    if (!out) return false;
    *out = NULL;
    u64 flags = irq_save();
    for (u32 i = 0; i < CAP_TABLE_MAX; ++i) {
        if (tables[i].used) continue;
        cap_table_t *table = &tables[i];
        for (u32 j = 0; j < CAP_SLOT_MAX; ++j) {
            if (!table->slots[j].generation)
                table->slots[j].generation = 1;
            table->slots[j].used = false;
            table->slots[j].object = NULL;
            table->slots[j].parent_table = NULL;
        }
        table->id = next_table_id++;
        table->used = true;
        *out = table;
        irq_restore(flags);
        return true;
    }
    irq_restore(flags);
    return false;
}

bool cap_table_destroy(cap_table_t *table) {
    u64 flags = irq_save();
    if (!table_valid(table)) {
        irq_restore(flags);
        return false;
    }
    for (u32 i = 0; i < CAP_SLOT_MAX; ++i) {
        struct cap_slot *slot = &table->slots[i];
        slot->used = false;
        slot->object = NULL;
        slot->type = CAP_TYPE_NONE;
        slot->rights = 0;
        slot->parent_table = NULL;
        slot->parent_slot = 0;
        slot->parent_generation = 0;
        ++slot->generation;
        if (!slot->generation) ++slot->generation;
    }
    table->used = false;
    table->id = 0;
    irq_restore(flags);
    return true;
}

bool cap_install(cap_table_t *table, cap_type_t type, void *object,
                 u32 rights, u64 *handle_out) {
    if (!table || !object || !handle_out || type != CAP_TYPE_ENDPOINT ||
        !rights || (rights & ~valid_endpoint_rights)) return false;
    u64 flags = irq_save();
    u32 index = 0;
    if (!find_free_slot(table, &index)) {
        irq_restore(flags);
        return false;
    }
    struct cap_slot *slot = &table->slots[index];
    slot->object = object;
    slot->type = type;
    slot->rights = rights;
    slot->parent_table = NULL;
    slot->parent_slot = 0;
    slot->parent_generation = 0;
    slot->used = true;
    *handle_out = make_handle(index, slot->generation);
    irq_restore(flags);
    return true;
}

bool cap_derive(cap_table_t *source, u64 source_handle,
                cap_table_t *destination, u32 rights, u64 *handle_out) {
    if (!source || !destination || source == destination || !rights ||
        !handle_out) return false;
    cap_type_t type = CAP_TYPE_NONE;
    u32 source_rights = 0;
    void *object = NULL;
    u64 flags = irq_save();
    if (!resolve_inner(source, source_handle, &type, &source_rights,
                       &object, 0) || !(source_rights & CAP_RIGHT_GRANT) ||
        (rights & ~source_rights) || type != CAP_TYPE_ENDPOINT) {
        irq_restore(flags);
        return false;
    }
    u32 index = 0;
    if (!find_free_slot(destination, &index)) {
        irq_restore(flags);
        return false;
    }
    struct cap_slot *slot = &destination->slots[index];
    slot->object = object;
    slot->type = type;
    slot->rights = rights;
    slot->parent_table = source;
    slot->parent_slot = (u32)source_handle;
    slot->parent_generation = (u32)(source_handle >> 32);
    slot->used = true;
    *handle_out = make_handle(index, slot->generation);
    irq_restore(flags);
    return true;
}

bool cap_revoke(cap_table_t *table, u64 handle) {
    u64 flags = irq_save();
    if (!table_valid(table)) {
        irq_restore(flags);
        return false;
    }
    u32 index = (u32)handle;
    u32 generation = (u32)(handle >> 32);
    if (index >= CAP_SLOT_MAX) {
        irq_restore(flags);
        return false;
    }
    struct cap_slot *slot = &table->slots[index];
    if (!slot->used || slot->generation != generation) {
        irq_restore(flags);
        return false;
    }
    slot->used = false;
    slot->object = NULL;
    slot->type = CAP_TYPE_NONE;
    slot->rights = 0;
    slot->parent_table = NULL;
    ++slot->generation;
    if (!slot->generation) ++slot->generation;
    irq_restore(flags);
    return true;
}

bool cap_lookup(cap_table_t *table, u64 handle, cap_type_t type,
                u32 required_rights, void **object_out) {
    cap_type_t actual_type = CAP_TYPE_NONE;
    u32 rights = 0;
    void *object = NULL;
    u64 flags = irq_save();
    bool valid = resolve_inner(table, handle, &actual_type, &rights,
                               &object, 0) && actual_type == type &&
                 (rights & required_rights) == required_rights;
    if (valid && object_out) *object_out = object;
    irq_restore(flags);
    return valid;
}

u32 cap_live_count(const cap_table_t *table) {
    u64 flags = irq_save();
    if (!table_valid(table)) {
        irq_restore(flags);
        return 0;
    }
    u32 count = 0;
    for (u32 i = 0; i < CAP_SLOT_MAX; ++i)
        if (table->slots[i].used) ++count;
    irq_restore(flags);
    return count;
}
