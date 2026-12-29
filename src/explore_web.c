/* Cost-ordered graph expansion. The two public ABIs use the same
 * frontier. Read physical proofs only for settled winners. */
#include "pg_core.h"
#include "geo.h"
#include "utils/builtins.h"
#include "utils/datum.h"
#include <math.h>

typedef struct {
    lp_id from, rel;
    double rating, deviation, volatility;
    int64 matches;
} WebNodeInfo;

typedef struct {
    int source;
    lp_id target, rel, claim;
    lp_rating rating;
    int64 matches;
    double cost;
} WebEdge;

typedef struct {
    lp_frontier *frontier;
    lp_vec(lp_id) sources;
    lp_vec(WebEdge) edges;
    lp_idmap *targets;
    lp_id member, trajectory;
    size_t fan, scored, window;
    double tax;
    bool truncated, binary;
} WebRead;

static int web_order(const void *a, const void *b)
{
    const WebEdge *x=a, *y=b;
    if (x->source!=y->source) return x->source<y->source ? -1 : 1;
    if (x->cost!=y->cost) return x->cost<y->cost ? -1 : 1;
    return memcmp(x->claim.b,y->claim.b,sizeof(lp_id));
}

/* A window is a memory boundary. Merge its fully scored destinations with
 * earlier winners in the same total order. A discarded destination already
 * has fan distinct, cheaper (or tie-preferred) alternatives from its source. */
static void web_reduce(WebRead *w)
{
    if (w->edges.n==w->scored) return;
    lp_idmap_clear(w->targets);
    for (size_t i=w->scored;i<w->edges.n;i++)
        lp_idmap_put(w->targets,&w->edges.v[i].target,NULL);
    size_t n=lp_idmap_count(w->targets);
    PgSalience *stats=palloc_array(PgSalience,n);
    lp_pg_posting_counts(lp_idmap_keys(w->targets),(int)n,stats);
    size_t kept=w->scored;
    for (size_t i=w->scored;i<w->edges.n;i++) {
        WebEdge e=w->edges.v[i];
        const lp_reached *prev=lp_frontier_find(w->frontier,&e.target);
        const lp_reached *at=lp_frontier_find(w->frontier,w->sources.v+e.source);
        int64 df=stats[lp_idmap_find(w->targets,&e.target)].df;
        e.cost=at->cost+lp_cost(&e.rating,LP_QUERY_CONFIDENCE_K,w->tax)+log2((double)df+2.0);
        if (!isfinite(e.cost)) ereport(ERROR,(errmsg("Non-finite graph edge cost")));
        if (prev && (prev->cost<e.cost || (prev->cost==e.cost && prev->hops<=at->hops+1))) continue;
        w->edges.v[kept++]=e;
    }
    pfree(stats);
    if (kept>1) lp_sort(w->edges.v,kept,sizeof(WebEdge),web_order);
    size_t out=0;
    int source=-1;
    double boundary=0;
    for (size_t i=0;i<kept;i++) {
        WebEdge *e=w->edges.v+i;
        if (source!=e->source) {
            source=e->source;
            lp_idmap_clear(w->targets);
        }
        if (lp_idmap_count(w->targets)>=w->fan && (!w->binary || e->cost>boundary)) {
            if (lp_idmap_find(w->targets,&e->target)<0) w->truncated=true;
            continue;
        }
        bool fresh;
        lp_idmap_put(w->targets,&e->target,&fresh);
        if (fresh) {
            boundary=e->cost;
            w->edges.v[out++]=*e;
        }
    }
    w->edges.n=w->scored=out;
}

static void web_claim_visit(const PgClaimHit *hit, void *ctx)
{
    WebRead *w=ctx;
    const lp_id *source=w->sources.v+hit->i-1;
    ScopedGeo g=geo_of(hit->path);
    lp_claim_parts claim;
    bool decoded=lp_claim_decode(g.p,&claim);
    geo_free(&g);
    if (!decoded) return;
    WebEdge e={.source=(int)hit->i-1,.claim=hit->entity,
        .rating={hit->rating,hit->deviation,hit->volatility},.matches=hit->matches};
    if (claim.arity>3) {
        /* The standing belongs to the entire observed trajectory. */
        e.target=hit->entity;
        e.rel=w->trajectory;
    } else {
        if (lp_id_eq(source,&claim.subj)) e.target=claim.obj;
        else if (lp_id_eq(source,&claim.obj)) e.target=claim.subj;
        else return;
        e.rel=claim.has_relation ? claim.rel : w->member;
    }
    const lp_reached *prev=lp_frontier_find(w->frontier,&e.target);
    if (prev && prev->closed) return;
    lp_push(&w->edges,e);
    if (w->edges.n-w->scored>=w->window) web_reduce(w);
}

