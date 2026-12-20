/* Forward sequence pass, gap fills, and 4D geometric/trajectory coupling
 * (laplace_fills, laplace_forward, laplace_couple, laplace_curves). */
#include "pg_core.h"
#include "geo.h"
#include "catalog/pg_type.h"
#include "utils/builtins.h"
#include "laplace/consensus.h"
#include "laplace/linalg.h"
#include <math.h>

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
typedef struct { lp_id entity; Datum path; int16 tier; } Held;
typedef lp_vec(Held) Helds;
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
typedef struct { Helds *dst; bool is_hub; MemoryContext keepctx; } ForwardSegCtx;
static void forward_seg_hit(const PgHolderHit *hit, void *context){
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

static inline bool couple_is_ws_id(const lp_tier0_record *t0, const lp_layout *fl, const lp_field *ws_f, const lp_id *id){
    if (!t0 || !fl || !ws_f) return false;
    int64_t cp = lp_tier0_codepoint(t0, id);
    return cp >= 0 && lp_flags_get(fl, (uint32_t)cp, ws_f) != 0;
}

typedef lp_vec(lp_id) Followers;
typedef struct {
    const lp_tier0_record *t0;
    const lp_layout *flags;
    const lp_field *white;
} LexicalSkip;
static bool skip_whitespace(void *ctx, const lp_id *id){
    const LexicalSkip *s=ctx;
    return couple_is_ws_id(s->t0,s->flags,s->white,id);
}

/* A run can yield more matches than there are vertices. The native
 * operation reports the actual cardinality even when the buffer is short. */
static size_t path_successors(lp_path p,const lp_id *phrase,size_t np,
                              LexicalSkip *skip, Followers *out,bool *reaches_end){
    size_t count=lp_path_follows_ex(p,phrase,np,skip ? skip_whitespace : NULL,skip,
                                    out->v,out->cap,reaches_end);
    if (count>out->cap) {
        lp_vec_reserve(out,count);
        count=lp_path_follows_ex(p,phrase,np,skip ? skip_whitespace : NULL,skip,
                                 out->v,out->cap,reaches_end);
    }
    return count;
}

typedef struct {
    int64 paths,runs;
    lp_idmap *counts;
} SuffixCounts;
typedef struct {
    const lp_id *ids,*witnesses;
    const int16 *tiers;
    int n,start,nwitnesses;
    SuffixCounts *suffix;
    lp_idmap *wanted;
    uint64 epoch;
    Followers out;
    MemoryContext owner,batch;
    Helds pending;
    size_t window,bytes;
} SuffixScan;

/* The shortest nonblank suffix is a necessary subset of every longer
 * suffix. Read its observation posting set once. Mark membership once per
 * path, then extend left until a necessary constituent is absent. */
static void count_suffixes(SuffixScan *scan, Datum path, int16 tier){
    Geo g=geo_of(path);
    ++scan->epoch;
    /* For a one-constituent suffix the membership walk already sees
     * every immediate successor. Keep runs compressed for that count. */
    int first=scan->start;
    bool single=first==scan->n-1, can_follow=!single;
    SuffixCounts *terminal=scan->suffix+first;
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
        SuffixCounts *s=scan->suffix+i;
        s->paths++;
        if (!can_follow) continue;
        size_t found=path_successors(g.p,scan->ids+i,(size_t)(scan->n-i),NULL,&scan->out,NULL);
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
        count_suffixes(scan,h->path,h->tier);
    }
    MemoryContextSwitchTo(old);
    MemoryContextReset(scan->batch);
    scan->pending.n=0;
    scan->bytes=0;
}

