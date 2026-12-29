/* A containing path is only a nomination. Keep one qualifying outgoing
 * claim as evidence for each subject, then page the subjects in path order. */
#include "facet_internal.h"

typedef struct {
    int16 tier;
    ParsedClaimRow proof;
} Subject;

typedef struct {
    MemoryContext owner, scratch;
    const lp_id *relations, *excluded;
    int nrelations, nexcluded;
    lp_id *ids;
    int16 *tiers;
    size_t count, capacity, need;
    lp_vec(Subject) page;
    ParsedClaimVec proofs;
} SubjectQuery;

static int subject_order(const void *left, const void *right)
{
    const Subject *a = left, *b = right;
    if (a->tier != b->tier) return a->tier < b->tier ? -1 : 1;
    return memcmp(a->proof.subj.b, b->proof.subj.b, sizeof(lp_id));
}

static void qualify_subjects(SubjectQuery *q)
{
    if (!q->count) return;
    CHECK_FOR_INTERRUPTS();
    MemoryContext saved = MemoryContextSwitchTo(q->scratch);
    lp_pg_facet_select(q->ids, (int)q->count, 1, 1, true, q->relations, q->nrelations,
                       q->excluded, q->nexcluded, NULL, &q->proofs);
    MemoryContextSwitchTo(q->owner);
    for (size_t i = 0; i < q->proofs.n; ++i) {
        const ParsedClaimRow *r = q->proofs.v+i;
        if (r->ord < 1 || (uint64)r->ord > q->count || !lp_id_eq(q->ids+r->ord-1, &r->subj))
            elog(ERROR, "Outgoing claim does not match the nominated subject");
        Subject next = {.tier=q->tiers[r->ord-1], .proof=*r};
        lp_push(&q->page, next);
    }
    /* Every holder ID occurs once in the joint posting stream. A subject
     * displaced by need earlier eligible IDs can never enter this page. */
    if (q->page.n > 1) lp_sort(q->page.v, q->page.n, sizeof(Subject), subject_order);
    q->page.n = Min(q->page.n, q->need);
    lp_vec_free(&q->proofs);
    q->count = 0;
    MemoryContextSwitchTo(saved);
    MemoryContextReset(q->scratch);
}

static void nominate_subject(const PgHolderHit *hit, void *arg)
{
    SubjectQuery *q = arg;
    if (hit->hub || !hit->path) elog(ERROR, "Incomplete joint holder stream");
    q->ids[q->count] = hit->entity;
    q->tiers[q->count++] = hit->tier;
    if (q->count == q->capacity) qualify_subjects(q);
}

PG_FUNCTION_INFO_V1(laplace_claim_subjects);
Datum laplace_claim_subjects(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_claim_subjects", &td);
    if (PG_ARGISNULL(0) || PG_ARGISNULL(1) || PG_ARGISNULL(3) || PG_ARGISNULL(4))
        ereport(ERROR,(errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),errmsg("Missing subject query arguments")));
    int32 lim = PG_GETARG_INT32(3), off = PG_GETARG_INT32(4);
    if (lim < 0 || off < 0)
        ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),errmsg("Invalid subject page bounds")));
    SubjectQuery q = {.owner=CurrentMemoryContext, .need=(size_t)off + lim};
    int n;
    lp_id *members = ids_of(PG_GETARG_ARRAYTYPE_P(0), &n);
    q.relations = ids_of(PG_GETARG_ARRAYTYPE_P(1), &q.nrelations);
    if (!PG_ARGISNULL(2)) q.excluded = ids_of(PG_GETARG_ARRAYTYPE_P(2), &q.nexcluded);
    if (!n || !q.nrelations || !lim) PG_RETURN_NULL();

    q.capacity = Min(frontier_window_ids(), Max(q.need, (size_t)BLCKSZ/sizeof(Subject)));
    q.ids = palloc_array(lp_id, q.capacity);
    q.tiers = palloc_array(int16, q.capacity);
    q.scratch = AllocSetContextCreate(q.owner, "Claim subject eligibility", ALLOCSET_DEFAULT_SIZES);
    PG_TRY();
    {
        lp_pg_holders_direct(members, 1, members+1, n-1, false, -1, -1, 3, 0, 0, nominate_subject, &q);
        qualify_subjects(&q);
        for (size_t i = off; i < q.page.n; ++i) {
            Subject *s = q.page.v+i;
            ParsedClaimRow *r = &s->proof;
            Datum values[] = {PointerGetDatum(&r->subj), Int16GetDatum(s->tier),
                PointerGetDatum(&r->claim), PointerGetDatum(&r->rel), PointerGetDatum(&r->obj),
                Float8GetDatum(r->confidence), Int64GetDatum(r->matches)};
            bool nulls[lengthof(values)] = {false};
            set_put(fcinfo, ts, td, values, nulls);
        }
    }
    PG_FINALLY();
    {
        lp_vec_free(&q.proofs);
        lp_vec_free(&q.page);
        MemoryContextDelete(q.scratch);
    }
    PG_END_TRY();
    PG_RETURN_NULL();
}
