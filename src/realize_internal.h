#ifndef LAPLACE_REALIZE_INTERNAL_H
#define LAPLACE_REALIZE_INTERNAL_H
#include "pg_core.h"
#include "geo.h"
#include "catalog/pg_type.h"
#include "lib/stringinfo.h"
#include "utils/builtins.h"

typedef struct { lp_realize_child *kid; size_t nkid; bool have, tuple, opaque, claim, scalar; } TNode;

size_t lp_pg_realize_tnode(lp_idmap *t, const lp_id *id);
void lp_pg_realize_read_levels(lp_idmap *t, MemoryContext keep, bool labels, const lp_idmap *inspect);
void lp_pg_realize_render(lp_realizer *walk, lp_idmap *t, const lp_id *id, StringInfo out);

#endif
