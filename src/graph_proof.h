/* One batch of original winning trajectories shared by graph readers. */
#ifndef LAPLACE_GRAPH_PROOF_H
#define LAPLACE_GRAPH_PROOF_H
#include "pg_core.h"
#include "utils/datum.h"

typedef struct {
    Datum path;
    lp_mask256 mask;
} PgGraphProof;
typedef struct {
    lp_idmap *claims;
    MemoryContext context;
} PgGraphBatch;

static inline void graph_proof_path(const lp_id *id,Datum path,Datum mask,void *ctx)
{
    PgGraphBatch *b=ctx;
    PgGraphProof *p=lp_idmap_lookup(b->claims,id);
    if (!p || p->path || !path || !mask) elog(ERROR,"Invalid or duplicate graph proof");
    MemoryContext old=MemoryContextSwitchTo(b->context);
    p->path=datumCopy(path,false,-1);
    p->mask=lp_pg_phys_mask256(mask);
    MemoryContextSwitchTo(old);
}

#endif
