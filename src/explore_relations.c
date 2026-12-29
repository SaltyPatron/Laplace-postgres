/* Zero-SPI Native C relation summary, adjacency, co-occurrence, and relation band operators. */
#include "pg_core.h"
#include "geo.h"
#include "access/table.h"
#include "catalog/pg_type.h"
#include "lib/stringinfo.h"
#include "lib/binaryheap.h"
#include "utils/datum.h"
#include "miscadmin.h"
#include "utils/builtins.h"
#include <math.h>
#include <string.h>

static inline double exp_conf2(double rating, double dev, double vol)
{
    lp_rating r = { rating, dev, vol };
    return lp_confidence(&r, 2.0);
}

static inline lp_id relation_label_id(lp_path path, lp_id member)
{
    if (lp_path_len(path) == 2) return member;
    return lp_path_id(path, lp_path_run(path, 0) > 1 ? 0 : 1);
}

typedef struct {
    bool found;
    lp_id rel;
    double conf;
    int64 matches;
    lp_id id_member;
} RelSumBest;

static void rel_sum_hit(const PgClaimHit *hit, void *ctx)
{
    RelSumBest *b = (RelSumBest *)ctx;
    if (!hit->path) return;
    ScopedGeo g = geo_of(hit->path);
    if (lp_path_len(g.p) < 2) return;
    b->found = true;
    b->rel = relation_label_id(g.p, b->id_member);
    b->conf = exp_conf2(hit->rating, hit->deviation, hit->volatility);
    b->matches = hit->matches;
}

PG_FUNCTION_INFO_V1(laplace_relation_summary);
Datum laplace_relation_summary(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    if (get_call_result_type(fcinfo, NULL, &td) != TYPEFUNC_COMPOSITE)
        ereport(ERROR, (errmsg("laplace_relation_summary: composite result expected")));
    td = BlessTupleDesc(td);

    if (PG_ARGISNULL(0) || PG_ARGISNULL(1)) PG_RETURN_NULL();
    bytea *xb = PG_GETARG_BYTEA_PP(0), *yb = PG_GETARG_BYTEA_PP(1);
    if (VARSIZE_ANY_EXHDR(xb) != sizeof(lp_id) || VARSIZE_ANY_EXHDR(yb) != sizeof(lp_id))
        ereport(ERROR, (errcode(ERRCODE_INVALID_BINARY_REPRESENTATION),
                        errmsg("laplace_relation_summary: x_id and y_id must be 16 bytes")));
    lp_id pair[2];
    memcpy(pair[0].b, VARDATA_ANY(xb), sizeof(lp_id));
    memcpy(pair[1].b, VARDATA_ANY(yb), sizeof(lp_id));
    int32 max_text = (PG_NARGS() > 2 && !PG_ARGISNULL(2)) ? PG_GETARG_INT32(2) : 160;

    MemoryContext rctx = AllocSetContextCreate(CurrentMemoryContext, "laplace_relation_summary", ALLOCSET_DEFAULT_SIZES);
    lp_idmap *cmap = lp_idmap_sized(sizeof(PgCoord4));
    lp_idmap *lmap = lp_idmap_sized(sizeof(PgLabelEntry));
    HeapTuple tup = NULL;

    PG_TRY();
    {
        lp_idmap_put(cmap, &pair[0], NULL);
        lp_idmap_put(cmap, &pair[1], NULL);
        lp_pg_coords_load(cmap);
        const PgCoord4 *ca = (const PgCoord4 *)lp_idmap_lookup(cmap, &pair[0]);
        const PgCoord4 *cb = (const PgCoord4 *)lp_idmap_lookup(cmap, &pair[1]);
        bool has_geo = (ca && ca->has && cb && cb->has);
        double geo = has_geo ? lp_distance4(ca->x, cb->x) : 0.0;

        RelSumBest best = { 0 };
        lp_text_id(lp_pg_text_context(), "member", 6, &best.id_member);
        /* x -> y is ordered. The frontier qualifies both endpoints before
         * selecting the single best standing (confidence, then claim ID).
         * A reverse assertion must never be presented as x -> y. */
        lp_pg_claims_each_direct(&pair[0], 1, 1, lp_pg_kind_mask(LP_KIND_CLAIM),
                                 NULL, 0, 1, NULL, 0, 0, &pair[1], 1,
                                 rel_sum_hit, &best);

        text *t_rel = NULL;
        if (best.found) {
            lp_pg_realize_labels_map(&best.rel, 1, max_text, false, rctx, lmap);
            const PgLabelEntry *rl = (const PgLabelEntry *)lp_idmap_lookup(lmap, &best.rel);
            if (rl && rl->text && rl->len > 0)
                t_rel = cstring_to_text_with_len(rl->text, rl->len);
        }
        text *t_plane = cstring_to_text(best.found ? "relation" : "geometric");
        text *t_verd = cstring_to_text(!best.found ? "unattested" : (best.conf >= 0.5 ? "supported" : "contested"));

        Datum v[6] = {
            t_rel ? PointerGetDatum(t_rel) : (Datum)0,
            PointerGetDatum(t_plane),
            best.found ? Float8GetDatum(best.conf) : (Datum)0,
            best.found ? Int64GetDatum(best.matches) : (Datum)0,
            has_geo ? Float8GetDatum(geo) : (Datum)0,
            PointerGetDatum(t_verd)
        };
        bool nl[6] = { (t_rel == NULL), false, !best.found, !best.found, !has_geo, false };
        tup = heap_form_tuple(td, v, nl);
    }
    PG_FINALLY();
    {
        lp_idmap_free(lmap);
        lp_idmap_free(cmap);
        MemoryContextDelete(rctx);
    }
    PG_END_TRY();
    PG_RETURN_DATUM(HeapTupleGetDatum(tup));
}