static void suffix_observation(const PgHolderHit *hit,void *context){
    SuffixScan *scan=context;
    if (!hit->path || hit->hub)
        ereport(ERROR,(errmsg("laplace_forward_suffix: incomplete observation scan")));
    if (!scan->nwitnesses) {
        CHECK_FOR_INTERRUPTS();
        count_suffixes(scan,hit->path,hit->tier);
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
    /* fan governs witness proof batches only. All observations contribute. */
    if (fan>0 && (uint64)fan<scan.window) scan.window=(size_t)fan;
    scan.batch=AllocSetContextCreate(scan.owner,"laplace suffix witnesses",ALLOCSET_DEFAULT_SIZES);
    for (int i=0;i<=start;i++) lp_idmap_put(scan.wanted,ids+i,NULL);
    lp_pg_holders_direct(ids+start,1,ids+start+1,n-start-1,false,floor,-1,2,0,0,suffix_observation,&scan);
    flush_suffixes(&scan);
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
                        lp_pg_holders_direct(ids + probe, 1, ids + i, np, true, (int16)floor, -1, 2, 0, 0, forward_seg_hit, &sctx);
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
                    size_t found=path_successors(g.p,ids+i,(size_t)np,NULL,&out,NULL);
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

/* ---------------------------------------------------------------- COUPLE, one coarse native operator
 * laplace_couple(occ, fan, refuse, shape, shape_n, keep): the coupling field of an admitted observation
 * (Sequence 20.2), in one call: bounded direct-AM indexed set access, zero SQL/SPI.
 *   strand       every claim holding an occurrence, refusals out before the fan (15.5): the claim's other end
 *   containment  every in-scope observation holding an occurrence (19.3)
 *   shape        the observed curves nearest the observation's own (19.6, 19.7): nominated by the GIN (what holds the
 *                occurrences) and the GiST (what lies nearest its centroid), each realized from its children's real
 *                coordinates and measured natively under the firmware's shape; the keep nearest, with their vertices
 * One row a response, its route kept apart (the field is typed state, not one scalar): route 0 strand, 1 containment,
 * 2 shape. occ: the occurrence it answers (1-based), 0 for shape. */
enum { ROUTE_STRAND = 0, ROUTE_CONTAIN = 1, ROUTE_SHAPE = 2 };
typedef struct { FunctionCallInfo fcinfo; Tuplestorestate *ts; TupleDesc td; Oid el; } Field;
static void emit(Field *f, const lp_id *id, int occ, int route, const lp_rating *r, const lp_id *via, const lp_id *rel, int tier, double distance, const lp_id *vert, int nvert){
    Datum o[11]; bool nl[11] = { 0 };
    o[0] = id_datum(id); o[1] = Int32GetDatum(occ); o[2] = Int16GetDatum(route);
    if (route == ROUTE_STRAND) { o[3] = Float8GetDatum(r->rating); o[4] = Float8GetDatum(r->deviation); o[5] = Float8GetDatum(r->volatility); o[6] = id_datum(via); o[7] = id_datum(rel); }
    else for (int k = 3; k <= 7; k++) { nl[k] = true; o[k] = 0; }
    o[8] = Int16GetDatum(tier);
    if (route == ROUTE_SHAPE) o[9] = Float8GetDatum(distance); else { nl[9] = true; o[9] = 0; }
    if (vert) o[10] = PointerGetDatum(id_array_of(f->el, vert, nvert)); else { nl[10] = true; o[10] = 0; }
    set_put(f->fcinfo, f->ts, f->td, o, nl);
    pfree(DatumGetPointer(o[0]));
    if (route==ROUTE_STRAND) { pfree(DatumGetPointer(o[6])); pfree(DatumGetPointer(o[7])); }
    if (vert) pfree(DatumGetPointer(o[10]));
}
/* An observed curve: the entity, its constituents, and its distance from the observation's own. */
typedef struct { lp_id id; lp_id *v; int nv; double d; } Curve;
static int by_distance(const void *a, const void *b){
    const Curve *x=a, *y=b;
    if (isfinite(x->d)!=isfinite(y->d)) return isfinite(x->d) ? -1 : 1;
    if (isfinite(x->d) && x->d!=y->d) return x->d < y->d ? -1 : 1;
    return memcmp(x->id.b,y->id.b,sizeof(lp_id));
}
typedef lp_vec(Curve) Curves;
/* Preserve the full trajectory. A PostgreSQL allocation failure must not
 * masquerade as an absent curve. */
static double *curve_scratch(const Curves *curves){
    size_t longest=1;
    for (size_t i=0;i<curves->n;i++) longest=Max(longest,(size_t)curves->v[i].nv);
    return palloc(sizeof(double)*4*longest);
}
static void nominate(Curves *cv, lp_idmap *seen, const lp_id *id, Datum path){
    bool fresh; lp_idmap_put(seen, id, &fresh); if (!fresh) return;
    Geo g = geo_of(path); size_t n=curve_length(g.p); if (n<2) { geo_free(&g); return; }
    Curve *c = lp_vec_add(cv); c->id = *id; c->v = palloc(sizeof(lp_id) * n); c->nv = (int)lp_path_expand(g.p, c->v, n);
    geo_free(&g);
}
static double measure(int shape, double shape_n, const double *a, size_t na, const double *b, size_t nb){
    switch (shape) {
        case 1: return lp_frechet4_outliers(a, na, b, nb, (unsigned)shape_n);
        case 2: { size_t s; double d = lp_dtw4(a, na, b, nb, &s); return s ? d / (double)s : d; }
        case 3: return (double)lp_edr4(a, na, b, nb, shape_n);
        case 4: return lp_frechet4_sub(a, na, b, nb, NULL, NULL);
        default: return nb > na ? lp_frechet4_sub(a, na, b, nb, NULL, NULL) : lp_frechet4(a, na, b, nb);
    }
}
/* A discarded curve already has keep distinct predecessors under the
 * total (distance, ID) order. It cannot enter the final prefix. Duplicates
 * arriving after a flush are rechecked against the retained IDs. */
typedef struct {
    Curves candidates;
    lp_idmap *seen;
    size_t measured, bytes, keep;
    int shape, npa;
    double shape_n, *pa;
    MemoryContext owner;
} ShapeSelection;

static void rank_shapes(ShapeSelection *s){
    Curves *cv=&s->candidates;
    if (cv->n<=s->measured) return;
    MemoryContext old=MemoryContextSwitchTo(s->owner);
    lp_idmap *coords=lp_idmap_sized(sizeof(PgCoord4));
    for (size_t i=s->measured;i<cv->n;i++)
        for (int j=0;j<cv->v[i].nv;j++) lp_idmap_put(coords,cv->v[i].v+j,NULL);
    lp_pg_coords_load(coords);
    double *b=curve_scratch(cv);
    for (size_t i=s->measured;i<cv->n;i++) {
        CHECK_FOR_INTERRUPTS();
        Curve *c=cv->v+i;
        size_t nb=lp_pg_curve_points(coords,c->v,(size_t)c->nv,b);
        c->d=nb<2 ? INFINITY : measure(s->shape,s->shape_n,s->pa,(size_t)s->npa,b,nb);
    }
    pfree(b);
    lp_idmap_free(coords);
    lp_sort(cv->v,cv->n,sizeof(Curve),by_distance);
    lp_idmap_free(s->seen);
    s->seen=lp_idmap_new();
    size_t n=0;
    while (n<cv->n && n<s->keep && isfinite(cv->v[n].d)) {
        lp_idmap_put(s->seen,&cv->v[n].id,NULL);
        n++;
    }
    for (size_t i=n;i<cv->n;i++) pfree(cv->v[i].v);
    cv->n=s->measured=n;
    s->bytes=0;
    MemoryContextSwitchTo(old);
}

static void consider_shape(ShapeSelection *s,const lp_id *id,Datum path){
    if (s->npa<2) return;
    MemoryContext old=MemoryContextSwitchTo(s->owner);
    size_t before=s->candidates.n;
    nominate(&s->candidates,s->seen,id,path);
    if (s->candidates.n>before) {
        s->bytes+=sizeof(Curve)+(sizeof(lp_id)+sizeof(PgCoord4))*(size_t)s->candidates.v[before].nv;
        if (s->bytes>=(size_t)work_mem*1024) rank_shapes(s);
    }
    MemoryContextSwitchTo(old);
}

typedef struct { Field *f; const lp_id *occ; int nocc; } StrandCollect;
static void couple_strand_hit(const PgClaimHit *hit, void *context){
    StrandCollect *c=context;
    int idx=(int)hit->i-1;
    if (idx<0 || idx>=c->nocc || !hit->path)
        elog(ERROR,"laplace_couple: missing ranked strand");
    Geo g=geo_of(hit->path);
    lp_claim_parts claim;
    if (!lp_claim_decode(g.p,&claim)) elog(ERROR,"laplace_couple: invalid ranked strand");
    lp_id ends[]={claim.subj,claim.obj};
    int other=lp_tuple_other(ends,lengthof(ends),&c->occ[idx]);
    if (other<0) elog(ERROR,"laplace_couple: ranked strand has no other endpoint");
    lp_rating rt={hit->rating,hit->deviation,hit->volatility};
    emit(c->f,&ends[other],idx+1,ROUTE_STRAND,&rt,&c->occ[idx],
         claim.has_relation ? &claim.rel : &c->occ[idx],0,0.0,NULL,0);
    geo_free(&g);
}

typedef struct {
    Field *f;
    const int *orig_idx;
    int group_n;
    ShapeSelection *selection;
    const lp_id *witnesses, *exclude;
    int nwitnesses;
    Helds pending;
    lp_vec(int) ord;
    MemoryContext owner, batch;
    size_t bytes;
    const lp_id *occ;
    int nocc;
    const bool *layout;
    lp_idmap *projected;
} ContainCollect;

static void admit_container(ContainCollect *c, const Held *h, int ord){
    emit(c->f,&h->entity,ord,ROUTE_CONTAIN,NULL,NULL,NULL,h->tier,0.0,NULL,0);
    if (c->selection) consider_shape(c->selection,&h->entity,h->path);
    if (c->projected) {
        bool first=false;
        lp_idmap_put(c->projected,&h->entity,&first);
        if (!first) return;
        Geo g=geo_of(h->path);
        for (int i=0;i<c->nocc;i++) {
            if (c->layout[i] && lp_path_holds(g.p,c->occ+i,1,true))
                emit(c->f,&h->entity,i+1,ROUTE_CONTAIN,NULL,NULL,NULL,h->tier,0.0,NULL,0);
        }
        geo_free(&g);
    }
}

static void flush_containers(ContainCollect *c){
    size_t n=c->pending.n;
    if (!n) return;
    MemoryContext old=MemoryContextSwitchTo(c->batch);
    lp_id *ids=palloc_array(lp_id,n);
    bool *allowed=palloc_array(bool,n);
    for (size_t i=0;i<n;i++) ids[i]=c->pending.v[i].entity;
    lp_pg_filter_witness_entities(ids,n,c->witnesses,c->nwitnesses,allowed);
    MemoryContextSwitchTo(c->owner);
    for (size_t i=0;i<n;i++) if (allowed[i]) admit_container(c,c->pending.v+i,c->ord.v[i]);
    c->pending.n=c->ord.n=c->bytes=0;
    MemoryContextSwitchTo(old);
    MemoryContextReset(c->batch);
}

static void couple_contain_hit(const PgHolderHit *hit, void *context){
    ContainCollect *c=context;
    int64 idx=hit->ordinal-1;
    if (hit->hub || !hit->path || idx<0 || idx>=c->group_n)
        elog(ERROR,"laplace_couple: incomplete observation scan");
    if (c->exclude && lp_id_eq(&hit->entity,c->exclude)) return;
    int ord=c->orig_idx[idx]+1;
    Held h={hit->entity,hit->path,hit->tier};
    MemoryContext old=MemoryContextSwitchTo(c->owner);
    if (!c->nwitnesses) admit_container(c,&h,ord);
    else {
        /* The window bounds retained proof inputs only. Every batch and the
         * final partial batch pass through exactly the same scope check. */
        if (c->selection || c->projected) {
            MemoryContextSwitchTo(c->batch);
            struct varlena *copy=PG_DETOAST_DATUM_COPY(hit->path);
            h.path=PointerGetDatum(copy);
            c->bytes+=VARSIZE(copy);
            MemoryContextSwitchTo(c->owner);
        } else h.path=0;
        lp_push(&c->pending,h);
        lp_push(&c->ord,ord);
        if (c->pending.n>=frontier_window_ids() || c->bytes>=(size_t)work_mem*1024)
            flush_containers(c);
    }
    MemoryContextSwitchTo(old);
}
static void couple_knn_path(const lp_id *id, Datum path, Datum mask, void *context){
    (void)mask;
    if (path) consider_shape(context,id,path);
}
PG_FUNCTION_INFO_V1(laplace_couple);
Datum laplace_couple(PG_FUNCTION_ARGS){
    Field f = { fcinfo, NULL, NULL, InvalidOid }; f.ts = set_begin(fcinfo, "laplace_couple", &f.td);
    for (int a = 0; a <= 5; a++) if (PG_ARGISNULL(a)) PG_RETURN_NULL();
    bool has_scope = PG_NARGS() > 6 && !PG_ARGISNULL(6);
    lp_id *witnesses = NULL; int nwitnesses = 0;
    if (has_scope) {
        witnesses = ids_of(PG_GETARG_ARRAYTYPE_P(6), &nwitnesses);
        if (!nwitnesses) { pfree(witnesses); PG_RETURN_NULL(); }
    }
    Oid idarr = get_fn_expr_argtype(fcinfo->flinfo, 0); f.el = get_element_type(idarr);
    int nocc; lp_id *occ = ids_of(PG_GETARG_ARRAYTYPE_P(0), &nocc);
    int64 fan = PG_GETARG_INT64(1);
    int nrefuse; lp_id *refuse = ids_of(PG_GETARG_ARRAYTYPE_P(2), &nrefuse);
    int16 shape = PG_GETARG_INT16(3); double shape_n = PG_GETARG_FLOAT8(4); int32 keep = PG_GETARG_INT32(5);
    if (fan<0 || keep<0 || shape < -1 || shape > 4)
        ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),errmsg("laplace_couple: invalid fan, keep or shape")));
    if (PG_NARGS()>7 && PG_ARGISNULL(7))
        ereport(ERROR,(errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),errmsg("laplace_couple: k is required")));
    double k=PG_NARGS()>7 ? PG_GETARG_FLOAT8(7) : 2.0;
    if (!isfinite(k)) ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),errmsg("laplace_couple: nonfinite k")));
    const lp_id *exclude=PG_NARGS()>8 && !PG_ARGISNULL(8) ? (const lp_id *)PG_GETARG_POINTER(8) : NULL;
    if (!fan) PG_RETURN_NULL();
    /* Web 15.5: shared endpoint rank across directions. A higher degree
     * cannot invalidate already qualified strands. The legacy overloads
     * use the same confidence as claims_each. Engine provides firmware k. */
    if (nocc>0) {
        StrandCollect sc={&f,occ,nocc};
        PgEdgeQuery q={.strand=true,.k=k,.exclude_target=exclude,.refuse=refuse,.nrefuse=nrefuse,
            .scoped=has_scope,.witnesses=witnesses,.nwitnesses=nwitnesses,.idarr=idarr};
        lp_pg_ranked_edges(occ,nocc,fan,&q,couple_strand_hit,&sc);
    }
    pfree(refuse);
    /* containment: what holds each occurrence, the paths kept as the shape's GIN nominations */
    ShapeSelection selection={.shape=shape,.shape_n=shape_n,.keep=(size_t)keep,.owner=CurrentMemoryContext};
    double cen[4]={0};
    bool *layout=NULL;
    if (shape >= 0 && keep > 0 && nocc > 0) {
        /* the observation's own curve, and its salience-weighted centroid for the GiST */
        PgSalience *sal = palloc(sizeof(PgSalience) * (size_t)nocc);
        lp_pg_salience(occ, nocc, has_scope ? witnesses : NULL, has_scope ? nwitnesses : 0, sal);
        lp_idmap *oc = lp_idmap_sized(sizeof(PgCoord4)); for (int i = 0; i < nocc; i++) lp_idmap_put(oc, &occ[i], NULL); lp_pg_coords_load(oc);
        double *pa = palloc(sizeof(double) * 4 * (size_t)nocc), wsum = 0.0; int npa = 0;
        for (int i = 0; i < nocc; i++) {
            const PgCoord4 *c = lp_idmap_lookup(oc, &occ[i]);
            if (c && c->has) {
                memcpy(pa + 4 * npa++, c->x, 32);
                double w = sal[i].salience;
                if (w > 0.0) {
                    for (int k = 0; k < 4; k++) cen[k] += w * c->x[k];
                    wsum += w;
                }
            }
        }
        lp_idmap_free(oc);
        /* Pull 19.11: in a weighted query a separator has exactly zero
         * topical weight. It remains in the curve and is projected at
         * every matching ordinal of each nominated observation. A holder
         * sharing only layout cannot ground a content match. An all-layout
         * query or a raw containment read has no such restriction. */
        if (wsum>0.0) {
            for (int i=0;i<nocc;i++) if (sal[i].layout) {
                if (!layout) layout=palloc0_array(bool,nocc);
                layout[i]=true;
            }
        }
        pfree(sal);
        if (wsum > 0.0) {
            for (int k = 0; k < 4; k++) cen[k] /= wsum;
        } else {
            for (int i = 0; i < npa; i++) for (int k = 0; k < 4; k++) cen[k] += pa[4 * i + k] / npa;
        }
        selection.pa=pa;
        selection.npa=npa;
        selection.seen=lp_idmap_new();
    }
    int16 max_occ_tier = 0;
    if (nocc > 0) {
        int16 *occ_tier = palloc(sizeof(int16) * (size_t)nocc);
        lp_pg_lookup_entity_tiers(occ, (size_t)nocc, occ_tier);
        for (int i = 0; i < nocc; i++) if (occ_tier[i] > max_occ_tier) max_occ_tier = occ_tier[i];
        lp_idmap *projected=layout?lp_idmap_new():NULL;
        bool *done = palloc0(sizeof(bool) * (size_t)nocc);
        if (layout) memcpy(done,layout,(size_t)nocc*sizeof(bool));
        lp_id *g_ids = palloc(sizeof(lp_id) * (size_t)nocc);
        int *g_orig = palloc(sizeof(int) * (size_t)nocc);
        MemoryContext cctx = has_scope ? AllocSetContextCreate(CurrentMemoryContext, "couple contain scope", ALLOCSET_DEFAULT_SIZES) : NULL;
        for (int i = 0; i < nocc; i++) {
            if (done[i] || occ_tier[i] < 0) continue;
            int16 t = occ_tier[i];
            int gn = 0;
            for (int j = i; j < nocc; j++) {
                if (!done[j] && occ_tier[j] == t) {
                    done[j] = true;
                    g_ids[gn] = occ[j];
                    g_orig[gn] = j;
                    gn++;
                }
            }
            ContainCollect cc={.f=&f,.orig_idx=g_orig,.group_n=gn,.selection=selection.npa>=2?&selection:NULL,
                .witnesses=witnesses,.nwitnesses=nwitnesses,.exclude=exclude,
                .owner=CurrentMemoryContext,.batch=cctx,.occ=occ,.nocc=nocc,.layout=layout,.projected=projected};
            lp_pg_holders_direct(g_ids,gn,NULL,0,true,t,-1,2,0,0,couple_contain_hit,&cc);
            flush_containers(&cc);
            lp_vec_free(&cc.pending); lp_vec_free(&cc.ord);
        }
        if (cctx) MemoryContextDelete(cctx);
        lp_idmap_free(projected);
        if (layout) pfree(layout);
        pfree(g_orig); pfree(g_ids); pfree(done); pfree(occ_tier);
    }
    if (selection.npa>=2) {
        /* the GiST's nominations: what lies nearest the centroid, at a tier that composes */
        if (fan>PG_INT32_MAX)
            ereport(ERROR,(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),errmsg("laplace_couple: GiST nomination count exceeds int32")));
        PgKnnHit *hits=palloc_array(PgKnnHit,(int)fan);
        int16 knn_min=Max(max_occ_tier,3);
        int16 knn_max=max_occ_tier==PG_INT16_MAX ? PG_INT16_MAX : max_occ_tier+1;
        int nk=lp_pg_knn4d_scoped(cen,(int)fan,knn_min,max_occ_tier>=3,knn_max,
                                  exclude,witnesses,nwitnesses,hits);
        if (nk>0) {
            lp_id *knn_ids=palloc_array(lp_id,nk);
            for (int i=0;i<nk;i++) {
                knn_ids[i]=hits[i].id;
                pfree(DatumGetPointer(hits[i].coord));
            }
            lp_pg_lookup_paths(knn_ids,(size_t)nk,false,couple_knn_path,&selection);
            pfree(knn_ids);
        }
        pfree(hits);
        rank_shapes(&selection);
        for (size_t i=0;i<selection.candidates.n;i++) {
            Curve *c=selection.candidates.v+i;
            emit(&f,&c->id,0,ROUTE_SHAPE,NULL,NULL,NULL,0,c->d,c->v,c->nv);
            pfree(c->v);
        }
    }
    if (selection.pa) pfree(selection.pa);
    lp_idmap_free(selection.seen);
    lp_vec_free(&selection.candidates);
    if (witnesses) pfree(witnesses);
    pfree(occ);
    PG_RETURN_NULL();
}