typedef struct {
    Datum path;
    lp_mask256 mask;
} WebProof;
typedef struct {
    lp_idmap *claims;
    MemoryContext context;
} WebReadback;

static void web_path(const lp_id *id,Datum path,Datum mask,void *ctx)
{
    WebReadback *b=ctx;
    WebProof *p=lp_idmap_lookup(b->claims,id);
    if (!p || p->path || !path || !mask) elog(ERROR,"Invalid or duplicate entity web proof");
    MemoryContext old=MemoryContextSwitchTo(b->context);
    p->path=datumCopy(path,false,-1);
    p->mask=lp_pg_phys_mask256(mask);
    MemoryContextSwitchTo(old);
}

static void web_emit(FunctionCallInfo fcinfo,Tuplestorestate *ts,TupleDesc td,
                     WebRead *w,lp_idmap *info,const lp_id *closed,size_t n)
{
    WebReadback b={lp_idmap_sized(sizeof(WebProof)),
        AllocSetContextCreate(CurrentMemoryContext,"Laplace selected graph proofs",ALLOCSET_SMALL_SIZES)};
    lp_idmap *counts=lp_idmap_sized(sizeof(int64));
    PG_TRY(); {
        for (size_t base=0;base<n;base+=w->window) {
            CHECK_FOR_INTERRUPTS();
            size_t end=Min(n,base+w->window);
            lp_idmap_clear(b.claims);
            lp_idmap_clear(counts);
            MemoryContextReset(b.context);
            for (size_t i=base;i<end;i++) {
                const lp_reached *r=lp_frontier_find(w->frontier,closed+i);
                if (!r || !r->closed) elog(ERROR,"Missing settled graph destination");
                if (r->hops) *(WebProof *)lp_idmap_get(b.claims,&r->claim,NULL)=(WebProof){0};
            }
            lp_pg_claim_witness_counts(b.claims,counts,NULL);
            if (w->binary)
                lp_pg_lookup_paths(lp_idmap_keys(b.claims),lp_idmap_count(b.claims),true,web_path,&b);
            for (size_t i=base;i<end;i++) {
                CHECK_FOR_INTERRUPTS();
                const lp_reached *r=lp_frontier_find(w->frontier,closed+i);
                if (!r->hops) continue;
                const WebNodeInfo *ni=lp_idmap_lookup(info,&r->id);
                const int64 *count=lp_idmap_lookup(counts,&r->claim);
                if (!ni || !count) elog(ERROR,"Unresolved entity web predecessor");
                lp_rating rating={ni->rating,ni->deviation,ni->volatility};
                Datum v[17]={PointerGetDatum(&ni->from),PointerGetDatum(&ni->rel),PointerGetDatum(&r->id),
                    Int16GetDatum((int16)r->hops),Float8GetDatum(lp_confidence(&rating,LP_QUERY_CONFIDENCE_K)),
                    Int64GetDatum(*count),Float8GetDatum(lp_confidence(&rating,0.0)),
                    BoolGetDatum(lp_claim_verdict(ni->rating,ni->deviation,(uint64_t)Max(ni->matches,(int64)1))==LP_VERDICT_REFUTED)};
                bool nl[lengthof(v)]={0};
                if (w->binary) {
                    const WebProof *p=lp_idmap_lookup(b.claims,&r->claim);
                    if (!p || !p->path) elog(ERROR,"Missing physical proof for settled graph destination");
                    v[8]=PointerGetDatum(&r->claim);
                    v[9]=Float8GetDatum(ni->rating);
                    v[10]=Float8GetDatum(ni->deviation);
                    v[11]=Float8GetDatum(ni->volatility);
                    v[12]=Int64GetDatum(ni->matches);
                    v[13]=p->path;
                    v[14]=PointerGetDatum(&p->mask);
                    v[15]=Float8GetDatum(r->cost);
                    v[16]=BoolGetDatum(w->truncated);
                } else {
                    for (int k=0;k<3;k++) v[k]=PointerGetDatum(bytes_datum((const uint8 *)DatumGetPointer(v[k]),sizeof(lp_id)));
                }
                set_put(fcinfo,ts,td,v,nl);
                if (!w->binary) for (int k=0;k<3;k++) pfree(DatumGetPointer(v[k]));
            }
        }
    } PG_FINALLY(); {
        MemoryContextDelete(b.context);
        lp_idmap_free(counts);
        lp_idmap_free(b.claims);
    } PG_END_TRY();
}

