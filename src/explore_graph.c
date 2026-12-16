/* Bounded Explore walk. The path, testimony and consensus planes share IDs.
 * Discovery drops duplicate vertices, never ordered placements. The final
 * induced read also returns links across branches and back to earlier hops. */
#include "pg_core.h"
#include "geo.h"
#include "utils/builtins.h"

typedef lp_vec(lp_id) IdList;
enum Lane { DOWN, UP, TESTIMONY, PEER, LANES };
typedef struct {
    IdList lane[LANES];
    size_t cursor[LANES];
    int turn, used;
} Neighbors;
typedef struct {
    lp_id subject, predicate, object;
    bool binary;
} RelationParts;
typedef struct {
    lp_idmap *nodes, *projections, *standing, *counts;
    lp_id *front;
    int n, fan, limit;
    lp_mask claim_bit;
    Neighbors *next;
    bool partial;
    FunctionCallInfo call;
    TupleDesc desc;
    Tuplestorestate *rows;
} Graph;

static void offer(Graph *g, int i, enum Lane lane, lp_id id)
{
    if (lp_idmap_find(g->nodes, &id) >= 0) return;
    IdList *list = &g->next[i].lane[lane];
    if (list->n >= (size_t)g->fan) { g->partial = true; return; }
    for (size_t k=0; k<list->n; k++) if (lp_id_eq(&list->v[k], &id)) return;
    lp_push(list, id);
}

/* The input frontier is a slice of the admission order. */
static int front_index(Graph *g, const lp_id *id)
{
    int64 at = lp_idmap_find(g->nodes, id);
    if (at < 0) return -1;
    int i = (int)at - ((int)lp_idmap_count(g->nodes) - g->n);
    return i >= 0 && i < g->n ? i : -1;
}

static void project_tuple(Graph *g, const lp_id *id, lp_path path)
{
    uint64 len = lp_path_len(path);
    if (len != 2 && len != 3) return;
    RelationParts *p = lp_idmap_get(g->projections, id, NULL);
    p->subject = lp_path_id(path, 0);
    p->object = lp_path_id(path, path.n - 1);
    p->binary = len == 2;
    if (len == 3) p->predicate = lp_path_id(path, lp_path_run(path,0) > 1 ? 0 : 1);
}

static void children(const lp_id *id, Datum path, Datum mask, void *ctx)
{
    Graph *g = ctx;
    int i = front_index(g,id);
    if (i < 0) return;
    Geo geo = geo_of(path);
    if (lp_pg_phys_mask_w0(mask) & g->claim_bit) project_tuple(g,id,geo.p);
    for (size_t j=0; j<geo.p.n; j++) {
        if (g->next[i].lane[DOWN].n >= (size_t)g->fan) { g->partial=true; break; }
        offer(g,i,DOWN,lp_path_id(geo.p,j));
    }
}

static void parents(const PgHolderHit *hit,void *ctx)
{
    Graph *g=ctx;
    int i=(int)hit->ordinal-1;
    if (i<0 || i>=g->n || hit->hub) return;
    offer(g,i,UP,hit->entity);
    if (hit->kind && hit->path) project_tuple(g,&hit->entity,geo_of(hit->path).p);
}

/* Seek candidate claim IDs below a registered source without materializing
 * the whole corpus. Follow the same stored role bits as the record reader.
 * Only a matching primary-index testimony row can admit a witness link. */
typedef struct {
    lp_idmap *next, *plain, *claims;
    size_t fan;
    bool partial;
} Seek;
static void seek_path(const lp_id *id, Datum path, Datum mask, void *ctx)
{
    Seek *s=ctx;
    Geo geo=geo_of(path);
    (void)id; (void)mask;
    bool records=lp_pg_path_has_roles(path,(1u<<LP_SAID_HOLDS)|(1u<<LP_SAID_RECORD)|(1u<<LP_SAID_CLAIM));
    for (size_t k=0; k<geo.p.n; k++) {
        uint32 role=lp_path_said(geo.p,k);
        if (role==LP_SAID_METADATA || role==LP_SAID_VOICE || role==LP_SAID_TUPLE) continue;
        if (!role && records) continue;
        lp_id child=lp_path_id(geo.p,k);
        lp_idmap *dst=role==LP_SAID_CLAIM ? s->claims : role ? s->next : s->plain;
        if (lp_idmap_count(dst)>=s->fan) {
            s->partial=true;
            if (!records || dst==s->claims) break;
        } else lp_idmap_put(dst,&child,NULL);
    }
}

