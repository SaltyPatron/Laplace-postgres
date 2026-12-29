/* Shared collector for continuation standings and their ranked trajectories. */
#include "pg_core.h"
#include "geo.h"
#include "frontier_gin_internal.h"
#include "catalog/pg_type.h"
#include "lib/stringinfo.h"
#include "utils/builtins.h"
#include <string.h>

/* One indexed parent AND (any requested child) probe. Posting order cannot
 * select the evidence for an aggregate. A trajectory may revisit a position,
 * but its standing contributes once per distinct adjacent child. */
enum { LINE_MIN_TIER = 4, LINE_MAX_TIER = 6 };

typedef struct {
    lp_id game;
    size_t child;
} Continuation;
typedef struct {
    lp_id parent;
    lp_idmap *children;
    lp_idmap **rated;
    size_t cap, window;
    lp_id *excluded;
    const lp_id *required;
    int nexcluded;
    AttrNumber a_id, a_path, a_tier, a_mask;
    lp_mask claim_bits;
    MemoryContext owner;
    lp_vec(Continuation) hits;
} ChessContScanCtx;

/* Flush adjacency hits even mid-scan. Unrated paths never consume the
 * per-child cap, and repeated occurrences of a rated game count only once. */
static void flush_continuations(ChessContScanCtx *c)
{
    if (!c->hits.n) return;
    CHECK_FOR_INTERRUPTS();
    lp_idmap *ids=lp_idmap_new();
    for (size_t i=0;i<c->hits.n;i++)
        lp_idmap_put(ids,&c->hits.v[i].game,NULL);
    lp_idmap *standings=lp_idmap_sized(sizeof(PgStandingEntry));
    lp_pg_lookup_standings(lp_idmap_keys(ids),lp_idmap_count(ids),standings);
    for (size_t i=0;i<c->hits.n;i++) {
        const Continuation *hit=&c->hits.v[i];
        const PgStandingEntry *st=lp_idmap_lookup(standings,&hit->game);
        if (!st || !st->present || st->matches<=0) continue;
        lp_idmap **games=&c->rated[hit->child];
        if (!*games) *games=lp_idmap_sized(sizeof(PgStandingEntry));
        if (lp_idmap_find(*games,&hit->game)>=0) continue;
        if (lp_idmap_count(*games)>=c->cap)
            ereport(ERROR,(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
                errmsg("laplace_chess_continuations: rated trajectories exceed requested cap")));
        *(PgStandingEntry *)lp_idmap_get(*games,&hit->game,NULL)=*st;
    }
    lp_idmap_free(standings);
    lp_idmap_free(ids);
    c->hits.n=0;
}

static bool chess_cont_gin_visit(TupleTableSlot *slot, void *ctx)
{
    ChessContScanCtx *c=ctx;
    bool missing;
    Datum dm=slot_getattr(slot,c->a_mask,&missing);
    if (missing || !(lp_pg_phys_mask_w0(dm)&c->claim_bits)) return true;
    Datum dt=slot_getattr(slot,c->a_tier,&missing);
    if (missing || DatumGetInt16(dt)<LINE_MIN_TIER || DatumGetInt16(dt)>LINE_MAX_TIER) return true;
    Datum di=slot_getattr(slot,c->a_id,&missing);
    if (missing) return true;
    Datum dp=slot_getattr(slot,c->a_path,&missing);
    if (missing) return true;
    ScopedGeo g=geo_of(dp);
    if (g.p.n && (c->nexcluded || c->required)) {
        lp_id first=lp_path_id(g.p,0);
        if(c->required && !lp_id_eq(&first,c->required)){
            geo_free(&g);
            return true;
        }
        for (int i=0;i<c->nexcluded;i++) {
            if (lp_id_eq(&first,&c->excluded[i])) {
                geo_free(&g);
                return true;
            }
        }
    }
    for (size_t k=0;k<g.p.n;k++) {
        lp_id id=lp_path_id(g.p,k);
        if (!lp_id_eq(&id,&c->parent)) continue;
        /* The next logical position is the parent within a repeated run,
         * then the first position in the next packed vertex. */
        for (size_t j=k+(lp_path_run(g.p,k)==1);j<g.p.n && j<=k+1;j++) {
            lp_id child=lp_path_id(g.p,j);
            int64 idx=lp_idmap_find(c->children,&child);
            if (idx<0) continue;
            MemoryContext old=MemoryContextSwitchTo(c->owner);
            Continuation *hit=lp_vec_add(&c->hits);
            memcpy(hit->game.b,DatumGetPointer(di),sizeof(lp_id));
            hit->child=(size_t)idx;
            if (c->hits.n>=c->window) flush_continuations(c);
            MemoryContextSwitchTo(old);
        }
    }
    geo_free(&g);
    return true;
}

typedef struct {
    const lp_id *id;
    const PgStandingEntry *standing;
    double confidence;
} RankedLine;

