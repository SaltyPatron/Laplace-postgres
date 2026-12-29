#include "couple_internal.h"
#include "frontier_gin_internal.h"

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
    ScopedGeo g = geo_of(hit->path);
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

static void filter_forward_held(Helds *groups,size_t ng,PgWitnessBatch *proofs,bool more){
    size_t total = 0;
    for (size_t g = 0; g < ng; g++) total += groups[g].n;
    if (!total) return;
    lp_id *ids = palloc(total * sizeof *ids);
    bool *allowed = palloc(total * sizeof *allowed);
    size_t k = 0;
    for (size_t g = 0; g < ng; g++)
        for (size_t r = 0; r < groups[g].n; r++) ids[k++] = groups[g].v[r].entity;
    lp_pg_filter_witness_batch(proofs,ids,total,allowed,more);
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
    lp_id next,source;
} ForwardSuffixRow;

typedef struct { int64 times; lp_id source; } SuffixHit;

/* Count every eligible occurrence. Retain a deterministic witness path
 * for the successor without depending on heap order or transfer size. */
static void suffix_credit(SuffixCounts *s,const lp_id *next,const lp_id *entity,int64 times){
    if (!s->counts) s->counts=lp_idmap_sized(sizeof(SuffixHit));
    bool fresh;
    SuffixHit *hit=lp_idmap_get(s->counts,next,&fresh);
    if (fresh) *hit=(SuffixHit){.source=*entity};
    else if (memcmp(entity->b,hit->source.b,sizeof entity->b)<0) hit->source=*entity;
    if (times>PG_INT64_MAX-hit->times)
        ereport(ERROR,(errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE),errmsg("suffix count exceeds bigint")));
    hit->times+=times;
}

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

static inline bool credit_terminal(SuffixScan *scan,SuffixCounts *terminal,const lp_id *entity,
                                  lp_path p,size_t k,const lp_id *id){
    size_t run=lp_path_run(p,k);
    if (run==1 && k+1==p.n) return false;
    if (run>1) suffix_credit(terminal,id,entity,(int64)(run-1));
    if (k+1<p.n) {
        lp_id after=lp_path_id(p,k+1);
        suffix_credit(terminal,&after,entity,1);
        if (scan->via_layout && couple_is_ws_id(scan->skip->t0,scan->skip->flags,scan->skip->white,&after)
            && (lp_path_run(p,k+1)>1 || k+2<p.n)) {
            lp_id next=lp_path_run(p,k+1)>1 ? after : lp_path_id(p,k+2);
            bool fresh;
            SuffixCounts *pair=lp_idmap_get(scan->via_layout,&after,&fresh);
            if (fresh) *pair=(SuffixCounts){0};
            suffix_credit(pair,&next,entity,1);
        }
    }
    return true;
}

/* The shortest nonblank suffix is a necessary subset of every longer
 * suffix. Read its observation posting set once. Mark membership once per
 * path, then extend left until a necessary constituent is absent. */
static void count_suffixes(SuffixScan *scan, const lp_id *entity, Datum path, int16 tier){
    if (scan->ordered) {
        Datum values[]={path,Int16GetDatum(tier),id_datum(entity)};
        bool nulls[]={false,false,false};
        set_put(scan->ordered,scan->ordered_rows,scan->ordered_desc,values,nulls);
        pfree(DatumGetPointer(values[2]));
        return;
    }
    ScopedGeo g=geo_of(path);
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
            can_follow |= credit_terminal(scan,terminal,entity,g.p,k,&id);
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
        for (size_t x=0;x<found;x++) suffix_credit(s,scan->out.v+x,entity,1);
    }
    MemoryContextSwitchTo(old);
    geo_free(&g);
}

static void flush_suffixes(SuffixScan *scan,bool more){
    if (!scan->pending.n) return;
    MemoryContext old=MemoryContextSwitchTo(scan->batch);
    if (scan->proofs) filter_forward_held(&scan->pending,1,scan->proofs,more);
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
    if (hit->hub || !hit->path)
        ereport(ERROR,(errmsg("laplace_forward_suffix: incomplete observation scan")));
    /* Retain the flat carrier until transfer. A toasted observation may
     * otherwise require a second set of reads after the order check. */
    Datum path=hit->path;
    CHECK_FOR_INTERRUPTS();
    ScopedGeo ordered=scan->ordered ? geo_of(path) : (Geo){0};
    if (scan->ordered) {
        if (!lp_path_follows(ordered.p,scan->ids,(size_t)scan->n,NULL,0)) return;
        if (ordered.detoasted) path=PointerGetDatum(ordered.detoasted);
    }
    if (!scan->proofs) {
        count_suffixes(scan,&hit->entity,path,hit->tier);
        return;
    }
    MemoryContext old=MemoryContextSwitchTo(scan->batch);
    struct varlena *copy=PG_DETOAST_DATUM_COPY(path);
    geo_free(&ordered);
    scan->bytes+=VARSIZE(copy)+sizeof(Held);
    MemoryContextSwitchTo(scan->owner);
    lp_push(&scan->pending,((Held){hit->entity,PointerGetDatum(copy),hit->tier}));
    MemoryContextSwitchTo(old);
    if (scan->pending.n>=scan->window || scan->bytes>=(size_t)work_mem*1024)
        flush_suffixes(scan,true);
}