static void seek_witness(const lp_id *id,const lp_id *lineage,double trust,void *ctx)
{
    Graph *g=ctx;
    int i=front_index(g,id);
    (void)lineage; (void)trust;
    if (i<0) return;
    Seek s={.claims=lp_idmap_new(),.fan=(size_t)g->fan};
    lp_idmap *level=lp_idmap_new(), *visited=lp_idmap_new();
    lp_idmap_put(level,id,NULL);
    while (lp_idmap_count(level) && lp_idmap_count(s.claims)<s.fan) {
        CHECK_FOR_INTERRUPTS();
        s.next=lp_idmap_new();
        s.plain=lp_idmap_new();
        lp_pg_lookup_paths(lp_idmap_keys(level),lp_idmap_count(level),false,seek_path,&s);
        for (size_t j=0;j<lp_idmap_count(s.plain);j++) {
            if (lp_idmap_count(s.next)>=s.fan) {s.partial=true;break;}
            lp_idmap_put(s.next,lp_idmap_key(s.plain,j),NULL);
        }
        lp_idmap_free(s.plain);
        elog(DEBUG1,"Graph source: %zu candidates, %zu claims",lp_idmap_count(s.next),lp_idmap_count(s.claims));
        lp_idmap_free(level);
        level=lp_idmap_new();
        for (size_t j=0;j<lp_idmap_count(s.next);j++) {
            const lp_id *child=lp_idmap_key(s.next,j);
            bool fresh;
            lp_idmap_put(visited,child,&fresh);
            if (fresh) lp_idmap_put(level,child,NULL);
        }
        lp_idmap_free(s.next);
    }
    if (s.partial || lp_idmap_count(level)) g->partial=true;
    PgAttrRows a={0};
    lp_pg_read_attestation_pk(lp_idmap_keys(s.claims),(int)lp_idmap_count(s.claims),NULL,&a,NULL);
    for (size_t k=0; k<a.n; k++) if (lp_id_eq(&a.v[k].trunk,id))
        offer(g,i,TESTIMONY,a.v[k].claim);
    lp_vec_free(&a);
    lp_idmap_free(visited);lp_idmap_free(level);lp_idmap_free(s.claims);
}

static void discover(Graph *g)
{
    lp_pg_lookup_paths(g->front,g->n,true,children,g);
    lp_pg_preview_holders(g->front,g->n,(int64)g->fan+1,parents,g);
    PgAttrRows a={0};
    lp_pg_read_attestation_pk(g->front,g->n,NULL,&a,NULL);
    for (size_t j=0; j<a.n; j++) {
        int i=front_index(g,&a.v[j].claim);
        if (i>=0) offer(g,i,TESTIMONY,a.v[j].trunk);
    }
    lp_vec_free(&a);
    lp_pg_lookup_witnesses(g->front,g->n,false,seek_witness,g);
    lp_pg_lookup_standings(lp_idmap_keys(g->projections),lp_idmap_count(g->projections),g->standing);
    for (size_t k=0; k<lp_idmap_count(g->projections); k++) {
        const lp_id *id=lp_idmap_key(g->projections,k);
        const PgStandingEntry *st=lp_idmap_lookup(g->standing,id);
        if (!st || !st->present) continue;
        const RelationParts *p=lp_idmap_at(g->projections,k);
        int i=front_index(g,&p->subject), j=front_index(g,&p->object);
        if (i>=0) offer(g,i,PEER,p->object);
        if (j>=0) offer(g,j,PEER,p->subject);
    }
}

