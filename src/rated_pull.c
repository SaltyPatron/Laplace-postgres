/* A best-first pull over qualified three-operand claims.
 *
 * The heap contains paths and deferred pages. A page is keyed by the cost
 * through its first unread edge. All subsequent edges have at least that
 * cost, and further steps cannot lower it. Thus removing a path from the
 * heap proves that no deferred work could have produced a cheaper path.
 * Equal bounds are opened first, so page widths never decide ties.
 */
#include "pg_core.h"
#include "geo.h"
#include "catalog/pg_type.h"
#include "lib/pairingheap.h"
#include <math.h>

typedef struct PathStep {
    pairingheap_node link;
    struct PathStep *parent;
    lp_id id, claim, relation;
    double cost, rating, deviation;
    int32 hops;
    /* A page points to its settled parent. end is the inclusive prefix
     * length to request. A real path has end == 0. */
    int64 skip, end, seen;
    bool wide;
} PathStep;

typedef struct {
    pairingheap queue;
    lp_idmap *settled;
    PgEdgeQuery edges;
    int64 fan; /* admitted strands per expanded ID, independent of fetch width */
    MemoryContext permanent;
} Pull;

static int cheaper(const pairingheap_node *a, const pairingheap_node *b, void *unused)
{
    const PathStep *x = pairingheap_const_container(PathStep, link, a);
    const PathStep *y = pairingheap_const_container(PathStep, link, b);
    if (x->cost != y->cost) return x->cost < y->cost ? 1 : -1;
    if (x->hops != y->hops) return x->hops < y->hops ? 1 : -1;
    if (!!x->end != !!y->end) return x->end ? 1 : -1;
    int cmp = memcmp(y->claim.b, x->claim.b, sizeof(lp_id));
    if (!cmp) cmp = memcmp(y->id.b, x->id.b, sizeof(lp_id));
    return cmp;
}

static void defer_edges(Pull *s, PathStep *parent, int64 skip, int64 end, double bound)
{
    PathStep *page = MemoryContextAllocZero(s->permanent, sizeof *page);
    page->parent = parent;
    page->id = parent->id;
    page->hops = parent->hops + 1;
    page->skip = skip;
    page->end = end;
    page->cost = bound;
    pairingheap_add(&s->queue, &page->link);
}

typedef struct { Pull *search; PathStep **pages; } PageRead;
static void read_edge(const PgClaimHit *hit, void *ctx)
{
    PageRead *read = ctx;
    Pull *s = read->search;
    PathStep *page = read->pages[hit->i - 1], *at = page->parent;
    if (++page->seen <= page->skip) return;
    lp_rating rating = {hit->rating, hit->deviation, hit->volatility};
    double cost = at->cost + lp_cost(&rating, s->edges.k, s->edges.per_hop);
    if (!isfinite(cost) || cost < page->cost)
        ereport(ERROR, (errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE), errmsg("invalid ranked edge bound")));
    if (page->seen > page->end) {
        /* R2: qualify before admission. Exactly one lookahead distinguishes
         * a full fan from an omitted strand without admitting it. */
        if (page->end == s->fan) { at->wide = true; return; }
        /* The extra row is a bound, never discarded evidence. Widening
         * geometrically avoids rescanning every previous prefix per edge. */
        int64 next = page->end > PG_INT64_MAX / 2 ? PG_INT64_MAX : page->end * 2;
        defer_edges(s, at, page->end, Min(next,s->fan), cost);
        return;
    }
    ScopedGeo g = geo_of(hit->path);
    lp_claim_parts c;
    if (!lp_claim_decode(g.p, &c) || c.arity != 3)
        ereport(ERROR, (errmsg("invalid pull edge")));
    geo_free(&g);
    lp_id id = lp_id_eq(&c.subj, &at->id) ? c.obj : c.subj;
    const int32 *hops = lp_idmap_lookup(s->settled, &id);
    if (hops && *hops <= page->hops) return;
    PathStep *to = MemoryContextAllocZero(s->permanent, sizeof *to);
    to->id = id;
    to->parent = at;
    to->hops = page->hops;
    to->cost = cost;
    to->claim = hit->entity;
    to->relation = c.rel;
    to->rating = hit->rating;
    to->deviation = hit->deviation;
    pairingheap_add(&s->queue, &to->link);
}