PG_FUNCTION_INFO_V1(laplace_entity_web);
Datum laplace_entity_web(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_entity_web", &td);
    if (PG_ARGISNULL(0)) PG_RETURN_NULL();

    bool binary=PG_NARGS()==7;
    lp_id seed;
    double tax=0.25;
    if (binary) {
        seed=*(const lp_id *)PG_GETARG_POINTER(0);
        tax=PG_GETARG_FLOAT8(6);
        if (!isfinite(tax) || tax<0)
            ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),errmsg("invalid graph hop tax")));
    } else {
        bytea *sb=PG_GETARG_BYTEA_PP(0);
        if (VARSIZE_ANY_EXHDR(sb)!=sizeof(lp_id))
            ereport(ERROR,(errcode(ERRCODE_INVALID_BINARY_REPRESENTATION),
                           errmsg("laplace_entity_web: seed must be 16 bytes")));
        memcpy(seed.b,VARDATA_ANY(sb),sizeof(lp_id));
    }

    int32 maxhops = (PG_NARGS() > 1 && !PG_ARGISNULL(1)) ? PG_GETARG_INT32(1) : 2;
    int64 fan = (PG_NARGS() > 2 && !PG_ARGISNULL(2)) ? (int64)PG_GETARG_INT32(2) : 16;
    int64 max_nodes = (PG_NARGS() > 3 && !PG_ARGISNULL(3)) ? (int64)PG_GETARG_INT32(3) : 128;
    if (maxhops < 0 || fan < 0 || max_nodes < 0 || maxhops > PG_INT16_MAX)
        ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                       errmsg("laplace_entity_web: invalid hops, fanout or node budget")));
    if (!maxhops || !fan || max_nodes <= 1) PG_RETURN_NULL();

    lp_frontier *f=lp_frontier_new();
    WebRead w={.frontier=f,.fan=(size_t)fan,.tax=tax,.binary=binary,.targets=lp_idmap_new(),
        .window=Max((size_t)1,Min(frontier_window_ids(),
            (size_t)work_mem*1024/(sizeof(WebEdge)+sizeof(PgSalience))))};
    if (binary) {
        w.member=*(const lp_id *)PG_GETARG_POINTER(4);
        w.trajectory=*(const lp_id *)PG_GETARG_POINTER(5);
    } else if (!lp_text_id(lp_pg_text_context(),"member",6,&w.member) ||
               !lp_text_id(lp_pg_text_context(),"trajectory",10,&w.trajectory))
        elog(ERROR,"Missing legacy graph relation identities");
    lp_idmap *info=lp_idmap_sized(sizeof(WebNodeInfo));
    lp_vec(lp_id) closed={0};
    PG_TRY();
    {
        lp_frontier_reach(f,&seed,NULL,NULL,0,0,0);
        while (closed.n<(size_t)max_nodes) {
            CHECK_FOR_INTERRUPTS();
            double least=lp_frontier_least(f);
            if (!isfinite(least)) break;
            /* df is nonnegative. log2(df+2) adds at least one to every
             * crossing, so no descendant can precede this whole band. */
            double boundary=least+w.tax+log2(2.0);
            w.sources.n=w.edges.n=w.scored=0;
            do {
                const lp_reached *x=lp_frontier_next(f);
                if (!x) break;
                lp_push(&closed,x->id);
                if ((int32)x->hops<maxhops) lp_push(&w.sources,x->id);
            } while (closed.n<(size_t)max_nodes && lp_frontier_least(f)<boundary);
            if (closed.n==(size_t)max_nodes || !w.sources.n) continue;
            lp_pg_claim_windows(w.sources.v,(int)w.sources.n,0,NULL,0,0,web_claim_visit,&w);
            web_reduce(&w);
            for (size_t i=0;i<w.edges.n;i++) {
                const WebEdge *e=w.edges.v+i;
                lp_id from=w.sources.v[e->source];
                uint32 hops=lp_frontier_find(f,&from)->hops+1;
                if (!lp_frontier_reach(f,&e->target,&from,&e->claim,e->cost,0,hops)) continue;
                WebNodeInfo *ni=lp_idmap_get(info,&e->target,NULL);
                *ni=(WebNodeInfo){from,e->rel,e->rating.rating,e->rating.deviation,
                                  e->rating.volatility,e->matches};
            }
        }

        if (closed.n==(size_t)max_nodes && (w.sources.n || isfinite(lp_frontier_least(f))))
            w.truncated=true;
        web_emit(fcinfo,ts,td,&w,info,closed.v,closed.n);
    }
    PG_FINALLY();
    {
        lp_vec_free(&w.sources);
        lp_vec_free(&w.edges);
        lp_vec_free(&closed);
        lp_idmap_free(w.targets);
        lp_idmap_free(info);
        lp_frontier_free(f);
    }
    PG_END_TRY();
    PG_RETURN_NULL();
}
