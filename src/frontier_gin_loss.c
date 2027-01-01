/* Evidence for salience. GIN finds the union of claims and asserted paths.
 * Sort only matching prompt positions and outcomes, so work_mem can spill
 * without retaining whole detoasted trajectories or truncating a posting. */
#include "frontier_gin_internal.h"
#include "catalog/pg_operator_d.h"
#include "utils/tuplesort.h"

typedef struct { int u; double score; } LossHit;
typedef struct {
    lp_id id;                  /* leading bytes group the two routes by identity */
    uint8 route;
    bool scored;
    int n;
    LossHit hits[FLEXIBLE_ARRAY_MEMBER];
} LossProjection;

typedef struct {
    Tuplesortstate *sort;
    lp_idmap *wanted, *excluded;
    uint64 excluded_rows, duplicate_rows, decoded_rows, decoded_vertices;
    MemoryContext work;
    size_t capacity;
    LossProjection *projection;
    lp_mask bits;
    bool require_marked, claim_endpoints;
    AttrNumber id, path, mask;
    bool *seen;
    const PgLossSpan *spans;
    int *next, nspans;
    uint64 *checked;
    lp_idmap *partners;
} LossScan;

static inline bool loss_marked(uint32 said, uint32 outcome)
{
    return said == LP_SAID_RECORD || said == LP_SAID_CLAIM || outcome != 0;
}

static inline double loss_metadata(lp_path path, size_t i)
{
    double m;
    memcpy(&m, path.v + (4 * i + 3) * sizeof m, sizeof m);
    return m;
}

/* Only inspect packed M here. Even a refused relation can carry an explicit
 * outcome on any vertex, including a vertex outside the prompt. */
static bool loss_has_marks(lp_path path)
{
    for (size_t i = 0; i < path.n; i++) {
        CHECK_FOR_INTERRUPTS();
        double m = loss_metadata(path, i);
        if (loss_marked(lp_m_said(m), lp_m_outcome(m))) return true;
    }
    return false;
}

/* Retain one aligned projection across tuple resets. Only matching
 * identities need a slot, even if the path has millions of vertices. */
static void loss_reserve(LossScan *s, size_t n)
{
    n = s->spans ? (size_t)s->nspans : Min(n, lp_idmap_count(s->wanted));
    if (n <= s->capacity) return;
    if (s->projection) pfree((char *)s->projection - MAXALIGN(VARHDRSZ));
    Size bytes = add_size(offsetof(LossProjection, hits),
                          mul_size(sizeof(LossHit), n));
    char *buffer = MemoryContextAllocZero(s->work, add_size(MAXALIGN(VARHDRSZ), bytes));
    s->projection = (LossProjection *)(buffer + MAXALIGN(VARHDRSZ));
    s->capacity = n;
}

/* An inline interval has no node of its own on this trajectory. The
 * intersection only nominates a path. Verify the original vertices in
 * order, including every separator and repeated position. For endpoint
 * testimony the entire interval must begin or end at a claim boundary. */
static void project_intervals(LossScan *s, LossProjection *p, lp_path path,
                              int head, bool endpoints)
{
    for (int at=head;at;at=s->next[at-1]) {
        CHECK_FOR_INTERRUPTS();
        int u=at-1;
        if (s->checked[u]==s->decoded_rows) continue;
        s->checked[u]=s->decoded_rows;
        const PgLossSpan *span=s->spans+u;
        bool end=false, start=false;
        size_t followed=lp_path_follows_ex(path,span->vertices,span->length,NULL,NULL,NULL,0,&end);
        if (!followed && !end) continue;
        if (endpoints && !end) {
            lp_path_precedes_ex(path,span->vertices,span->length,NULL,NULL,NULL,0,&start);
            if (!start) continue;
        }
        /* A mark on a single letter is not a mark on the entire span.
         * Use the path's aggregate outcome or the attested standing. */
        p->hits[p->n++]=(LossHit){u,NAN};
    }
}