/* ---------------------------------------------------------------- CURVES, the shape a trajectory realizes
 * laplace_curves(ids): each entity's realized curve, the LINESTRING ZM through its constituents' real coordinates in
 * path order, every repetition kept, as COUPLE realizes the curves it measures (at least two constituents, a missing
 * coordinate invalidates the curve). The curve is what the shape measures (laplace_frechet4d, laplace_hausdorff4d,
 * laplace_dtw4d, laplace_edr4d) are given; the packed path's carrier doubles are identity, never shape. One row an
 * input occurrence, in input order; curve_ewkb is null for an atom, an absent entity, or fewer than two realized
 * vertices. */
typedef struct { lp_id *v; int nv; } CurveSlot;
typedef struct { lp_idmap *slots; MemoryContext keep; } CurveRead;
static void curve_path(const lp_id *id, Datum path, Datum mask, void *context){
    (void)mask; CurveRead *r = context; CurveSlot *s = lp_idmap_lookup(r->slots, id); if (!s || s->v) return;
    Geo g = geo_of(path); size_t n=curve_length(g.p); if (n<2) { geo_free(&g); return; }
    MemoryContext previous = MemoryContextSwitchTo(r->keep);
    s->v = palloc(sizeof(lp_id) * n); s->nv = (int)lp_path_expand(g.p, s->v, n);
    geo_free(&g);
    MemoryContextSwitchTo(previous);
}
PG_FUNCTION_INFO_V1(laplace_curves);
Datum laplace_curves(PG_FUNCTION_ARGS){
    TupleDesc td; Tuplestorestate *ts = set_begin(fcinfo, "laplace_curves", &td);
    int n; lp_id *ids = ids_of(PG_GETARG_ARRAYTYPE_P(0), &n);
    CurveRead r = { lp_idmap_sized(sizeof(CurveSlot)), CurrentMemoryContext };
    for (int i = 0; i < n; i++) lp_idmap_put(r.slots, &ids[i], NULL);
    lp_pg_lookup_paths(lp_idmap_keys(r.slots), lp_idmap_count(r.slots), false, curve_path, &r);
    lp_idmap *kc = lp_idmap_sized(sizeof(PgCoord4)); size_t most = 0;
    for (size_t s = 0; s < lp_idmap_count(r.slots); s++) { CurveSlot *c = lp_idmap_at(r.slots, s);
        for (int k = 0; k < c->nv; k++) lp_idmap_put(kc, &c->v[k], NULL); if ((size_t)c->nv > most) most = (size_t)c->nv; }
    lp_pg_coords_load(kc);
    double *b = palloc(sizeof(double) * 4 * (most ? most : 1));
    for (int i = 0; i < n; i++) {
        const CurveSlot *c = lp_idmap_lookup(r.slots, &ids[i]); int nb = 0;
        if (c) nb = (int)lp_pg_curve_points(kc, c->v, (size_t)c->nv, b);
        Datum o[3]; bool nl[3] = { false, false, nb < 2 };
        o[0] = Int64GetDatum((int64)i + 1); o[1] = id_datum(&ids[i]); o[2] = (Datum)0;
        if (nb >= 2) { size_t need = lp_ewkb_line_zm(b, (size_t)nb, NULL, NULL, 0); bytea *e = palloc(VARHDRSZ + need); SET_VARSIZE(e, VARHDRSZ + need);
            if (lp_ewkb_line_zm(b, (size_t)nb, NULL, (uint8 *)VARDATA(e), need) != need) ereport(ERROR, (errmsg("laplace_curves: curve encoding failed")));
            o[2] = PointerGetDatum(e); }
        set_put(fcinfo, ts, td, o, nl);
    }
    pfree(b); lp_idmap_free(kc); lp_idmap_free(r.slots); pfree(ids);
    PG_RETURN_NULL();
}

/* ---------------------------------------------------------------- batched pair roles (pull_degrees.c roles_of) */
typedef struct { lp_id entity; Datum path; } RoleHit;
typedef lp_vec(RoleHit) RoleHitVec;
typedef struct { lp_id a, b; bool solved; } UniqueRolePair;
typedef struct {
    RoleHitVec *pair_hits;
    const size_t *slot_u;
    lp_idmap **slot_seen;
    int nslots;
    MemoryContext ctx;
} RoleBatchCollect;

static void role_batch_hit(const PgHolderHit *hit, void *context){
    RoleBatchCollect *c = context;
    /* There is no completeness column in the role API. An over-budget
     * pair cannot be represented by zero votes without changing the winner. */
    if (hit->hub) ereport(ERROR,(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
        errmsg("laplace_roles_of: fan cannot cover every matching observation"),
        errhint("Use NULL fan for the complete evidence set.")));
    if (!hit->path) elog(ERROR,"laplace_roles_of: missing observation path");
    if (hit->ordinal < 1 || hit->ordinal > (int64)c->nslots) return;
    int slot = (int)(hit->ordinal - 1);
    if (!c->slot_seen[slot]) c->slot_seen[slot] = lp_idmap_new();
    bool fresh;
    lp_idmap_get(c->slot_seen[slot], &hit->entity, &fresh);
    if (!fresh) return;
    MemoryContext old = MemoryContextSwitchTo(c->ctx);
    RoleHit rh = { hit->entity, PointerGetDatum(PG_DETOAST_DATUM_COPY(hit->path)) };
    lp_push(&c->pair_hits[c->slot_u[slot]], rh);
    MemoryContextSwitchTo(old);
}

static void role_run_batch(const lp_id *partners, const size_t *slot_u, int nslots,
                           const lp_id *anchor, int nanchor, int64 fan, int16 kinds,
                           RoleHitVec *pair_hits, MemoryContext pairctx)
{
    lp_idmap **slot_seen = palloc0(sizeof(lp_idmap *) * (size_t)nslots);
    RoleBatchCollect c = { pair_hits, slot_u, slot_seen, nslots, pairctx };
    PG_TRY(); {
        lp_pg_holders_direct(partners, nslots, anchor, nanchor, true, -1, fan, kinds, 0, 0, role_batch_hit, &c);
    } PG_FINALLY(); {
        for (int i = 0; i < nslots; i++)
            if (slot_seen[i]) lp_idmap_free(slot_seen[i]);
        pfree(slot_seen);
    } PG_END_TRY();
}

