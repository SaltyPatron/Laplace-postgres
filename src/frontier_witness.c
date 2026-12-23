#include "frontier_gin_internal.h"
#include "geo.h"
#include "laplace/highway.h"
#include <limits.h>

/* A witness proves a candidate directly, through an attested ancestor,
 * or through containment under the witness itself. Visit each unresolved
 * ID once. A downward walk from the witness alone cannot rule out an
 * independently attested ancestor elsewhere in the DAG. */
typedef struct { size_t child, next; } WitnessLink;
typedef struct { size_t first; bool allowed; } ProofNode;
typedef struct {
    lp_idmap *scope, *nodes, *front;
    lp_vec(WitnessLink) links;
    lp_vec(lp_vertex) vertices;
    lp_vec(size_t) queue;
    PgAttrRows att;
} WitnessProof;

static size_t proof_node(WitnessProof *wf, const lp_id *id)
{
    bool fresh;
    size_t at = lp_idmap_put(wf->nodes, id, &fresh);
    if (fresh) {
        ProofNode *n = lp_idmap_at(wf->nodes, at);
        *n = (ProofNode){ .first = SIZE_MAX, .allowed = lp_idmap_find(wf->scope, id) >= 0 };
    }
    return at;
}

static void witness_filter_visit(const lp_id *parent, Datum path, Datum mask, void *context)
{
    WitnessProof *wf = context;
    (void)mask;
    Geo g = geo_of(path);
    if (!g.p.n) return;
    lp_vec_reserve(&wf->vertices, g.p.n);
    if (lp_path_decode(g.p, wf->vertices.v, g.p.n) != g.p.n)
        ereport(ERROR, (errmsg("Witness path decode failed")));
    size_t p = SIZE_MAX;
    for (size_t k = 0; k < g.p.n; k++) {
        const lp_vertex *v = &wf->vertices.v[k];
        if (v->said == LP_SAID_METADATA || v->said == LP_SAID_DEPENDENCE) continue;
        const size_t *child = lp_idmap_lookup(wf->front, &v->id);
        if (!child) continue;
        if (p == SIZE_MAX) p = proof_node(wf, parent);
        ProofNode *node = lp_idmap_at(wf->nodes, p);
        WitnessLink link = { .child = *child, .next = node->first };
        node->first = wf->links.n;
        lp_push(&wf->links, link);
    }
}

static void proof_unresolved(WitnessProof *wf, size_t begin, size_t end)
{
    lp_idmap_clear(wf->front);
    for (size_t i = begin; i < end; i++) {
        ProofNode *node = lp_idmap_at(wf->nodes, i);
        if (!node->allowed)
            *(size_t *)lp_idmap_get(wf->front, lp_idmap_key(wf->nodes, i), NULL) = i;
    }
}

static void witness_prove_frontier(WitnessProof *wf, size_t begin, size_t end)
{
    proof_unresolved(wf, begin, end);
    size_t n = lp_idmap_count(wf->front);
    if (!n) return;
    bool proved = false;
    for (size_t base = 0; base < n; ) {
        int count = (int)Min(n - base, (size_t)INT_MAX);
        wf->att.n = 0;
        lp_pg_read_attestation_pk(lp_idmap_keys(wf->front) + base, count, wf->scope, &wf->att, NULL);
        for (size_t i = 0; i < wf->att.n; i++) {
            ProofNode *node = lp_idmap_lookup(wf->nodes, &wf->att.v[i].claim);
            if (!node) ereport(ERROR, (errmsg("Unexpected claim in witness frontier")));
            node->allowed = true;
            proved = true;
        }
        base += count;
    }
    if (proved) proof_unresolved(wf, begin, end);
}

static void prove_witness_scope(const lp_id *entities, size_t count, const lp_id *witnesses,
                                int nwitnesses, bool direct_checked, bool *allowed)
{
    if (!entities || !allowed || !count) return;
    memset(allowed, 0, count * sizeof *allowed);
    if (!witnesses || nwitnesses <= 0) return;
    if (lp_pg_scope_filter_downward(entities, count, witnesses, nwitnesses, allowed)) return;
    MemoryContext caller = CurrentMemoryContext;
    MemoryContext work = AllocSetContextCreate(caller, "Witness reachability", ALLOCSET_DEFAULT_SIZES);
    MemoryContextSwitchTo(work);
    WitnessProof *wf = palloc0(sizeof(*wf));
    wf->scope = lp_idmap_new();
    wf->nodes = lp_idmap_sized(sizeof(ProofNode));
    wf->front = lp_idmap_sized(sizeof(size_t));
    PG_TRY(); {
        for (int i = 0; i < nwitnesses; i++) lp_idmap_put(wf->scope, witnesses+i, NULL);
        for (size_t i = 0; i < count; i++) proof_node(wf, entities+i);
        size_t begin = 0;
        while (begin < lp_idmap_count(wf->nodes)) {
            CHECK_FOR_INTERRUPTS();
            size_t end = lp_idmap_count(wf->nodes);
            if (!begin && direct_checked) proof_unresolved(wf, begin, end);
            else witness_prove_frontier(wf, begin, end);
            if (!lp_idmap_count(wf->front)) break;
            lp_pg_lookup_containers(lp_idmap_keys(wf->front), lp_idmap_count(wf->front),
                                    false, false, witness_filter_visit, wf);
            begin = end;
        }
        /* Shared parents can be found at different depths. Propagate each
         * proof once, after collecting all incident child links. */
        for (size_t i = 0; i < lp_idmap_count(wf->nodes); i++)
            if (((ProofNode *)lp_idmap_at(wf->nodes, i))->allowed) lp_push(&wf->queue, i);
        for (size_t i = 0; i < wf->queue.n; i++) {
            CHECK_FOR_INTERRUPTS();
            ProofNode *p = lp_idmap_at(wf->nodes, wf->queue.v[i]);
            for (size_t j = p->first; j != SIZE_MAX; j = wf->links.v[j].next) {
                size_t c = wf->links.v[j].child;
                ProofNode *child = lp_idmap_at(wf->nodes, c);
                if (child->allowed) continue;
                child->allowed = true;
                lp_push(&wf->queue, c);
            }
        }
        for (size_t i = 0; i < count; i++)
            allowed[i] = ((ProofNode *)lp_idmap_lookup(wf->nodes, entities+i))->allowed;
    } PG_FINALLY(); {
        lp_idmap_free(wf->scope);
        lp_idmap_free(wf->nodes);
        lp_idmap_free(wf->front);
        lp_vec_free(&wf->att);
        lp_vec_free(&wf->links);
        lp_vec_free(&wf->queue);
        lp_vec_free(&wf->vertices);
        MemoryContextSwitchTo(caller);
        MemoryContextDelete(work);
    } PG_END_TRY();
}

void lp_pg_filter_witness_entities(const lp_id *entities, size_t count,
                                   const lp_id *witnesses, int nwitnesses, bool *allowed)
{
    prove_witness_scope(entities, count, witnesses, nwitnesses, false, allowed);
}

/* Caller already read the complete scoped claim set for the seed IDs. */
void lp_pg_filter_witness_ancestors(const lp_id *entities, size_t count,
                                    const lp_id *witnesses, int nwitnesses, bool *allowed)
{
    prove_witness_scope(entities, count, witnesses, nwitnesses, true, allowed);
}