static bool loss_project(TupleTableSlot *slot, void *context)
{
    LossScan *s = context;
    bool missing;
    Datum mask = slot_getattr(slot, s->mask, &missing);
    if (missing) return true;
    lp_mask bits = lp_pg_phys_mask_w0(mask);
    bool is_claim = (bits & lp_pg_kind_mask(LP_KIND_CLAIM)) != 0;
    if ((bits & s->bits) != s->bits) return true;
    /* The first pass covers every eligible claim, whether the policy
     * selects all positions or endpoints. The second pass admits only
     * non-claim assertions. A scoped PK walk combines both in one pass. */
    if (is_claim && !s->bits && !s->require_marked) {
        s->duplicate_rows++;
        return true;
    }
    Datum id = slot_getattr(slot, s->id, &missing);
    if (missing) ereport(ERROR, (errmsg("Native loss holder is null")));
    Datum path = slot_getattr(slot, s->path, &missing);
    if (missing) ereport(ERROR, (errmsg("Native loss path is null")));
    ScopedGeo g = geo_of(path);
    if (!g.p.n) return true;
    if (is_claim && s->excluded) {
        lp_claim_parts parts;
        if (lp_claim_decode(g.p, &parts) && parts.has_relation &&
            lp_idmap_find(s->excluded, &parts.rel) >= 0 && !loss_has_marks(g.p)) {
            s->excluded_rows++;
            return true;
        }
    }
    if (s->require_marked && !is_claim && !loss_has_marks(g.p)) return true;
    bool endpoints = is_claim && s->claim_endpoints;
    size_t nv = g.p.n;
    loss_reserve(s, endpoints ? Min(nv, (size_t)2) : nv);
    s->decoded_rows++;
    s->decoded_vertices += nv;
    LossProjection *p = s->projection;
    p->n = 0;
    p->id = *(const lp_id *)DatumGetPointer(id);
    p->route = (s->bits || is_claim) ? 0 : 1;
    double sum = 0, weight = 0;
    for (size_t i = 0; i < nv; i++) {
        CHECK_FOR_INTERRUPTS();
        double m = loss_metadata(g.p, i);
        uint32 outcome = lp_m_outcome(m);
        bool marked = loss_marked(lp_m_said(m), outcome);
        double score = 0;
        if (marked) {
            uint32 spare = 0;
            if (outcome == LP_OUTCOME_SCORE) {
                double xyz[3];
                memcpy(xyz, g.p.v + 4 * i * sizeof(double), sizeof(xyz));
                spare = lp_xyz_spare(xyz);
            }
            score = lp_outcome_score(outcome, spare);
            double run = (double)lp_m_run(m);
            sum += score * run;
            weight += run;
        }
        /* Outcome marks on ANY vertex contribute to the score. A
         * firmware choosing endpoints assigns that score only to the
         * arguments of a claim, never its interior vocabulary. */
        if (!s->spans && endpoints && i && i+1<nv) continue;
        lp_id child = lp_path_id(g.p, i);
        const int *u = lp_idmap_lookup(s->wanted, &child);
        if (s->spans) {
            if (u) project_intervals(s,p,g.p,*u,endpoints);
            continue;
        }
        if (!u || s->seen[*u]) continue;
        s->seen[*u] = true;
        LossHit *hit = &p->hits[p->n++];
        hit->u = *u;
        hit->score = marked ? score : NAN;
    }
    if (!p->n) return true;
    p->scored = weight > 0;
    for (int i = 0; i < p->n; i++) {
        LossHit *hit = &p->hits[i];
        s->seen[hit->u] = false;
        if (isnan(hit->score)) hit->score = p->scored ? sum / weight : 0;
        hit->score = Min(1.0, Max(0.0, hit->score));
    }
    size_t bytes = offsetof(LossProjection, hits) + p->n * sizeof(LossHit);
    bytea *record = (bytea *)((char *)p - VARHDRSZ);
    SET_VARSIZE(record, add_size(VARHDRSZ, bytes));
    tuplesort_putdatum(s->sort, PointerGetDatum(record), false);
    return true;              /* the GIN visitor resets its per-tuple context */
}

static void loss_from_scope(TupleTableSlot *slot, const PresenceKey *key, void *context)
{
    (void)key;
    loss_project(slot, context);
}

typedef struct {
    LossProjection *p;
    double trust, win, loss;
    bool allowed;
} LossRow;

