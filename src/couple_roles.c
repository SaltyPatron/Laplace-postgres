#include "couple_internal.h"

/* ---------------------------------------------------------------- batched pair roles (pull_degrees.c roles_of) */
typedef struct { lp_id entity; Datum path; } RoleHit;
typedef lp_vec(RoleHit) RoleHitVec;
typedef struct { lp_id a, b; bool solved; } UniqueRolePair;
typedef struct {
    RoleHitVec *pair_hits;
    const size_t *slot_u;
    lp_idmap **slot_seen;
    int nslots;
    MemoryContext ctx;
} RoleBatchCollect;

static void role_batch_hit(const PgHolderHit *hit, void *context){
    RoleBatchCollect *c = context;
    /* There is no completeness column in the role API. An over-budget
     * pair cannot be represented by zero votes without changing the winner. */
    if (hit->hub) ereport(ERROR,(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
        errmsg("laplace_roles_of: fan cannot cover every matching observation"),
        errhint("Use NULL fan for the complete evidence set.")));
    if (!hit->path) elog(ERROR,"laplace_roles_of: missing observation path");
    if (hit->ordinal < 1 || hit->ordinal > (int64)c->nslots) return;
    int slot = (int)(hit->ordinal - 1);
    if (!c->slot_seen[slot]) c->slot_seen[slot] = lp_idmap_new();
    bool fresh;
    lp_idmap_get(c->slot_seen[slot], &hit->entity, &fresh);
    if (!fresh) return;
    MemoryContext old = MemoryContextSwitchTo(c->ctx);
    RoleHit rh = { hit->entity, PointerGetDatum(PG_DETOAST_DATUM_COPY(hit->path)) };
    lp_push(&c->pair_hits[c->slot_u[slot]], rh);
    MemoryContextSwitchTo(old);
}

static void role_run_batch(const lp_id *partners, const size_t *slot_u, int nslots,
                           const lp_id *anchor, int nanchor, int64 fan, int16 kinds,
                           RoleHitVec *pair_hits, MemoryContext pairctx)
{
    lp_idmap **slot_seen = palloc0(sizeof(lp_idmap *) * (size_t)nslots);
    RoleBatchCollect c = { pair_hits, slot_u, slot_seen, nslots, pairctx };
    PG_TRY(); {
        lp_pg_holders_direct(partners, nslots, anchor, nanchor, true, -1, fan, kinds, 0, 0, role_batch_hit, &c);
    } PG_FINALLY(); {
        for (int i = 0; i < nslots; i++)
            if (slot_seen[i]) lp_idmap_free(slot_seen[i]);
        pfree(slot_seen);
    } PG_END_TRY();
}

