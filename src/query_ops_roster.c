/* A source roster is a page of testimony, not a reconstruction of the
 * source. Only unregistered file/trunk queries require a containment walk. */
#include "frontier_gin_internal.h"
#include "query_ops_internal.h"

typedef struct {
    lp_id claim, lineage;
    int64 games;
    bool has_lineage;
} RosterKey;

typedef struct { QPath3 path; int64 games; lp_id claim; } RosterRow;
typedef lp_vec(RosterRow) RosterPage;

static int roster_order(const void *a, const void *b)
{
    const RosterKey *x = a, *y = b;
    int cmp = memcmp(x->claim.b, y->claim.b, sizeof(lp_id));
    if (cmp) return cmp;
    if (x->has_lineage != y->has_lineage) return x->has_lineage ? -1 : 1;
    return x->has_lineage ? memcmp(x->lineage.b, y->lineage.b, sizeof(lp_id)) : 0;
}

/* Qualify before taking the limit. Keep distinct lineage rows and the
 * exact bigint observation count, even when several rows share a path. */
static void qualify_roster(RosterPage *page, size_t limit, const RosterKey *rows, size_t n)
{
    size_t pos = 0;
    while (pos < n && page->n < limit) {
        CHECK_FOR_INTERRUPTS();
        size_t count = Min(n - pos, limit - page->n);
        lp_idmap *paths = lp_idmap_sized(sizeof(QPath3));
        lp_id *ids = palloc_array(lp_id, count);
        for (size_t i = 0; i < count; i++) ids[i] = rows[pos+i].claim;
        lp_pg_lookup_paths(ids, count, false, lp_pg_q_path3_visit, paths);
        for (size_t i = 0; i < count; i++) {
            const QPath3 *path = lp_idmap_lookup(paths, ids+i);
            if (!path || path->nparts < 2) continue;
            RosterRow row = { *path, rows[pos+i].games, rows[pos+i].claim };
            lp_push(page, row);
        }
        pos += count;
        lp_idmap_free(paths);
        pfree(ids);
    }
}

/* The partial index orders a witness's rows by claim. Complete a claim
 * before qualifying a page so equal keys, in arbitrary heap order, retain
 * the canonical lineage tie break even at a batch boundary. */
static void roster_partition(Relation tab, const lp_id *source,
                             RosterPage *page, size_t limit)
{
    Oid part = RelationGetRelid(tab);
    AttrNumber ac = get_attnum(part, "claim"), aw = get_attnum(part, "witness");
    AttrNumber al = get_attnum(part, "lineage"), ag = get_attnum(part, "games");
    Oid type = get_atttype(part, aw);
    Relation idx = lp_pg_testimony_index(tab, aw, ag);
    if (!idx)
        ereport(ERROR, (errmsg("laplace_source_roster: missing (witness, claim) testimony index")));
    Oid eq = get_opfamily_member(idx->rd_opfamily[0], type, type, BTEqualStrategyNumber);
    ScanKeyData sk;
    ScanKeyEntryInitialize(&sk, 0, 1, BTEqualStrategyNumber, type, idx->rd_indcollation[0],
                           get_opcode(eq), PointerGetDatum(source));
    IndexScanDesc scan = index_beginscan(tab, idx, GetActiveSnapshot(), NULL, 1, 0);
    index_rescan(scan, &sk, 1, NULL, 0);
    TupleTableSlot *slot = table_slot_create(tab, NULL);
    lp_vec(RosterKey) rows = {0};
    size_t capacity = BLCKSZ / sizeof(RosterKey);
    while (index_getnext_slot(scan, ForwardScanDirection, slot)) {
        CHECK_FOR_INTERRUPTS();
        bool missing;
        Datum claim = slot_getattr(slot, ac, &missing);
        if (missing) ereport(ERROR, (errmsg("null claim in source roster")));
        RosterKey row = { .claim = *(const lp_id *)DatumGetPointer(claim) };
        if (rows.n >= Min(capacity, limit - page->n) &&
            !lp_id_eq(&rows.v[rows.n-1].claim, &row.claim)) {
            lp_sort(rows.v, rows.n, sizeof(row), roster_order);
            qualify_roster(page, limit, rows.v, rows.n);
            rows.n = 0;
            if (page->n == limit) break;
        }
        Datum games = slot_getattr(slot, ag, &missing);
        if (missing) ereport(ERROR, (errmsg("null games in source roster")));
        row.games = DatumGetInt64(games);
        Datum lineage = slot_getattr(slot, al, &missing);
        row.has_lineage = !missing;
        if (!missing) row.lineage = *(const lp_id *)DatumGetPointer(lineage);
        lp_push(&rows, row);
        ExecClearTuple(slot);
    }
    index_endscan(scan);
    index_close(idx, NoLock);
    ExecDropSingleTupleTableSlot(slot);
    if (rows.n > 1) lp_sort(rows.v, rows.n, sizeof(*rows.v), roster_order);
    qualify_roster(page, limit, rows.v, rows.n);
    lp_vec_free(&rows);
}

