/* Rank binary claims in standing order. Classification is a caller-owned
 * predicate set over canonical handles. Never enumerate a predicate's
 * database-wide posting list to answer a page request. */
#include "read_ops_internal.h"
#include "frontier_gin_internal.h"

typedef struct {
    StandingRow standing;
    lp_claim_parts parts;
    lp_mask256 mask;
    int16 tier;
    bool path, decoded;
} Leader;

typedef struct {
    lp_idmap *predicates, *ranks, *tiers;
    Leader *rows;
    lp_mask256 required;
    int16 tier;
    bool filter_mask;
    size_t width;
} LeaderWindow;

static void read_leader_path(const lp_id *id, Datum path, Datum mask, void *arg)
{
    LeaderWindow *w = arg;
    int64 ordinal = lp_idmap_find(w->ranks,id);
    if (ordinal < 0) elog(ERROR,"Unexpected leaderboard path");
    Leader *row = &w->rows[ordinal];
    row->mask = lp_pg_phys_mask256(mask);
    row->tier = *(const int16 *)lp_idmap_lookup(w->tiers,id);
    row->path = true;
    /* A word, sentence or file with a second vertex is not a claim.
     * Use the same occurrence eligibility as physicality_predicates. */
    if (!(row->mask.w[0] & lp_pg_kind_mask(LP_KIND_CLAIM))) return;
    ScopedGeo g = geo_of(path);
    row->decoded = lp_claim_decode(g.p,&row->parts);
}

static bool leader_eligible(const LeaderWindow *w, const Leader *row)
{
    if (w->tier >= 0 && row->tier != w->tier) return false;
    if (w->predicates && (!row->decoded || !row->parts.has_relation ||
                          lp_idmap_find(w->predicates,&row->parts.rel)<0)) return false;
    if (w->filter_mask) {
        if (!row->path) return false;
        for (size_t i=0; i<lengthof(row->mask.w); i++)
            if ((row->mask.w[i] & w->required.w[i]) != w->required.w[i]) return false;
    }
    return true;
}

static int compare_leaders(const void *a, const void *b)
{
    const Leader *x = a, *y = b;
    if (x->standing.matches != y->standing.matches)
        return x->standing.matches > y->standing.matches ? -1 : 1;
    return lp_pg_ro_cmp_standing_row_desc(&x->standing,&y->standing);
}

static int compare_confidence(const void *a,const void *b)
{
    const Leader *x=a,*y=b;
    return lp_pg_ro_cmp_standing_row_desc(&x->standing,&y->standing);
}

/* A nonexistent or sparse predicate must not walk all of consensus.
 * Collect at most one transfer window from the ordered predicate index.
 * If there is another candidate the prefix proves nothing: discard it
 * and stream all eligible standings in rank order instead. */
static bool collect_if_small(const PgPredicateRun *run,const lp_id *claim,void *context)
{
    (void)run;
    LeaderWindow *w=context;
    if (lp_idmap_count(w->ranks)>=w->width) return false;
    lp_idmap_put(w->ranks,claim,NULL);
    return true;
}

static bool small_projection(LeaderWindow *w,int64 minimum)
{
    if (!w->predicates) return false;
    const char *columns[]={"entity","path","tier","mask"},*key=NULL;
    Relation paths=lp_pg_read_parent(lp_pg_relation("physicality"),&key,columns,lengthof(columns));
    /* A tier filter inside the probe could walk an entire dense posting
     * list just to disprove a tier. Recheck tier on the bounded rows. */
    bool complete=lp_pg_scan_predicates(w->predicates,-1,collect_if_small,w);
    table_close(paths,NoLock);
    size_t n=lp_idmap_count(w->ranks);
    if (!complete || !n) return complete;
    const lp_id *ids=lp_idmap_keys(w->ranks);
    lp_idmap *ratings=lp_idmap_sized(sizeof(PgStandingEntry));
    PG_TRY(); {
        lp_pg_lookup_standings(ids,n,ratings);
        lp_pg_lookup_paths_until(ids,n,true,read_leader_path,w,NULL,w->tiers);
        for (size_t i=0;i<n;i++) {
            const PgStandingEntry *entry=lp_idmap_lookup(ratings,ids+i);
            if (!entry || !entry->present || entry->matches<minimum) continue;
            w->rows[i].standing=(StandingRow){.claim=ids[i],.rating=entry->rating,
                .deviation=entry->deviation,.volatility=entry->volatility,.matches=entry->matches,
                .confidence=lp_pg_ro_standing_confidence(entry->rating,entry->deviation)};
        }
    } PG_FINALLY(); {
        lp_idmap_free(ratings);
    } PG_END_TRY();
    return true;
}

static void emit_leader(FunctionCallInfo fcinfo, Tuplestorestate *ts, TupleDesc td, Leader *row)
{
    StandingRow *st = &row->standing;
    Datum values[] = {PointerGetDatum(&st->claim),PointerGetDatum(&row->parts.rel),
        PointerGetDatum(&row->parts.subj),PointerGetDatum(&row->parts.obj),
        Float8GetDatum(st->rating),Float8GetDatum(st->deviation),Float8GetDatum(st->volatility),
        Int64GetDatum(st->matches),Float8GetDatum(st->confidence),Int16GetDatum(row->tier),
        PointerGetDatum(&row->mask)};
    bool nulls[lengthof(values)] = {false};
    nulls[1] = !row->decoded || !row->parts.has_relation;
    nulls[2] = nulls[3] = !row->decoded;
    nulls[10] = !row->path;
    set_put(fcinfo,ts,td,values,nulls);
}