PG_FUNCTION_INFO_V1(laplace_roles_of);
Datum laplace_roles_of(PG_FUNCTION_ARGS){
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_roles_of", &td);
    if (PG_ARGISNULL(0) || PG_ARGISNULL(1)) PG_RETURN_NULL();
    int nl_count = 0, nr_count = 0;
    lp_id *left = ids_of(PG_GETARG_ARRAYTYPE_P(0), &nl_count);
    lp_id *right = ids_of(PG_GETARG_ARRAYTYPE_P(1), &nr_count);
    int64 fan = PG_ARGISNULL(2) ? -1 : PG_GETARG_INT64(2);
    int16 kinds = (PG_NARGS() > 3 && !PG_ARGISNULL(3)) ? PG_GETARG_INT16(3) : 3;
    if (kinds < 1 || kinds > 3) {
        pfree(left); pfree(right);
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE), errmsg("laplace_roles_of: invalid kinds")));
    }
    if (nl_count != nr_count) {
        pfree(left); pfree(right);
        ereport(ERROR, (errcode(ERRCODE_ARRAY_SUBSCRIPT_ERROR), errmsg("laplace_roles_of: left and right arrays must match length")));
    }
    if (nl_count <= 0) { pfree(left); pfree(right); PG_RETURN_NULL(); }

    MemoryContext pairctx = AllocSetContextCreate(CurrentMemoryContext, "laplace_roles_of", ALLOCSET_DEFAULT_SIZES);
    lp_strmap *pair_map = lp_strmap_sized(sizeof(size_t));
    size_t *input_to_u = palloc(sizeof(size_t) * (size_t)nl_count);
    UniqueRolePair *upairs = palloc(sizeof(UniqueRolePair) * (size_t)nl_count);
    size_t nu = 0;
    for (int k = 0; k < nl_count; k++) {
        lp_id pair[2] = { left[k], right[k] };
        if (lp_id_cmp(&pair[0], &pair[1]) > 0) { lp_id tmp = pair[0]; pair[0] = pair[1]; pair[1] = tmp; }
        bool fresh;
        size_t *slot = lp_strmap_get(pair_map, pair, sizeof pair, &fresh);
        if (fresh) {
            *slot = nu;
            upairs[nu].a = pair[0];
            upairs[nu].b = pair[1];
            upairs[nu].solved = false;
            nu++;
        }
        input_to_u[k] = *slot;
    }
    lp_strmap_free(pair_map);

    RoleHitVec *pair_hits = palloc0(sizeof(RoleHitVec) * nu);
    lp_id *batch_ids = palloc(sizeof(lp_id) * nu);
    size_t *batch_u = palloc(sizeof(size_t) * nu);
    lp_idmap *deg_map = lp_idmap_sized(sizeof(int32));

    PG_TRY(); {
        /* Pass 1: batch all self-pairs (a == b) into a single GIN scan. */
        int ns = 0;
        size_t remaining = 0;
        for (size_t u = 0; u < nu; u++) {
            if (lp_id_eq(&upairs[u].a, &upairs[u].b)) {
                batch_ids[ns] = upairs[u].a;
                batch_u[ns] = u;
                upairs[u].solved = true;
                ns++;
            } else {
                remaining++;
            }
        }
        if (ns > 0)
            role_run_batch(batch_ids, batch_u, ns, NULL, 0, fan, kinds, pair_hits, pairctx);

        /* Pass 2: greedily group remaining distinct pairs by shared anchor so each
         * anchor's partners are resolved in a single GIN intersection scan. */
        while (remaining > 0) {
            CHECK_FOR_INTERRUPTS();
            lp_idmap_clear(deg_map);
            lp_id best_anchor = upairs[0].a;
            int32 best_deg = 0;
            for (size_t u = 0; u < nu; u++) {
                if (upairs[u].solved) continue;
                bool fresh;
                int32 *da = lp_idmap_get(deg_map, &upairs[u].a, &fresh);
                *da = fresh ? 1 : (*da + 1);
                if (*da > best_deg) { best_deg = *da; best_anchor = upairs[u].a; }
                int32 *db = lp_idmap_get(deg_map, &upairs[u].b, &fresh);
                *db = fresh ? 1 : (*db + 1);
                if (*db > best_deg) { best_deg = *db; best_anchor = upairs[u].b; }
            }
            int m = 0;
            for (size_t u = 0; u < nu; u++) {
                if (upairs[u].solved) continue;
                if (lp_id_eq(&upairs[u].a, &best_anchor)) {
                    batch_ids[m] = upairs[u].b;
                    batch_u[m] = u;
                    upairs[u].solved = true;
                    m++;
                } else if (lp_id_eq(&upairs[u].b, &best_anchor)) {
                    batch_ids[m] = upairs[u].a;
                    batch_u[m] = u;
                    upairs[u].solved = true;
                    m++;
                }
            }
            remaining -= (size_t)m;
            role_run_batch(batch_ids, batch_u, m, &best_anchor, 1, fan, kinds, pair_hits, pairctx);
        }

        for (int k = 0; k < nl_count; k++) {
            const RoleHitVec *hv = &pair_hits[input_to_u[k]];
            for (size_t i = 0; i < hv->n; i++) {
                const RoleHit *rh = &hv->v[i];
                Datum o[3] = { Int64GetDatum((int64)k + 1), id_datum(&rh->entity), rh->path };
                bool nl[3] = { false, false, false };
                set_put(fcinfo, ts, td, o, nl);
                pfree(DatumGetPointer(o[1]));
            }
        }
    } PG_FINALLY(); {
        for (size_t u = 0; u < nu; u++) lp_vec_free(&pair_hits[u]);
        pfree(pair_hits);
        pfree(batch_ids);
        pfree(batch_u);
        pfree(upairs);
        pfree(input_to_u);
        lp_idmap_free(deg_map);
        MemoryContextDelete(pairctx);
        pfree(left); pfree(right);
    } PG_END_TRY();
    PG_RETURN_NULL();
}

/* ---------------------------------------------------------------- multi-tier upward multiplicity closure (fills.c) */
typedef struct { int64 times; int16 tier; int32 level; } FillsAcc;
typedef struct {
    lp_idmap *front;
    const int16 *front_tiers;
    int32 level;
    lp_idmap *level_seen;
    lp_idmap *acc;        /* lp_id -> FillsAcc */
    lp_idmap *next_delta; /* lp_id -> int64 */
} FillsClosureCtx;

static inline int64 sat_mul_i64(int64 a, uint64_t b){
    if (a <= 0 || b == 0) return 0;
    if (b > (uint64_t)(PG_INT64_MAX / a)) return PG_INT64_MAX;
    return a * (int64)b;
}
static inline int64 sat_add_i64(int64 a, int64 b){
    if (a > PG_INT64_MAX - b) return PG_INT64_MAX;
    return a + b;
}

static void fills_closure_hit(const PgHolderHit *hit, void *context){
    FillsClosureCtx *c = context;
    if (hit->hub || !hit->path) return;
    bool fresh_lvl;
    lp_idmap_get(c->level_seen, &hit->entity, &fresh_lvl);
    if (!fresh_lvl) return;

    Geo g = geo_of(hit->path);
    int64 gain=0;
    for (size_t k=0;k<g.p.n;k++) {
        lp_id part=lp_path_id(g.p,k);
        int64 i=lp_idmap_find(c->front,&part);
        if (i<0 || (c->front_tiers[i]>=0 && hit->tier<=c->front_tiers[i])) continue;
        int64 delta=*(int64 *)lp_idmap_at(c->front,(size_t)i);
        gain=sat_add_i64(gain,sat_mul_i64(delta,lp_path_run(g.p,k)));
    }
    geo_free(&g);
    if (gain <= 0) return;

    bool fresh;
    FillsAcc *acc = lp_idmap_get(c->acc, &hit->entity, &fresh);
    if (fresh) *acc = (FillsAcc){ gain, hit->tier, c->level };
    else {
        acc->times = sat_add_i64(acc->times, gain);
        if (hit->tier > acc->tier) acc->tier = hit->tier;
    }
    int64 *nd = lp_idmap_get(c->next_delta, &hit->entity, &fresh);
    *nd = fresh ? gain : sat_add_i64(*nd, gain);
}

PG_FUNCTION_INFO_V1(laplace_fills_closure);
Datum laplace_fills_closure(PG_FUNCTION_ARGS){
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_fills_closure", &td);
    if (PG_ARGISNULL(0)) PG_RETURN_NULL();
    int n = 0; lp_id *seeds = ids_of(PG_GETARG_ARRAYTYPE_P(0), &n);
    if (n <= 0) { pfree(seeds); PG_RETURN_NULL(); }

    int64 *seed_times = NULL;
    if (PG_NARGS() > 1 && !PG_ARGISNULL(1)) {
        ArrayType *ta = PG_GETARG_ARRAYTYPE_P(1);
        Datum *td_vals; bool *td_null; int ntimes = 0;
        deconstruct_array(ta, INT8OID, 8, FLOAT8PASSBYVAL, TYPALIGN_DOUBLE, &td_vals, &td_null, &ntimes);
        if (ntimes != n) {
            pfree(td_vals); pfree(td_null); pfree(seeds);
            ereport(ERROR, (errcode(ERRCODE_ARRAY_SUBSCRIPT_ERROR), errmsg("laplace_fills_closure: seeds and seed_times must match length")));
        }
        seed_times = palloc(sizeof(int64) * (size_t)n);
        for (int i = 0; i < n; i++) seed_times[i] = td_null[i] ? 0 : DatumGetInt64(td_vals[i]);
        pfree(td_vals); pfree(td_null);
    }
    int32 max_levels = (PG_NARGS() > 2 && !PG_ARGISNULL(2)) ? PG_GETARG_INT32(2) : 64;
    if (max_levels < 1) max_levels = 1;

    lp_idmap *acc = lp_idmap_sized(sizeof(FillsAcc));
    lp_idmap *front = lp_idmap_sized(sizeof(int64));
    lp_idmap *next = lp_idmap_sized(sizeof(int64));
    lp_idmap *level_seen = lp_idmap_new();

    PG_TRY(); {
        for (int i = 0; i < n; i++) {
            int64 w = seed_times ? seed_times[i] : 1;
            if (w <= 0) continue;
            bool fresh;
            int64 *cur = lp_idmap_get(front, seeds + i, &fresh);
            *cur = fresh ? w : sat_add_i64(*cur, w);
        }
        for (int32 lvl = 1; lvl <= max_levels && lp_idmap_count(front) > 0; lvl++) {
            CHECK_FOR_INTERRUPTS();
            size_t nf = lp_idmap_count(front);
            const lp_id *fids = lp_idmap_keys(front);
            int16 *ftiers = palloc(sizeof(int16) * nf);
            if (nf>PG_INT32_MAX) ereport(ERROR,(errmsg("laplace_fills_closure: frontier exceeds GIN ordinal range")));
            lp_pg_lookup_entity_tiers(fids, nf, ftiers);
            int16 min_tier = INT16_MAX;
            for (size_t i = 0; i < nf; i++) {
                if (ftiers[i] >= 0 && ftiers[i] < min_tier) min_tier = ftiers[i];
            }
            if (min_tier != INT16_MAX) {
                lp_idmap_clear(next);
                lp_idmap_clear(level_seen);
                FillsClosureCtx ctx = { front, ftiers, lvl, level_seen, acc, next };
                lp_pg_holders_direct(fids, (int)nf, NULL, 0, false, min_tier, -1, 3, 0, 0, fills_closure_hit, &ctx);
                lp_idmap *previous=front; front=next; next=previous;
            } else {
                lp_idmap_clear(front);
            }
            pfree(ftiers);
        }
        for (size_t i = 0; i < lp_idmap_count(acc); i++) {
            const FillsAcc *a = lp_idmap_at(acc, i);
            Datum o[4] = {
                id_datum(lp_idmap_key(acc, i)),
                Int64GetDatum(a->times),
                Int16GetDatum(a->tier),
                Int32GetDatum(a->level)
            };
            bool nl[4] = { false, false, false, false };
            set_put(fcinfo, ts, td, o, nl);
            pfree(DatumGetPointer(o[0]));
        }
    } PG_FINALLY(); {
        lp_idmap_free(acc); lp_idmap_free(front);
        lp_idmap_free(next); lp_idmap_free(level_seen);
        if (seed_times) pfree(seed_times);
        pfree(seeds);
    } PG_END_TRY();
    PG_RETURN_NULL();
}