/* The Engine verifies longer, overlapping suffixes and lexical eligibility
 * from the original path. Recheck the necessary ordered run before reading
 * testimony, and never materialize standings for these observation rows. */
PG_FUNCTION_INFO_V1(laplace_ordered_holders);
Datum laplace_ordered_holders(PG_FUNCTION_ARGS){
    SuffixScan scan={.ordered=fcinfo,.owner=CurrentMemoryContext,.window=frontier_window_ids()};
    scan.ordered_rows=set_begin(fcinfo,"laplace_ordered_holders",&scan.ordered_desc);
    if (PG_ARGISNULL(0) || PG_ARGISNULL(1) || PG_ARGISNULL(2))
        ereport(ERROR,(errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),errmsg("ordered holders require ids, pivot and floor")));
    lp_id *ids=ids_of(PG_GETARG_ARRAYTYPE_P(0),&scan.n);
    scan.ids=ids;
    int pivot=PG_GETARG_INT32(1);
    int16 floor=PG_GETARG_INT16(2);
    if (pivot<1 || pivot>scan.n || floor< -1)
        ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),errmsg("invalid ordered holder pivot or tier")));
    lp_id *scope=NULL;
    int ns=0;
    if (!PG_ARGISNULL(3)) {
        scope=ids_of(PG_GETARG_ARRAYTYPE_P(3),&ns);
        if (!ns) { pfree(ids); pfree(scope); PG_RETURN_NULL(); }
    }
    scan.proofs=lp_pg_witness_batch(scan.owner,scope,ns);
    scan.batch=AllocSetContextCreate(scan.owner,"Laplace ordered holders",ALLOCSET_DEFAULT_SIZES);
    lp_id *rest=palloc_array(lp_id,scan.n);
    int m=0;
    for (int i=0;i<scan.n;i++) if (i!=pivot-1) rest[m++]=ids[i];
    lp_pg_holders_direct(ids+pivot-1,1,rest,m,false,floor,-1,2,0,0,suffix_observation,&scan);
    flush_suffixes(&scan,false);
    lp_pg_witness_batch_end(scan.proofs);
    MemoryContextDelete(scan.batch);
    lp_vec_free(&scan.pending);
    if (scope) pfree(scope);
    pfree(rest);
    pfree(ids);
    PG_RETURN_NULL();
}

void lp_pg_scan_suffixes(SuffixScan *scan,int16 floor){
    for (int i=0;i<=scan->start;i++) lp_idmap_put(scan->wanted,scan->ids+i,NULL);
    const lp_id *key=scan->ids+scan->start;
    lp_pg_holders_direct(key,1,key+1,scan->n-scan->start-1,false,floor,-1,2,0,0,
                         suffix_observation,scan);
    flush_suffixes(scan,false);
}

