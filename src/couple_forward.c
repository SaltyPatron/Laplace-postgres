#include "couple_internal.h"

/* ---------------------------------------------------------------- fills
 * laplace_fills(keys): every path above the lowest key that holds any of them, with the times each key is held by
 * that path (including runs). */
typedef struct {
    FunctionCallInfo fcinfo;
    Tuplestorestate *ts;
    TupleDesc td;
    lp_id *unique_ids;
    lp_idmap *wanted;
    uint64_t *times;
    size_t *matched;
} FillsVisit;
static void fills_hit(const PgHolderHit *hit, void *context){
    FillsVisit *v = context;
    if (hit->hub || !hit->path) return;
    Geo g = geo_of(hit->path);
    size_t n=0;
    for (size_t k=0;k<g.p.n;k++) {
        lp_id id=lp_path_id(g.p,k);
        int64 at=lp_idmap_find(v->wanted,&id);
        if (at<0) continue;
        if (!v->times[at]) v->matched[n++]=(size_t)at;
        v->times[at]+=lp_path_run(g.p,k);
    }
    geo_free(&g);
    for (size_t k=0;k<n;k++) {
        size_t i=v->matched[k];
        Datum o[4] = { id_datum(&hit->entity), id_datum(&v->unique_ids[i]),
                       Int64GetDatum((int64)v->times[i]), Int16GetDatum(hit->tier) };
        bool nl[4] = { false, false, false, false };
        set_put(v->fcinfo, v->ts, v->td, o, nl);
        pfree(DatumGetPointer(o[0])); pfree(DatumGetPointer(o[1]));
        v->times[i]=0;
    }
}
PG_FUNCTION_INFO_V1(laplace_fills);
Datum laplace_fills(PG_FUNCTION_ARGS){
    TupleDesc td; Tuplestorestate *ts = set_begin(fcinfo, "laplace_fills", &td);
    if (PG_ARGISNULL(0)) PG_RETURN_NULL();
    int n = 0; lp_id *ids = ids_of(PG_GETARG_ARRAYTYPE_P(0), &n);
    if (n <= 0) { pfree(ids); PG_RETURN_NULL(); }
    int n_unique = (int)lp_ids_unique(ids, (size_t)n);
    int16 *tiers = palloc(sizeof(int16) * (size_t)n_unique);
    lp_pg_lookup_entity_tiers(ids, (size_t)n_unique, tiers);
    int16 min_tier = INT16_MAX;
    for (int i = 0; i < n_unique; i++) if (tiers[i] >= 0 && tiers[i] < min_tier) min_tier = tiers[i];
    pfree(tiers);
    if (min_tier == INT16_MAX) { pfree(ids); PG_RETURN_NULL(); }
    FillsVisit ctx={fcinfo,ts,td,ids,lp_idmap_new(),palloc0(sizeof(uint64_t)*(size_t)n_unique),
                    palloc(sizeof(size_t)*(size_t)n_unique)};
    for (int i=0;i<n_unique;i++) lp_idmap_put(ctx.wanted,ids+i,NULL);
    lp_pg_holders_direct(ids, n_unique, NULL, 0, false, min_tier, -1, 3, 0, 0, fills_hit, &ctx);
    lp_idmap_free(ctx.wanted); pfree(ctx.matched); pfree(ctx.times); pfree(ids);
    PG_RETURN_NULL();
}

/* laplace_forward(ids, fan): the forward pass over every contiguous segment of a prompt at once. For each segment
 * [i..j] of the prompt's constituents: the observations holding all of its parts (claims left out), how many hold it as
 * a run, and what follows the run in each, counted. Fan limits the per-word
 * cache only. On overflow, probe the segment intersection directly. A full
 * word cache or an exact segment probe gives the same qualifying paths.
 * One row per continuation (next, times);
 * a segment held by nothing, or held where nothing follows the run, has a row with next null. Direct index access
 * fetches the paths that hold a segment through the GIN container index; the runs are matched and what follows them is
 * counted here, by Laplace-Native: precedes, contains and co-occurrence from the trajectories, no softmax, no window. */