/* ---------------------------------------------------------------- 6. Next-to (Adjacency) & Occurs-with (Co-occurrence) */

static bool is_sep_entity(const lp_id *id, const lp_tier0_record *t0)
{
    if (!t0) return false;
    int64_t cp = lp_tier0_codepoint(t0, id);
    if (cp < 0) return false;
    return (cp <= 0x20 || cp == ',' || cp == '.' || cp == ';' || cp == ':' ||
            cp == '(' || cp == ')' || cp == '[' || cp == ']' || cp == '"' || cp == '\'');
}

typedef struct {
    lp_id peer;
    bool after;
    int64 occs;
    int64 paths;
    uint64 last_seen;
} AdjEntry;

static int cmp_adj_entry(const void *a, const void *b)
{
    const AdjEntry *x = (const AdjEntry *)a, *y = (const AdjEntry *)b;
    if (x->after != y->after) return !x->after ? -1 : 1;
    if (x->occs != y->occs) return x->occs > y->occs ? -1 : 1;
    if (x->paths != y->paths) return x->paths > y->paths ? -1 : 1;
    return memcmp(x->peer.b, y->peer.b, sizeof(lp_id));
}

typedef lp_vec(AdjEntry) AdjEntryVec;

typedef struct { lp_id id; Datum path; } AdjPath;

static int adj_later(bh_node_type a, bh_node_type b, void *arg)
{
    const AdjPath *x = (AdjPath *)DatumGetPointer(a), *y = (AdjPath *)DatumGetPointer(b);
    return memcmp(x->id.b, y->id.b, sizeof x->id.b);
}

typedef struct {
    lp_id target;
    const lp_tier0_record *t0;
    lp_idmap *before_idx;
    lp_idmap *after_idx;
    AdjEntryVec *entries;
    uint64 generation;
    uint64 candidates;
    uint32 budget;
    MemoryContext memory;
    binaryheap *selected;
} AdjCollect;