static void forward_suffixes(FunctionCallInfo fcinfo,Tuplestorestate *ts,TupleDesc td,
                             const lp_id *ids,int n,const int16 *tiers,const int *w_at,
                             PgWitnessBatch *proofs,int64 fan,bool sources){
    if (fan < -1) ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                                errmsg("laplace_forward_suffix: invalid fan")));
    int start=n-1;
    int16 floor=-1;
    while (start>=0 && w_at[start]<0) { floor=Max(floor,tiers[start]); start--; }
    if (start<0) return;
    floor=Max(floor,tiers[start]);
    SuffixScan scan={.ids=ids,.tiers=tiers,.n=n,.start=start,.owner=CurrentMemoryContext,
        .proofs=proofs,.wanted=lp_idmap_sized(sizeof(uint64)),
        .window=frontier_window_ids(),.suffix=palloc0(sizeof(SuffixCounts)*(size_t)(start+1))};
    if (fan>0 && (uint64)fan<scan.window) scan.window=(size_t)fan;
    scan.batch=AllocSetContextCreate(scan.owner,"laplace suffix witnesses",ALLOCSET_DEFAULT_SIZES);
    /* All starts, including the terminal alone, are part of the result.
     * The terminal plus trailing layout is the common GIN intersection.
     * A positive fan controls the witness transfer window above. Stopping
     * the scan there would discard evidence before positional recheck. */
    lp_pg_scan_suffixes(&scan,floor);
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
            const SuffixHit *hit=lp_idmap_at(s->counts,k);
            ForwardSuffixRow row={i+1,n,s->paths,s->runs,hit->times,
                                  *lp_idmap_key(s->counts,k),hit->source};
            lp_push(&rows,row);
        }
        lp_idmap_free(s->counts);
        lp_sort(rows.v,rows.n,sizeof *rows.v,cmp_forward_suffix);
        for (size_t k=0;k<rows.n;k++) {
            ForwardSuffixRow *r=rows.v+k;
            Datum v[]={Int32GetDatum(r->i),Int32GetDatum(r->j),Int64GetDatum(r->paths),
                       Int64GetDatum(r->runs),id_datum(&r->next),Int64GetDatum(r->times),
                       sources ? id_datum(&r->source) : (Datum)0};
            bool nl[7]={false};
            set_put(fcinfo,ts,td,v,nl);
            pfree(DatumGetPointer(v[4]));
            if (sources) pfree(DatumGetPointer(v[6]));
        }
    }
    lp_vec_free(&rows);
    pfree(scan.suffix);
}