/* Coalesce only pages already at the same bound. A smaller batch merely
 * leaves the remaining pages in the heap, ahead of equal-cost paths. */
static void read_pages(Pull *s, PathStep *first, MemoryContext scratch)
{
    MemoryContext old = MemoryContextSwitchTo(scratch);
    size_t window = frontier_window_ids();
    lp_vec(PathStep *) pages = {0};
    lp_vec(lp_id) ids = {0};
    lp_push(&pages,first);
    lp_push(&ids,first->id);
    while (pages.n < window && !pairingheap_is_empty(&s->queue)) {
        PathStep *p = pairingheap_container(PathStep, link, pairingheap_first(&s->queue));
        if (p->cost != first->cost || p->end != first->end || p->hops != first->hops) break;
        pairingheap_remove_first(&s->queue);
        lp_push(&pages,p);
        lp_push(&ids,p->id);
    }
    PageRead read = {s, pages.v};
    int64 prefix = first->end == PG_INT64_MAX ? first->end : first->end + 1;
    lp_pg_ranked_edges(ids.v, (int)ids.n, prefix, &s->edges, read_edge, &read);
    for (size_t i = 0; i < pages.n; i++) pfree(pages.v[i]);
    lp_vec_free(&ids);
    lp_vec_free(&pages);
    MemoryContextSwitchTo(old);
    MemoryContextReset(scratch);
}

static void emit_path(FunctionCallInfo fcinfo, Tuplestorestate *ts, TupleDesc td, Oid el,
                      const PathStep *r, int64 ordinal, bool goal)
{
    if ((Size)r->hops >= MaxAllocSize / sizeof(lp_id))
        ereport(ERROR, (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED), errmsg("pull path exceeds SQL array capacity")));
    int h = r->hops;
    lp_id *chain = palloc_array(lp_id, h + 1), *claims = palloc_array(lp_id, Max(h, 1));
    const PathStep *p = r;
    for (int i = h; i >= 0; i--, p = p->parent) {
        chain[i] = p->id;
        if (i) claims[i - 1] = p->claim;
    }
    Datum o[14] = {Int64GetDatum(ordinal), id_datum(&r->id), id_datum(&chain[0])};
    bool nl[14] = {false};
    if (h) {
        o[3] = id_datum(&r->parent->id); o[4] = id_datum(&r->claim); o[5] = id_datum(&r->relation);
        o[6] = Float8GetDatum(r->rating); o[7] = Float8GetDatum(r->deviation);
    } else for (int z = 3; z <= 7; z++) nl[z] = true;
    o[8] = Float8GetDatum(r->cost); o[9] = Int32GetDatum(h); o[10] = BoolGetDatum(r->wide);
    o[11] = BoolGetDatum(goal);
    o[12] = PointerGetDatum(id_array_of(el, chain, h + 1));
    o[13] = PointerGetDatum(id_array_of(el, claims, h));
    set_put(fcinfo, ts, td, o, nl);
}