static void registered_source(const lp_id *id, const lp_id *lineage, double trust, void *ctx)
{
    (void)id; (void)lineage; (void)trust;
    *(bool *)ctx = true;
}

static void roster_page(const lp_id *source, size_t limit, RosterPage *page)
{
    bool registered = false;
    lp_pg_lookup_witnesses(source, 1, false, registered_source, &registered);
    if (registered) {
        const Oid *parts;
        int count = lp_pg_canonical_partitions("attestation", &parts, NULL, NULL, NULL);
        for (int i = 0; i < count && page->n < limit; i++) {
            Relation tab = table_open(parts[i], AccessShareLock);
            roster_partition(tab, source, page, limit);
            table_close(tab, NoLock);
        }
        return;
    }

    PgContainedSeriesRows series = {0};
    lp_pg_contained_series(source, 1, &series);
    RosterKey rows[BLCKSZ / sizeof(RosterKey)];
    size_t n = 0;
    for (size_t i = 0; i < series.n && page->n < limit; i++) {
        if (series.v[i].games <= 0) continue;
        rows[n++] = (RosterKey){ .claim=series.v[i].claim, .games=Max(INT64_C(1), (int64)llround(series.v[i].games)) };
        if (n == lengthof(rows)) {
            qualify_roster(page, limit, rows, n);
            n = 0;
        }
    }
    qualify_roster(page, limit, rows, n);
    lp_vec_free(&series);
}

/* The binary reader exposes the witnessed claim and preserves the arity of
 * [subject,object] records. There is no inferred predicate for such a row. */
PG_FUNCTION_INFO_V1(laplace_source_roster_handles);
Datum laplace_source_roster_handles(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_source_roster_handles", &td);
    if (PG_ARGISNULL(0) || PG_ARGISNULL(1)) PG_RETURN_NULL();
    const lp_id *source = (const lp_id *)PG_GETARG_POINTER(0);
    int32 lim = PG_GETARG_INT32(1);
    if (lim < 0) ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                                errmsg("Source roster requires a nonnegative page limit")));
    if (!lim) PG_RETURN_NULL();
    MemoryContext work = AllocSetContextCreate(CurrentMemoryContext, "source roster page", ALLOCSET_DEFAULT_SIZES);
    MemoryContext caller = MemoryContextSwitchTo(work);
    RosterPage page = {0};
    roster_page(source, (size_t)lim, &page);
    MemoryContextSwitchTo(caller);
    for (size_t i=0;i<page.n;i++) {
        const RosterRow *row = page.v+i;
        const QPath3 *path = &row->path;
        Datum values[] = {PointerGetDatum(&row->claim),PointerGetDatum(&path->p0),
                          PointerGetDatum(&path->p1),PointerGetDatum(&path->p2),Int64GetDatum(row->games)};
        bool nulls[] = {false,false,path->nparts<3,false,false};
        set_put(fcinfo,ts,td,values,nulls);
    }
    lp_vec_free(&page);
    MemoryContextDelete(work);
    PG_RETURN_NULL();
}