/* ---------------------------------------------------------------- zero-SPI completions & branch continuations
 * Uses UAX #29 segmentation + physicality branch inspection + sub-trajectory 4D Fréchet (lp_frechet4_sub) + salience
 * coupling inside PostgreSQL shared buffers, eliminating C# inline SQL CTE pyramids and ASCII space hacks. */
typedef struct {
    lp_id id;
    int32 best_span;
    int64 total_times;
    int64 total_paths;
} CompAcc;

static bool is_ili_str_local(const char *s, int len){
    if (len < 2 || s[0] != 'i') return false;
    for (int i = 1; i < len; i++) if (s[i] < '0' || s[i] > '9') return false;
    return true;
}

static bool is_blank_str_local(const char *s, int len){
    for (int i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c > 0x20u) return false;
    }
    return true;
}

static void comp_accum(lp_idmap *acc, const lp_id *id, int32 span, int64 times, int64 paths){
    bool fresh = false;
    CompAcc *a = lp_idmap_get(acc, id, &fresh);
    if (fresh) {
        a->id = *id;
        a->best_span = span;
        a->total_times = times;
        a->total_paths = paths;
    } else {
        if (span > a->best_span) a->best_span = span;
        a->total_times = sat_add_i64(a->total_times, times);
        a->total_paths = sat_add_i64(a->total_paths, paths);
    }
}

typedef struct {
    const lp_id *anchors;
    int nanchors;
    lp_idmap *by_target; /* target -> number of distinct anchors */
    lp_idmap *score_sum; /* target -> double */
    lp_idmap *pairs;
} CompCoupleCtx;

static void comp_couple_hit(const PgClaimHit *hit, void *context){
    CompCoupleCtx *c = context;
    int idx = (int)hit->i - 1;
    if (idx<0 || idx>=c->nanchors || !hit->path) return;
    Geo g=geo_of(hit->path);
    if (g.p.n<2) { geo_free(&g); return; }
    lp_id part[]={lp_path_id(g.p,0),lp_path_id(g.p,g.p.n-1)};
    geo_free(&g);
    int other=lp_tuple_other(part,2,&c->anchors[idx]);
    if (other<0) return;
    lp_rating rt = { hit->rating, hit->deviation, hit->volatility };
    double conf = lp_confidence(&rt, 2.0);
    if (conf < 0.05) conf = 0.05;
    lp_id pair[2]={c->anchors[idx],part[other]},key;
    lp_id_compose(pair,2,&key);
    bool fresh;
    lp_idmap_put(c->pairs,&key,&fresh);
    if (fresh) (*(int *)lp_idmap_get(c->by_target,&part[other],NULL))++;
    *(double *)lp_idmap_get(c->score_sum, &part[other], NULL) += conf;
}

static int cmp_comp_acc(const void *pa, const void *pb){
    const CompAcc *a = pa, *b = pb;
    if (a->best_span != b->best_span) return a->best_span > b->best_span ? -1 : 1;
    if (a->total_times != b->total_times) return a->total_times > b->total_times ? -1 : 1;
    if (a->total_paths != b->total_paths) return a->total_paths > b->total_paths ? -1 : 1;
    return memcmp(a->id.b, b->id.b, sizeof(lp_id));
}

/* Downward branch inspection helper: extracts the leading non-whitespace constituent of a higher-tier sibling. */
typedef struct {
    const lp_tier0_record *t0;
    const lp_layout *fl;
    const lp_field *ws_f;
    lp_idmap *first_word;
} SiblingLeadCtx;

static void sibling_lead_visit(const lp_id *id, Datum path, Datum mask, void *context){
    (void)mask;
    SiblingLeadCtx *c = context;
    if (!path) return;
    Geo g = geo_of(path);
    for (size_t k=0;k<g.p.n;k++) {
        lp_id word=lp_path_id(g.p,k);
        if (!couple_is_ws_id(c->t0,c->fl,c->ws_f,&word)) {
            bool fresh=false;
            lp_id *dst=lp_idmap_get(c->first_word,id,&fresh);
            if (fresh) *dst=word;
            break;
        }
    }
    geo_free(&g);
}