static int game_order(const void *a,const void *b)
{
    const RankedLine *x=a,*y=b;
    return memcmp(x->id,y->id,sizeof(lp_id));
}

static int rank_order(const void *a,const void *b)
{
    const RankedLine *x=a,*y=b;
    return x->confidence==y->confidence ? game_order(a,b) : (x->confidence>y->confidence ? -1 : 1);
}

typedef struct { lp_idmap *paths; MemoryContext owner; } CurvePaths;
static void collect_curve(const lp_id *id,Datum path,Datum mask,void *context)
{
    CurvePaths *c=context;
    Datum *out=lp_idmap_lookup(c->paths,id);
    if (out && !*out) *out=geo_copy_to(c->owner,path);
}

/* Sum in game-ID order, then elect curves with all boundary ties. Fetch
 * geometry only for elected trajectories, in bounded lookup windows. */
static void emit_child(FunctionCallInfo fcinfo, Tuplestorestate *ts, TupleDesc td,
                       int ordinal, const lp_id *child,lp_idmap *rated,size_t fan)
{
    if (!rated) return;
    size_t n=lp_idmap_count(rated);
    RankedLine *line=palloc_array(RankedLine,n);
    for (size_t i=0;i<n;i++)
        line[i]=(RankedLine){lp_idmap_key(rated,i),lp_idmap_at(rated,i),0};
    lp_sort(line,n,sizeof(*line),game_order);
    int64 games=0;
    double weighted_rating=0,weighted_dev=0,weight_sum=0;
    for (size_t i=0;i<n;i++) {
        const PgStandingEntry *st=line[i].standing;
        if (st->matches>PG_INT64_MAX-games)
            ereport(ERROR,(errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE),
                errmsg("laplace_chess_continuations: match count exceeds bigint")));
        double w=(double)st->matches;
        games+=st->matches;
        weighted_rating+=st->rating*w;
        weighted_dev+=st->deviation*w;
        weight_sum+=w;
        if (fan) {
            lp_rating rating={st->rating,st->deviation,st->volatility};
            line[i].confidence=lp_confidence(&rating,LP_QUERY_CONFIDENCE_K);
        }
    }
    lp_rating avg={weighted_rating/weight_sum,weighted_dev/weight_sum,0.06};
    bytea *cid=bytes_datum(child->b,sizeof(lp_id));
    Datum v[12]={Int32GetDatum(ordinal),PointerGetDatum(cid),Int64GetDatum(games),
                 Float8GetDatum(avg.rating),Float8GetDatum(avg.deviation),
                 Float8GetDatum(lp_confidence(&avg,LP_QUERY_CONFIDENCE_K))};
    bool nl[12]={0};
    if (!fan) set_put(fcinfo,ts,td,v,nl);
    else {
        lp_sort(line,n,sizeof(*line),rank_order);
        size_t end=Min(fan,n);
        while (end<n && line[end].confidence==line[end-1].confidence) end++;
        CurvePaths c={lp_idmap_sized(sizeof(Datum)),CurrentMemoryContext};
        for (size_t start=0;start<end;) {
            CHECK_FOR_INTERRUPTS();
            size_t limit=Min(end,start+frontier_window_ids());
            for (size_t j=start;j<limit;j++) *(Datum *)lp_idmap_get(c.paths,line[j].id,NULL)=0;
            lp_pg_lookup_paths_tiers(lp_idmap_keys(c.paths),lp_idmap_count(c.paths),false,
                                     LINE_MIN_TIER,LINE_MAX_TIER,collect_curve,&c);
            for (size_t j=start;j<limit;j++) {
                const PgStandingEntry *st=line[j].standing;
                Datum path=*(Datum *)lp_idmap_lookup(c.paths,line[j].id);
                if (!path) elog(ERROR,"laplace_chess_continuation_curves: elected trajectory missing");
                v[6]=PointerGetDatum(line[j].id);
                v[7]=path;
                v[8]=Float8GetDatum(st->rating);
                v[9]=Float8GetDatum(st->deviation);
                v[10]=Float8GetDatum(st->volatility);
                v[11]=Int64GetDatum(st->matches);
                set_put(fcinfo,ts,td,v,nl);
                pfree(DatumGetPointer(path));
            }
            lp_idmap_clear(c.paths);
            start=limit;
        }
        lp_idmap_free(c.paths);
    }
    pfree(cid);
    pfree(line);
}