PG_FUNCTION_INFO_V1(laplace_leader_handles);
Datum laplace_leader_handles(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo,"laplace_leaderboard",&td);
    if (PG_ARGISNULL(3) || PG_ARGISNULL(4) || PG_ARGISNULL(5) || PG_ARGISNULL(6))
        ereport(ERROR,(errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),errmsg("missing leaderboard page arguments")));
    int64 minimum = PG_GETARG_INT64(3);
    int32 lim = PG_GETARG_INT32(4), off = PG_GETARG_INT32(5);
    bool by_matches = PG_GETARG_BOOL(6);
    int16 tier = PG_ARGISNULL(2) ? -1 : PG_GETARG_INT16(2);
    if (minimum < 1 || lim < 0 || off < 0 || (!PG_ARGISNULL(2) && (tier<0 || tier>255)))
        ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),errmsg("invalid leaderboard bounds")));
    if (!lim) PG_RETURN_NULL();
    int np = 0;
    lp_id *predicates = PG_ARGISNULL(0) ? NULL : ids_of(PG_GETARG_ARRAYTYPE_P(0),&np);
    if (!PG_ARGISNULL(0) && !np) PG_RETURN_NULL();
    size_t need = (size_t)off + lim;
    size_t width = Min(frontier_window_ids(), Max(need, (size_t)BLCKSZ/sizeof(Leader)));
    LeaderWindow w = {.tier=tier, .width=width, .filter_mask=!PG_ARGISNULL(1)};
    if (w.filter_mask) w.required = lp_pg_phys_mask256(PG_GETARG_DATUM(1));
    w.rows = palloc0_array(Leader,width);
    w.ranks = lp_idmap_new();
    w.tiers = lp_idmap_sized(sizeof(int16));
    if (np) w.predicates = lp_idmap_new();
    StandingMerge merge = {0};
    lp_vec(Leader) best = {0};
    uint64 scanned = 0;
    PG_TRY(); {
        for (int i=0; i<np; i++) lp_idmap_put(w.predicates,predicates+i,NULL);
        bool done=small_projection(&w,minimum);
        if (done) {
            scanned=lp_idmap_count(w.ranks);
            for (size_t i=0;i<scanned;i++)
                if (w.rows[i].standing.matches>=minimum && leader_eligible(&w,w.rows+i))
                    lp_push(&best,w.rows[i]);
            if (best.n>1) lp_sort(best.v,best.n,sizeof(Leader),
                                  by_matches ? compare_leaders : compare_confidence);
            if (best.n>need) best.n=need;
        } else if (by_matches) lp_pg_ro_matches_merge_open(&merge,minimum);
        else lp_pg_ro_standing_merge_open(&merge,minimum);
        while (!done) {
            CHECK_FOR_INTERRUPTS();
            lp_idmap_clear(w.ranks);
            lp_idmap_clear(w.tiers);
            size_t n = 0;
            size_t take = !by_matches && !np && tier<0 && !w.filter_mask ? Min(width,need-best.n) : width;
            while (n<take) {
                StandingRow sr;
                if (!lp_pg_ro_standing_merge_next(&merge,&sr) ||
                    (by_matches && best.n>=need && sr.matches<best.v[need-1].standing.matches)) {
                    done=true;
                    break;
                }
                if (lp_idmap_put(w.ranks,&sr.claim,NULL)!=n)
                    elog(ERROR,"Duplicate leaderboard standing");
                w.rows[n++] = (Leader){.standing=sr};
            }
            if (!n) break;
            scanned += n;
            lp_pg_lookup_paths_until(lp_idmap_keys(w.ranks),n,true,read_leader_path,&w,NULL,w.tiers);
            for (size_t i=0; i<n; i++) {
                if (!leader_eligible(&w,&w.rows[i])) continue;
                lp_push(&best,w.rows[i]);
                if (!by_matches && best.n==need) { done=true; break; }
            }
            /* The matches index supplies no confidence order. Retain at most
             * one page prefix plus a transfer window and exhaust every
             * partition at the boundary before applying the offset. */
            if (by_matches && best.n>1) {
                lp_sort(best.v,best.n,sizeof(Leader),compare_leaders);
                if (best.n>need) best.n=need;
            }
        }
        for (size_t i=(size_t)off; i<best.n; i++) emit_leader(fcinfo,ts,td,&best.v[i]);
        elog(DEBUG1,"Laplace leaderboard: " UINT64_FORMAT " standings, %zu eligible prefix",scanned,best.n);
    } PG_FINALLY(); {
        lp_pg_ro_standing_merge_close(&merge);
        lp_vec_free(&best);
        lp_idmap_free(w.ranks);
        lp_idmap_free(w.tiers);
        if (w.predicates) lp_idmap_free(w.predicates);
        pfree(w.rows);
    } PG_END_TRY();
    PG_RETURN_NULL();
}