static void loss_reduce(lp_idmap *batch, lp_idmap *roots, PgWitnessBatch *proofs, bool more,
                        bool already_scoped, double *win, double *loss)
{
    int n = (int)lp_idmap_count(batch);
    PgAttrRows rows = {0};
    lp_pg_read_attestation_pk(lp_idmap_keys(batch), n, roots, &rows, NULL);
    for (size_t i = 0; i < rows.n; i++) {
        CHECK_FOR_INTERRUPTS();
        PgAttrRow *a = &rows.v[i];
        LossRow *r = lp_idmap_lookup(batch, &a->claim);
        if (!r) ereport(ERROR, (errmsg("Unexpected claim in salience frontier")));
        double mean = a->games > 0 ? a->score / a->games : 0.5;
        mean = Min(1.0, Max(0.0, mean));
        double w = a->trust > 0 ? a->trust : 1.0;
        r->trust += w;
        r->win += w * mean;
        r->loss += w * (1.0 - mean);
    }
    lp_vec_free(&rows);
    if (proofs && !already_scoped) {
        lp_id *check = palloc_array(lp_id, n);
        bool *allowed = palloc_array(bool, n);
        int m = 0;
        for (int i = 0; i < n; i++) {
            CHECK_FOR_INTERRUPTS();
            LossRow *r = lp_idmap_at(batch, i);
            if (r->p->scored && !r->trust) check[m++] = r->p->id;
        }
        if (m) lp_pg_filter_witness_batch(proofs,check,(size_t)m,allowed,more);
        for (int i = 0; i < m; i++)
            ((LossRow *)lp_idmap_lookup(batch, &check[i]))->allowed = allowed[i];
    }
    for (int i = 0; i < n; i++) {
        CHECK_FOR_INTERRUPTS();
        LossRow *r = lp_idmap_at(batch, i);
        if (proofs && !already_scoped && !r->trust && !r->allowed) continue;
        for (int j = 0; j < r->p->n; j++) {
            CHECK_FOR_INTERRUPTS();
            LossHit h = r->p->hits[j];
            double w = r->trust > 0 ? r->trust : 1.0;
            win[h.u] += r->p->scored ? w * h.score : r->win;
            loss[h.u] += r->p->scored ? w * (1.0 - h.score) : r->loss;
        }
    }
}