/* A segment's observations: each path as it lies, and its tier. */
typedef struct { Helds *w_held; bool *w_hub; int nw; MemoryContext wordctx; } ForwardBatchCtx;
static void forward_batch_hit(const PgHolderHit *hit, void *context){
    ForwardBatchCtx *c = context;
    int64 ord = hit->ordinal - 1;
    if (ord < 0 || ord >= c->nw) return;
    if (hit->hub) { c->w_hub[ord] = true; return; }
    if (!hit->path) return;
    MemoryContext old = MemoryContextSwitchTo(c->wordctx);
    Datum copied = PointerGetDatum(PG_DETOAST_DATUM_COPY(hit->path));
    lp_push(&c->w_held[ord], ((Held){ hit->entity, copied, hit->tier }));
    MemoryContextSwitchTo(old);
}
void lp_pg_forward_seg_hit(const PgHolderHit *hit, void *context){
    ForwardSegCtx *c = context;
    if (hit->hub) { c->is_hub = true; return; }
    if (!hit->path) return;
    MemoryContext old = MemoryContextSwitchTo(c->keepctx);
    Datum copied = PointerGetDatum(PG_DETOAST_DATUM_COPY(hit->path));
    lp_push(c->dst, ((Held){ hit->entity, copied, hit->tier }));
    MemoryContextSwitchTo(old);
}

static void filter_forward_held(Helds *groups, size_t ng, const lp_id *witnesses, int nwitnesses){
    size_t total = 0;
    for (size_t g = 0; g < ng; g++) total += groups[g].n;
    if (!total) return;
    if (nwitnesses <= 0) {
        for (size_t g = 0; g < ng; g++) groups[g].n = 0;
        return;
    }
    lp_id *ids = palloc(total * sizeof *ids);
    bool *allowed = palloc(total * sizeof *allowed);
    size_t k = 0;
    for (size_t g = 0; g < ng; g++)
        for (size_t r = 0; r < groups[g].n; r++) ids[k++] = groups[g].v[r].entity;
    lp_pg_filter_witness_entities(ids, total, witnesses, nwitnesses, allowed);
    k = 0;
    for (size_t g = 0; g < ng; g++) {
        size_t kept = 0;
        for (size_t r = 0; r < groups[g].n; r++) {
            if (allowed[k++]) groups[g].v[kept++] = groups[g].v[r];
        }
        groups[g].n = kept;
    }
    pfree(allowed);
    pfree(ids);
}
typedef struct {
    int32 i, j;
    int64 paths, runs, times;
    lp_id next;
} ForwardSuffixRow;

static int cmp_forward_suffix(const void *a, const void *b){
    const ForwardSuffixRow *x = a, *y = b;
    int64 sx = (int64)(x->j - x->i), sy = (int64)(y->j - y->i);
    if (sx != sy) return sx > sy ? -1 : 1;
    if (x->times != y->times) return x->times > y->times ? -1 : 1;
    return memcmp(x->next.b, y->next.b, sizeof(lp_id));
}


void lp_pg_observed_successor(SuffixScan *scan,const lp_id *id,int32 span,int64 times){
    bool fresh;
    PgCompAcc *a=lp_idmap_get(scan->observed,id,&fresh);
    if (fresh) *a=(PgCompAcc){.id=*id};
    a->best_span=Max(a->best_span,span);
    if (!times) return;
    if (times>PG_INT64_MAX-a->total_times)
        ereport(ERROR,(errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE),errmsg("continuation frequency exceeds bigint")));
    a->total_times+=times;
    if (a->last_path!=scan->epoch) {
        a->last_path=scan->epoch;
        a->total_paths++;
    }
}

/* The shortest nonblank suffix is a necessary subset of every longer
 * suffix. Read its observation posting set once. Mark membership once per
 * path, then extend left until a necessary constituent is absent. */