static void adj_measure(AdjCollect *c, Datum path)
{
    ScopedGeo g = geo_of(path);
    c->generation++;
    if (g.p.n < 2) return;

    for (size_t i = 0; i < g.p.n; i++) {
        lp_id cur = lp_path_id(g.p, i);
        if (!lp_id_eq(&cur, &c->target)) continue;

        /* Step backward across whitespace/punctuation separators */
        for (size_t b = i; b-- > 0;) {
            lp_id pid = lp_path_id(g.p, b);
            if (is_sep_entity(&pid, c->t0)) continue;
            if (!lp_id_eq(&pid, &c->target)) {
                bool fr = false;
                size_t slot = lp_idmap_put(c->before_idx, &pid, &fr);
                if (fr) {
                    *(size_t *)lp_idmap_at(c->before_idx, slot) = c->entries->n;
                    AdjEntry ae = { pid, false, 0, 0, 0 };
                    lp_push(c->entries, ae);
                }
                size_t idx = *(size_t *)lp_idmap_at(c->before_idx, slot);
                c->entries->v[idx].occs++;
                if (c->entries->v[idx].last_seen != c->generation) {
                    c->entries->v[idx].last_seen = c->generation;
                    c->entries->v[idx].paths++;
                }
            }
            break;
        }
        /* Step forward across whitespace/punctuation separators */
        for (size_t a = i + 1; a < g.p.n; a++) {
            lp_id nid = lp_path_id(g.p, a);
            if (is_sep_entity(&nid, c->t0)) continue;
            if (!lp_id_eq(&nid, &c->target)) {
                bool fr = false;
                size_t slot = lp_idmap_put(c->after_idx, &nid, &fr);
                if (fr) {
                    *(size_t *)lp_idmap_at(c->after_idx, slot) = c->entries->n;
                    AdjEntry ae = { nid, true, 0, 0, 0 };
                    lp_push(c->entries, ae);
                }
                size_t idx = *(size_t *)lp_idmap_at(c->after_idx, slot);
                c->entries->v[idx].occs++;
                if (c->entries->v[idx].last_seen != c->generation) {
                    c->entries->v[idx].last_seen = c->generation;
                    c->entries->v[idx].paths++;
                }
            }
            break;
        }
    }
}

/* Deterministic content-ID budget matching laplace_entity_cooccurrence:
 * copy packed datums only for the smallest LP_COOCC_PATHS holder IDs so
 * high-frequency hubs never detoast millions of paths or allocate per-row maps. */
static void adj_holder_hit(const PgHolderHit *hit, void *ctx)
{
    AdjCollect *c = (AdjCollect *)ctx;
    CHECK_FOR_INTERRUPTS();
    if (!hit->path) return;
    c->candidates++;
    if (!c->budget) { adj_measure(c, hit->path); return; }
    AdjPath *item = NULL;
    if (c->candidates > c->budget) {
        item = (AdjPath *)DatumGetPointer(binaryheap_first(c->selected));
        if (memcmp(hit->entity.b, item->id.b, sizeof item->id.b) >= 0) return;
        pfree(DatumGetPointer(item->path));
    }
    MemoryContext prior = MemoryContextSwitchTo(c->memory);
    if (!item) item = palloc(sizeof *item);
    item->id = hit->entity;
    item->path = datumCopy(hit->path, false, -1);
    if (c->candidates > c->budget) binaryheap_replace_first(c->selected, PointerGetDatum(item));
    else binaryheap_add(c->selected, PointerGetDatum(item));
    MemoryContextSwitchTo(prior);
}

