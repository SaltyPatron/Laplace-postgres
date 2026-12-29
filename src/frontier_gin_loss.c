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
    uint64 excluded_rows, decoded_rows, decoded_vertices;
    MemoryContext work;
    lp_vertex *vertices;
    size_t capacity;
    LossProjection *projection;
    lp_mask bits;
    bool require_marked, claim_endpoints;
    AttrNumber id, path, mask;
    bool *seen;
} LossScan;

static inline bool loss_marked(uint32 said, uint32 outcome)
{
    return said == LP_SAID_RECORD || said == LP_SAID_CLAIM || outcome != 0;
}

/* Only inspect packed M here. Even a refused relation can carry an explicit
 * outcome on any vertex, including a vertex outside the prompt. */
static bool loss_has_marks(lp_path path)
{
    for (size_t i = 0; i < path.n; i++) {
        double m;
        memcpy(&m, path.v + (4 * i + 3) * sizeof m, sizeof m);
        if (loss_marked(lp_m_said(m), lp_m_outcome(m))) return true;
    }
    return false;
}

/* The visitor's tuple context is reset after each row. Retain one aligned
 * decode buffer and one projection in the scan context. tuplesort copies
 * each variable-width datum before returning to the visitor. */
static void loss_reserve(LossScan *s, size_t n)
{
    if (n <= s->capacity) return;
    if (s->vertices) pfree(s->vertices);
    if (s->projection) pfree((char *)s->projection - MAXALIGN(VARHDRSZ));
    s->vertices = MemoryContextAlloc(s->work, mul_size(n, sizeof(lp_vertex)));
    Size bytes = add_size(offsetof(LossProjection, hits),
                          mul_size(sizeof(LossHit), Min(n, lp_idmap_count(s->wanted))));
    char *buffer = MemoryContextAllocZero(s->work, add_size(MAXALIGN(VARHDRSZ), bytes));
    s->projection = (LossProjection *)(buffer + MAXALIGN(VARHDRSZ));
    s->capacity = n;
}