PG_FUNCTION_INFO_V1(laplace_roles_of);
Datum laplace_roles_of(PG_FUNCTION_ARGS){
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_roles_of", &td);
    if (PG_ARGISNULL(0) || PG_ARGISNULL(1)) PG_RETURN_NULL();
    int nl_count = 0, nr_count = 0;
    lp_id *left = ids_of(PG_GETARG_ARRAYTYPE_P(0), &nl_count);
    lp_id *right = ids_of(PG_GETARG_ARRAYTYPE_P(1), &nr_count);
    int64 fan = PG_ARGISNULL(2) ? -1 : PG_GETARG_INT64(2);
    int16 kinds = (PG_NARGS() > 3 && !PG_ARGISNULL(3)) ? PG_GETARG_INT16(3) : 3;
    if (kinds < 1 || kinds > 3) {
        pfree(left); pfree(right);
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE), errmsg("laplace_roles_of: invalid kinds")));
    }
    if (nl_count != nr_count) {
        pfree(left); pfree(right);
        ereport(ERROR, (errcode(ERRCODE_ARRAY_SUBSCRIPT_ERROR), errmsg("laplace_roles_of: left and right arrays must match length")));
    }
    if (nl_count <= 0) { pfree(left); pfree(right); PG_RETURN_NULL(); }

    MemoryContext pairctx = AllocSetContextCreate(CurrentMemoryContext, "laplace_roles_of", ALLOCSET_DEFAULT_SIZES);
    lp_strmap *pair_map = lp_strmap_sized(sizeof(size_t));
    size_t *input_to_u = palloc(sizeof(size_t) * (size_t)nl_count);
    UniqueRolePair *upairs = palloc(sizeof(UniqueRolePair) * (size_t)nl_count);
    size_t nu = 0;
    for (int k = 0; k < nl_count; k++) {
        lp_id pair[2] = { left[k], right[k] };
        if (lp_id_cmp(&pair[0], &pair[1]) > 0) { lp_id tmp = pair[0]; pair[0] = pair[1]; pair[1] = tmp; }
        bool fresh;
        size_t *slot = lp_strmap_get(pair_map, pair, sizeof pair, &fresh);
        if (fresh) {
            *slot = nu;
            upairs[nu].a = pair[0];
            upairs[nu].b = pair[1];
            upairs[nu].solved = false;
            nu++;
        }
        input_to_u[k] = *slot;
    }
    lp_strmap_free(pair_map);

    RoleHitVec *pair_hits = palloc0(sizeof(RoleHitVec) * nu);
    lp_id *batch_ids = palloc(sizeof(lp_id) * nu);
    size_t *batch_u = palloc(sizeof(size_t) * nu);
    lp_idmap *deg_map = lp_idmap_sized(sizeof(int32));

    PG_TRY(); {
        /* Pass 1: batch all self-pairs (a == b) into a single GIN scan. */
        int ns = 0;
        size_t remaining = 0;
        for (size_t u = 0; u < nu; u++) {
            if (lp_id_eq(&upairs[u].a, &upairs[u].b)) {
                batch_ids[ns] = upairs[u].a;
                batch_u[ns] = u;
                upairs[u].solved = true;
                ns++;
            } else {
                remaining++;
            }
        }
        if (ns > 0)
            role_run_batch(batch_ids, batch_u, ns, NULL, 0, fan, kinds, pair_hits, pairctx);

        /* Pass 2: greedily group remaining distinct pairs by shared anchor so each
         * anchor's partners are resolved in a single GIN intersection scan. */
        while (remaining > 0) {
            CHECK_FOR_INTERRUPTS();
            lp_idmap_clear(deg_map);
            lp_id best_anchor = upairs[0].a;
            int32 best_deg = 0;
            for (size_t u = 0; u < nu; u++) {
                if (upairs[u].solved) continue;
                bool fresh;
                int32 *da = lp_idmap_get(deg_map, &upairs[u].a, &fresh);
                *da = fresh ? 1 : (*da + 1);
                if (*da > best_deg) { best_deg = *da; best_anchor = upairs[u].a; }
                int32 *db = lp_idmap_get(deg_map, &upairs[u].b, &fresh);
                *db = fresh ? 1 : (*db + 1);
                if (*db > best_deg) { best_deg = *db; best_anchor = upairs[u].b; }
            }
            int m = 0;
            for (size_t u = 0; u < nu; u++) {
                if (upairs[u].solved) continue;
                if (lp_id_eq(&upairs[u].a, &best_anchor)) {
                    batch_ids[m] = upairs[u].b;
                    batch_u[m] = u;
                    upairs[u].solved = true;
                    m++;
                } else if (lp_id_eq(&upairs[u].b, &best_anchor)) {
                    batch_ids[m] = upairs[u].a;
                    batch_u[m] = u;
                    upairs[u].solved = true;
                    m++;
                }
            }
            remaining -= (size_t)m;
            role_run_batch(batch_ids, batch_u, m, &best_anchor, 1, fan, kinds, pair_hits, pairctx);
        }

        for (int k = 0; k < nl_count; k++) {
            const RoleHitVec *hv = &pair_hits[input_to_u[k]];
            for (size_t i = 0; i < hv->n; i++) {
                const RoleHit *rh = &hv->v[i];
                Datum o[3] = { Int64GetDatum((int64)k + 1), id_datum(&rh->entity), rh->path };
                bool nl[3] = { false, false, false };
                set_put(fcinfo, ts, td, o, nl);
                pfree(DatumGetPointer(o[1]));
            }
        }
    } PG_FINALLY(); {
        for (size_t u = 0; u < nu; u++) lp_vec_free(&pair_hits[u]);
        pfree(pair_hits);
        pfree(batch_ids);
        pfree(batch_u);
        pfree(upairs);
        pfree(input_to_u);
        lp_idmap_free(deg_map);
        MemoryContextDelete(pairctx);
        pfree(left); pfree(right);
    } PG_END_TRY();
    PG_RETURN_NULL();
}

/* ---------------------------------------------------------------- multi-tier upward multiplicity closure (fills.c) */
typedef struct { int64 times; int16 tier; int32 level; } FillsAcc;
typedef struct {
    lp_idmap *front;
    const int16 *front_tiers;
    int32 level;
    lp_idmap *level_seen;
    lp_idmap *acc;        /* lp_id -> FillsAcc */
    lp_idmap *next_delta; /* lp_id -> int64 */
} FillsClosureCtx;

static inline int64 sat_mul_i64(int64 a, uint64_t b){
    if (a <= 0 || b == 0) return 0;
    if (b > (uint64_t)(PG_INT64_MAX / a)) return PG_INT64_MAX;
    return a * (int64)b;
}
static inline int64 sat_add_i64(int64 a, int64 b){
    if (a > PG_INT64_MAX - b) return PG_INT64_MAX;
    return a + b;
}