PG_FUNCTION_INFO_V1(laplace_entity_adjacency);
Datum laplace_entity_adjacency(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_entity_adjacency", &td);
    if (PG_ARGISNULL(0)) PG_RETURN_NULL();

    bytea *ib = PG_GETARG_BYTEA_PP(0);
    if (VARSIZE_ANY_EXHDR(ib) != sizeof(lp_id))
        ereport(ERROR, (errcode(ERRCODE_INVALID_BINARY_REPRESENTATION),
                        errmsg("laplace_entity_adjacency: id must be 16 bytes")));
    lp_id target;
    memcpy(target.b, VARDATA_ANY(ib), sizeof(lp_id));
    int32 lim = (PG_NARGS() > 1 && !PG_ARGISNULL(1)) ? PG_GETARG_INT32(1) : 24;
    int32 max_text = (PG_NARGS() > 2 && !PG_ARGISNULL(2)) ? PG_GETARG_INT32(2) : 160;
    if (lim < 1) lim = 1;

    MemoryContext actx = AllocSetContextCreate(CurrentMemoryContext, "laplace_entity_adjacency", ALLOCSET_DEFAULT_SIZES);
    AdjEntryVec entries = { 0 };
    lp_idmap *b_idx = lp_idmap_sized(sizeof(size_t));
    lp_idmap *a_idx = lp_idmap_sized(sizeof(size_t));
    lp_idmap *lmap = lp_idmap_sized(sizeof(PgLabelEntry));

    PG_TRY();
    {
        AdjCollect col = {
            .target = target,
            .t0 = lp_pg_tier0(),
            .before_idx = b_idx,
            .after_idx = a_idx,
            .entries = &entries,
            .budget = LP_COOCC_PATHS,
            .memory = actx,
            .selected = binaryheap_allocate(LP_COOCC_PATHS, adj_later, NULL)
        };
        lp_pg_holders_bounded_direct(&target, 1, NULL, 0, false, 0, LP_COOCC_MAX_TIER, -1, 3, 0, 0, adj_holder_hit, &col);
        while (!binaryheap_empty(col.selected)) {
            CHECK_FOR_INTERRUPTS();
            AdjPath *item = (AdjPath *)DatumGetPointer(binaryheap_remove_first(col.selected));
            adj_measure(&col, item->path);
            pfree(DatumGetPointer(item->path));
            pfree(item);
        }
        binaryheap_free(col.selected);
        bool truncated = col.generation < col.candidates;
        ereport(NOTICE,
                (errmsg("laplace_entity_adjacency: tiers=1..%d paths=" UINT64_FORMAT
                        " total=" UINT64_FORMAT " budget=%u truncated=%s peers=%zu",
                        LP_COOCC_MAX_TIER, col.generation, col.candidates, col.budget,
                        truncated ? "true" : "false", entries.n)));
        if (entries.n > 0) {
            if (entries.n > 1)
                lp_sort(entries.v, entries.n, sizeof(AdjEntry), cmp_adj_entry);

            lp_vec(AdjEntry) kept = { 0 };
            int32 nb = 0, na = 0;
            for (size_t i = 0; i < entries.n; i++) {
                if (!entries.v[i].after) {
                    if (nb >= lim) continue;
                    nb++;
                } else {
                    if (na >= lim) continue;
                    na++;
                }
                lp_push(&kept, entries.v[i]);
            }

            lp_idmap *req = lp_idmap_new();
            for (size_t i = 0; i < kept.n; i++) lp_idmap_put(req, &kept.v[i].peer, NULL);
            lp_pg_realize_labels_map(lp_idmap_keys(req), lp_idmap_count(req), max_text, false, actx, lmap);
            lp_idmap_free(req);

            for (size_t i = 0; i < kept.n; i++) {
                const AdjEntry *ae = &kept.v[i];
                char phx[33]; lp_id_hex(&ae->peer, phx);
                const PgLabelEntry *pl = (const PgLabelEntry *)lp_idmap_lookup(lmap, &ae->peer);
                text *t_dir = cstring_to_text(ae->after ? "follows" : "precedes");
                bytea *b_pr = bytes_datum(ae->peer.b, sizeof(lp_id));
                text *t_lbl = (pl && pl->text && pl->len > 0) ? cstring_to_text_with_len(pl->text, pl->len) : cstring_to_text_with_len(phx, 32);

                Datum v[5] = {
                    PointerGetDatum(t_dir), PointerGetDatum(b_pr), PointerGetDatum(t_lbl),
                    Int64GetDatum(ae->occs), Int64GetDatum(ae->paths)
                };
                bool nl[5] = { false };
                set_put(fcinfo, ts, td, v, nl);
                pfree(t_dir); pfree(b_pr); pfree(t_lbl);
            }
            lp_vec_free(&kept);
        }
    }
    PG_FINALLY();
    {
        lp_idmap_free(lmap);
        lp_idmap_free(a_idx);
        lp_idmap_free(b_idx);
        lp_vec_free(&entries);
        MemoryContextDelete(actx);
    }
    PG_END_TRY();
    PG_RETURN_NULL();
}

typedef struct {
    lp_id peer;
    int64 co_paths;
    double salience;
    double score;
} CooccEntry;

static int cmp_coocc_entry(const void *a, const void *b)
{
    const CooccEntry *x = (const CooccEntry *)a, *y = (const CooccEntry *)b;
    if (x->score != y->score) return x->score > y->score ? -1 : 1;
    if (x->co_paths != y->co_paths) return x->co_paths > y->co_paths ? -1 : 1;
    return memcmp(x->peer.b, y->peer.b, sizeof(lp_id));
}

typedef struct {
    lp_id target;
    const lp_tier0_record *t0;
    lp_idmap *counts;
    uint64 generation;
    uint32 radius;
    uint64 clipped;
    MemoryContext memory;
    binaryheap *selected;
    uint32 budget;
    uint64 candidates;
} CooccCollect;