/* Inspect suffix + multi-tier upward/downward physicality continuations + sub-trajectory 4D Fréchet for ids[0..n-1]. */
static void collect_continuations_native(const lp_id *ids, int n, int64 fan, bool include_coupled,
                                         MemoryContext work_ctx, lp_idmap *acc){
    if (n <= 0) return;
    const lp_tier0_record *t0 = lp_pg_tier0();
    const lp_layout *fl = lp_pg_flags();
    const lp_field *ws_f = fl ? lp_flags_field(fl, "White_Space") : NULL;

    int16 *tier = palloc(sizeof(int16) * (size_t)n);
    for (int i = 0; i < n; i++) tier[i] = -1;
    lp_pg_lookup_entity_tiers(ids, (size_t)n, tier);

    LexicalSkip skip={t0,fl,ws_f};
    Helds held[2] = { { 0 }, { 0 } };
    lp_idmap *followed = lp_idmap_sized(sizeof(int64));
    lp_idmap *ascend = lp_idmap_sized(sizeof(int32)); /* boundary container id -> span */
    Followers out = { 0 };
    Curves sub_cv = { 0 };
    lp_idmap *sub_seen = lp_idmap_new();

    /* Whole-sequence composite handle itself is a boundary candidate for upward physicality ascent */
    if (n == 1) {
        *(int32 *)lp_idmap_get(ascend, &ids[0], NULL) = 1;
    } else {
        int end_trim = n;
        while (end_trim > 0 && couple_is_ws_id(t0, fl, ws_f, &ids[end_trim - 1])) end_trim--;
        if (end_trim >= 2) {
            lp_id comp;
            lp_id_compose(ids, (size_t)end_trim, &comp);
            *(int32 *)lp_idmap_get(ascend, &comp, NULL) = end_trim;
        }
    }

    int cur = 0, have = 0, j = n - 1, floor = -1, words = 0;
    int32 max_suffix_span = -1;
    for (int i = n - 1; i >= 0; i--) {
        CHECK_FOR_INTERRUPTS();
        words += (tier[i] > 0 || !couple_is_ws_id(t0, fl, ws_f, &ids[i]));
        if (tier[i] > floor) floor = tier[i];
        int next = cur ^ 1, np = j - i + 1;
        held[next].n = 0;
        if (!words) { have = 0; continue; }
        if (!have) {
            int probe = i;
            for (int k = i; k <= j; k++) if (tier[k] == floor) { probe = k; break; }
            ForwardSegCtx sctx = { &held[next], false, work_ctx };
            lp_pg_holders_direct(ids + probe, 1, ids + i, np, true, (int16)floor, fan, 2, 0, 0, forward_seg_hit, &sctx);
            have = !sctx.is_hub;
            if (!have) { cur = next; continue; }
            for (size_t r = 0; r < held[next].n; r++)
                nominate(&sub_cv, sub_seen, &held[next].v[r].entity, held[next].v[r].path);
        } else {
            for (size_t r = 0; r < held[cur].n; r++) {
                const Held *h = &held[cur].v[r]; Geo g = geo_of(h->path);
                if (h->tier > floor && lp_path_holds(g.p, ids + i, (size_t)np, true)) lp_push(&held[next], *h);
            }
        }
        if (held[next].n == 0) break;
        int64 paths = (int64)held[next].n;
        int32 span = j - i;
        lp_idmap_clear(followed);
        for (size_t r = 0; r < held[next].n; r++) {
            Geo g = geo_of(held[next].v[r].path);
            bool reaches_end = false;
            size_t found=path_successors(g.p,ids+i,(size_t)np,&skip,&out,&reaches_end);
            geo_free(&g);
            for (size_t x = 0; x < found; x++)
                (*(int64 *)lp_idmap_get(followed, &out.v[x], NULL))++;
            if (reaches_end) {
                bool fresh = false;
                int32 *sp = lp_idmap_get(ascend, &held[next].v[r].entity, &fresh);
                if (fresh || span + 1 > *sp) *sp = span + 1;
            }
        }
        for (size_t x = 0; x < lp_idmap_count(followed); x++) {
            if (span > max_suffix_span) max_suffix_span = span;
            comp_accum(acc, lp_idmap_key(followed, x), span, *(int64 *)lp_idmap_at(followed, x), paths);
        }
        cur = next;
    }

    /* Multi-tier upward physicality ascent + downward sibling branch inspection when match reaches container end */
    if (lp_idmap_count(ascend) > 0) {
        size_t na=lp_idmap_count(ascend);
        const lp_id *a_ids=lp_idmap_keys(ascend);
        Helds parents = { 0 };
        ForwardSegCtx pctx = { &parents, false, work_ctx };
        /* A parent holding multiple boundary IDs contributes once, with
         * each matching occurrence counted on its original path. */
        if (na>PG_INT32_MAX) ereport(ERROR,(errmsg("laplace: too many ascent operands for GIN")));
        lp_pg_holders_direct(a_ids,(int)na,NULL,0,false,-1,-1,2,0,0,forward_seg_hit,&pctx);
        lp_idmap *sib_counts = lp_idmap_sized(sizeof(int64));
        lp_idmap *sib_span = lp_idmap_sized(sizeof(int32));
        for (size_t r = 0; r < parents.n; r++) {
            nominate(&sub_cv, sub_seen, &parents.v[r].entity, parents.v[r].path);
            Geo g = geo_of(parents.v[r].path);
            lp_id next_word={{0}};
            bool have_next=false;
            for (size_t k=g.p.n;k--;) {
                lp_id child=lp_path_id(g.p,k);
                uint64 run=lp_path_run(g.p,k);
                bool blank=skip_whitespace(&skip,&child);
                const int32 *span=lp_idmap_lookup(ascend,&child);
                if (span) {
                    /* A run contributes its last successor and, unless
                     * skipped, each of its internal repeated successors. */
                    for (int internal=0;internal<2;internal++) {
                        if (internal ? (blank || run<2) : !have_next) continue;
                        const lp_id *id=internal ? &child : &next_word;
                        int64 times=internal ? (int64)run-1 : blank ? (int64)run : 1;
                        *(int64 *)lp_idmap_get(sib_counts,id,NULL)+=times;
                        bool fresh=false;
                        int32 *sp=lp_idmap_get(sib_span,id,&fresh);
                        if (fresh || *span>*sp) *sp=*span;
                    }
                }
                if (!blank) { next_word=child; have_next=true; }
            }
            geo_free(&g);
        }
        size_t nsib = lp_idmap_count(sib_counts);
        if (nsib > 0) {
            lp_id *sib_ids = palloc(sizeof(lp_id) * nsib);
            for (size_t x = 0; x < nsib; x++) sib_ids[x] = *lp_idmap_key(sib_counts, x);
            lp_idmap *first_word = lp_idmap_sized(sizeof(lp_id));
            SiblingLeadCtx slc = { t0, fl, ws_f, first_word };
            lp_pg_lookup_paths(sib_ids, nsib, false, sibling_lead_visit, &slc);
            for (size_t x = 0; x < nsib; x++) {
                const lp_id *sid = &sib_ids[x];
                int64 cnt = *(int64 *)lp_idmap_at(sib_counts, x);
                int32 sp = *(int32 *)lp_idmap_lookup(sib_span, sid);
                if (sp > max_suffix_span) max_suffix_span = sp;
                comp_accum(acc, sid, sp, cnt, (int64)parents.n);
                const lp_id *lead = lp_idmap_lookup(first_word, sid);
                if (lead && !lp_id_eq(lead, sid))
                    comp_accum(acc, lead, sp, cnt, (int64)parents.n);
            }
            lp_idmap_free(first_word);
            pfree(sib_ids);
        }
        lp_idmap_free(sib_span);
        lp_idmap_free(sib_counts);
        lp_vec_free(&parents);
    }
    lp_idmap_free(ascend);

    /* Sub-trajectory 4D Fréchet inspection over physicalities when exact suffix match is short/absent (typos/case/fuzzy) */
    if (max_suffix_span < 2 && n >= 2) {
        PgSalience *sal = palloc(sizeof(PgSalience) * (size_t)n);
        lp_pg_salience_df(ids, n, sal);
        /* Nominate containers of the most salient constituent + GiST 4D centroid neighbors */
        int best_s = -1;
        for (int i = 0; i < n; i++) {
            if (sal[i].df > 0 && !couple_is_ws_id(t0, fl, ws_f, &ids[i])) {
                if (best_s < 0 || sal[i].salience > sal[best_s].salience) best_s = i;
            }
        }
        if (best_s >= 0) {
            Helds sh = { 0 };
            ForwardSegCtx sctx = { &sh, false, work_ctx };
            lp_pg_holders_direct(&ids[best_s], 1, NULL, 0, true, tier[best_s], fan, 2, 0, 0, forward_seg_hit, &sctx);
            for (size_t r = 0; r < sh.n; r++)
                nominate(&sub_cv, sub_seen, &sh.v[r].entity, sh.v[r].path);
            lp_vec_free(&sh);
        }
        lp_idmap *kc = lp_idmap_sized(sizeof(PgCoord4));
        for (int i = 0; i < n; i++) lp_idmap_put(kc, &ids[i], NULL);
        for (size_t i = 0; i < sub_cv.n; i++)
            for (int k = 0; k < sub_cv.v[i].nv; k++) lp_idmap_put(kc, &sub_cv.v[i].v[k], NULL);
        lp_pg_coords_load(kc);

        double *qa = palloc(sizeof(double) * 4 * (size_t)n);
        size_t nqa = lp_pg_curve_points(kc, ids, (size_t)n, qa);
        if (nqa == (size_t)n && nqa >= 2 && sub_cv.n > 0) {
            double *cb=curve_scratch(&sub_cv);
            for (size_t i = 0; i < sub_cv.n; i++) {
                size_t nv_cap=(size_t)sub_cv.v[i].nv;
                size_t ncb = lp_pg_curve_points(kc, sub_cv.v[i].v, nv_cap, cb);
                if (ncb != nv_cap || ncb <= nqa) continue;
                size_t ms = 0, me = 0;
                double df = lp_frechet4_sub(qa, nqa, cb, ncb, &ms, &me);
                /* Tight DUCET/B4 neighborhood (< 0.12 chord bottleneck) aligns typos, case variants & inflections */
                if (df <= 0.12 && me + 1 < ncb) {
                    int after = (int)me + 1;
                    while (after < sub_cv.v[i].nv && couple_is_ws_id(t0, fl, ws_f, &sub_cv.v[i].v[after])) after++;
                    if (after < sub_cv.v[i].nv) {
                        comp_accum(acc, &sub_cv.v[i].v[after], (int32)(nqa - 1), 1, 1);
                    }
                }
            }
            pfree(cb);
        }
        pfree(qa);
        lp_idmap_free(kc);

        /* One indexed endpoint probe for every distinct witnessed anchor.
         * Count independent anchor IDs without a fixed-width bitmap. */
        if (include_coupled) {
            lp_idmap *anchors=lp_idmap_new();
            for (int i=0;i<n;i++)
                if (sal[i].df>0 && !couple_is_ws_id(t0,fl,ws_f,ids+i)) lp_idmap_put(anchors,ids+i,NULL);
            int count=(int)lp_idmap_count(anchors);
            if (count>=2) {
                lp_idmap *by_t=lp_idmap_sized(sizeof(int));
                lp_idmap *sc_t=lp_idmap_sized(sizeof(double));
                CompCoupleCtx cctx={lp_idmap_keys(anchors),count,by_t,sc_t,lp_idmap_new()};
                lp_pg_claims_each_direct(cctx.anchors,count,-1,lp_pg_kind_mask(LP_KIND_CLAIM),
                                         NULL,0,3,NULL,0,0,NULL,0,comp_couple_hit,&cctx);
                for (size_t x=0;x<lp_idmap_count(by_t);x++) {
                    int deg=*(int *)lp_idmap_at(by_t,x);
                    if (deg<2) continue;
                    if (deg>PG_INT32_MAX/4) ereport(ERROR,(errmsg("laplace: coupled span exceeds integer range")));
                    const lp_id *cand = lp_idmap_key(by_t, x);
                    bool in_prompt = false;
                    for (int i = 0; i < n; i++) if (lp_id_eq(&ids[i], cand)) { in_prompt = true; break; }
                    if (in_prompt || couple_is_ws_id(t0, fl, ws_f, cand)) continue;
                    double sc = *(double *)lp_idmap_lookup(sc_t, cand);
                    int64 wt = (int64)llround(sc * 100.0);
                    if (wt < 1) wt = 1;
                    comp_accum(acc, cand, deg * 4, wt, deg);
                }
                lp_idmap_free(sc_t);
                lp_idmap_free(by_t);
                lp_idmap_free(cctx.pairs);
            }
            lp_idmap_free(anchors);
        }
        pfree(sal);
    }

    lp_idmap_free(sub_seen);
    lp_vec_free(&sub_cv);
    lp_vec_free(&out);
    lp_idmap_free(followed);
    lp_vec_free(&held[0]);
    lp_vec_free(&held[1]);
    pfree(tier);
}

void lp_pg_collect_continuations(const lp_id *ids, int n, int64 fan, bool include_coupled,
                                 MemoryContext work_ctx, lp_idmap *acc)
{
    collect_continuations_native(ids, n, fan, include_coupled, work_ctx, acc);
}