static bool advance(Graph *g, Neighbors *n, int hop)
{
    for (int t=0; t<LANES; t++) {
        int lane=n->turn;
        n->turn=(lane+1)%LANES;
        IdList *ids=&n->lane[lane];
        while (n->cursor[lane]<ids->n) {
            const lp_id *id=&ids->v[n->cursor[lane]++];
            if (lp_idmap_find(g->nodes,id)>=0) continue;
            if (n->used>=g->fan) {g->partial=true; return false;}
            *(int *)lp_idmap_get(g->nodes,id,NULL)=hop;
            n->used++;
            return true;
        }
    }
    return false;
}

static void walk(Graph *g,int hops)
{
    int start=0;
    for (int hop=1; hop<=hops; hop++) {
        CHECK_FOR_INTERRUPTS();
        int end=(int)lp_idmap_count(g->nodes);
        if (end==start) break;
        if (end>=g->limit) {g->partial=true;break;}
        g->n=end-start;
        g->front=(lp_id *)lp_idmap_keys(g->nodes)+start;
        g->next=palloc0_array(Neighbors,g->n);
        discover(g);
        /* Round-robin by frontier node and direction. Leave space for the
         * remaining requested layers when breadth exceeds the node budget. */
        int room=g->limit-end;
        int budget=hop==1 ? room : (int)(((int64)room+hops-hop)/(hops-hop+1));
        bool more=true;
        while (more && budget>0) {
            more=false;
            for (int i=0;i<g->n && budget>0;i++) {
                if (advance(g,&g->next[i],hop)) {budget--;more=true;}
            }
        }
        if (!budget && more) g->partial=true;
        for (int i=0; i<g->n; i++)
            for (int j=0; j<LANES; j++) lp_vec_free(&g->next[i].lane[j]);
        pfree(g->next);
        start=end;
    }
}

static void emit(Graph *g,const lp_id *from,const lp_id *to,const char *kind,
                 size_t ordinal,uint32 run,uint32 said,const lp_id *claim,const lp_id *predicate)
{
    const int *h1=lp_idmap_lookup(g->nodes,from), *h2=lp_idmap_lookup(g->nodes,to);
    if (!h1 || !h2 || lp_id_eq(from,to)) return;
    const PgStandingEntry *s=claim ? lp_idmap_lookup(g->standing,claim) : NULL;
    const int64 *w=claim ? lp_idmap_lookup(g->counts,claim) : NULL;
    Datum v[19]={PointerGetDatum(from),PointerGetDatum(to),Int32GetDatum(*h1),Int32GetDatum(*h2),
        CStringGetTextDatum(kind),Int64GetDatum((int64)ordinal),Int64GetDatum(run),Int32GetDatum(said),
        PointerGetDatum(claim),PointerGetDatum(predicate)};
    bool nl[19]={0};
    nl[5]=nl[6]=nl[7]=!ordinal;
    nl[8]=!claim; nl[9]=!predicate;
    for(int k=10;k<=17;k++) nl[k]=true;
    if (s && s->present) {
        lp_rating r={s->rating,s->deviation,s->volatility};
        v[10]=Float8GetDatum(r.rating);v[11]=Float8GetDatum(r.deviation);
        v[12]=Float8GetDatum(r.volatility);v[13]=Int64GetDatum(s->matches);
        v[15]=Float8GetDatum(lp_confidence(&r,2.0));
        v[16]=Float8GetDatum(2.0*lp_confidence(&r,0.0)-1.0);
        v[17]=BoolGetDatum(lp_confidence(&r,-2.0)<0.5);
        for(int k=10;k<=17;k++) nl[k]=false;
    }
    nl[14]=!w;
    if(w)v[14]=Int64GetDatum(*w);
    v[18]=BoolGetDatum(g->partial);
    set_put(g->call,g->rows,g->desc,v,nl);
    pfree(DatumGetPointer(v[4]));
}