/* Scan outwards in both directions, once per direction even for repeated
 * anchors. A run consumes its full span. A generation clears membership
 * logically without reallocating or clearing all previously seen peers. */
static void coocc_side(CooccCollect *c, lp_path path, bool reverse)
{
    uint32 left = 0;
    uint64 gap = 0;
    bool seen_target = false, clipped = false;
    for (size_t k = 0; k < path.n; k++) {
        CHECK_FOR_INTERRUPTS();
        size_t i = reverse ? path.n - 1 - k : k;
        lp_id id = lp_path_id(path, i);
        if (lp_id_eq(&id, &c->target)) {
            if (!reverse && gap > (seen_target ? 2 * (uint64)c->radius : c->radius))
                clipped = true;
            gap = 0;
            seen_target = true;
            left = c->radius;
            continue;
        }
        uint32 run = lp_path_run(path, i);
        if (!reverse) gap += run;
        if (!left) continue;
        left = run >= left ? 0 : left - run;
        if (c->t0 && lp_tier0_codepoint(c->t0, &id) >= 0) continue;
        PgPeerCount *peer = lp_idmap_get(c->counts, &id, NULL);
        if (peer->last_seen != c->generation) {
            peer->last_seen = c->generation;
            peer->paths++;
        }
    }
    if (!reverse && (clipped || gap > c->radius)) c->clipped++;
}

static void coocc_measure(CooccCollect *c, Datum path)
{
    ScopedGeo g = geo_of(path);
    c->generation++;
    if (g.p.n < 2) return;
    coocc_side(c, g.p, false);
    coocc_side(c, g.p, true);
}

/* Select by full content identity. Physical order, partition, client
 * pagination and the order of GIN pending-list cleanup have no vote.
 * Copy the packed datum (including an external TOAST pointer as-is)
 * while the slot is pinned. Only final winners open their trajectories. */
typedef struct { lp_id id; Datum path; } CooccPath;
static int coocc_later(bh_node_type a,bh_node_type b,void *arg)
{
    const CooccPath *x=(CooccPath *)DatumGetPointer(a), *y=(CooccPath *)DatumGetPointer(b);
    return memcmp(x->id.b,y->id.b,sizeof x->id.b);
}
static void coocc_holder_hit(const PgHolderHit *hit, void *ctx)
{
    CooccCollect *c=ctx;
    CHECK_FOR_INTERRUPTS();
    if (!hit->path) return;
    c->candidates++;
    if (!c->budget) { coocc_measure(c,hit->path); return; }
    CooccPath *item=NULL;
    if (c->candidates>c->budget) {
        item=(CooccPath *)DatumGetPointer(binaryheap_first(c->selected));
        if (memcmp(hit->entity.b,item->id.b,sizeof item->id.b)>=0) return;
        pfree(DatumGetPointer(item->path));
    }
    MemoryContext prior=MemoryContextSwitchTo(c->memory);
    if (!item) item=palloc(sizeof *item);
    item->id=hit->entity;
    item->path=datumCopy(hit->path,false,-1);
    if (c->candidates>c->budget) binaryheap_replace_first(c->selected,PointerGetDatum(item));
    else binaryheap_add(c->selected,PointerGetDatum(item));
    MemoryContextSwitchTo(prior);
}