static void fills_closure_hit(const PgHolderHit *hit, void *context){
    FillsClosureCtx *c = context;
    if (hit->hub || !hit->path) return;
    bool fresh_lvl;
    lp_idmap_get(c->level_seen, &hit->entity, &fresh_lvl);
    if (!fresh_lvl) return;

    ScopedGeo g = geo_of(hit->path);
    int64 gain=0;
    for (size_t k=0;k<g.p.n;k++) {
        lp_id part=lp_path_id(g.p,k);
        int64 i=lp_idmap_find(c->front,&part);
        if (i<0 || (c->front_tiers[i]>=0 && hit->tier<=c->front_tiers[i])) continue;
        int64 delta=*(int64 *)lp_idmap_at(c->front,(size_t)i);
        gain=sat_add_i64(gain,sat_mul_i64(delta,lp_path_run(g.p,k)));
    }
    geo_free(&g);
    if (gain <= 0) return;

    bool fresh;
    FillsAcc *acc = lp_idmap_get(c->acc, &hit->entity, &fresh);
    if (fresh) *acc = (FillsAcc){ gain, hit->tier, c->level };
    else {
        acc->times = sat_add_i64(acc->times, gain);
        if (hit->tier > acc->tier) acc->tier = hit->tier;
    }
    int64 *nd = lp_idmap_get(c->next_delta, &hit->entity, &fresh);
    *nd = fresh ? gain : sat_add_i64(*nd, gain);
}

PG_FUNCTION_INFO_V1(laplace_fills_closure);
Datum laplace_fills_closure(PG_FUNCTION_ARGS){
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_fills_closure", &td);
    if (PG_ARGISNULL(0)) PG_RETURN_NULL();
    int n = 0; lp_id *seeds = ids_of(PG_GETARG_ARRAYTYPE_P(0), &n);
    if (n <= 0) { pfree(seeds); PG_RETURN_NULL(); }

    int64 *seed_times = NULL;
    if (PG_NARGS() > 1 && !PG_ARGISNULL(1)) {
        ArrayType *ta = PG_GETARG_ARRAYTYPE_P(1);
        Datum *td_vals; bool *td_null; int ntimes = 0;
        deconstruct_array(ta, INT8OID, 8, FLOAT8PASSBYVAL, TYPALIGN_DOUBLE, &td_vals, &td_null, &ntimes);
        if (ntimes != n) {
            pfree(td_vals); pfree(td_null); pfree(seeds);
            ereport(ERROR, (errcode(ERRCODE_ARRAY_SUBSCRIPT_ERROR), errmsg("laplace_fills_closure: seeds and seed_times must match length")));
        }
        seed_times = palloc(sizeof(int64) * (size_t)n);
        for (int i = 0; i < n; i++) seed_times[i] = td_null[i] ? 0 : DatumGetInt64(td_vals[i]);
        pfree(td_vals); pfree(td_null);
    }
    int32 max_levels = (PG_NARGS() > 2 && !PG_ARGISNULL(2)) ? PG_GETARG_INT32(2) : 64;
    if (max_levels < 1) max_levels = 1;

    lp_idmap *acc = lp_idmap_sized(sizeof(FillsAcc));
    lp_idmap *front = lp_idmap_sized(sizeof(int64));
    lp_idmap *next = lp_idmap_sized(sizeof(int64));
    lp_idmap *level_seen = lp_idmap_new();

    PG_TRY(); {
        for (int i = 0; i < n; i++) {
            int64 w = seed_times ? seed_times[i] : 1;
            if (w <= 0) continue;
            bool fresh;
            int64 *cur = lp_idmap_get(front, seeds + i, &fresh);
            *cur = fresh ? w : sat_add_i64(*cur, w);
        }
        for (int32 lvl = 1; lvl <= max_levels && lp_idmap_count(front) > 0; lvl++) {
            CHECK_FOR_INTERRUPTS();
            size_t nf = lp_idmap_count(front);
            const lp_id *fids = lp_idmap_keys(front);
            int16 *ftiers = palloc(sizeof(int16) * nf);
            if (nf>PG_INT32_MAX) ereport(ERROR,(errmsg("laplace_fills_closure: frontier exceeds GIN ordinal range")));
            lp_pg_lookup_entity_tiers(fids, nf, ftiers);
            int16 min_tier = INT16_MAX;
            for (size_t i = 0; i < nf; i++) {
                if (ftiers[i] >= 0 && ftiers[i] < min_tier) min_tier = ftiers[i];
            }
            if (min_tier != INT16_MAX) {
                lp_idmap_clear(next);
                lp_idmap_clear(level_seen);
                FillsClosureCtx ctx = { front, ftiers, lvl, level_seen, acc, next };
                lp_pg_holders_direct(fids, (int)nf, NULL, 0, false, min_tier, -1, 3, 0, 0, fills_closure_hit, &ctx);
                lp_idmap *previous=front; front=next; next=previous;
            } else {
                lp_idmap_clear(front);
            }
            pfree(ftiers);
        }
        for (size_t i = 0; i < lp_idmap_count(acc); i++) {
            const FillsAcc *a = lp_idmap_at(acc, i);
            Datum o[4] = {
                id_datum(lp_idmap_key(acc, i)),
                Int64GetDatum(a->times),
                Int16GetDatum(a->tier),
                Int32GetDatum(a->level)
            };
            bool nl[4] = { false, false, false, false };
            set_put(fcinfo, ts, td, o, nl);
            pfree(DatumGetPointer(o[0]));
        }
    } PG_FINALLY(); {
        lp_idmap_free(acc); lp_idmap_free(front);
        lp_idmap_free(next); lp_idmap_free(level_seen);
        if (seed_times) pfree(seed_times);
        pfree(seeds);
    } PG_END_TRY();
    PG_RETURN_NULL();
}