static void measure_loss(Oid phys, const lp_id *ids, int n, const int64 *df, const PgLossSpan *spans,
                         const lp_id *scope, int nscope, const lp_id *exclude, int nexclude,
                         bool claim_endpoints, PgLoss *contrast)
{
    const char *selected[] = {"entity", "path", "mask"}, *column = NULL;
    Relation parent = lp_pg_read_parent(phys, &column, selected, lengthof(selected));
    MemoryContext caller = CurrentMemoryContext;
    MemoryContext work = AllocSetContextCreate(caller, "Salience evidence", ALLOCSET_DEFAULT_SIZES);
    MemoryContextSwitchTo(work);
    MemoryContext buf = AllocSetContextCreate(work, "Salience batch", ALLOCSET_DEFAULT_SIZES);
    PgWitnessBatch *proofs=lp_pg_witness_batch(work,scope,nscope);
    LossScan s = {
        .work = work, .claim_endpoints = claim_endpoints,
        .sort = tuplesort_begin_datum(BYTEAOID, ByteaLessOperator, InvalidOid, false, work_mem, NULL, TUPLESORT_NONE),
        .excluded = nexclude ? lp_idmap_new() : NULL,
        .wanted = lp_idmap_sized(sizeof(int)), .bits = lp_pg_kind_mask(LP_KIND_CLAIM),
        .id = get_attnum(phys, "entity"), .path = get_attnum(phys, "path"), .mask = get_attnum(phys, "mask"),
        .seen = palloc0_array(bool, n), .spans=spans, .nspans=n,
        .next=spans ? palloc_array(int,n) : NULL, .checked=spans ? palloc0_array(uint64,n) : NULL,
        .partners=spans ? lp_idmap_new() : NULL
    };
    lp_idmap *batch = lp_idmap_sized(sizeof(LossRow));
    lp_idmap *roots = nscope > 0 ? lp_idmap_new() : NULL;
    PG_TRY(); {
        double *win = palloc0_array(double, n), *loss = palloc0_array(double, n);
        for (int i = 0; i < n; i++) {
            CHECK_FOR_INTERRUPTS();
            if (spans) {
                const PgLossSpan *a=spans+i;
                bool fresh;
                int *head=lp_idmap_get(s.wanted,a->vertices+a->pivot,&fresh);
                s.next[i]=fresh ? 0 : *head;
                *head=i+1;
                lp_idmap_put(s.partners,a->vertices+(a->pivot ? 0 : a->length-1),NULL);
            } else if (df[i] > 0) *(int *)lp_idmap_get(s.wanted, &ids[i], NULL) = i;
        }
        for (int i = 0; i < nscope; i++) lp_idmap_put(roots, &scope[i], NULL);
        for (int i = 0; i < nexclude; i++) lp_idmap_put(s.excluded, exclude + i, NULL);
        /* Holder fan bounds apply to observations only. Every visible
         * claim or assertion can change the signed contrast, including
         * the last posting. Keep both nomination sets exhaustive. */
        bool already_scoped = false;
        PresenceKey *authorized = NULL;
        size_t nauthorized = 0;
        if (nscope > 0 && lp_pg_scope_subgraph(scope, nscope, 4096, &authorized, &nauthorized)) {
            s.bits = 0;
            s.require_marked = true;
            if (nauthorized > 0)
                lp_pg_indexed_keys_tiers(parent, column, authorized, nauthorized, -1, -1, loss_from_scope, &s);
            pfree(authorized);
            already_scoped = true;
        } else {
            lp_pg_gin_scan_container_rows(parent, column, s.wanted, 3, s.partners, spans!=NULL,
                                          !spans && claim_endpoints ? 3 : 0, NULL,
                                          lp_pg_gin_low_mask(s.bits), false, 0, -1, -1, loss_project, &s);
            s.bits = 0;
            lp_pg_gin_scan_container_rows(parent, column, s.wanted, 3, s.partners, spans!=NULL, 0, NULL,
                                          (lp_mask256){0}, true, 0, -1, -1, loss_project, &s);
        }
        elog(DEBUG1, "Laplace salience excluded claim projections=" UINT64_FORMAT
             " duplicate claims=" UINT64_FORMAT " decoded=" UINT64_FORMAT " vertices=" UINT64_FORMAT,
             s.excluded_rows, s.duplicate_rows, s.decoded_rows, s.decoded_vertices);
        tuplesort_performsort(s.sort);
        MemoryContextSwitchTo(buf);
        lp_id last = {0};
        bool have_last = false, missing;
        Datum value;
        size_t bytes = 0;
        while (tuplesort_getdatum(s.sort, true, false, &value, &missing, NULL)) {
            CHECK_FOR_INTERRUPTS();
            if (missing) ereport(ERROR, (errmsg("Missing salience projection")));
            bytea *record = DatumGetByteaPP(value);
            const char *data = VARDATA_ANY(record);
            if (have_last && !memcmp(last.b, data, sizeof(last))) continue;
            Size len = VARSIZE_ANY_EXHDR(record);
            LossProjection *p = palloc(len);
            memcpy(p, data, len);
            last = p->id;
            have_last = true;
            LossRow *r = lp_idmap_get(batch, &last, NULL);
            *r = (LossRow){.p = p};
            bytes += len + sizeof(LossRow) + sizeof(lp_id);
            if (bytes >= (size_t)work_mem * 1024 || lp_idmap_count(batch) == INT_MAX) {
                loss_reduce(batch, roots, proofs, true, already_scoped, win, loss);
                lp_idmap_clear(batch);
                MemoryContextReset(buf);
                bytes = 0;
            }
        }
        if (lp_idmap_count(batch)) loss_reduce(batch, roots, proofs, false, already_scoped, win, loss);
        for (int i = 0; i < n; i++) {
            double weight = loss[i] + win[i];
            contrast[i] = (PgLoss){(loss[i] - win[i]) / (weight + 1.0), weight > 0.0};
        }
    } PG_FINALLY(); {
        MemoryContextSwitchTo(caller);
        tuplesort_end(s.sort);
        lp_idmap_free(roots);
        lp_idmap_free(batch);
        lp_idmap_free(s.excluded);
        lp_idmap_free(s.wanted);
        lp_idmap_free(s.partners);
        MemoryContextDelete(work);
        table_close(parent, NoLock);
    } PG_END_TRY();
}

void lp_pg_loss_uncached(Oid phys,const lp_id *ids,int n,const int64 *df,
                         const lp_id *scope,int ns,const lp_id *exclude,int ne,
                         bool endpoints,PgLoss *contrast)
{
    measure_loss(phys,ids,n,df,NULL,scope,ns,exclude,ne,endpoints,contrast);
}

void lp_pg_loss_spans(Oid phys,const PgLossSpan *spans,int n,
                      const lp_id *scope,int ns,const lp_id *exclude,int ne,
                      bool endpoints,PgLoss *contrast)
{
    measure_loss(phys,NULL,n,NULL,spans,scope,ns,exclude,ne,endpoints,contrast);
}