static void placements(const lp_id *id,Datum path,Datum mask,void *ctx)
{
    Graph *g=ctx;
    Geo geo=geo_of(path);
    if (lp_pg_phys_mask_w0(mask)&g->claim_bit) project_tuple(g,id,geo.p);
    for (size_t k=0;k<geo.p.n;k++) {
        lp_id child=lp_path_id(geo.p,k);
        emit(g,id,&child,"path",k+1,lp_path_run(geo.p,k),lp_path_said(geo.p,k),NULL,NULL);
    }
}
static int pair_order(const void *a,const void *b)
{
    const PgAttrRow *x=a,*y=b;
    int c=memcmp(x->claim.b,y->claim.b,sizeof(lp_id));
    return c?c:memcmp(x->trunk.b,y->trunk.b,sizeof(lp_id));
}
static void induced(Graph *g)
{
    const lp_id *ids=lp_idmap_keys(g->nodes);
    size_t n=lp_idmap_count(g->nodes);
    lp_pg_lookup_paths(ids,n,true,placements,g);
    lp_idmap *claims=lp_idmap_new();
    for(size_t i=0;i<n;i++) lp_idmap_put(claims,&ids[i],NULL);
    for(size_t i=0;i<lp_idmap_count(g->projections);i++) {
        const RelationParts *p=lp_idmap_at(g->projections,i);
        if(lp_idmap_find(g->nodes,&p->subject)>=0 && lp_idmap_find(g->nodes,&p->object)>=0)
            lp_idmap_put(claims,lp_idmap_key(g->projections,i),NULL);
    }
    PgAttrRows a={0};
    lp_pg_lookup_standings(lp_idmap_keys(claims),lp_idmap_count(claims),g->standing);
    lp_pg_read_attestation_pk(lp_idmap_keys(claims),(int)lp_idmap_count(claims),NULL,&a,NULL);
    if(a.n>1) lp_sort(a.v,a.n,sizeof(*a.v),pair_order);
    for(size_t i=0;i<a.n;i++) {
        if(i && !pair_order(&a.v[i-1],&a.v[i]))continue;
        bool fresh;
        int64 *w=lp_idmap_get(g->counts,&a.v[i].claim,&fresh);
        *w=fresh?1:*w+1;
    }
    for(size_t i=0;i<a.n;i++) {
        if(i && !pair_order(&a.v[i-1],&a.v[i]))continue;
        emit(g,&a.v[i].trunk,&a.v[i].claim,"attestation",0,0,0,&a.v[i].claim,NULL);
    }
    for(size_t i=0;i<lp_idmap_count(g->projections);i++) {
        const lp_id *id=lp_idmap_key(g->projections,i);
        const PgStandingEntry *s=lp_idmap_lookup(g->standing,id);
        const RelationParts *p=lp_idmap_at(g->projections,i);
        if(s && s->present && lp_idmap_find(g->counts,id)>=0)
            emit(g,&p->subject,&p->object,"consensus",0,0,0,id,p->binary?NULL:&p->predicate);
    }
    lp_vec_free(&a);
    lp_idmap_free(claims);
}

PG_FUNCTION_INFO_V1(laplace_graph_walk);
Datum laplace_graph_walk(PG_FUNCTION_ARGS)
{
    Graph g={.fan=PG_GETARG_INT32(2),.limit=PG_GETARG_INT32(3),.call=fcinfo};
    int hops=PG_GETARG_INT32(1);
    g.rows=set_begin(fcinfo,"laplace_graph_walk",&g.desc);
    if(hops<0 || g.fan<0 || g.limit<0)
        ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),errmsg("negative graph bound")));
    if(!hops || !g.fan || g.limit<=1) PG_RETURN_NULL();
    g.claim_bit=lp_pg_kind_mask("claim");
    g.nodes=lp_idmap_sized(sizeof(int));
    g.projections=lp_idmap_sized(sizeof(RelationParts));
    g.standing=lp_idmap_sized(sizeof(PgStandingEntry));
    g.counts=lp_idmap_sized(sizeof(int64));
    *(int *)lp_idmap_get(g.nodes,(const lp_id *)PG_GETARG_POINTER(0),NULL)=0;
    walk(&g,hops);
    induced(&g);
    lp_idmap_free(g.counts);lp_idmap_free(g.standing);
    lp_idmap_free(g.projections);lp_idmap_free(g.nodes);
    PG_RETURN_NULL();
}
