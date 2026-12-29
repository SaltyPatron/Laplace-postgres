#pragma once
#include "access/visibilitymap.h"
#include "storage/bufmgr.h"

#define LP_VM_MAPSIZE (BLCKSZ - MAXALIGN(SizeOfPageHeaderData))
#define LP_VM_BLOCKS_PER_BYTE (BITS_PER_BYTE / BITS_PER_HEAPBLOCK)
#define LP_VM_BLOCKS_PER_PAGE ((BlockNumber)(LP_VM_MAPSIZE * LP_VM_BLOCKS_PER_BYTE))

/* A batch can revisit the same VM pages for each key. Retain a bounded
 * set of pins for one relation, never a copy of its visibility flags.
 * visibilitymap_get_status revalidates the slot on collisions or growth. */
typedef struct {
    Buffer first, *slots;
    uint32 count;
} PgVisibilityPins;

static inline PgVisibilityPins lp_pg_vm_pins(Relation table, bool multiple)
{
    PgVisibilityPins pins={0};
    if (!multiple) return pins;
    uint32 n=1+RelationGetNumberOfBlocks(table)/LP_VM_BLOCKS_PER_PAGE;
    LimitAdditionalPins(&n);
    if (n>1) {
        pins.slots=palloc0_array(Buffer,n);
        pins.count=n;
    }
    return pins;
}

static inline Buffer *lp_pg_vm_pin(PgVisibilityPins *pins,BlockNumber block)
{
    if (!pins->slots) return &pins->first;
    uint32 page=block/LP_VM_BLOCKS_PER_PAGE;
    return pins->slots+(page<pins->count ? page : page%pins->count);
}

static inline bool lp_pg_vm_visible(Relation table,BlockNumber block,PgVisibilityPins *pins)
{
    return VM_ALL_VISIBLE(table,block,lp_pg_vm_pin(pins,block));
}

static inline void lp_pg_vm_end(PgVisibilityPins *pins)
{
    if (BufferIsValid(pins->first)) ReleaseBuffer(pins->first);
    for (uint32 i=0;i<pins->count;i++)
        if (BufferIsValid(pins->slots[i])) ReleaseBuffer(pins->slots[i]);
    if (pins->slots) pfree(pins->slots);
    *pins=(PgVisibilityPins){0};
}