PG_FUNCTION_INFO_V1(laplace_entity_cooccurrence);
Datum laplace_entity_cooccurrence(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_entity_cooccurrence", &td);
    if (PG_ARGISNULL(0)) PG_RETURN_NULL();

    const bool handles=td->natts==7;
    lp_id target;
    if(handles)target=*(const lp_id *)PG_GETARG_POINTER(0);
    else{
        bytea *ib = PG_GETARG_BYTEA_PP(0);
        if (VARSIZE_ANY_EXHDR(ib) != sizeof(lp_id))
            ereport(ERROR, (errcode(ERRCODE_INVALID_BINARY_REPRESENTATION),
                            errmsg("laplace_entity_cooccurrence: id must be 16 bytes")));
        memcpy(target.b, VARDATA_ANY(ib), sizeof(lp_id));
    }
    int32 lim = (PG_NARGS() > 1 && !PG_ARGISNULL(1)) ? PG_GETARG_INT32(1) : 24;
    int32 max_text = (PG_NARGS() > 2 && !PG_ARGISNULL(2)) ? PG_GETARG_INT32(2) : 160;
    if (lim < 1) lim = 1;

    int16 ceiling = LP_COOCC_MAX_TIER;
    int32 radius = LP_COOCC_RADIUS;
    bool page = handles || PG_NARGS()==4;
    int budget_arg=handles?2:3;
    int32 budget=PG_NARGS()==5 ? 0 : LP_COOCC_PATHS;
    if (page && !PG_ARGISNULL(budget_arg)) {
        budget=PG_GETARG_INT32(budget_arg);
        if (budget<=0 || budget>LP_COOCC_PATHS)
            ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                           errmsg("path_budget must be in 1..%d",LP_COOCC_PATHS)));
    }
    if (PG_NARGS() == 5) {
        if (PG_ARGISNULL(3) || PG_ARGISNULL(4) ||
            (ceiling = PG_GETARG_INT16(3)) <= 0 || (radius = PG_GETARG_INT32(4)) <= 0)
            ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                            errmsg("cooccurrence requires a positive max_tier and radius")));
    }
    MemoryContext cctx = AllocSetContextCreate(CurrentMemoryContext, "laplace_entity_cooccurrence", ALLOCSET_DEFAULT_SIZES);
    lp_idmap *counts = lp_idmap_sized(sizeof(PgPeerCount));
    lp_idmap *lmap = lp_idmap_sized(sizeof(PgLabelEntry));

    PG_TRY();
    {
        PgPeerScope scope={.target=target,.ceiling=ceiling,.radius=(uint32)radius,.budget=(uint32)budget};
        const char *columns[]={"entity","path","tier","mask"}, *column=NULL;
        Relation paths=lp_pg_read_parent(lp_pg_relation("physicality"),&column,columns,lengthof(columns));
        bool reused=lp_pg_peer_counts_read(&scope,counts);
        if (!reused) {
            CooccCollect col={.target=target,.t0=lp_pg_tier0(),.counts=counts,.radius=(uint32)radius,
                              .budget=scope.budget,.memory=cctx};
            if (budget) col.selected=binaryheap_allocate(budget,coocc_later,NULL);
            lp_pg_holders_bounded_direct(&target,1,NULL,0,false,0,ceiling,-1,3,0,0,coocc_holder_hit,&col);
            if (col.selected) {
                while (!binaryheap_empty(col.selected)) {
                    CHECK_FOR_INTERRUPTS();
                    CooccPath *item=(CooccPath *)DatumGetPointer(binaryheap_remove_first(col.selected));
                    coocc_measure(&col,item->path);
                    pfree(DatumGetPointer(item->path));
                    pfree(item);
                }
                binaryheap_free(col.selected);
            }
            scope.paths=col.generation;
            scope.candidates=col.candidates;
            scope.clipped=col.clipped;
            lp_pg_peer_counts_store(&scope,counts);
        }
        table_close(paths,NoLock);
        size_t nc = lp_idmap_count(counts);
        bool truncated=scope.paths<scope.candidates || scope.clipped!=0;
        /* Preserve the four-column ABI. Distinguish the requested scope,
         * clipped paths and output pagination, including empty pages. */
        ereport(NOTICE,
                (errmsg("laplace_entity_cooccurrence: tiers=1..%d radius=%d paths=" UINT64_FORMAT
                        " total=" UINT64_FORMAT " budget=%u radius_clipped=" UINT64_FORMAT
                        " truncated=%s peers=%zu omitted=%zu histogram=%s",
                        ceiling,radius,scope.paths,scope.candidates,scope.budget,scope.clipped,
                        truncated?"true":"false",nc,nc>(size_t)lim?nc-(size_t)lim:0,
                        reused?"reused":"scanned")));
        Datum v[8]={0,0,0,0,Int64GetDatum(scope.paths),Int64GetDatum(scope.candidates),
                    Int64GetDatum(scope.clipped),BoolGetDatum(truncated)};
        if (page && !nc) {
            bool empty[8]={true,true,true,true,false,false,false,false};
            set_put(fcinfo,ts,td,v+handles,empty+handles);
        }
        if (nc > 0) {
            /* Frequency alone cannot bound the final information-weighted
             * score. Send the complete peer set through one salience probe. */
            if (nc > MaxAllocSize / sizeof(CooccEntry) || nc > MaxAllocSize / sizeof(PgSalience))
                ereport(ERROR, (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
                                errmsg("cooccurrence peer set exceeds addressable memory")));
            CooccEntry *arr = (CooccEntry *)palloc0(sizeof(CooccEntry) * nc);
            for (size_t i = 0; i < nc; i++) {
                CHECK_FOR_INTERRUPTS();
                arr[i].peer = *lp_idmap_key(counts, i);
                arr[i].co_paths = ((const PgPeerCount *)lp_idmap_at(counts, i))->paths;
            }
            PgSalience *sals = (PgSalience *)palloc(sizeof(PgSalience) * nc);
            lp_pg_peer_salience(counts, sals);

            for (size_t i = 0; i < nc; i++) {
                CHECK_FOR_INTERRUPTS();
                arr[i].salience = sals[i].salience;
                double ib = sals[i].info_bits > 0.0 ? sals[i].info_bits : 0.0;
                arr[i].score = (double)arr[i].co_paths * sals[i].salience * ib;
            }
            pfree(sals);
            if (nc > 1) lp_sort(arr, nc, sizeof(CooccEntry), cmp_coocc_entry);

            size_t nout = nc < (size_t)lim ? nc : (size_t)lim;
            if (!handles) {
                lp_id *oids = (lp_id *)palloc(sizeof(lp_id) * nout);
                for (size_t i = 0; i < nout; i++) {
                    CHECK_FOR_INTERRUPTS();
                    oids[i] = arr[i].peer;
                }
                lp_pg_realize_labels_map(oids, nout, max_text, false, cctx, lmap);
                pfree(oids);
            }

            for (size_t i = 0; i < nout; i++) {
                CHECK_FOR_INTERRUPTS();
                v[2]=Int64GetDatum(arr[i].co_paths); v[3]=Float8GetDatum(arr[i].salience);
                bool nl[8] = { false };
                if (handles) {
                    v[1]=PointerGetDatum(&arr[i].peer);
                    set_put(fcinfo,ts,td,v+1,nl+1);
                    continue;
                }
                char phx[33]; lp_id_hex(&arr[i].peer, phx);
                const PgLabelEntry *pl = (const PgLabelEntry *)lp_idmap_lookup(lmap, &arr[i].peer);
                bytea *b_pr = bytes_datum(arr[i].peer.b, sizeof(lp_id));
                text *t_lbl = (pl && pl->text && pl->len > 0) ? cstring_to_text_with_len(pl->text, pl->len) : cstring_to_text_with_len(phx, 32);

                v[0]=PointerGetDatum(b_pr); v[1]=PointerGetDatum(t_lbl);
                set_put(fcinfo, ts, td, v, nl);
                pfree(b_pr); pfree(t_lbl);
            }
            pfree(arr);
        }
    }
    PG_FINALLY();
    {
        lp_idmap_free(lmap);
        lp_idmap_free(counts);
        MemoryContextDelete(cctx);
    }
    PG_END_TRY();
    PG_RETURN_NULL();
}