static void count_suffixes(SuffixScan *scan, const lp_id *entity, Datum path, int16 tier){
    Geo g=geo_of(path);
    ++scan->epoch;
    /* For a one-constituent suffix the membership walk already sees
     * every immediate successor. Keep runs compressed for that count. */
    int first=scan->start;
    bool single=!scan->observed && first==scan->n-1, can_follow=!single;
    SuffixCounts *terminal=single ? scan->suffix+first : NULL;
    MemoryContext old=MemoryContextSwitchTo(scan->owner);
    for (size_t k=0;k<g.p.n;k++) {
        lp_id id=lp_path_id(g.p,k);
        uint64 *stamp=lp_idmap_lookup(scan->wanted,&id);
        if (!stamp) continue;
        *stamp=scan->epoch;
        if (single && lp_id_eq(&id,scan->ids+first)) {
            size_t run=lp_path_run(g.p,k);
            if (run==1 && k+1==g.p.n) continue;
            if (!terminal->counts) terminal->counts=lp_idmap_sized(sizeof(int64));
            if (run>1) *(int64 *)lp_idmap_get(terminal->counts,&id,NULL)+=(int64)(run-1);
            if (k+1<g.p.n) {
                lp_id after=lp_path_id(g.p,k+1);
                (*(int64 *)lp_idmap_get(terminal->counts,&after,NULL))++;
            }
            can_follow=true;
        }
    }
    if (single) { terminal->paths++; terminal->runs+=can_follow; first--; }
    for (int i=first;i>=0;i--) {
        if (tier<=scan->tiers[i] ||
            *(const uint64 *)lp_idmap_lookup(scan->wanted,scan->ids+i)!=scan->epoch) break;
        if (scan->observed) {
            bool end=false;
            size_t found=couple_path_successors(g.p,scan->ids+i,(size_t)(scan->n-i),
                                         scan->skip,&scan->out,&end);
            /* Every longer exact suffix contains this one, including
             * suffixes ending exactly at the container boundary. */
            if (!found && !end) break;
            int32 span=scan->n-i;
            if (found && i==scan->start) lp_idmap_put(scan->direct,entity,NULL);
            if (end) {
                bool fresh;
                int32 *best=lp_idmap_get(scan->ascend,entity,&fresh);
                if (fresh || *best<span) *best=span;
            }
            for (size_t x=0;x<found;x++)
                lp_pg_observed_successor(scan,scan->out.v+x,span-1,i==scan->start);
            continue;
        }
        SuffixCounts *s=scan->suffix+i;
        s->paths++;
        if (!can_follow) continue;
        size_t found=couple_path_successors(g.p,scan->ids+i,(size_t)(scan->n-i),NULL,&scan->out,NULL);
        if (!found) { can_follow=false; continue; }
        s->runs++;
        if (!s->counts) s->counts=lp_idmap_sized(sizeof(int64));
        for (size_t x=0;x<found;x++) (*(int64 *)lp_idmap_get(s->counts,scan->out.v+x,NULL))++;
    }
    MemoryContextSwitchTo(old);
    geo_free(&g);
}

static void flush_suffixes(SuffixScan *scan){
    if (!scan->pending.n) return;
    MemoryContext old=MemoryContextSwitchTo(scan->batch);
    if (scan->nwitnesses)
        filter_forward_held(&scan->pending,1,scan->witnesses,scan->nwitnesses);
    for (size_t k=0;k<scan->pending.n;k++) {
        CHECK_FOR_INTERRUPTS();
        Held *h=scan->pending.v+k;
        count_suffixes(scan,&h->entity,h->path,h->tier);
    }
    MemoryContextSwitchTo(old);
    MemoryContextReset(scan->batch);
    scan->pending.n=0;
    scan->bytes=0;
}

static void suffix_observation(const PgHolderHit *hit,void *context){
    SuffixScan *scan=context;
    if (hit->hub) {
        if (scan->observed)
            ereport(ERROR,(errmsg("laplace_forward_suffix: incomplete observation scan")));
        return;
    }
    if (!hit->path)
        ereport(ERROR,(errmsg("laplace_forward_suffix: incomplete observation scan")));
    if (!scan->nwitnesses) {
        CHECK_FOR_INTERRUPTS();
        count_suffixes(scan,&hit->entity,hit->path,hit->tier);
        return;
    }
    MemoryContext old=MemoryContextSwitchTo(scan->batch);
    struct varlena *copy=PG_DETOAST_DATUM_COPY(hit->path);
    scan->bytes+=VARSIZE(copy)+sizeof(Held);
    MemoryContextSwitchTo(scan->owner);
    lp_push(&scan->pending,((Held){hit->entity,PointerGetDatum(copy),hit->tier}));
    MemoryContextSwitchTo(old);
    if (scan->pending.n>=scan->window || scan->bytes>=(size_t)work_mem*1024)
        flush_suffixes(scan);
}

void lp_pg_scan_suffixes(SuffixScan *scan,int16 floor){
    for (int i=0;i<=scan->start;i++) lp_idmap_put(scan->wanted,scan->ids+i,NULL);
    const lp_id *key=scan->ids+scan->start;
    lp_pg_holders_direct(key,1,key+1,scan->n-scan->start-1,false,floor,-1,2,0,0,
                         suffix_observation,scan);
    flush_suffixes(scan);
}