PG_FUNCTION_INFO_V1(laplace_source_roster);
Datum laplace_source_roster(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_source_roster", &td);
    if (PG_ARGISNULL(0)) PG_RETURN_NULL();

    bytea *sb = PG_GETARG_BYTEA_PP(0);
    if (VARSIZE_ANY_EXHDR(sb) != sizeof(lp_id))
        ereport(ERROR, (errcode(ERRCODE_INVALID_BINARY_REPRESENTATION),
                        errmsg("laplace_source_roster: source_id must be 16 bytes")));
    lp_id src_id;
    memcpy(src_id.b, VARDATA_ANY(sb), sizeof(lp_id));
    int32 lim = (PG_NARGS() > 1 && !PG_ARGISNULL(1)) ? PG_GETARG_INT32(1) : 25;
    if (lim <= 0) PG_RETURN_NULL();

    MemoryContext rctx = AllocSetContextCreate(CurrentMemoryContext, "laplace_source_roster", ALLOCSET_DEFAULT_SIZES);
    MemoryContext caller = MemoryContextSwitchTo(rctx);
    RosterPage page = {0};
    roster_page(&src_id, (size_t)lim, &page);
    lp_idmap *req = lp_idmap_new();
    lp_idmap *lmap = lp_idmap_sized(sizeof(PgLabelEntry));
    lp_id id_member = {{0}};
    lp_text_id(lp_pg_text_context(), "member", 6, &id_member);
    for (size_t i = 0; i < page.n; i++) {
        const QPath3 *qp = &page.v[i].path;
        lp_idmap_put(req, &qp->p0, NULL);
        lp_idmap_put(req, qp->nparts >= 3 ? &qp->p1 : &id_member, NULL);
        lp_idmap_put(req, &qp->p2, NULL);
    }
    if (lp_idmap_count(req))
        lp_pg_realize_labels_map(lp_idmap_keys(req), lp_idmap_count(req), 256, false, rctx, lmap);
    lp_idmap_free(req);
    MemoryContextSwitchTo(caller);
    for (size_t i = 0; i < page.n; i++) {
        const QPath3 *qp = &page.v[i].path;
        lp_id rel = qp->nparts >= 3 ? qp->p1 : id_member;
        const PgLabelEntry *sl = (const PgLabelEntry *)lp_idmap_lookup(lmap, &qp->p0);
        const PgLabelEntry *rl = (const PgLabelEntry *)lp_idmap_lookup(lmap, &rel);
        const PgLabelEntry *ol = (const PgLabelEntry *)lp_idmap_lookup(lmap, &qp->p2);
        char rhx[33]; lp_id_hex(&rel, rhx);

        bytea *b_sb = bytes_datum(qp->p0.b, sizeof(lp_id));
        bytea *b_ob = bytes_datum(qp->p2.b, sizeof(lp_id));
        text *t_sl = (sl && !sl->is_hex && sl->text) ? cstring_to_text_with_len(sl->text, sl->len) : cstring_to_text("");
        text *t_rl = (rl && rl->text && rl->len > 0) ? cstring_to_text_with_len(rl->text, rl->len) : cstring_to_text_with_len(rhx, 32);
        text *t_ol = (ol && !ol->is_hex && ol->text) ? cstring_to_text_with_len(ol->text, ol->len) : cstring_to_text("");
        int64 obs = page.v[i].games;

        Datum v[6] = {
            PointerGetDatum(b_sb),
            PointerGetDatum(t_sl),
            PointerGetDatum(t_rl),
            PointerGetDatum(b_ob),
            PointerGetDatum(t_ol),
            Int64GetDatum(obs)
        };
        bool nl[6] = { false };
        set_put(fcinfo, ts, td, v, nl);
        pfree(b_sb); pfree(b_ob); pfree(t_sl); pfree(t_rl); pfree(t_ol);
    }
    lp_idmap_free(lmap);
    lp_vec_free(&page);
    MemoryContextDelete(rctx);
    PG_RETURN_NULL();
}