/* ---------------------------------------------------------------- 7. laplace_relation_bands */

PG_FUNCTION_INFO_V1(laplace_relation_bands);
Datum laplace_relation_bands(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_relation_bands", &td);

    int nbands = 0;
    const PgGovernedBandDef *defs = lp_pg_governed_bands(&nbands);

    for (int bi = 0; bi < nbands; bi++) {
        const PgGovernedBandDef *d = &defs[bi];
        int64 rel_types = 0;
        int64 cons_rows = 0;
        bool *pres=palloc0_array(bool,d->npreds);
        PgSalience *sals=palloc0_array(PgSalience,d->npreds);
        lp_pg_present(d->preds,d->npreds,pres);
        lp_pg_salience_df(d->preds,d->npreds,sals);
        for (int k=0;k<d->npreds;k++) {
            if (pres[k] || sals[k].df>0) rel_types++;
            cons_rows+=sals[k].df;
        }
        pfree(sals);
        pfree(pres);

        text *t_name = cstring_to_text(d->name);
        Datum v[5] = {
            Int32GetDatum(d->band),
            PointerGetDatum(t_name),
            Int32GetDatum(d->band),
            Int64GetDatum(rel_types > 0 ? rel_types : (int64)d->npreds),
            Int64GetDatum(cons_rows)
        };
        bool nl[5] = { false };
        set_put(fcinfo, ts, td, v, nl);
        pfree(t_name);
    }
    PG_RETURN_NULL();
}