static bool loss_project(TupleTableSlot *slot, void *context)
{
    LossScan *s = context;
    bool missing;
    bool is_claim = false;
    if (s->bits || s->require_marked || s->claim_endpoints) {
        Datum m = slot_getattr(slot, s->mask, &missing);
        if (missing) return true;
        is_claim = (lp_pg_phys_mask_w0(m) & lp_pg_kind_mask(LP_KIND_CLAIM)) != 0;
        if (s->bits && (lp_pg_phys_mask_w0(m) & s->bits) != s->bits) return true;
        /* In the two-scan plan all eligible claims were already read
         * through the endpoint index. Only non-claim assertions remain.
         * A witness-scoped walk visits both in a single pass. */
        if (s->claim_endpoints && is_claim && !s->bits && !s->require_marked) return true;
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
    loss_reserve(s, g.p.n);
    lp_vertex *v = s->vertices;
    size_t nv = lp_path_decode(g.p, v, g.p.n);
    if (nv != g.p.n) ereport(ERROR, (errmsg("Native loss path decode failed")));
    s->decoded_rows++;
    s->decoded_vertices += nv;
    LossProjection *p = s->projection;
    p->n = 0;
    p->id = *(const lp_id *)DatumGetPointer(id);
    p->route = (s->bits || is_claim) ? 0 : 1;
    double sum = 0, weight = 0;
    for (size_t i = 0; i < nv; i++) {
        bool marked = loss_marked(v[i].said, v[i].outcome);
        double score = marked ? lp_outcome_score(v[i].outcome, v[i].spare) : 0;
        if (marked) {
            double run = v[i].run ? (double)v[i].run : 1.0;
            sum += score * run;
            weight += run;
        }
        /* Outcome marks on ANY vertex contribute to the score. A
         * firmware choosing endpoints assigns that score only to the
         * arguments of a claim, never its interior vocabulary. */
        if (is_claim && s->claim_endpoints && i && i+1<nv) continue;
        const int *u = lp_idmap_lookup(s->wanted, &v[i].id);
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

static void loss_reduce(lp_idmap *batch, lp_idmap *roots, const lp_id *scope, int nscope,
                        bool already_scoped, double *win, double *loss)
{
    int n = (int)lp_idmap_count(batch);
    PgAttrRows rows = {0};
    lp_pg_read_attestation_pk(lp_idmap_keys(batch), n, roots, &rows, NULL);
    for (size_t i = 0; i < rows.n; i++) {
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
    if (nscope > 0 && !already_scoped) {
        lp_id *check = palloc_array(lp_id, n);
        bool *allowed = palloc_array(bool, n);
        int m = 0;
        for (int i = 0; i < n; i++) {
            LossRow *r = lp_idmap_at(batch, i);
            if (r->p->scored && !r->trust) check[m++] = r->p->id;
        }
        if (m) lp_pg_filter_witness_entities(check, (size_t)m, scope, nscope, allowed);
        for (int i = 0; i < m; i++)
            ((LossRow *)lp_idmap_lookup(batch, &check[i]))->allowed = allowed[i];
    }
    for (int i = 0; i < n; i++) {
        LossRow *r = lp_idmap_at(batch, i);
        if (nscope > 0 && !already_scoped && !r->trust && !r->allowed) continue;
        for (int j = 0; j < r->p->n; j++) {
            LossHit h = r->p->hits[j];
            double w = r->trust > 0 ? r->trust : 1.0;
            win[h.u] += r->p->scored ? w * h.score : r->win;
            loss[h.u] += r->p->scored ? w * (1.0 - h.score) : r->loss;
        }
    }
}

void lp_pg_salience_loss(Oid phys, const lp_id *ids, int n, const bool *glue,
                         const lp_id *scope, int nscope, const lp_id *exclude, int nexclude,
                         bool claim_endpoints, double *contrast)
{
    const char *selected[] = {"entity", "path", "mask"}, *column = NULL;
    Relation parent = lp_pg_read_parent(phys, &column, selected, lengthof(selected));
    MemoryContext caller = CurrentMemoryContext;
    MemoryContext work = AllocSetContextCreate(caller, "Salience evidence", ALLOCSET_DEFAULT_SIZES);
    MemoryContextSwitchTo(work);
    MemoryContext buf = AllocSetContextCreate(work, "Salience batch", ALLOCSET_DEFAULT_SIZES);
    LossScan s = {
        .work = work, .claim_endpoints = claim_endpoints,
        .sort = tuplesort_begin_datum(BYTEAOID, ByteaLessOperator, InvalidOid, false, work_mem, NULL, TUPLESORT_NONE),
        .excluded = nexclude ? lp_idmap_new() : NULL,
        .wanted = lp_idmap_sized(sizeof(int)), .bits = lp_pg_kind_mask(LP_KIND_CLAIM),
        .id = get_attnum(phys, "entity"), .path = get_attnum(phys, "path"), .mask = get_attnum(phys, "mask"),
        .seen = palloc0_array(bool, n)
    };
    lp_idmap *batch = lp_idmap_sized(sizeof(LossRow));
    lp_idmap *roots = nscope > 0 ? lp_idmap_new() : NULL;
    PG_TRY(); {
        double *win = palloc0_array(double, n), *loss = palloc0_array(double, n);
        for (int i = 0; i < n; i++)
            if (!glue[i]) *(int *)lp_idmap_get(s.wanted, &ids[i], NULL) = i;
        for (int i = 0; i < nscope; i++) lp_idmap_put(roots, &scope[i], NULL);
        for (int i = 0; i < nexclude; i++) lp_idmap_put(s.excluded, exclude + i, NULL);
        /* Posting predictions are ranking inputs. Neither they nor the
         * child's tier establish absence of an outcome on a parent.
         * When scoped to a bounded witness subgraph, scan only the
         * authorized entities via PK instead of scanning global GIN. */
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
            lp_pg_gin_scan_container_rows(parent, column, s.wanted, 3, NULL, false, claim_endpoints ? 3 : 0, NULL,
                                          lp_pg_gin_low_mask(s.bits), false, 0, -1, -1, loss_project, &s);
            s.bits = 0;
            lp_pg_gin_scan_container_rows(parent, column, s.wanted, 3, NULL, false, 0, NULL,
                                          (lp_mask256){0}, true, 0, -1, -1, loss_project, &s);
        }
        elog(DEBUG1, "Laplace salience excluded claim projections=" UINT64_FORMAT
             " decoded=" UINT64_FORMAT " vertices=" UINT64_FORMAT,
             s.excluded_rows, s.decoded_rows, s.decoded_vertices);
        tuplesort_performsort(s.sort);
        MemoryContextSwitchTo(buf);
        lp_id last = {0};
        bool have_last = false, missing;
        Datum value;
        size_t bytes = 0;
        while (tuplesort_getdatum(s.sort, true, false, &value, &missing, NULL)) {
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
                loss_reduce(batch, roots, scope, nscope, already_scoped, win, loss);
                lp_idmap_clear(batch);
                MemoryContextReset(buf);
                bytes = 0;
            }
        }
        if (lp_idmap_count(batch)) loss_reduce(batch, roots, scope, nscope, already_scoped, win, loss);
        for (int i = 0; i < n; i++) contrast[i] = (loss[i] - win[i]) / (loss[i] + win[i] + 1.0);
    } PG_FINALLY(); {
        MemoryContextSwitchTo(caller);
        tuplesort_end(s.sort);
        lp_idmap_free(roots);
        lp_idmap_free(batch);
        lp_idmap_free(s.excluded);
        lp_idmap_free(s.wanted);
        MemoryContextDelete(work);
        table_close(parent, NoLock);
    } PG_END_TRY();
}