PG_FUNCTION_INFO_V1(laplace_completions);
Datum laplace_completions(PG_FUNCTION_ARGS){
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_completions", &td);
    if (PG_ARGISNULL(0)) PG_RETURN_NULL();
    text *prompt = PG_GETARG_TEXT_PP(0);
    int32 lim = (PG_NARGS() > 1 && !PG_ARGISNULL(1)) ? PG_GETARG_INT32(1) : 16;
    if (lim <= 0 || VARSIZE_ANY_EXHDR(prompt) <= 0) PG_RETURN_NULL();

    MemoryContext cctx = AllocSetContextCreate(CurrentMemoryContext, "laplace_completions", ALLOCSET_DEFAULT_SIZES);
    lp_idmap *acc = lp_idmap_sized(sizeof(CompAcc));
    lp_idmap *labels = lp_idmap_sized(sizeof(PgLabelEntry));

    PG_TRY(); {
        size_t np = 0;
        trunk_of(prompt, NULL, 0, &np);
        if (np > 0) {
            lp_ref *parts = MemoryContextAlloc(cctx, sizeof(lp_ref) * np);
            size_t got = 0;
            trunk_of(prompt, parts, np, &got);
            lp_id *ids = MemoryContextAlloc(cctx, sizeof(lp_id) * Max(got, (size_t)1));
            for (size_t i = 0; i < got; i++) ids[i] = parts[i].id;
            collect_continuations_native(ids, (int)got, -1, true, cctx, acc);
        }

        size_t ncand = lp_idmap_count(acc);
        if (ncand > 0) {
            CompAcc *rows = MemoryContextAlloc(cctx, sizeof(CompAcc) * ncand);
            for (size_t i = 0; i < ncand; i++) rows[i] = *(const CompAcc *)lp_idmap_at(acc, i);
            lp_sort(rows, ncand, sizeof(CompAcc), cmp_comp_acc);

            /* Blank and unresolved labels do not count toward the requested rows. */
            size_t lcap = ncand;
            lp_id *lids = MemoryContextAlloc(cctx, sizeof(lp_id) * lcap);
            for (size_t i = 0; i < lcap; i++) lids[i] = rows[i].id;
            lp_pg_realize_labels_map(lids, lcap, 256, false, cctx, labels);

            int32 emitted = 0;
            for (size_t i = 0; i < lcap && emitted < lim; i++) {
                const PgLabelEntry *le = lp_idmap_lookup(labels, &rows[i].id);
                if (!le || le->is_hex || le->len <= 0) continue;
                if (is_blank_str_local(le->text, le->len) || is_ili_str_local(le->text, le->len)) continue;
                text *t_lbl = cstring_to_text_with_len(le->text, le->len);
                Datum v[5] = {
                    PointerGetDatum(bytes_datum(rows[i].id.b, sizeof(lp_id))),
                    PointerGetDatum(t_lbl),
                    Int32GetDatum(rows[i].best_span),
                    Int64GetDatum(rows[i].total_times),
                    Int64GetDatum(rows[i].total_paths)
                };
                bool nl[5] = { false, false, false, false, false };
                set_put(fcinfo, ts, td, v, nl);
                pfree(DatumGetPointer(v[0]));
                pfree(t_lbl);
                emitted++;
            }
        }
    } PG_FINALLY(); {
        lp_idmap_free(labels);
        lp_idmap_free(acc);
        MemoryContextDelete(cctx);
    } PG_END_TRY();
    PG_RETURN_NULL();
}

typedef struct { lp_id *ids; int n; MemoryContext ctx; } TopicPartsCtx;
static void topic_parts_visit(const lp_id *id, Datum path, Datum mask, void *context){
    (void)id; (void)mask;
    TopicPartsCtx *c = context;
    if (!path || c->ids) return;
    Geo g = geo_of(path);
    size_t len = lp_path_len(g.p);
    if (!len) return;
    if (len > MaxAllocSize / sizeof(lp_id))
        ereport(ERROR, (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED), errmsg("topic exceeds PostgreSQL allocation size")));
    MemoryContext old = MemoryContextSwitchTo(c->ctx);
    c->ids = palloc(sizeof(lp_id) * len);
    c->n = (int)lp_path_expand(g.p, c->ids, len);
    MemoryContextSwitchTo(old);
}

typedef struct {
    lp_id id;
    int64 times;
    int64 paths;
    uint64 seed_tie;
} WalkContRow;

static int cmp_walk_cont(const void *pa, const void *pb){
    const WalkContRow *a = pa, *b = pb;
    if (a->paths != b->paths) return a->paths > b->paths ? -1 : 1;
    if (a->times != b->times) return a->times > b->times ? -1 : 1;
    if (a->seed_tie != b->seed_tie) return a->seed_tie < b->seed_tie ? -1 : 1;
    return memcmp(a->id.b, b->id.b, sizeof(lp_id));
}

PG_FUNCTION_INFO_V1(laplace_walk_continuations);
Datum laplace_walk_continuations(PG_FUNCTION_ARGS){
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_walk_continuations", &td);
    if (PG_ARGISNULL(0)) PG_RETURN_NULL();
    bytea *topic_b = PG_GETARG_BYTEA_PP(0);
    if (VARSIZE_ANY_EXHDR(topic_b) != sizeof(lp_id))
        ereport(ERROR, (errcode(ERRCODE_INVALID_BINARY_REPRESENTATION),
                        errmsg("laplace_walk_continuations: topic must be 16 bytes")));
    lp_id topic;
    memcpy(topic.b, VARDATA_ANY(topic_b), sizeof(lp_id));

    int32 steps = (PG_NARGS() > 1 && !PG_ARGISNULL(1)) ? PG_GETARG_INT32(1) : 8;
    int32 max_stride = (PG_NARGS() > 2 && !PG_ARGISNULL(2)) ? PG_GETARG_INT32(2) : 0;
    double spread = (PG_NARGS() > 3 && !PG_ARGISNULL(3)) ? PG_GETARG_FLOAT8(3) : 0.25;
    int32 breadth = (PG_NARGS() > 4 && !PG_ARGISNULL(4)) ? PG_GETARG_INT32(4) : 32;
    if (steps < 1 || breadth < 1 || max_stride < 0 || !(spread >= 0.0 && spread <= 1.0))
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE), errmsg("invalid continuation controls")));
    bool has_seed = (PG_NARGS() > 5 && !PG_ARGISNULL(5));
    uint64 seed = has_seed ? (uint64)PG_GETARG_INT64(5) : 0;

    MemoryContext wctx = AllocSetContextCreate(CurrentMemoryContext, "laplace_walk_continuations", ALLOCSET_DEFAULT_SIZES);
    lp_idmap *acc = lp_idmap_sized(sizeof(CompAcc));
    lp_idmap *labels = lp_idmap_sized(sizeof(PgLabelEntry));

    PG_TRY(); {
        TopicPartsCtx tp = { NULL, 0, wctx };
        lp_pg_lookup_paths(&topic, 1, false, topic_parts_visit, &tp);
        const lp_id *seq = tp.n > 0 ? tp.ids : &topic;
        int seq_n = tp.n > 0 ? tp.n : 1;
        if (max_stride > 0 && seq_n > max_stride) {
            seq += (seq_n - max_stride);
            seq_n = max_stride;
        }
        collect_continuations_native(seq, seq_n, (int64)breadth, false, wctx, acc);

        size_t ncand = lp_idmap_count(acc);
        if (ncand > 0) {
            int64 max_t = 0;
            for (size_t i = 0; i < ncand; i++) {
                const CompAcc *a = lp_idmap_at(acc, i);
                if (a->total_times > max_t) max_t = a->total_times;
            }
            double floor_t = (double)max_t * (1.0 - spread);
            WalkContRow *rows = MemoryContextAlloc(wctx, sizeof(WalkContRow) * ncand);
            size_t nr = 0;
            for (size_t i = 0; i < ncand; i++) {
                const CompAcc *a = lp_idmap_at(acc, i);
                if (max_t > 0 && (double)a->total_times + 1e-9 < floor_t) continue;
                uint64 tie = 0;
                if (has_seed) {
                    uint8 buf[24];
                    memcpy(buf, a->id.b, 16);
                    memcpy(buf + 16, &seed, 8);
                    tie = lp_hash_bytes(buf, 24);
                }
                rows[nr++] = (WalkContRow){ a->id, a->total_times, a->total_paths, tie };
            }
            if (nr > 0) {
                lp_sort(rows, nr, sizeof(WalkContRow), cmp_walk_cont);
                size_t lcap = nr;
                lp_id *lids = MemoryContextAlloc(wctx, sizeof(lp_id) * lcap);
                for (size_t i = 0; i < lcap; i++) lids[i] = rows[i].id;
                lp_pg_realize_labels_map(lids, lcap, 256, false, wctx, labels);

                int32 emitted = 0;
                for (size_t i = 0; i < lcap && emitted < steps; i++) {
                    const PgLabelEntry *le = lp_idmap_lookup(labels, &rows[i].id);
                    const char *txt = NULL; int tlen = 0; char hex[33];
                    if (le && le->len > 0 && !is_blank_str_local(le->text, le->len)) {
                        txt = le->text; tlen = le->len;
                    } else if (!le || le->is_hex) {
                        lp_id_hex(&rows[i].id, hex); txt = hex; tlen = 32;
                    } else {
                        continue;
                    }
                    text *t_rep = cstring_to_text_with_len(txt, tlen);
                    Datum v[3] = {
                        PointerGetDatum(t_rep),
                        Float8GetDatum((double)rows[i].times),
                        Int64GetDatum(rows[i].paths)
                    };
                    bool nl[3] = { false, false, false };
                    set_put(fcinfo, ts, td, v, nl);
                    pfree(t_rep);
                    emitted++;
                }
            }
        }
    } PG_FINALLY(); {
        lp_idmap_free(labels);
        lp_idmap_free(acc);
        MemoryContextDelete(wctx);
    } PG_END_TRY();
    PG_RETURN_NULL();
}

/* ---------------------------------------------------------------- Gauge-locked spectral eigenmaps & Gram-Schmidt novelty
 * Zero-SPI SQL/C operators backed by Laplace::linalg (lp_eigenmap -> lp_procrustes against S^3/B^4 entity.coord,
 * and lp_gram_schmidt iterative orthogonal residual novelty). */
typedef struct {
    lp_idmap *idx_map;
    double *W;
    int n;
} SpectralClaimCtx;

static void spectral_claim_hit(const PgClaimHit *hit, void *context){
    SpectralClaimCtx *c = context;
    int src = (int)hit->i - 1;
    if (src < 0 || src >= c->n || !hit->path) return;
    Geo g = geo_of(hit->path);
    if (lp_path_len(g.p) < 2) return;
    lp_rating rt = { hit->rating, hit->deviation, hit->volatility };
    double conf = lp_confidence(&rt, 2.0);
    if (!(conf > 0.0)) return;
    for (size_t k = 0; k < g.p.n; k++) {
        lp_id id = lp_path_id(g.p, k);
        const int *dstp = lp_idmap_lookup(c->idx_map, &id);
        if (!dstp || *dstp == src) continue;
        int dst = *dstp;
        /* Series-parallel conductance union: 1 - (1 - w_old)*(1 - conf) */
        double w_old = c->W[(size_t)src * (size_t)c->n + (size_t)dst];
        /* Preserve the exact update order of an expanded run. */
        double w_new = w_old;
        for (uint32 run = lp_path_run(g.p, k); run; run--) {
            double next = 1.0 - (1.0 - w_new) * (1.0 - conf);
            if (next == w_new) break;
            w_new = next;
        }
        c->W[(size_t)src * (size_t)c->n + (size_t)dst] = w_new;
        c->W[(size_t)dst * (size_t)c->n + (size_t)src] = w_new;
    }
}