static void forward_suffixes(FunctionCallInfo fcinfo,Tuplestorestate *ts,TupleDesc td,
                             const lp_id *ids,int n,const int16 *tiers,const int *w_at,
                             const lp_id *witnesses,int nwitnesses,int64 fan){
    if (fan < -1) ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                                errmsg("laplace_forward_suffix: invalid fan")));
    int start=n-1;
    int16 floor=-1;
    while (start>=0 && w_at[start]<0) { floor=Max(floor,tiers[start]); start--; }
    if (start<0) return;
    floor=Max(floor,tiers[start]);
    SuffixScan scan={.ids=ids,.tiers=tiers,.n=n,.start=start,.owner=CurrentMemoryContext,
        .witnesses=witnesses,.nwitnesses=nwitnesses,.wanted=lp_idmap_sized(sizeof(uint64)),
        .window=frontier_window_ids(),.suffix=palloc0(sizeof(SuffixCounts)*(size_t)(start+1))};
    if (fan>0 && (uint64)fan<scan.window) scan.window=(size_t)fan;
    scan.batch=AllocSetContextCreate(scan.owner,"laplace suffix witnesses",ALLOCSET_DEFAULT_SIZES);
    /* For multi-token suffixes under a finite fan, first intersect the final
     * word with its preceding content word so a tier-0 / high-df terminal token
     * (e.g. 'i' or 'a') never triggers an unbounded multi-million-row scan.
     * Fall back to a fan-bounded single-token scan only when no multi-token
     * continuation exists. */
    int prev=start-1;
    while (prev>=0 && w_at[prev]<0) prev--;
    if (fan>0 && prev>=0) {
        for (int i=0;i<=scan.start;i++) lp_idmap_put(scan.wanted,scan.ids+i,NULL);
        int16 pair_floor=Max(floor,tiers[prev]);
        int tail_n=n-start-1;
        /* Anchor the pair intersection on the higher-tier constituent so a
         * tier-0 scalar (e.g. 'i', 'a') never drives an unbounded GIN scan,
         * and always enforce the finite fan cap (per_part = true). */
        bool prev_primary=(tiers[prev]>tiers[start]);
        const lp_id *primary=prev_primary ? (ids+prev) : (ids+start);
        lp_id *req=palloc(sizeof(lp_id)*(size_t)(1+tail_n));
        req[0]=prev_primary ? ids[start] : ids[prev];
        for (int k=0;k<tail_n;k++) req[1+k]=ids[start+1+k];
        lp_pg_holders_direct(primary,1,req,1+tail_n,true,pair_floor,fan,2,0,0,
                             suffix_observation,&scan);
        flush_suffixes(&scan);
        pfree(req);
        bool have_multi=false;
        for (int i=0;i<=prev && !have_multi;i++)
            if (scan.suffix[i].counts && lp_idmap_count(scan.suffix[i].counts)>0) have_multi=true;
        /* Always discard the 1-token terminal bucket accumulated from the 2-word
         * intersection (it only saw paths containing ids[prev]). */
        if (scan.suffix[start].counts) { lp_idmap_free(scan.suffix[start].counts); scan.suffix[start].counts=NULL; }
        scan.suffix[start].paths=scan.suffix[start].runs=0;
        if (!have_multi) {
            const lp_id *key=ids+start;
            lp_pg_holders_direct(key,1,key+1,n-start-1,true,floor,fan,2,0,0,
                                 suffix_observation,&scan);
            flush_suffixes(&scan);
        }
    } else if (fan>0) {
        for (int i=0;i<=scan.start;i++) lp_idmap_put(scan.wanted,scan.ids+i,NULL);
        const lp_id *key=ids+start;
        lp_pg_holders_direct(key,1,key+1,n-start-1,true,floor,fan,2,0,0,
                             suffix_observation,&scan);
        flush_suffixes(&scan);
    } else {
        lp_pg_scan_suffixes(&scan,floor);
    }
    MemoryContextDelete(scan.batch);
    lp_vec_free(&scan.pending);
    lp_vec_free(&scan.out);
    lp_idmap_free(scan.wanted);
    lp_vec(ForwardSuffixRow) rows={0};
    for (int i=0;i<=start;i++) {
        SuffixCounts *s=scan.suffix+i;
        if (!s->counts) continue;
        rows.n=0;
        for (size_t k=0;k<lp_idmap_count(s->counts);k++) {
            ForwardSuffixRow row={i+1,n,s->paths,s->runs,*(int64 *)lp_idmap_at(s->counts,k),
                                  *lp_idmap_key(s->counts,k)};
            lp_push(&rows,row);
        }
        lp_idmap_free(s->counts);
        lp_sort(rows.v,rows.n,sizeof *rows.v,cmp_forward_suffix);
        for (size_t k=0;k<rows.n;k++) {
            ForwardSuffixRow *r=rows.v+k;
            Datum v[]={Int32GetDatum(r->i),Int32GetDatum(r->j),Int64GetDatum(r->paths),
                       Int64GetDatum(r->runs),id_datum(&r->next),Int64GetDatum(r->times)};
            bool nl[6]={false};
            set_put(fcinfo,ts,td,v,nl);
            pfree(DatumGetPointer(v[4]));
        }
    }
    lp_vec_free(&rows);
    pfree(scan.suffix);
}