static Datum read_continuations(FunctionCallInfo fcinfo,bool curves)
{
    if (PG_NARGS()<=2 || PG_ARGISNULL(2) || PG_GETARG_INT32(2)<1)
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_chess_continuations: cap must be non-NULL and >= 1")));
    if (curves && (PG_ARGISNULL(3) || PG_GETARG_INT32(3)<1 || PG_ARGISNULL(4)))
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_chess_continuation_curves: positive fan and excluded prefixes required")));
    TupleDesc td;
    const char *fn=curves ? "laplace_chess_continuation_curves" : "laplace_chess_continuations";
    Tuplestorestate *ts=set_begin(fcinfo,fn,&td);

    if (PG_ARGISNULL(0) || PG_ARGISNULL(1))
        PG_RETURN_NULL();

    bytea *pb = PG_GETARG_BYTEA_PP(0);
    if (VARSIZE_ANY_EXHDR(pb) != sizeof(lp_id))
        ereport(ERROR, (errcode(ERRCODE_INVALID_BINARY_REPRESENTATION),
                        errmsg("laplace_chess_continuations: parent_pos must be 16 bytes")));
    lp_id parent;
    memcpy(parent.b, VARDATA_ANY(pb), sizeof(lp_id));

    int n = 0;
    lp_id *children = lp_pg_parse_bytea_ids(PG_GETARG_ARRAYTYPE_P(1), &n, "laplace_chess_continuations", true, false);
    if (n <= 0) {
        pfree(children);
        PG_RETURN_NULL();
    }

    const char *cols[4] = { "entity", "path", "tier", "mask" };
    const char *id_col = NULL;
    Relation phys = lp_pg_read_parent(lp_pg_relation("physicality"), &id_col, cols, 4);
    ChessContScanCtx sctx;
    memset(&sctx, 0, sizeof sctx);
    sctx.parent = parent;
    sctx.cap=(size_t)PG_GETARG_INT32(2);
    sctx.window=frontier_window_ids();
    int tags=curves?4:3;
    if(PG_NARGS()>tags){
        if(PG_ARGISNULL(tags))
            ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                           errmsg("chess continuations require explicit excluded prefixes")));
        sctx.excluded=ids_of(PG_GETARG_ARRAYTYPE_P(tags),&sctx.nexcluded);
    }
    if(PG_NARGS()>tags+1 && !PG_ARGISNULL(tags+1)){
        sctx.required=(const lp_id *)PG_GETARG_POINTER(tags+1);
        for(int i=0;i<sctx.nexcluded;i++)
            if(lp_id_eq(sctx.required,&sctx.excluded[i]))
                ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                               errmsg("required chess prefix is also excluded")));
    }
    sctx.owner = CurrentMemoryContext;
    sctx.children=lp_idmap_sized(sizeof(uint64));
    for (int i=0;i<n;i++) *(uint64 *)lp_idmap_get(sctx.children,children+i,NULL)=0;
    sctx.rated=palloc0_array(lp_idmap *,lp_idmap_count(sctx.children));
    sctx.a_id = get_attnum(RelationGetRelid(phys), "entity");
    sctx.a_path = get_attnum(RelationGetRelid(phys), "path");
    sctx.a_tier = get_attnum(RelationGetRelid(phys), "tier");
    sctx.a_mask = get_attnum(RelationGetRelid(phys), "mask");
    sctx.claim_bits = lp_pg_kind_mask(LP_KIND_CLAIM);
    lp_idmap *req_map = lp_idmap_sized(sizeof(uint64));
    bool fresh = false;
    *(uint64 *)lp_idmap_at(req_map, lp_idmap_put(req_map, &parent, &fresh)) = 0;

    if(sctx.required)
        *(uint64 *)lp_idmap_get(req_map,sctx.required,NULL)=0;
    PG_TRY(); {
        /* GIN min_floor is exclusive. A board at t3 is not a game line. */
        lp_pg_gin_scan_container_rows(phys,id_col,sctx.children,3,req_map,false,0,NULL,
            lp_pg_gin_low_mask(sctx.claim_bits),false,0,LINE_MIN_TIER-1,LINE_MAX_TIER,chess_cont_gin_visit,&sctx);
    } PG_FINALLY(); {
        lp_idmap_free(req_map);
        table_close(phys, AccessShareLock);
    } PG_END_TRY();

    flush_continuations(&sctx);
    lp_vec_free(&sctx.hits);
    size_t fan=curves ? (size_t)PG_GETARG_INT32(3) : 0;
    for (int i=0;i<n;i++)
        emit_child(fcinfo,ts,td,i+1,children+i,sctx.rated[lp_idmap_find(sctx.children,children+i)],fan);
    for (size_t i=0;i<lp_idmap_count(sctx.children);i++)
        if (sctx.rated[i]) lp_idmap_free(sctx.rated[i]);
    pfree(sctx.rated);
    if (sctx.excluded) pfree(sctx.excluded);
    lp_idmap_free(sctx.children);
    pfree(children);
    PG_RETURN_NULL();
}

PG_FUNCTION_INFO_V1(laplace_chess_continuations);
Datum laplace_chess_continuations(PG_FUNCTION_ARGS)
{
    return read_continuations(fcinfo,false);
}

PG_FUNCTION_INFO_V1(laplace_chess_continuation_curves);
Datum laplace_chess_continuation_curves(PG_FUNCTION_ARGS)
{
    return read_continuations(fcinfo,true);
}