PG_FUNCTION_INFO_V1(laplace_pull);
Datum laplace_pull(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_pull", &td);
    if (PG_ARGISNULL(2) || PG_ARGISNULL(4) || PG_ARGISNULL(7) || PG_ARGISNULL(8))
        ereport(ERROR, (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED), errmsg("pull controls cannot be null")));
    int32 hops = PG_GETARG_INT32(2);
    /* As in laplace_claims_each, explicit NULL admits all qualified edges.
     * A positive fan asks about a smaller graph. Neither mode makes a
     * broad vertex impassable. The first page can never need more than the
     * requested output before duplicate paths and filters are considered.
     * If it proves insufficient, read_edge queues the remaining prefix. */
    int64 fan = PG_ARGISNULL(3) ? PG_INT64_MAX : PG_GETARG_INT64(3);
    int64 nodes = PG_GETARG_INT64(4);
    double k = PG_GETARG_FLOAT8(7), tax = PG_GETARG_FLOAT8(8);
    if (hops < 0 || fan < 0 || nodes < 0 || !isfinite(k) || !isfinite(tax) || tax < 0)
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE), errmsg("invalid pull controls")));
    if (PG_ARGISNULL(0) || nodes == 0) PG_RETURN_NULL();
    int ns = 0, ng = 0;
    lp_id *seeds = ids_of(PG_GETARG_ARRAYTYPE_P(0), &ns);
    lp_id *goals = PG_ARGISNULL(1) ? NULL : ids_of(PG_GETARG_ARRAYTYPE_P(1), &ng);
    int64 page = Min(fan, Min(nodes,(int64)frontier_window_ids()));
    Pull s = {.fan=fan, .queue.ph_compare=cheaper, .permanent=CurrentMemoryContext};
    PgEdgeQuery *q = &s.edges;
    q->idarr = get_fn_expr_argtype(fcinfo->flinfo, 0);
    q->k = k;
    q->per_hop = tax;
    if (!PG_ARGISNULL(5)) q->middle = ids_of(PG_GETARG_ARRAYTYPE_P(5), &q->nmiddle);
    if (!PG_ARGISNULL(6)) q->refuse = ids_of(PG_GETARG_ARRAYTYPE_P(6), &q->nrefuse);
    q->scoped = PG_NARGS() > 9 && !PG_ARGISNULL(9);
    if (q->scoped) q->witnesses = ids_of(PG_GETARG_ARRAYTYPE_P(9), &q->nwitnesses);
    s.settled = lp_idmap_sized(sizeof(int32));
    lp_idmap *goal = lp_idmap_new();
    lp_vec(PathStep *) result = {0};
    MemoryContext scratch = AllocSetContextCreate(CurrentMemoryContext, "pull page", ALLOCSET_DEFAULT_SIZES);
    PG_TRY(); {
        for (int i = 0; i < ng; i++) lp_idmap_put(goal, goals + i, NULL);
        size_t left = lp_idmap_count(goal);
        for (int i = 0; i < ns; i++) {
            PathStep *seed = palloc0(sizeof *seed);
            seed->id = seeds[i];
            pairingheap_add(&s.queue, &seed->link);
        }
        while (!pairingheap_is_empty(&s.queue)) {
            CHECK_FOR_INTERRUPTS();
            PathStep *p = pairingheap_container(PathStep, link, pairingheap_remove_first(&s.queue));
            if (p->end) { read_pages(&s, p, scratch); continue; }
            bool fresh;
            int32 *fewest = lp_idmap_get(s.settled, &p->id, &fresh);
            /* A cheaper arrival can have less remaining depth. It only
             * dominates this path when it used no more hops. Keep immutable
             * parents so a later shorter arrival cannot rewrite a proof. */
            if (!fresh && *fewest <= p->hops) { pfree(p); continue; }
            *fewest = p->hops;
            if (fresh) {
                lp_push(&result, p);
                if (left && lp_idmap_find(goal, &p->id) >= 0 && --left == 0) break;
                if (result.n == (uint64)nodes) {
                    if (left && (!pairingheap_is_empty(&s.queue) || (fan && p->hops < hops)))
                        ereport(ERROR, (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
                                        errmsg("laplace_pull: node budget reached before resolving all goals")));
                    break;
                }
            }
            if (fan && p->hops < hops)
                defer_edges(&s, p, 0, page, p->cost + tax);
        }
        Oid el = get_element_type(q->idarr);
        for (size_t i = 0; i < result.n; i++) {
            CHECK_FOR_INTERRUPTS();
            MemoryContext old = MemoryContextSwitchTo(scratch);
            emit_path(fcinfo, ts, td, el, result.v[i], i + 1, lp_idmap_find(goal, &result.v[i]->id) >= 0);
            MemoryContextSwitchTo(old);
            MemoryContextReset(scratch);
        }
    } PG_FINALLY(); {
        lp_vec_free(&result);
        lp_idmap_free(goal);
        lp_idmap_free(s.settled);
        MemoryContextDelete(scratch);
    } PG_END_TRY();
    PG_RETURN_NULL();
}