static Datum run_laplace_forward(PG_FUNCTION_ARGS, bool suffix_only){
    TupleDesc td; Tuplestorestate *ts = set_begin(fcinfo, suffix_only ? "laplace_forward_suffix" : "laplace_forward", &td);
    if (PG_ARGISNULL(0) || PG_ARGISNULL(1)) PG_RETURN_NULL();
    bool has_scope = PG_NARGS() > 2 && !PG_ARGISNULL(2);
    lp_id *witnesses = NULL; int nwitnesses = 0;
    if (has_scope) {
        witnesses = ids_of(PG_GETARG_ARRAYTYPE_P(2), &nwitnesses);
        if (!nwitnesses) { pfree(witnesses); PG_RETURN_NULL(); }
    }
    int n; lp_id *ids = ids_of(PG_GETARG_ARRAYTYPE_P(0), &n); int64 fan = PG_GETARG_INT64(1);
    if (fan < -1) ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),errmsg("laplace_forward: invalid fan")));
    if (n < (suffix_only ? 1 : 2)) { pfree(ids); if (witnesses) pfree(witnesses); PG_RETURN_NULL(); }
    const lp_tier0_record *t0 = lp_pg_tier0();
    const lp_layout *fl = lp_pg_flags();
    const lp_field *ws_f = fl ? lp_flags_field(fl, "White_Space") : NULL;
    int16 *tier = palloc(sizeof(int16) * (size_t)n);
    for (int i = 0; i < n; i++) tier[i] = -1;
    lp_pg_lookup_entity_tiers(ids, (size_t)n, tier);
    lp_idmap *followed = lp_idmap_sized(sizeof(int64)); Followers out = { 0 };
    MemoryContext keepctx = AllocSetContextCreate(CurrentMemoryContext, "laplace_forward held", ALLOCSET_DEFAULT_SIZES),
                  wordctx = AllocSetContextCreate(CurrentMemoryContext, "laplace_forward words", ALLOCSET_DEFAULT_SIZES);
    lp_idmap *words_by_id=lp_idmap_new();
    int *w_at = palloc(sizeof(int) * (size_t)n), nw = 0;
    for (int i = 0; i < n; i++) {
        bool is_word_seg = tier[i] > 0 || !couple_is_ws_id(t0, fl, ws_f, &ids[i]);
        w_at[i] = -1; if (!is_word_seg) continue;
        w_at[i]=(int)lp_idmap_put(words_by_id,ids+i,NULL);
    }
    nw=(int)lp_idmap_count(words_by_id);
    const lp_id *w_ids=lp_idmap_keys(words_by_id);
    Helds *w_held = palloc0(sizeof(Helds) * (size_t)(nw ? nw : 1));
    bool *w_hub = palloc0(sizeof(bool) * (size_t)(nw ? nw : 1));
    if (!suffix_only && nw > 0) {
        ForwardBatchCtx bctx = { w_held, w_hub, nw, wordctx };
        if (!fan) memset(w_hub, true, sizeof(bool) * (size_t)nw);
        else lp_pg_holders_direct(w_ids, nw, NULL, 0, true, -1, fan, 2, 0, 0, forward_batch_hit, &bctx);
        if (has_scope) filter_forward_held(w_held, (size_t)nw, witnesses, nwitnesses);
    }
    Helds held[2] = { { 0 }, { 0 } };
    if (suffix_only) {
        forward_suffixes(fcinfo,ts,td,ids,n,tier,w_at,witnesses,nwitnesses,fan);
    } else {
        for (int i = 0; i < n; i++) {
            CHECK_FOR_INTERRUPTS();
            MemoryContextReset(keepctx);
            int cur = 0, have = 0, floor = tier[i], words = (tier[i] > 0 || !couple_is_ws_id(t0, fl, ws_f, &ids[i]));
            for (int j = i + 1; j < n; j++) {
                CHECK_FOR_INTERRUPTS();
                words += (tier[j] > 0 || !couple_is_ws_id(t0, fl, ws_f, &ids[j]));
                if (tier[j] > floor) floor = tier[j];
                int next = cur ^ 1, np = j - i + 1; held[next].n = 0;
                if (!words) { have = 0; continue; }
                if (!have) {
                    int best_w = -1;
                    for (int k = i; k <= j; k++) if (w_at[k] >= 0 && !w_hub[w_at[k]]) {
                        if (best_w < 0 || w_held[w_at[k]].n < w_held[best_w].n) best_w = w_at[k];
                    }
                    if (best_w >= 0) {
                        const Helds *src = &w_held[best_w];
                        for (size_t r = 0; r < src->n; r++) {
                            const Held *h = &src->v[r]; Geo g = geo_of(h->path);
                            if (h->tier > floor && lp_path_holds(g.p, ids + i, (size_t)np, true)) lp_push(&held[next], *h);
                        }
                        have = 1;
                    } else {
                        /* All constituent caches overflowed. No conclusion about
                         * the intersection follows from an individual df. */
                        int probe = i;
                        for (int k = i; k <= j; k++) if (tier[k] == floor) { probe = k; break; }
                        ForwardSegCtx sctx = { &held[next], false, keepctx };
                        lp_pg_holders_direct(ids + probe, 1, ids + i, np, true, (int16)floor, -1, 2, 0, 0, lp_pg_forward_seg_hit, &sctx);
                        if (has_scope) filter_forward_held(&held[next], 1, witnesses, nwitnesses);
                        have = 1;
                    }
                } else
                    for (size_t r = 0; r < held[cur].n; r++) { const Held *h = &held[cur].v[r]; Geo g = geo_of(h->path);
                        if (h->tier > floor && lp_path_holds(g.p, &ids[j], 1, true)) lp_push(&held[next], *h); }
                uint64 paths = held[next].n; int64 runs = 0; bool unfollowed = paths == 0;
                lp_idmap_clear(followed);
                for (size_t r = 0; r < held[next].n; r++) {
                    Geo g = geo_of(held[next].v[r].path);
                    size_t found=couple_path_successors(g.p,ids+i,(size_t)np,NULL,&out,NULL);
                    geo_free(&g);
                    if (!found) { unfollowed = true; continue; }
                    runs++;
                    for (size_t x = 0; x < found; x++) (*(int64 *)lp_idmap_get(followed, &out.v[x], NULL))++;
                }
                Datum v[6]; bool nl[6] = { false, false, false, false, false, false };
                v[0] = Int32GetDatum(i + 1); v[1] = Int32GetDatum(j + 1); v[2] = Int64GetDatum((int64)paths); v[3] = Int64GetDatum(runs);
                for (size_t x = 0; x < lp_idmap_count(followed); x++) { v[4] = id_datum(lp_idmap_key(followed, x)); v[5] = Int64GetDatum(*(int64 *)lp_idmap_at(followed, x)); set_put(fcinfo, ts, td, v, nl); }
                if (unfollowed) { v[4] = (Datum)0; nl[4] = true; v[5] = Int64GetDatum(0); set_put(fcinfo, ts, td, v, nl); }
                cur = next;
            }
        }
    }
    for (int k = 0; k < nw; k++) lp_vec_free(&w_held[k]);
    pfree(w_held); pfree(w_hub); lp_idmap_free(words_by_id); pfree(w_at); pfree(tier); pfree(ids);
    if (witnesses) pfree(witnesses);
    MemoryContextDelete(keepctx); MemoryContextDelete(wordctx);
    lp_idmap_free(followed); lp_vec_free(&out); lp_vec_free(&held[0]); lp_vec_free(&held[1]);
    PG_RETURN_NULL();
}

PG_FUNCTION_INFO_V1(laplace_forward);
Datum laplace_forward(PG_FUNCTION_ARGS){ return run_laplace_forward(fcinfo, false); }

PG_FUNCTION_INFO_V1(laplace_forward_suffix);
Datum laplace_forward_suffix(PG_FUNCTION_ARGS){ return run_laplace_forward(fcinfo, true); }