static Datum run_laplace_forward(PG_FUNCTION_ARGS, bool suffix_only,bool sources){
    const char *name=sources ? "laplace_forward_suffix_sources" : suffix_only ? "laplace_forward_suffix" : "laplace_forward";
    TupleDesc td; Tuplestorestate *ts = set_begin(fcinfo,name,&td);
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
    PgWitnessBatch *proofs=lp_pg_witness_batch(wordctx,witnesses,nwitnesses);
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
        if (has_scope) filter_forward_held(w_held,(size_t)nw,proofs,true);
    }
    Helds held[2] = { { 0 }, { 0 } };
    if (suffix_only) {
        forward_suffixes(fcinfo,ts,td,ids,n,tier,w_at,proofs,fan,sources);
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
                            const Held *h = &src->v[r]; ScopedGeo g = geo_of(h->path);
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
                        if (has_scope) filter_forward_held(&held[next],1,proofs,true);
                        have = 1;
                    }
                } else
                    for (size_t r = 0; r < held[cur].n; r++) { const Held *h = &held[cur].v[r]; ScopedGeo g = geo_of(h->path);
                        if (h->tier > floor && lp_path_holds(g.p, &ids[j], 1, true)) lp_push(&held[next], *h); }
                uint64 paths = held[next].n; int64 runs = 0; bool unfollowed = paths == 0;
                lp_idmap_clear(followed);
                for (size_t r = 0; r < held[next].n; r++) {
                    ScopedGeo g = geo_of(held[next].v[r].path);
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
Datum laplace_forward(PG_FUNCTION_ARGS){ return run_laplace_forward(fcinfo, false,false); }

/* Independent starts share one union, one proof per holder, and one
 * traversal per carrier. Retain duplicate input positions as a linked list. */
typedef struct {
    SuffixScan *scans;
    lp_idmap *heads;
    int *links;
    Helds held;
    size_t bytes, window;
    MemoryContext owner, batch;
    PgWitnessBatch *proofs;
} SuffixBatch;

static void credit_observation(SuffixBatch *b,const lp_id *entity,Datum path,int16 tier){
    ScopedGeo g=geo_of(path);
    MemoryContext old=MemoryContextSwitchTo(b->owner);
    for(size_t k=0;k<g.p.n;k++){
        lp_id id=lp_path_id(g.p,k);
        const int *head=lp_idmap_lookup(b->heads,&id);
        if(!head)continue;
        for(int i=*head;i>=0;i=b->links[i]){
            SuffixScan *s=b->scans+i;
            if(tier>*s->tiers)credit_terminal(s,s->suffix,entity,g.p,k,&id);
        }
    }
    MemoryContextSwitchTo(old);
    geo_free(&g);
}

static void suffix_batch_flush(SuffixBatch *b,bool more){
    if (!b->held.n) return;
    MemoryContext old=MemoryContextSwitchTo(b->batch);
    filter_forward_held(&b->held,1,b->proofs,more);
    for(size_t k=0;k<b->held.n;k++){
        CHECK_FOR_INTERRUPTS();
        Held *h=b->held.v+k;
        credit_observation(b,&h->entity,h->path,h->tier);
    }
    MemoryContextSwitchTo(old);
    MemoryContextReset(b->batch);
    b->bytes=b->held.n=0;
}

static void batch_observation(const PgHolderHit *hit,void *context){
    SuffixBatch *b=context;
    if (hit->hub || !hit->path)
        ereport(ERROR,(errmsg("incomplete batch observation scan")));
    if (!b->proofs) {
        credit_observation(b,&hit->entity,hit->path,hit->tier);
        return;
    }
    MemoryContext old=MemoryContextSwitchTo(b->batch);
    struct varlena *path=PG_DETOAST_DATUM_COPY(hit->path);
    MemoryContextSwitchTo(b->owner);
    lp_push(&b->held,((Held){hit->entity,PointerGetDatum(path),hit->tier}));
    MemoryContextSwitchTo(old);
    b->bytes+=VARSIZE(path)+sizeof(Held);
    if (b->held.n>=b->window || b->bytes>=(size_t)work_mem*1024) suffix_batch_flush(b,true);
}

typedef lp_vec(ForwardSuffixRow) SuffixRows;
static void sorted_suffix_rows(SuffixCounts *s,SuffixRows *rows){
    rows->n=0;
    if(!s->counts)return;
    for(size_t k=0;k<lp_idmap_count(s->counts);k++){
        const SuffixHit *hit=lp_idmap_at(s->counts,k);
        ForwardSuffixRow row={.next=*lp_idmap_key(s->counts,k),.times=hit->times};
        lp_push(rows,row);
    }
    lp_sort(rows->v,rows->n,sizeof *rows->v,cmp_forward_suffix);
    lp_idmap_free(s->counts);
    s->counts=NULL;
}

static int separator_order(const void *a,const void *b){
    const ForwardSuffixRow *x=a,*y=b;
    return memcmp(x->next.b,y->next.b,sizeof(lp_id));
}

/* Prefer the source index alone if its entire posting upper bound
 * fits one transfer. A small seed list can have a very large alphabet.
 * Both plans apply the same successor restriction before returning. */
static bool suffix_joint_scan(lp_idmap *heads){
    int n=(int)lp_idmap_count(heads);
    int64 *df=palloc0_array(int64,n);
    lp_pg_member_counts(lp_pg_relation("physicality"),lp_idmap_keys(heads),n,df,NULL,0,NULL,NULL,0);
    size_t room=frontier_window_ids();
    bool joint=false;
    for(int i=0;i<n;i++){
        if(df[i]<0 || (uint64)df[i]>room){joint=true;break;}
        room-=(size_t)df[i];
    }
    pfree(df);
    return joint;
}

PG_FUNCTION_INFO_V1(laplace_forward_batch);
Datum laplace_forward_batch(PG_FUNCTION_ARGS){
    TupleDesc td;
    Tuplestorestate *ts=set_begin(fcinfo,"laplace_forward_batch",&td);
    if(PG_ARGISNULL(0)||PG_ARGISNULL(1))ereport(ERROR,(errmsg("suffix batch requires ids and fan")));
    int n,ns=0;
    lp_id *ids=ids_of(PG_GETARG_ARRAYTYPE_P(0),&n);
    int64 fan=PG_GETARG_INT64(1);
    if(fan< -1)ereport(ERROR,(errmsg("invalid batch suffix fan")));
    lp_id *scope=PG_ARGISNULL(2)?NULL:ids_of(PG_GETARG_ARRAYTYPE_P(2),&ns);
    if(!n || (scope && !ns))PG_RETURN_NULL();
    lp_idmap *targets=NULL;
    if(PG_NARGS()>3 && !PG_ARGISNULL(3)){
        int nt=0;
        lp_id *allowed=ids_of(PG_GETARG_ARRAYTYPE_P(3),&nt);
        if(!nt)PG_RETURN_NULL();
        targets=lp_idmap_new();
        for(int j=0;j<nt;j++)lp_idmap_put(targets,allowed+j,NULL);
    }
    LexicalSkip layout={.t0=lp_pg_tier0(),.flags=lp_pg_flags()};
    layout.white=layout.flags?lp_flags_field(layout.flags,"White_Space"):NULL;
    if(!layout.t0 || !layout.white)ereport(ERROR,(errmsg("suffix batch requires Unicode layout ROM")));
    SuffixBatch b={.owner=CurrentMemoryContext,.window=frontier_window_ids(),
        .scans=palloc0_array(SuffixScan,n),.heads=lp_idmap_sized(sizeof(int)),.links=palloc_array(int,n)};
    b.batch=AllocSetContextCreate(b.owner,"Laplace suffix batch",ALLOCSET_DEFAULT_SIZES);
    b.proofs=lp_pg_witness_batch(b.owner,scope,ns);
    if(fan>0 && (uint64)fan<b.window)b.window=(size_t)fan;
    int16 *tiers=palloc_array(int16,n);
    lp_pg_lookup_entity_tiers(ids,n,tiers);
    SuffixCounts *direct=palloc0_array(SuffixCounts,n);
    int16 floor=PG_INT16_MAX;
    for(int i=0;i<n;i++){
        if(tiers[i]<=0 && couple_is_ws_id(layout.t0,layout.flags,layout.white,ids+i))continue;
        floor=Min(floor,tiers[i]);
        bool fresh;
        int *head=lp_idmap_get(b.heads,ids+i,&fresh);
        b.links[i]=fresh ? -1 : *head;
        *head=i;
        b.scans[i]=(SuffixScan){.tiers=tiers+i,.skip=&layout,
            .suffix=direct+i,.via_layout=lp_idmap_sized(sizeof(SuffixCounts))};
    }
    if(floor!=PG_INT16_MAX && targets && suffix_joint_scan(b.heads)){
        lp_idmap *members=lp_idmap_new();
        for(size_t j=0;j<lp_idmap_count(targets);j++)lp_idmap_put(members,lp_idmap_key(targets,j),NULL);
        for(size_t j=0;j<lp_idmap_count(b.heads);j++)lp_idmap_put(members,lp_idmap_key(b.heads,j),NULL);
        lp_pg_joint_observations(lp_idmap_keys(members),(int)lp_idmap_count(members),floor,batch_observation,&b);
        lp_idmap_free(members);
    }else if(floor!=PG_INT16_MAX)
        lp_pg_holders_direct(lp_idmap_keys(b.heads),(int)lp_idmap_count(b.heads),NULL,0,false,
                             floor,-1,2,0,0,batch_observation,&b);
    suffix_batch_flush(&b,false);
    lp_pg_witness_batch_end(b.proofs);
    MemoryContextDelete(b.batch);
    SuffixRows first={0},pairs={0};
    for(int i=0;i<n;i++){
        SuffixScan *s=b.scans+i;
        if(!s->suffix)continue;
        sorted_suffix_rows(s->suffix,&first);
        /* Direct and via-layout successor counts are exact in both plans.
         * Closed alphabets order separator groups by identity because
         * irrelevant one-member paths can also end in a separator. */
        for(size_t j=0;j<first.n;j++){
            if(targets && (lp_id_eq(ids+i,&first.v[j].next) || lp_idmap_find(targets,&first.v[j].next)<0))continue;
            Datum v[]={Int32GetDatum(i+1),0,PointerGetDatum(&first.v[j].next),Int64GetDatum(first.v[j].times)};
            bool nl[]={false,true,false,false};
            set_put(fcinfo,ts,td,v,nl);
        }
        if(targets && first.n>1)lp_sort(first.v,first.n,sizeof *first.v,separator_order);
        for(size_t j=0;j<first.n;j++){
            lp_id *via=&first.v[j].next;
            SuffixCounts *pair=lp_idmap_lookup(s->via_layout,via);
            if(!pair)continue;
            sorted_suffix_rows(pair,&pairs);
            for(size_t k=0;k<pairs.n;k++){
                if(targets && (lp_id_eq(ids+i,&pairs.v[k].next) || lp_idmap_find(targets,&pairs.v[k].next)<0))continue;
                Datum v[]={Int32GetDatum(i+1),PointerGetDatum(via),PointerGetDatum(&pairs.v[k].next),Int64GetDatum(pairs.v[k].times)};
                bool nl[4]={false};
                set_put(fcinfo,ts,td,v,nl);
            }
        }
        lp_idmap_free(s->via_layout);
    }
    if(targets)lp_idmap_free(targets);
    lp_idmap_free(b.heads);lp_vec_free(&b.held);pfree(b.links);
    lp_vec_free(&first);lp_vec_free(&pairs);
    PG_RETURN_NULL();
}

PG_FUNCTION_INFO_V1(laplace_forward_suffix);
Datum laplace_forward_suffix(PG_FUNCTION_ARGS){ return run_laplace_forward(fcinfo, true,false); }
PG_FUNCTION_INFO_V1(laplace_forward_suffix_sources);
Datum laplace_forward_suffix_sources(PG_FUNCTION_ARGS){ return run_laplace_forward(fcinfo,true,true); }