PG_FUNCTION_INFO_V1(laplace_spectral_anchors);
Datum laplace_spectral_anchors(PG_FUNCTION_ARGS){
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_spectral_anchors", &td);
    if (PG_ARGISNULL(0)) PG_RETURN_NULL();
    int n_in = 0;
    lp_id *raw = ids_of(PG_GETARG_ARRAYTYPE_P(0), &n_in);
    int32 dims = (PG_NARGS() > 1 && !PG_ARGISNULL(1)) ? PG_GETARG_INT32(1) : 4;
    int64 fan = (PG_NARGS() > 2 && !PG_ARGISNULL(2)) ? PG_GETARG_INT64(2) : 512;
    if (dims < 1 || fan < -1) {
        pfree(raw);
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_spectral_anchors: dims must be positive and fan must be at least -1")));
    }

    int n = (int)lp_ids_unique(raw, (size_t)n_in);
    /* lp_eigenmap requires two more samples than output dimensions. */
    if (dims > n - 2) {
        pfree(raw);
        PG_RETURN_NULL();
    }

    MemoryContext sctx = AllocSetContextCreate(CurrentMemoryContext, "laplace_spectral_anchors", ALLOCSET_DEFAULT_SIZES);
    lp_idmap *idx_map = lp_idmap_sized(sizeof(int));
    lp_idmap *cmap = lp_idmap_sized(sizeof(PgCoord4));

    PG_TRY(); {
        for (int i = 0; i < n; i++) {
            *(int *)lp_idmap_get(idx_map, &raw[i], NULL) = i;
            lp_idmap_put(cmap, &raw[i], NULL);
        }
        lp_pg_coords_load(cmap);

        if ((size_t)n > MaxAllocSize / sizeof(double) / (size_t)n)
            ereport(ERROR, (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED), errmsg("spectral matrix exceeds PostgreSQL allocation size")));
        double *W = MemoryContextAllocZero(sctx, sizeof(double) * (size_t)n * (size_t)n);
        SpectralClaimCtx cctx = { idx_map, W, n };
        lp_pg_claims_each_direct(raw, n, fan, lp_pg_kind_mask(LP_KIND_CLAIM),
                                 NULL, 0, 0, NULL, 0, 0, NULL, 0, spectral_claim_hit, &cctx);

        /* Also add weak structural co-containment conductance when pairs share observed physicalities */
        Helds ch = { 0 };
        ForwardSegCtx hctx = { &ch, false, sctx };
        lp_pg_holders_direct(raw, n, NULL, 0, true, -1, fan, 2, 0, 0, forward_seg_hit, &hctx);
        int *hit_idx = palloc_array(int, n);
        size_t *seen_at = palloc0_array(size_t, n);
        for (size_t r = 0; r < ch.n; r++) {
            Geo g = geo_of(ch.v[r].path);
            size_t plen = lp_path_len(g.p);
            if (plen < 2) continue;
            /* A co-containment pair contributes once per path. There can
             * be at most n distinct input IDs, independent of run length. */
            int nh = 0;
            for (size_t k = 0; k < g.p.n; k++) {
                lp_id id = lp_path_id(g.p, k);
                const int *ip = lp_idmap_lookup(idx_map, &id);
                if (!ip || seen_at[*ip] == r + 1) continue;
                seen_at[*ip] = r + 1;
                hit_idx[nh++] = *ip;
            }
            if (nh >= 2) {
                double c_edge = 1.0 / (double)plen;
                for (int a = 0; a < nh; a++) {
                    for (int b = a + 1; b < nh; b++) {
                        int u = hit_idx[a], v = hit_idx[b];
                        double w_old = W[(size_t)u * (size_t)n + (size_t)v];
                        double w_new = 1.0 - (1.0 - w_old) * (1.0 - c_edge);
                        W[(size_t)u * (size_t)n + (size_t)v] = w_new;
                        W[(size_t)v * (size_t)n + (size_t)u] = w_new;
                    }
                }
            }
        }
        pfree(seen_at); pfree(hit_idx);
        lp_vec_free(&ch);

        double *Y = MemoryContextAllocZero(sctx, sizeof(double) * (size_t)n * (size_t)dims);
        double *lambda = MemoryContextAllocZero(sctx, sizeof(double) * (size_t)dims);
        if (lp_eigenmap(W, (size_t)n, (size_t)dims, Y, lambda) == 0) {
            int d4 = Min(dims, 4);
            double *A4 = MemoryContextAllocZero(sctx, sizeof(double) * (size_t)n * (size_t)d4);
            double *B4 = MemoryContextAllocZero(sctx, sizeof(double) * (size_t)n * (size_t)d4);
            for (int i = 0; i < n; i++) {
                const PgCoord4 *c = lp_idmap_lookup(cmap, &raw[i]);
                for (int d = 0; d < d4; d++) {
                    A4[(size_t)i * (size_t)d4 + (size_t)d] = Y[(size_t)i * (size_t)dims + (size_t)d];
                    B4[(size_t)i * (size_t)d4 + (size_t)d] = (c && c->has) ? c->x[d] : 0.0;
                }
            }
            double R[16] = { 0 }, scale = 1.0;
            bool locked = (lp_procrustes(A4, B4, (size_t)n, (size_t)d4, R, &scale) == 0 && isfinite(scale) && scale > 0.0);

            Datum *cdat = MemoryContextAlloc(sctx, sizeof(Datum) * (size_t)dims);
            for (int i = 0; i < n; i++) {
                double shift2 = 0.0;
                for (int d = 0; d < dims; d++) {
                    double val = Y[(size_t)i * (size_t)dims + (size_t)d];
                    if (locked && d < d4) {
                        double rot = 0.0;
                        for (int k = 0; k < d4; k++)
                            rot += A4[(size_t)i * (size_t)d4 + (size_t)k] * R[(size_t)k * (size_t)d4 + (size_t)d];
                        val = scale * rot;
                        double diff = val - B4[(size_t)i * (size_t)d4 + (size_t)d];
                        shift2 += diff * diff;
                    }
                    cdat[d] = Float8GetDatum(val);
                }
                ArrayType *carr = construct_array_builtin(cdat, dims, FLOAT8OID);
                Datum row[5] = {
                    Int32GetDatum(i + 1),
                    id_datum(&raw[i]),
                    Float8GetDatum(lambda[0] < 0.0 ? 0.0 : lambda[0]),
                    PointerGetDatum(carr),
                    Float8GetDatum(sqrt(shift2))
                };
                bool nl[5] = { false, false, false, false, false };
                set_put(fcinfo, ts, td, row, nl);
                pfree(DatumGetPointer(row[1]));
                pfree(carr);
            }
        }
    } PG_FINALLY(); {
        lp_idmap_free(cmap);
        lp_idmap_free(idx_map);
        MemoryContextDelete(sctx);
        pfree(raw);
    } PG_END_TRY();
    PG_RETURN_NULL();
}

PG_FUNCTION_INFO_V1(laplace_gram_schmidt_novelty);
Datum laplace_gram_schmidt_novelty(PG_FUNCTION_ARGS){
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_gram_schmidt_novelty", &td);
    if (PG_ARGISNULL(0) || PG_ARGISNULL(1)) PG_RETURN_NULL();
    ArrayType *arr = PG_GETARG_ARRAYTYPE_P(0);
    int32 dim = PG_GETARG_INT32(1);
    if (dim <= 0 || dim > 4096)
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_gram_schmidt_novelty: dim must be between 1 and 4096")));
    Datum *elems = NULL;
    bool *nulls = NULL;
    int nelems = 0;
    deconstruct_array_builtin(arr, FLOAT8OID, &elems, &nulls, &nelems);
    if (nelems == 0) PG_RETURN_NULL();
    if (nelems % dim != 0)
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_gram_schmidt_novelty: flat vector length %d is not a multiple of dim %d", nelems, dim)));
    int m = nelems / dim;
    for (int i = 0; i < nelems; i++) {
        if (nulls[i] || !isfinite(DatumGetFloat8(elems[i])))
            ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                            errmsg("laplace_gram_schmidt_novelty: vector elements must be finite non-null floats")));
    }

    double *Q = palloc0(sizeof(double) * (size_t)dim * (size_t)dim);
    double *work = palloc0(sizeof(double) * (size_t)dim * (size_t)dim);
    double *rvec = palloc(sizeof(double) * (size_t)dim);
    Datum *bdat = palloc(sizeof(Datum) * (size_t)dim);
    int rank = 0;

    for (int i = 0; i < m; i++) {
        for (int d = 0; d < dim; d++)
            rvec[d] = DatumGetFloat8(elems[i * dim + d]);
        /* Project out existing Householder-QR basis Q[0..rank-1] */
        for (int j = 0; j < rank; j++) {
            const double *qj = Q + (size_t)j * (size_t)dim;
            double dot = 0.0;
            for (int d = 0; d < dim; d++) dot += qj[d] * rvec[d];
            for (int d = 0; d < dim; d++) rvec[d] -= dot * qj[d];
        }
        double norm2 = 0.0;
        for (int d = 0; d < dim; d++) norm2 += rvec[d] * rvec[d];
        double resid = sqrt(norm2);

        if (resid > 1e-12 && rank < dim) {
            memcpy(Q + (size_t)rank * (size_t)dim, rvec, sizeof(double) * (size_t)dim);
            memcpy(work, Q, sizeof(double) * (size_t)(rank + 1) * (size_t)dim);
            if (lp_gram_schmidt(work, (size_t)(rank + 1), (size_t)dim) == 0) {
                memcpy(Q, work, sizeof(double) * (size_t)(rank + 1) * (size_t)dim);
                for (int d = 0; d < dim; d++)
                    bdat[d] = Float8GetDatum(Q[(size_t)rank * (size_t)dim + (size_t)d]);
                rank++;
            } else {
                for (int d = 0; d < dim; d++) bdat[d] = Float8GetDatum(0.0);
                resid = 0.0;
            }
        } else {
            for (int d = 0; d < dim; d++) bdat[d] = Float8GetDatum(0.0);
            if (resid <= 1e-12) resid = 0.0;
        }

        ArrayType *barr = construct_array_builtin(bdat, dim, FLOAT8OID);
        Datum row[3] = {
            Int32GetDatum(i + 1),
            Float8GetDatum(resid),
            PointerGetDatum(barr)
        };
        bool nl[3] = { false, false, false };
        set_put(fcinfo, ts, td, row, nl);
        pfree(barr);
    }

    pfree(bdat);
    pfree(rvec);
    pfree(work);
    pfree(Q);
    PG_RETURN_NULL();
}
