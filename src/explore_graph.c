/* Bounded Explore walk. The path, testimony and consensus planes share IDs.
 * Discovery drops duplicate vertices, never ordered placements. The final
 * induced read also returns links across branches and back to earlier hops. */
#include "pg_core.h"
#include "geo.h"
#include "utils/builtins.h"

typedef lp_vec(lp_id) IdList;
enum Lane { DOWN, PEER, TESTIMONY, UP, DETAIL, LANES };
/* A property of this walk, never a tier on an entity. Entering an
 * unmarked constituent costs one descent. Coming back up from a glyph
 * does not turn its incidental holders into peers of the seed. */
typedef struct {
    int hop, descents;
    bool collection;
} Step;
typedef struct {
    IdList lane[LANES];
    size_t cursor[LANES];
    int turn, used;
    Step step;
    bool witness;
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
    for (size_t k=0; k<list->n; k++) if (lp_id_eq(&list->v[k], &id)) return;
    if (list->n >= (size_t)g->fan) { g->partial = true; return; }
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

typedef struct { size_t index; int16 tier; } Branch;
static int branch_order(const void *a,const void *b)
{
    const Branch *x=a,*y=b;
    if (x->tier!=y->tier) return x->tier>y->tier ? -1 : 1;
    return (x->index>y->index)-(x->index<y->index);
}

static bool record_role(uint32 role)
{
    return role==LP_SAID_RECORD || role==LP_SAID_HOLDS ||
           role==LP_SAID_CLAIM || role==LP_SAID_DEPENDENCE;
}

static bool has_records(lp_path path)
{
    for (size_t k=0;k<path.n;k++) if (record_role(lp_path_said(path,k))) return true;
    return false;
}

static void branch_tuple(const lp_id *id,Datum path,Datum mask,void *ctx)
{
    Graph *g=ctx;
    if (lp_pg_phys_mask_w0(mask)&g->claim_bit) project_tuple(g,id,geo_of(path).p);
}

/* Nominate from both ends and across the interior. Sweep marked records
 * only when the path mixes them with literal vertices. No label reads.
 * The induced read retains actual placement order, including repetitions. */
static void branches(Graph *g,int i,lp_path path,bool collection)
{
    size_t fan=(size_t)g->fan;
    lp_idmap *candidate=lp_idmap_new();
    for (size_t k=0;k<fan;k++) {
        size_t at=(size_t)((uint64)k*path.n/fan);
        size_t pos[]={at,k,path.n-1-k};
        for (size_t j=0;j<lengthof(pos);j++) {
            if (!collection && !record_role(lp_path_said(path,pos[j]))) continue;
            lp_id child=lp_path_id(path,pos[j]);
            lp_idmap_put(candidate,&child,NULL);
        }
    }
    if (!collection) {
        for (size_t k=0;k<path.n;k++) {
            uint32 role=lp_path_said(path,k);
            if (record_role(role) && lp_idmap_count(candidate)<fan) {
                lp_id child=lp_path_id(path,k);
                lp_idmap_put(candidate,&child,NULL);
            } else if (!record_role(role) && g->next[i].lane[DETAIL].n<fan)
                offer(g,i,DETAIL,lp_path_id(path,k));
            if (lp_idmap_count(candidate)>=fan && g->next[i].lane[DETAIL].n>=fan) break;
        }
    }
    size_t n=lp_idmap_count(candidate);
    if (!n) {lp_idmap_free(candidate);return;}
    int16 *tiers=palloc_array(int16,n);
    lp_pg_lookup_entity_tiers(lp_idmap_keys(candidate),n,tiers);
    Branch *ranked=palloc_array(Branch,n);
    for (size_t k=0;k<n;k++) ranked[k]=(Branch){k,tiers[k]};
    lp_sort(ranked,n,sizeof(Branch),branch_order);
    /* A long record can repeat one predicate thousands of times. Give
     * the other observed predicates a first turn, then fill by altitude.
     * No role is identified by spelling. Standing is checked in induced. */
    if (!collection && n>fan) {
        lp_idmap *predicates=lp_idmap_new();
        lp_pg_lookup_paths(lp_idmap_keys(candidate),n,true,branch_tuple,g);
        for (size_t k=0;k<n;k++) {
            const lp_id *id=lp_idmap_key(candidate,ranked[k].index);
            const RelationParts *p=lp_idmap_lookup(g->projections,id);
            if (p && !p->binary && lp_idmap_find(g->nodes,id)<0) {
                bool fresh;
                lp_idmap_put(predicates,&p->predicate,&fresh);
                if (fresh) offer(g,i,DOWN,*id);
            }
        }
        lp_idmap_free(predicates);
    }
    for (size_t k=0;k<n;k++) offer(g,i,DOWN,*lp_idmap_key(candidate,ranked[k].index));
    pfree(ranked);pfree(tiers);lp_idmap_free(candidate);
}

static void children(const lp_id *id, Datum path, Datum mask, void *ctx)
{
    Graph *g = ctx;
    int i = front_index(g,id);
    if (i < 0) return;
    Geo geo = geo_of(path);
    Neighbors *n=g->next+i;
    bool claim=(lp_pg_phys_mask_w0(mask) & g->claim_bit)!=0;
    if (claim) project_tuple(g,id,geo.p);
    size_t width=geo.p.n;
    if (width>(size_t)g->fan && (n->step.collection || has_records(geo.p))) {
        branches(g,i,geo.p,n->step.collection);
        g->partial=true;
        return;
    }
    for (size_t j=0; j<width; j++) {
        uint32 role=lp_path_said(geo.p,j);
        bool structural=record_role(role) || n->step.collection ||
            (role==0 && n->witness) || (claim && (j==0 || j+1==geo.p.n));
        offer(g,i,structural ? DOWN : DETAIL,lp_path_id(geo.p,j));
        /* A wide plain path has already been checked for marked roles.
         * Do not probe every remaining literal against a full detail list. */
        if (n->lane[DETAIL].n>=(size_t)g->fan &&
            (n->lane[DOWN].n>=(size_t)g->fan ||
             (width>(size_t)g->fan && !claim && !n->witness))) {
            if (j+1<width) g->partial=true;
            break;
        }
    }
}

typedef struct {
    Graph *g;
    const int *map;
    int n;
} UpCtx;

static void parents(const PgHolderHit *hit,void *ctx)
{
    UpCtx *u=ctx;
    Graph *g=u->g;
    int k=(int)hit->ordinal-1;
    if (k<0 || k>=u->n || hit->hub) return;
    int i=u->map[k];
    if (i<0 || i>=g->n) return;
    if (hit->kind && hit->path) {
        lp_path p=geo_of(hit->path).p;
        uint64 len=lp_path_len(p);
        if (len==2 || len==3) {
            /* Project claims directly onto peer consensus links rather than
             * adding reified [subject · relation · object] tuple hubs into UP. */
            project_tuple(g,&hit->entity,p);
            return;
        }
    }
    offer(g,i,UP,hit->entity);
}

/* Seek candidate claim IDs below a registered source without materializing
 * the whole corpus. Follow the same stored role bits as the record reader.
 * Only a matching primary-index testimony row can admit a witness link. */
typedef struct {
    lp_idmap *next, *plain, *claims;
    size_t fan;
    bool partial, collection;
} Seek;
static void seek_path(const lp_id *id, Datum path, Datum mask, void *ctx)
{
    Seek *s=ctx;
    Geo geo=geo_of(path);
    (void)id; (void)mask;
    bool records=has_records(geo.p);
    size_t width=geo.p.n;
    if (s->collection && !records && width>s->fan) {
        for (size_t j=0;j<s->fan;j++) {
            if (lp_idmap_count(s->plain)>=s->fan) break;
            lp_id child=lp_path_id(geo.p,(size_t)((uint64)j*width/s->fan));
            lp_idmap_put(s->plain,&child,NULL);
        }
        s->partial=true;
        return;
    }
    for (size_t k=0; k<width; k++) {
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
    g->next[i].witness=true;
    Seek s={.claims=lp_idmap_new(),.fan=(size_t)g->fan};
    lp_idmap *level=lp_idmap_new(), *visited=lp_idmap_new();
    lp_idmap_put(level,id,NULL);
    for (size_t depth=0;lp_idmap_count(level) && lp_idmap_count(s.claims)<s.fan;depth++) {
        CHECK_FOR_INTERRUPTS();
        s.collection=depth==1;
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
    lp_pg_lookup_witnesses(g->front,g->n,false,seek_witness,g);
    lp_pg_lookup_paths(g->front,g->n,true,children,g);
    lp_id *up_ids=palloc_array(lp_id,g->n);
    int *up_map=palloc_array(int,g->n);
    int n_up=0;
    for (int i=0; i<g->n; i++) {
        /* Never boomerang UP from a descended glyph/constituent into unrelated holders. */
        if (g->next[i].step.descents>0) continue;
        up_ids[n_up]=g->front[i];
        up_map[n_up++]=i;
    }
    if (n_up>0) {
        UpCtx u={.g=g,.map=up_map,.n=n_up};
        lp_pg_preview_holders(up_ids,n_up,(int64)g->fan+1,parents,&u);
    }
    pfree(up_map);
    pfree(up_ids);
    PgAttrRows a={0};
    lp_pg_read_attestation_pk(g->front,g->n,NULL,&a,NULL);
    for (size_t j=0; j<a.n; j++) {
        int i=front_index(g,&a.v[j].claim);
        if (i>=0) offer(g,i,TESTIMONY,a.v[j].trunk);
    }
    lp_vec_free(&a);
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

static bool advance(Graph *g, Neighbors *n, int hop, int descents)
{
    for (int t=0; t<LANES; t++) {
        int lane=n->turn;
        n->turn=(lane+1)%LANES;
        int cost=n->step.descents+(lane==DETAIL);
        if (hop>1 && cost!=descents) continue;
        IdList *ids=&n->lane[lane];
        while (n->cursor[lane]<ids->n) {
            const lp_id *id=&ids->v[n->cursor[lane]++];
            if (lp_idmap_find(g->nodes,id)>=0) continue;
            if (n->used>=g->fan) {g->partial=true; return false;}
            *(Step *)lp_idmap_get(g->nodes,id,NULL)=(Step){
                .hop=hop,.descents=cost,.collection=n->witness && lane==DOWN};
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
        int16 *tiers=palloc_array(int16,g->n);
        lp_pg_lookup_entity_tiers(g->front,g->n,tiers);
        Branch *order=palloc_array(Branch,g->n);
        int low=hop,high=0;
        for (int i=0;i<g->n;i++) {
            Step step=*(const Step *)lp_idmap_at(g->nodes,start+i);
            order[i]=(Branch){(size_t)i,tiers[i]};
            /* A scalar reached inside a composition can lead to an entire
             * character inventory. Keep that navigation for a scalar seed
             * or when the active structural branches are exhausted. */
            if (hop>1 && tiers[i]<=0 && !step.descents) step.descents=1;
            g->next[i].step=step;
            low=Min(low,step.descents); high=Max(high,step.descents+1);
        }
        lp_sort(order,g->n,sizeof(Branch),branch_order);
        pfree(tiers);
        discover(g);
        /* Round-robin by frontier node and direction. Leave space for the
         * remaining requested layers when breadth exceeds the node budget. */
        int room=g->limit-end;
        int budget=hop==1 ? room : (int)(((int64)room+hops-hop)/(hops-hop+1));
        for (int d=low;d<=high && budget>0;d++) {
            int before=budget;
            bool more=true;
            while (more && budget>0) {
                more=false;
                for (int i=0;i<g->n && budget>0;i++) {
                    if (advance(g,&g->next[order[i].index],hop,d)) {budget--;more=true;}
                }
            }
            if (!budget && more) g->partial=true;
            /* Once a branch has exceeded the preview limits, leave unused
             * room for its next layer instead of filling it with descendants
             * of incidental text. An explicit seed keeps all directions. */
            if (hop==1 || (g->partial && budget<before && hop<hops)) break;
        }
        for (int i=0; i<g->n; i++)
            for (int j=0; j<LANES; j++) lp_vec_free(&g->next[i].lane[j]);
        pfree(order);pfree(g->next);
        start=end;
    }
}

static void emit(Graph *g,const lp_id *from,const lp_id *to,const char *kind,
                 size_t ordinal,uint32 run,uint32 said,const lp_id *claim,const lp_id *predicate)
{
    const Step *h1=lp_idmap_lookup(g->nodes,from), *h2=lp_idmap_lookup(g->nodes,to);
    if (!h1 || !h2 || lp_id_eq(from,to)) return;
    const PgStandingEntry *s=claim ? lp_idmap_lookup(g->standing,claim) : NULL;
    const int64 *w=claim ? lp_idmap_lookup(g->counts,claim) : NULL;
    Datum v[19]={PointerGetDatum(from),PointerGetDatum(to),Int32GetDatum(h1->hop),Int32GetDatum(h2->hop),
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
    g.nodes=lp_idmap_sized(sizeof(Step));
    g.projections=lp_idmap_sized(sizeof(RelationParts));
    g.standing=lp_idmap_sized(sizeof(PgStandingEntry));
    g.counts=lp_idmap_sized(sizeof(int64));
    *(Step *)lp_idmap_get(g.nodes,(const lp_id *)PG_GETARG_POINTER(0),NULL)=(Step){0};
    walk(&g,hops);
    induced(&g);
    lp_idmap_free(g.counts);lp_idmap_free(g.standing);
    lp_idmap_free(g.projections);lp_idmap_free(g.nodes);
    PG_RETURN_NULL();
}
