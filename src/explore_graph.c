/* Bounded Explore walk. The path, testimony and consensus planes share IDs.
 * Discovery drops duplicate vertices, never ordered placements. The final
 * induced read also returns links across branches and back to earlier hops. */
#include "pg_core.h"
#include "frontier_gin_internal.h"
#include "catalog/pg_type.h"
#include "utils/array.h"
#include "utils/builtins.h"
#include "executor/instrument.h"
#include "portability/instr_time.h"
#include <ctype.h>

#define GF_CONSENSUS   1u
#define GF_ATTESTATION 2u
#define GF_PATH        4u
#define GF_ALL         (GF_CONSENSUS | GF_ATTESTATION | GF_PATH)

enum Lane { PEER, DOWN, TESTIMONY, UP, DETAIL, LANES };
/* A property of this walk, never a tier on an entity. Entering an
 * unmarked constituent costs one descent. Coming back up from a glyph
 * does not turn its incidental holders into peers of the seed. */
typedef struct {
    int hop, descents;
    bool collection, provenance;
} Step;
typedef struct {
    lp_idmap *lane[LANES], *branches;
    size_t cursor[LANES];
    int turn, used;
    Step step;
    bool witness;
} Neighbors;
typedef struct {
    lp_id subject, predicate, object;
    bool binary, local_out, local_in;
} RelationParts;
typedef struct {
    lp_idmap *nodes, *projections, *standing, *counts, *retired, *expanded;
    lp_idmap *assignments, *sources, *scoped, *branch_tiers, *source_claims;
    size_t testimony_bound, projected_budget;
    size_t next_comparison, tested_postings;
    PgRoutes *properties;
    lp_id *front;
    int n, fan, limit;
    uint32 family_mask;
    bool has_min_tier, has_max_tier;
    int16 min_tier, max_tier;
    int64 min_witnesses;
    lp_mask claim_bit;
    Neighbors *next;
    bool partial;
    FunctionCallInfo call;
    TupleDesc desc;
    Tuplestorestate *rows;
} Graph;

/* EXPLAIN sees one function scan. Expose the work inside that scan to a
 * diagnostic session, without logging handles, labels or witness data. */
typedef struct {
    instr_time time;
    int64 hits, reads;
    bool enabled;
} GraphTrace;

static GraphTrace graph_trace(void)
{
    GraphTrace t = {.enabled = message_level_is_interesting(DEBUG1)};
    if (t.enabled) {
        INSTR_TIME_SET_CURRENT(t.time);
        t.hits = pgBufferUsage.shared_blks_hit;
        t.reads = pgBufferUsage.shared_blks_read;
    }
    return t;
}

static void graph_phase(GraphTrace *t, const char *stage, size_t inputs, size_t results)
{
    if (!t->enabled) return;
    GraphTrace next = graph_trace();
    instr_time elapsed = next.time;
    INSTR_TIME_SUBTRACT(elapsed, t->time);
    elog(DEBUG1, "graph %s inputs=%zu results=%zu hits=" INT64_FORMAT
         " reads=" INT64_FORMAT " ms=%.3f", stage, inputs, results,
         next.hits - t->hits, next.reads - t->reads, INSTR_TIME_GET_MILLISEC(elapsed));
    *t = next;
}

/* Admission consumes fanout only after qualification and after checking the
 * whole graph for duplicates. Any number of earlier proposals can fail either
 * condition. An insertion-ordered set also preserves the first ranked offer. */
static void offer(Graph *g, int i, enum Lane lane, lp_id id)
{
    if (lp_idmap_find(g->nodes, &id) >= 0) return;
    lp_idmap **list = &g->next[i].lane[lane];
    if (!*list) *list = lp_idmap_new();
    lp_idmap_put(*list, &id, NULL);
}

/* The input frontier is a slice of the admission order. */
static int front_index(Graph *g, const lp_id *id)
{
    int64 at = lp_idmap_find(g->nodes, id);
    if (at < 0) return -1;
    int i = (int)at - ((int)lp_idmap_count(g->nodes) - g->n);
    return i >= 0 && i < g->n ? i : -1;
}

/* Direct hits, projected testimony and structural tuples must retain the
 * same directional property policy. Resolve typed predicate heads in
 * batches after collecting each frontier. */
static bool relation_parts(Graph *g,lp_path path,lp_mask mask,RelationParts *parts)
{
    lp_claim_parts c;
    if (!lp_claim_decode(path,&c) || c.arity>3) return false;
    *parts=(RelationParts){.subject=c.subj,.predicate=c.rel,.object=c.obj,.binary=!c.has_relation};
    if (g->properties) {
        parts->local_out=lp_pg_local_step(g->properties,&c,mask,path,true);
        parts->local_in=lp_pg_local_step(g->properties,&c,mask,path,false);
    }
    return true;
}

static void project_tuple(Graph *g,const lp_id *id,lp_path path,lp_mask mask)
{
    RelationParts parts;
    if (relation_parts(g,path,mask,&parts))
        *(RelationParts *)lp_idmap_get(g->projections,id,NULL)=parts;
}

static bool local_route(Graph *g,const RelationParts *p,bool outbound)
{
    return (outbound ? p->local_out : p->local_in) ||
           (!p->binary && lp_pg_internal_head(g->properties,&p->predicate));
}

/* An independently witnessed relational route to an assigned value still
 * allows expansion. A duplicate offer must not cancel that route. */
static void peer_route(Graph *g,const lp_id *peer,bool local)
{
    bool *linked=lp_idmap_get(g->assignments,peer,NULL);
    if (!local) *linked=true;
}

typedef struct { size_t index; int16 tier; } Branch;
static int branch_order(const void *a,const void *b)
{
    const Branch *x=a,*y=b;
    if (x->tier!=y->tier) return x->tier>y->tier ? -1 : 1;
    return (x->index>y->index)-(x->index<y->index);
}

static bool semantic_role(uint32 role)
{
    return role==LP_SAID_RECORD || role==LP_SAID_CLAIM || role==LP_SAID_DEPENDENCE;
}

static bool record_role(uint32 role)
{
    return semantic_role(role) || role==LP_SAID_HOLDS;
}

static bool has_records(lp_path path)
{
    for (size_t k=0;k<path.n;k++) if (record_role(lp_path_said(path,k))) return true;
    return false;
}

static bool is_holds_vein(lp_path path)
{
    bool has_holds = false, has_meta = false;
    for (size_t k=0;k<path.n;k++) {
        uint32 r = lp_path_said(path,k);
        if (r == LP_SAID_HOLDS) has_holds = true;
        else if (r == LP_SAID_METADATA) has_meta = true;
    }
    return has_holds && !has_meta;
}

static bool semantic_walk(const Graph *g)
{
    return (g->family_mask & (GF_CONSENSUS | GF_ATTESTATION)) != 0;
}

static void branch_tuple(const lp_id *id,Datum path,Datum mask,void *ctx)
{
    Graph *g=ctx;
    if (!(lp_pg_phys_mask_w0(mask)&g->claim_bit)) return;
    ScopedGeo geo = geo_of(path);
    project_tuple(g,id,geo.p,lp_pg_phys_mask_w0(mask));
}

/* Rank the complete set of marked records. Unmarked details retain their
 * stored order. The induced read emits every placement of an admitted ID. */
static void branches(Graph *g,int i,lp_path path,bool collection)
{
    bool sem = semantic_walk(g);
    lp_idmap *candidate=lp_idmap_new();
    for (size_t k=0;k<path.n;k++) {
        uint32 role=lp_path_said(path,k);
        lp_id child=lp_path_id(path,k);
        if (collection || (sem ? semantic_role(role) : record_role(role)))
            lp_idmap_put(candidate,&child,NULL);
        else
            offer(g,i,DETAIL,child);
    }
    g->next[i].branches=candidate;
}

/* A tier is a property of the stored path, valid for this snapshot.
 * Reuse it wherever the walk has already read that same path. */
static void load_tiers(Graph *g,lp_idmap *missing)
{
    size_t n=lp_idmap_count(missing);
    if (!n) return;
    int16 *values=palloc_array(int16,n);
    lp_pg_lookup_entity_tiers(lp_idmap_keys(missing),n,values);
    for (size_t k=0;k<n;k++)
        *(int16 *)lp_idmap_get(g->branch_tiers,lp_idmap_key(missing,k),NULL)=values[k];
    pfree(values);
}

static void graph_tiers(Graph *g,const lp_id *ids,size_t n,int16 *out)
{
    lp_idmap *missing=lp_idmap_new();
    for (size_t k=0;k<n;k++)
        if (!lp_idmap_lookup(g->branch_tiers,ids+k)) lp_idmap_put(missing,ids+k,NULL);
    load_tiers(g,missing);
    lp_idmap_free(missing);
    for (size_t k=0;k<n;k++) out[k]=*(const int16 *)lp_idmap_lookup(g->branch_tiers,ids+k);
}

static void rank_branches(Graph *g,int i,lp_idmap *candidate)
{
    bool sem=semantic_walk(g),collection=g->next[i].step.collection;
    size_t n=lp_idmap_count(candidate);
    if (!n) return;
    Branch *ranked=palloc_array(Branch,n);
    for (size_t k=0;k<n;k++) {
        const int16 *tier=lp_idmap_lookup(g->branch_tiers,lp_idmap_key(candidate,k));
        ranked[k]=(Branch){k,tier?*tier:-1};
    }
    lp_sort(ranked,n,sizeof(Branch),branch_order);
    /* A long record can repeat one predicate thousands of times. Give
     * the other observed predicates a first turn, then fill by altitude.
     * No role is identified by spelling. Standing is checked in induced. */
    if (!collection && sem) {
        lp_idmap *predicates=lp_idmap_new();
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
    pfree(ranked);
}

/* The callback only records local occurrences. Resolve the union once per
 * frontier, then scatter by parent. A tuple probe supplies both its tier
 * and its predicate. Collections only need altitude, not path payloads. */
static void resolve_branches(Graph *g)
{
    lp_idmap *tuples=lp_idmap_new(),*missing=lp_idmap_new();
    size_t parents=0,occurrences=0;
    for (int i=0;i<g->n;i++) {
        Neighbors *parent=g->next+i;
        size_t n=lp_idmap_count(parent->branches);
        if (!n) continue;
        parents++;
        occurrences+=n;
        if (!semantic_walk(g) || parent->step.collection) continue;
        for (size_t k=0;k<n;k++) {
            const lp_id *child=lp_idmap_key(parent->branches,k);
            if (!lp_idmap_lookup(g->projections,child)) lp_idmap_put(tuples,child,NULL);
        }
    }
    if (lp_idmap_count(tuples))
        lp_pg_lookup_paths_until(lp_idmap_keys(tuples),lp_idmap_count(tuples),true,
                                 branch_tuple,g,NULL,g->branch_tiers);
    for (int i=0;i<g->n;i++) {
        lp_idmap *ids=g->next[i].branches;
        for (size_t k=0;k<lp_idmap_count(ids);k++) {
            const lp_id *child=lp_idmap_key(ids,k);
            if (!lp_idmap_lookup(g->branch_tiers,child) && lp_idmap_find(tuples,child)<0)
                lp_idmap_put(missing,child,NULL);
        }
    }
    load_tiers(g,missing);
    elog(DEBUG1,"graph branches parents=%zu occurrences=%zu tuples=%zu tier_only=%zu",
         parents,occurrences,lp_idmap_count(tuples),lp_idmap_count(missing));
    lp_idmap_free(missing);
    lp_idmap_free(tuples);
    for (int i=0;i<g->n;i++) {
        lp_idmap *ids=g->next[i].branches;
        if (!ids) continue;
        rank_branches(g,i,ids);
        lp_idmap_free(ids);
        g->next[i].branches=NULL;
    }
}

static void children(const lp_id *id, Datum path, Datum mask, void *ctx)
{
    Graph *g = ctx;
    int i = front_index(g,id);
    if (i < 0 || g->next[i].step.provenance) return;
    ScopedGeo geo = geo_of(path);
    Neighbors *n=g->next+i;
    bool claim=(lp_pg_phys_mask_w0(mask) & g->claim_bit)!=0;
    if (claim) project_tuple(g,id,geo.p,lp_pg_phys_mask_w0(mask));
    size_t width=geo.p.n;
    bool sem = semantic_walk(g);
    /* Storage buckets retain detail priority, including the last member. */
    if (sem && is_holds_vein(geo.p)) {
        for (size_t j=0; j<width; j++) offer(g,i,DETAIL,lp_path_id(geo.p,j));
        return;
    }
    if (n->step.collection || has_records(geo.p)) {
        branches(g,i,geo.p,n->step.collection);
        return;
    }
    for (size_t j=0; j<width; j++) {
        uint32 role=lp_path_said(geo.p,j);
        bool role_artery = sem ? semantic_role(role) : record_role(role);
        bool structural = role_artery || n->step.collection ||
            (role==0 && n->witness) || (claim && (j==0 || j+1==geo.p.n));
        offer(g,i,structural ? DOWN : DETAIL,lp_path_id(geo.p,j));
    }
}

typedef struct {
    Graph *g;
    const int *map;
    int n;
} UpCtx;

static bool parents_complete(int64 ordinal, void *ctx)
{
    UpCtx *u=ctx;
    Graph *g=u->g;
    int i=u->map[ordinal-1];
    /* At most this many IDs can be taken by ALL lanes of this layer.
     * One extra distinct ID proves truncation even if every admission
     * collides with this lane. Tier filters qualify later, so cannot stop. */
    uint64 slots=Min((uint64)g->n*g->fan,(uint64)g->limit-lp_idmap_count(g->nodes));
    if(lp_idmap_count(g->next[i].lane[UP])<=slots)return false;
    if((g->family_mask & GF_CONSENSUS) && !g->min_witnesses)
        lp_idmap_put(g->retired,&g->front[i],NULL);
    return true;
}

static void parents(const PgHolderHit *hit,void *ctx)
{
    UpCtx *u=ctx;
    Graph *g=u->g;
    int k=(int)hit->ordinal-1;
    if (k<0 || k>=u->n || hit->hub) return;
    int i=u->map[k];
    if (i<0 || i>=g->n) return;
    if (hit->path) {
        ScopedGeo geo = geo_of(hit->path);
        lp_path p=geo.p;
        uint64 len=lp_path_len(p);
        if (hit->kind && (len==2 || len==3)) {
            /* Claims are discovered directly via lp_pg_claims_each_direct (GF_CONSENSUS);
             * never add reified [subject · relation · object] tuple hubs into UP. */
            if ((g->family_mask & GF_CONSENSUS) && g->min_witnesses == 0)
                project_tuple(g,&hit->entity,p,hit->form.w[0]);
            return;
        }
        if (semantic_walk(g)) {
            /* Skip anonymous LP_SAID_HOLDS storage-sharding veins when climbing UP. */
            if (is_holds_vein(p)) return;
        }
    }
    if (g->family_mask & GF_PATH) offer(g,i,UP,hit->entity);
}

/* Walk a source's stored record DAG once per distinct ID. A wrapper may be
 * attested itself and contain other claims. Stop at claim leaves, then require
 * the source's own testimony. Graph hops count edges, not storage wrappers. */
typedef struct {
    Graph *g;
    int index;
    lp_idmap *next, *visited, *claims, *roots, *predicates, *fallback, *membership;
    const lp_id *root;
    size_t offset, window, slots, verified, exclusive, all_slots, compared;
    bool spare, collection_children;
    bool done;
} Seek;

/* Every distinct first predicate precedes every replay. Nothing after
 * slots+1 unseen first choices can win this layer, even if all the other
 * nodes admit overlapping choices first. One extra proves truncation.
 * A prefix of raw records, duplicate predicates or misses proves nothing. */
static bool exclusive_choice(const Seek *s,const lp_id *id)
{
    Graph *g=s->g;
    for (int j=0;j<g->n;j++) {
        if (j==s->index) continue;
        for (int k=0;k<LANES;k++) {
            lp_idmap *lane=g->next[j].lane[k];
            if (lane && lp_idmap_find(lane,id)>=0) return false;
        }
    }
    return true;
}

static void verify_candidates(Seek *s)
{
    Graph *g=s->g;
    const lp_id *ids=lp_idmap_keys(s->claims)+s->offset;
    size_t count=lp_idmap_count(s->claims)-s->offset;
    if (!count) return;
    lp_idmap *verified=lp_idmap_new();
    /* Compare scattered claim probes with the witness's actual heap-page
     * runs, without fetching any pages during the estimate. Only a complete
     * MVCC-visible set may replace the composite-key join. The set serves
     * this one witness and is never itself an admission order. */
    if (!s->membership && count>s->compared && g->projected_budget) {
        s->compared=count;
        size_t bound=lp_pg_testimony_bound(s->root,1,g->projected_budget,count);
        if (bound!=SIZE_MAX) {
            s->membership=lp_idmap_new();
            lp_pg_testimony_claims(s->root,1,s->membership,NULL);
            elog(DEBUG1,"graph testimony witness_set=%zu page_budget=%zu prior_probes=%zu",
                 lp_idmap_count(s->membership),count,s->offset);
        }
    }
    if (s->membership) {
        for (size_t k=0;k<count;k++)
            if (lp_idmap_find(s->membership,ids+k)>=0) lp_idmap_put(verified,ids+k,NULL);
    } else {
        PgAttrRows rows={0};
        lp_pg_read_attestation_pk(ids,(int)count,s->roots,&rows,NULL);
        for (size_t k=0;k<rows.n;k++) lp_idmap_put(verified,&rows.v[k].claim,NULL);
        lp_vec_free(&rows);
    }
    size_t n=lp_idmap_count(verified);
    s->verified+=n;
    Graph batch={.projections=lp_idmap_sized(sizeof(RelationParts)),.claim_bit=g->claim_bit};
    if (n) lp_pg_lookup_paths_until(lp_idmap_keys(verified),n,true,branch_tuple,&batch,NULL,g->branch_tiers);
    static const lp_id bin_key={{0}};
    for (size_t k=0;k<count && !s->done;k++) {
        const lp_id *cid=ids+k;
        if (lp_idmap_find(verified,cid)<0) continue;
        if (lp_idmap_find(g->nodes,cid)>=0) continue;
        if (g->has_min_tier || g->has_max_tier) {
            const int16 *tier=lp_idmap_lookup(g->branch_tiers,cid);
            if (!tier || *tier<0 || (g->has_min_tier && *tier<g->min_tier) ||
                (g->has_max_tier && *tier>g->max_tier)) continue;
        }
        const RelationParts *p=lp_idmap_lookup(batch.projections,cid);
        bool first=false;
        if (p) lp_idmap_put(s->predicates,p->binary ? &bin_key : &p->predicate,&first);
        if (first) {
            offer(g,s->index,TESTIMONY,*cid);
            if (exclusive_choice(s,cid)) s->exclusive++;
        } else if (lp_idmap_count(s->fallback)<=s->all_slots) {
            lp_idmap_put(s->fallback,cid,NULL);
            if (!s->spare && exclusive_choice(s,cid)) s->spare=true;
        }
        /* A distinct fallback also proves omission once no first choice
         * can enter. It cannot outrank a first choice. */
        s->done=s->exclusive>s->slots || (s->exclusive==s->slots && s->spare) ||
                (g->next[s->index].lane[TESTIMONY] && lp_idmap_count(g->next[s->index].lane[TESTIMONY])>s->all_slots);
    }
    lp_idmap_free(batch.projections);
    lp_idmap_free(verified);
    s->offset+=count;

    /* Grow the I/O window on sparse lanes. Its size never limits evidence. */
    if (count==s->window) s->window=Min(frontier_window_ids(),s->window*2);
}

static void seek_candidate(Seek *s,const lp_id *id)
{
    lp_idmap_put(s->claims,id,NULL);
    if (lp_idmap_count(s->claims)-s->offset>=s->window) verify_candidates(s);
}

static void seek_path(const lp_id *id, Datum path, Datum mask, void *ctx)
{
    Seek *s=ctx;
    if (!lp_id_eq(id,s->root) && mask && (lp_pg_phys_mask_w0(mask) & s->g->claim_bit)) {
        seek_candidate(s,id);
        return;
    }
    lp_idmap *collections=s->g->next[s->index].lane[DOWN];
    if (collections && lp_idmap_find(collections,id)>=0) s->collection_children=true;
    ScopedGeo geo=geo_of(path);
    bool records=has_records(geo.p);
    for (size_t k=0; k<geo.p.n && !s->done; k++) {
        uint32 role=lp_path_said(geo.p,k);
        if (role==LP_SAID_METADATA || role==LP_SAID_VOICE || role==LP_SAID_TUPLE) continue;
        if (!role && records) continue;
        lp_id child=lp_path_id(geo.p,k);
        if (role==LP_SAID_CLAIM || role==LP_SAID_RECORD)
            seek_candidate(s,&child);
        if (role!=LP_SAID_CLAIM) {
            bool fresh;
            lp_idmap_put(s->visited,&child,&fresh);
            if (fresh) lp_idmap_put(s->next,&child,NULL);
        }
    }
    geo_free(&geo);
}

static void seek_witness(const lp_id *id,const lp_id *lineage,double trust,void *ctx)
{
    Graph *g=ctx;
    int i=front_index(g,id);
    (void)lineage; (void)trust;
    if (i<0 || g->next[i].step.provenance) return;
    g->next[i].witness=true;
    lp_idmap_free(g->source_claims);
    g->source_claims=NULL;
    lp_idmap_put(g->sources,id,NULL);
    g->testimony_bound=SIZE_MAX;
    g->next_comparison=BLCKSZ/sizeof(ItemPointerData);
    g->tested_postings=0;
    /* Previous endpoint scans did not include this source. Recheck the
     * corresponding induced pairs under the enlarged witness set. */
    if (lp_idmap_count(g->scoped)) {
        lp_idmap_free(g->scoped);
        g->scoped=lp_idmap_new();
    }
}

static void seek_testimony(Graph *g,int i)
{
    const lp_id *id=&g->front[i];
    uint64 sources=1;
    for (int j=i+1;j<g->n;j++) if(g->next[j].witness) sources++;
    size_t slots=Min(sources*g->fan,(uint64)g->limit-lp_idmap_count(g->nodes));
    Seek s={.g=g,.index=i,.claims=lp_idmap_new(),.visited=lp_idmap_new(),.root=id,
            .predicates=lp_idmap_new(),.roots=lp_idmap_new(),.fallback=lp_idmap_new(),
            .all_slots=Min((uint64)g->n*g->fan,(uint64)g->limit-lp_idmap_count(g->nodes)),
            .slots=slots,.window=Min(slots+1,frontier_window_ids())};
    lp_idmap *level=lp_idmap_new();
    lp_idmap_put(s.roots,id,NULL);
    lp_idmap_put(level,id,NULL);
    lp_idmap_put(s.visited,id,NULL);
    GraphTrace trace=graph_trace();
    while (!s.done && lp_idmap_count(level)) {
        CHECK_FOR_INTERRUPTS();
        s.next=lp_idmap_new();
        lp_idmap *tiers=s.collection_children ? g->branch_tiers : NULL;
        s.collection_children=false;
        lp_pg_lookup_paths_until(lp_idmap_keys(level),lp_idmap_count(level),true,seek_path,&s,&s.done,tiers);
        if (!s.done && lp_idmap_count(s.claims)>s.offset) verify_candidates(&s);
        graph_phase(&trace,"witness level",lp_idmap_count(level),lp_idmap_count(s.next));
        elog(DEBUG1,"graph candidates=%zu verified=%zu predicates=%zu",s.offset,s.verified,lp_idmap_count(s.predicates));
        lp_idmap_free(level);
        level=s.next;
    }
    for (size_t k=0;k<lp_idmap_count(s.fallback);k++)
        offer(g,i,TESTIMONY,*lp_idmap_key(s.fallback,k));
    lp_idmap_free(level);
    lp_idmap_free(s.visited);
    lp_idmap_free(s.claims);
    lp_idmap_free(s.roots);
    /* This membership set is exact only for its own source. Reuse it
     * while the active scope is identical, never for a wider scope. */
    if (s.membership && lp_idmap_count(g->sources)==1 && lp_idmap_find(g->sources,id)>=0) {
        lp_idmap_free(g->source_claims);
        g->source_claims=s.membership;
        s.membership=NULL;
        g->testimony_bound=lp_idmap_count(g->source_claims);
        g->next_comparison=SIZE_MAX;
    }
    lp_idmap_free(s.membership);
    lp_idmap_free(s.predicates);
    lp_idmap_free(s.fallback);
}

typedef struct {
    int front_idx;
    lp_id claim;
    lp_id peer;
    RelationParts parts;
    double confidence;
    int64 matches;
    PgStandingEntry standing;
} PeerHit;
typedef lp_vec(PeerHit) PeerHitVec;

typedef struct {
    Graph *g;
    const int *map;
    int n;
    PeerHitVec hits;
} PeerCtx;

static void claim_peer_hit(const PgClaimHit *hit, void *context)
{
    PeerCtx *pc = context;
    int k = (int)hit->i - 1;
    if (k < 0 || k >= pc->n || !hit->path) return;
    int i = pc->map[k];
    if (i < 0 || i >= pc->g->n) return;
    ScopedGeo geo = geo_of(hit->path);
    lp_path p = geo.p;
    RelationParts parts;
    if (!relation_parts(pc->g,p,hit->mask,&parts)) return;
    lp_id subject = parts.subject, object = parts.object;
    const lp_id *anchor = &pc->g->front[i];
    lp_id peer;
    if (lp_id_eq(&subject, anchor) && !lp_id_eq(&object, anchor)) peer = object;
    else if (lp_id_eq(&object, anchor) && !lp_id_eq(&subject, anchor)) peer = subject;
    else {
        if ((pc->g->family_mask & GF_PATH) && !pc->g->min_witnesses)
            *(RelationParts *)lp_idmap_get(pc->g->projections,&hit->entity,NULL)=parts;
        return;
    }
    PeerHit *ph = lp_vec_add(&pc->hits);
    ph->front_idx = i;
    ph->claim = hit->entity;
    ph->peer = peer;
    ph->parts = parts;
    lp_rating r = { hit->rating, hit->deviation, hit->volatility };
    ph->confidence = lp_confidence(&r, 2.0);
    ph->matches = hit->matches;
    ph->standing = (PgStandingEntry){
        .rating = hit->rating,
        .deviation = hit->deviation,
        .volatility = hit->volatility,
        .matches = hit->matches,
        .present = true,
    };
}

static int peer_hit_order(const void *a, const void *b)
{
    const PeerHit *x = a, *y = b;
    if (x->confidence != y->confidence) return x->confidence > y->confidence ? -1 : 1;
    if (x->matches != y->matches) return x->matches > y->matches ? -1 : 1;
    int c = memcmp(x->claim.b, y->claim.b, sizeof(lp_id));
    return c ? c : memcmp(x->peer.b, y->peer.b, sizeof(lp_id));
}

static int pair_order(const void *a, const void *b);

/* Ranked endpoint hits carry standings. Resolve only the remaining
 * structural projections, at most once per snapshot, including misses. */
static void missing_standings(Graph *g,lp_idmap *claims)
{
    lp_idmap *unknown=lp_idmap_new();
    for(size_t k=0;k<lp_idmap_count(claims);k++){
        const lp_id *claim=lp_idmap_key(claims,k);
        /* Discovery can offer peers only at the current endpoints. A path
         * containing a frontier ID solely in predicate position cannot
         * offer either endpoint. Leave its standing unknown until a later
         * frontier needs it or the induced read selects it. */
        if (claims == g->projections) {
            const RelationParts *p = lp_idmap_at(claims,k);
            if (front_index(g,&p->subject)<0 && front_index(g,&p->object)<0)
                continue;
        }
        if(lp_idmap_find(g->standing,claim)<0)lp_idmap_put(unknown,claim,NULL);
    }
    size_t n=lp_idmap_count(unknown);
    if(n){
        lp_pg_lookup_standings(lp_idmap_keys(unknown),n,g->standing);
        for(size_t k=0;k<n;k++){
            bool fresh;
            PgStandingEntry *st=lp_idmap_get(g->standing,lp_idmap_key(unknown,k),&fresh);
            if(fresh)*st=(PgStandingEntry){0};
        }
    }
    lp_idmap_free(unknown);
}

typedef struct {
    lp_idmap *wanted, *candidates;
    size_t projected;
    AttrNumber entity, path, mask;
    lp_mask256 bits;
    bool both;
    Graph *graph;
} WitnessJoin;

/* Compare costs only as a new endpoint union grows. Testing the entire
 * testimony index for every tiny endpoint set is itself a large scan.
 * Failed estimates can be reused across frontiers under this snapshot. */
static bool continue_endpoint_join(WitnessJoin *j)
{
    Graph *g=j->graph;
    size_t size=lp_idmap_count(j->candidates);
    if (size>=g->next_comparison) {
        size_t budget=Min(g->projected_budget,size*2);
        g->testimony_bound=lp_pg_testimony_bound(lp_idmap_keys(g->sources),
                                                 lp_idmap_count(g->sources),budget,SIZE_MAX);
        /* Only a count-only probe can prove that a smaller posting budget
         * would also fail. Keep that proof until the witness set changes. */
        g->tested_postings=budget;
        g->next_comparison=(budget==g->projected_budget || g->testimony_bound!=SIZE_MAX)
                           ? SIZE_MAX : budget+1;
    }
    return size<g->testimony_bound;
}

static bool witness_candidate(TupleTableSlot *slot,void *ctx)
{
    WitnessJoin *j=ctx;
    bool missing;
    Datum mask=slot_getattr(slot,j->mask,&missing);
    if (missing || !lp_pg_gin_mask_matches(mask,&j->bits)) return true;
    Datum datum=slot_getattr(slot,j->path,&missing);
    if (missing) ereport(ERROR,(errmsg("null claim path in graph witness join")));
    ScopedGeo geo=geo_of(datum);
    uint64 len=lp_path_len(geo.p);
    if (len==2 || len==3) {
        lp_id first=lp_path_id(geo.p,0),last=lp_path_id(geo.p,geo.p.n-1);
        bool a=lp_idmap_find(j->wanted,&first)>=0,b=lp_idmap_find(j->wanted,&last)>=0;
        if (j->both ? a && b : a || b) {
            Datum id=slot_getattr(slot,j->entity,&missing);
            if (missing) ereport(ERROR,(errmsg("null claim identity in graph witness join")));
            const lp_id *claim=(const lp_id *)DatumGetPointer(id);
            bool fresh;
            lp_idmap_put(j->candidates,claim,&fresh);
            if (fresh && j->graph->source_claims && lp_idmap_find(j->graph->source_claims,claim)>=0) {
                project_tuple(j->graph,claim,geo.p,lp_pg_phys_mask_w0(mask));
                j->projected++;
            }
        }
    }
    geo_free(&geo);
    return continue_endpoint_join(j);
}

/* Compare the complete endpoint x witness key set with both dimensions
 * of a source scan. A tightly packed witness still costs a visibility
 * check and a hash insertion per row. The index-only estimate selects
 * the access path. Only the subsequent MVCC scan supplies evidence. */
static const char *witness_intersect(Graph *g,lp_idmap *wanted,lp_idmap *observed)
{
    size_t n=lp_idmap_count(wanted);
    const lp_id *ids=lp_idmap_keys(wanted);
    if (!n) return "empty";
    size_t nw=lp_idmap_count(g->sources);
    size_t budget=nw>g->projected_budget/n ? g->projected_budget : nw*n;
    bool larger=g->testimony_bound==SIZE_MAX ? g->tested_postings>=budget :
                                                g->testimony_bound>budget;
    if (budget && !larger &&
        lp_pg_testimony_bound(lp_idmap_keys(g->sources),nw,budget,n)!=SIZE_MAX) {
        g->source_claims=lp_idmap_new();
        lp_pg_testimony_claims(lp_idmap_keys(g->sources),lp_idmap_count(g->sources),
                               g->source_claims,NULL);
        g->testimony_bound=lp_idmap_count(g->source_claims);
        g->next_comparison=SIZE_MAX;
        for (size_t i=0;i<n;i++)
            if (lp_idmap_find(g->source_claims,ids+i)>=0) lp_idmap_put(observed,ids+i,NULL);
        return "page intersection";
    }
    elog(DEBUG1,"graph composite join claims=%zu witnesses=%zu projection_budget=%zu tested=%zu",
         n,nw,budget,g->tested_postings);
    PgAttrRows rows={0};
    lp_pg_read_attestation_pk(ids,(int)n,g->sources,&rows,NULL);
    for (size_t i=0;i<rows.n;i++) lp_idmap_put(observed,&rows.v[i].claim,NULL);
    lp_vec_free(&rows);
    return "endpoint";
}

/* Project only witnessed claims incident to an endpoint we need. The
 * predicate preview is an admission order, never a pool of peer edges. */
static void witness_edges(Graph *g,bool induced)
{
    if (!lp_idmap_count(g->sources) || !(g->family_mask & GF_CONSENSUS) ||
        (!induced && g->min_witnesses)) return;
    size_t total=induced ? lp_idmap_count(g->nodes) : (size_t)g->n;
    const lp_id *keys=induced ? lp_idmap_keys(g->nodes) : g->front;
    lp_id *rest=palloc_array(lp_id,total);
    int count=0;
    for (size_t k=0;k<total;k++) {
        if (lp_idmap_find(g->expanded,keys+k)>=0 || lp_idmap_find(g->scoped,keys+k)>=0) continue;
        rest[count++]=keys[k];
        if (!induced) lp_idmap_put(g->scoped,keys+k,NULL);
    }
    if (count) {
        lp_idmap *wanted=lp_idmap_new(), *observed=lp_idmap_new();
        Oid target=lp_pg_relation("physicality");
        const char *cols[]={"entity","path","tier","mask"},*column;
        Relation paths=lp_pg_read_parent(target,&column,cols,lengthof(cols));
        WitnessJoin join={.wanted=lp_idmap_new(),.candidates=wanted,.both=induced,
                         .entity=get_attnum(target,"entity"),.path=get_attnum(target,"path"),
                         .mask=get_attnum(target,"mask"),.bits=lp_pg_gin_low_mask(g->claim_bit)};
        for (int k=0;k<count;k++) lp_idmap_put(join.wanted,rest+k,NULL);
        /* Compare actual endpoint candidates with an index-only upper
         * bound for the other side. A tiny witness on a common glyph can
         * be exhausted long before its endpoint bitmap. Use the same
         * snapshot for both sides. Never retain a prefix as evidence. */
        join.graph=g;
        lp_pg_gin_scan_container_rows(paths,column,join.wanted,3,NULL,false,
                                      induced ? 1 : 3,induced ? join.wanted : NULL,
                                      join.bits,false,0,-1,-1,witness_candidate,&join);
        table_close(paths,NoLock);
        lp_idmap_free(join.wanted);
        const char *plan="membership";
        if (lp_idmap_count(wanted)>=g->testimony_bound) {
            plan="witness";
            /* Complete witness-side projection also covers future endpoint
             * batches and the induced read. Newly discovered witnesses
             * start their own join. Account for retained projection memory. */
            if (g->source_claims) {
                lp_idmap_free(observed);
                observed=g->source_claims;
                g->source_claims=NULL;
            } else lp_pg_testimony_claims(lp_idmap_keys(g->sources),lp_idmap_count(g->sources),observed,NULL);
            g->projected_budget-=Min(g->projected_budget,lp_idmap_count(observed));
            lp_idmap_free(g->sources);
            g->sources=lp_idmap_new();
        } else if (!g->source_claims) plan=witness_intersect(g,wanted,observed);
        if (lp_idmap_count(observed))
            lp_pg_lookup_paths(lp_idmap_keys(observed),lp_idmap_count(observed),true,branch_tuple,g);
        elog(DEBUG1,"graph scoped endpoints=%d candidates=%zu witnessed=%zu plan=%s",count,
             lp_idmap_count(wanted),join.projected+lp_idmap_count(observed),plan);
        lp_idmap_free(wanted);
        lp_idmap_free(observed);
    }
    pfree(rest);
}

static void discover(Graph *g)
{
    GraphTrace trace=graph_trace();
    if (g->family_mask & GF_ATTESTATION)
        lp_pg_lookup_witnesses(g->front,g->n,false,seek_witness,g);
    graph_phase(&trace,"witnesses",g->n,lp_idmap_count(g->projections));
    if (g->family_mask & GF_PATH) {
        lp_pg_lookup_paths_until(g->front,g->n,true,children,g,NULL,g->branch_tiers);
        resolve_branches(g);
    }
    graph_phase(&trace,"children",g->n,lp_idmap_count(g->projections));

    lp_id *up_ids=palloc_array(lp_id,g->n);
    int *up_map=palloc_array(int,g->n);
    int n_up=0;
    for (int i=0; i<g->n; i++) {
        /* Never boomerang UP from a descended glyph/constituent into unrelated holders or claims. */
        if (g->next[i].step.descents>0 || g->next[i].step.provenance) continue;
        up_ids[n_up]=g->front[i];
        up_map[n_up++]=i;
    }
    if (n_up>0 && (g->family_mask & GF_PATH)) {
        UpCtx u={.g=g,.map=up_map,.n=n_up};
        /* A preview can consist entirely of tuples or visited parents. */
        if (g->has_min_tier || g->has_max_tier)
            lp_pg_holders_direct(up_ids,n_up,NULL,0,true,-1,-1,3,0,0,parents,&u);
        else
            lp_pg_holders_until(up_ids,n_up,parents,parents_complete,&u);
    }
    graph_phase(&trace,"parents",n_up,lp_idmap_count(g->projections));
    if (n_up>0 && (g->family_mask & GF_CONSENSUS)) {
        PeerCtx pc={.g=g,.map=up_map,.n=n_up};
        /* Only first/last endpoints can be peers. No raw claim prefix
         * proves sufficiency under witness, tier and distinct-peer filters. */
        lp_pg_claims_each_direct(up_ids, n_up, -1, g->claim_bit,
                                 NULL, 0, 3, NULL, 0, 0, NULL, 0,
                                 claim_peer_hit, &pc);
        for(int k=0;k<n_up;k++)lp_idmap_put(g->expanded,&up_ids[k],NULL);
        if (pc.hits.n && message_level_is_interesting(DEBUG1)) {
            size_t *by_front=palloc0_array(size_t,g->n);
            size_t largest=0;
            int item=0;
            for (size_t k=0;k<pc.hits.n;k++) {
                int pos=pc.hits.v[k].front_idx;
                if (++by_front[pos]>largest) { largest=by_front[pos]; item=pos; }
            }
            char hex[33];
            lp_id_hex(g->front+item,hex);
            elog(DEBUG1,"graph direct peers=%zu largest=%zu anchor=%s",pc.hits.n,largest,hex);
            pfree(by_front);
        }
        if (pc.hits.n > 1)
            lp_sort(pc.hits.v, pc.hits.n, sizeof(PeerHit), peer_hit_order);
        lp_idmap *wit_counts = NULL;
        if (g->min_witnesses > 0 && pc.hits.n > 0) {
            lp_idmap *cset = lp_idmap_new();
            for (size_t k = 0; k < pc.hits.n; k++)
                lp_idmap_put(cset, &pc.hits.v[k].claim, NULL);
            PgAttrRows ca = { 0 };
            lp_pg_read_attestation_pk(lp_idmap_keys(cset), (int)lp_idmap_count(cset), NULL, &ca, NULL);
            if (ca.n > 1) lp_sort(ca.v, ca.n, sizeof(*ca.v), pair_order);
            wit_counts = lp_idmap_sized(sizeof(int64));
            for (size_t k = 0; k < ca.n; k++) {
                if (k && !pair_order(&ca.v[k - 1], &ca.v[k])) continue;
                bool fresh = false;
                int64 *w = lp_idmap_get(wit_counts, &ca.v[k].claim, &fresh);
                *w = fresh ? 1 : *w + 1;
            }
            lp_vec_free(&ca);
            lp_idmap_free(cset);
        }
        /* Register all surviving consensus projections/standings first so induced()
         * captures cross-links, then diversify PEER admission across distinct predicates
         * (round 1: top hit per predicate, round 2: 2nd hit, round 3: remaining) so a single
         * high-frequency predicate cannot starve semantic arteries. */
        bool *eligible = pc.hits.n > 0 ? palloc0_array(bool, pc.hits.n) : NULL;
        lp_pg_routes_resolve(g->properties);
        for (size_t k = 0; k < pc.hits.n; k++) {
            PeerHit *ph = &pc.hits.v[k];
            if (g->min_witnesses > 0) {
                const int64 *wc = wit_counts ? lp_idmap_lookup(wit_counts, &ph->claim) : NULL;
                if (!wc || *wc < g->min_witnesses) continue;
            }
            *(RelationParts *)lp_idmap_get(g->projections, &ph->claim, NULL) = ph->parts;
            *(PgStandingEntry *)lp_idmap_get(g->standing, &ph->claim, NULL) = ph->standing;
            peer_route(g,&ph->peer,local_route(g,&ph->parts,lp_id_eq(&ph->peer,&ph->parts.object)));
            eligible[k] = true;
        }
        if (pc.hits.n > 0) {
            lp_idmap **pred_seen = palloc0_array(lp_idmap *, g->n);
            static const lp_id bin_key = {{0}};
            for (int round = 1; round <= 3; round++) {
                for (size_t k = 0; k < pc.hits.n; k++) {
                    if (!eligible[k]) continue;
                    const PeerHit *ph = &pc.hits.v[k];
                    if (round < 3) {
                        if (!pred_seen[ph->front_idx])
                            pred_seen[ph->front_idx] = lp_idmap_sized(sizeof(int));
                        const lp_id *pkey = ph->parts.binary ? &bin_key : &ph->parts.predicate;
                        bool fresh = false;
                        int *cnt = lp_idmap_get(pred_seen[ph->front_idx], pkey, &fresh);
                        if (fresh) *cnt = 0;
                        if (*cnt >= round) continue;
                        (*cnt)++;
                    }
                    offer(g, ph->front_idx, PEER, ph->peer);
                    eligible[k] = false;
                }
            }
            for (int fi = 0; fi < g->n; fi++)
                if (pred_seen[fi]) lp_idmap_free(pred_seen[fi]);
            pfree(pred_seen);
            pfree(eligible);
        }
        if (wit_counts) lp_idmap_free(wit_counts);
        lp_vec_free(&pc.hits);
    }
    pfree(up_map);
    pfree(up_ids);
    graph_phase(&trace,"peers",n_up,lp_idmap_count(g->projections));

    witness_edges(g,false);
    if (g->family_mask & GF_ATTESTATION) {
        PgAttrRows a={0};
        lp_pg_read_attestation_pk(g->front,g->n,NULL,&a,NULL);
        for (size_t j=0; j<a.n; j++) {
            int i=front_index(g,&a.v[j].claim);
            if (i>=0) offer(g,i,TESTIMONY,a.v[j].trunk);
        }
        lp_vec_free(&a);
    }
    if ((g->family_mask & GF_CONSENSUS) && g->min_witnesses == 0 && lp_idmap_count(g->projections) > 0) {
        lp_pg_routes_resolve(g->properties);
        missing_standings(g,g->projections);
        /* A bitmap is visited by heap location and its partition order is
         * adaptive. Rank projected claims by the same evidence and identity
         * order as direct peers before offering either endpoint. */
        PeerHitVec projected={0};
        for (size_t k=0; k<lp_idmap_count(g->projections); k++) {
            const RelationParts *p=lp_idmap_at(g->projections,k);
            int i=front_index(g,&p->subject), j=front_index(g,&p->object);
            if (i<0 && j<0) continue;
            const lp_id *id=lp_idmap_key(g->projections,k);
            const PgStandingEntry *st=lp_idmap_lookup(g->standing,id);
            if (!st || !st->present) continue;
            lp_rating rating={st->rating,st->deviation,st->volatility};
            double confidence=lp_confidence(&rating,2.0);
            if (i>=0) {
                peer_route(g,&p->object,local_route(g,p,true));
                PeerHit *hit=lp_vec_add(&projected);
                *hit=(PeerHit){.claim=*id,.peer=p->object,.front_idx=i,.confidence=confidence,.matches=st->matches};
            }
            if (j>=0) {
                peer_route(g,&p->subject,local_route(g,p,false));
                PeerHit *hit=lp_vec_add(&projected);
                *hit=(PeerHit){.claim=*id,.peer=p->subject,.front_idx=j,.confidence=confidence,.matches=st->matches};
            }
        }
        if (projected.n>1) lp_sort(projected.v,projected.n,sizeof(PeerHit),peer_hit_order);
        for (size_t k=0;k<projected.n;k++) {
            const PeerHit *hit=projected.v+k;
            offer(g,hit->front_idx,PEER,hit->peer);
        }
        lp_vec_free(&projected);
    }
    graph_phase(&trace,"evidence",g->n,lp_idmap_count(g->standing));
    for (int i=0;i<g->n;i++) {
        if (!g->next[i].witness) continue;
        lp_idmap *inverse=g->next[i].lane[TESTIMONY];
        g->next[i].lane[TESTIMONY]=NULL;
        seek_testimony(g,i);
        for (size_t k=0;k<lp_idmap_count(inverse);k++)
            offer(g,i,TESTIMONY,*lp_idmap_key(inverse,k));
        lp_idmap_free(inverse);
    }
}

static void filter_tiers(Graph *g)
{
    if (!g->has_min_tier && !g->has_max_tier) return;
    lp_idmap *cands = lp_idmap_new();
    for (int i = 0; i < g->n; i++) {
        for (int l = 0; l < LANES; l++) {
            lp_idmap *list = g->next[i].lane[l];
            for (size_t k = 0; k < lp_idmap_count(list); k++)
                lp_idmap_put(cands, lp_idmap_key(list,k), NULL);
        }
    }
    size_t nc = lp_idmap_count(cands);
    if (!nc) { lp_idmap_free(cands); return; }
    const lp_id *keys = lp_idmap_keys(cands);
    int16 *tiers = palloc_array(int16, nc);
    graph_tiers(g,keys,nc,tiers);
    const lp_tier0_record *t0 = lp_pg_tier0();
    for (size_t k = 0; k < nc; k++) {
        if (lp_tier0_codepoint(t0, &keys[k]) >= 0)
            tiers[k] = 0;
    }
    for (int i = 0; i < g->n; i++) {
        for (int l = 0; l < LANES; l++) {
            lp_idmap *list = g->next[i].lane[l];
            if (!list) continue;
            lp_idmap *kept=lp_idmap_new();
            for (size_t k = 0; k < lp_idmap_count(list); k++) {
                int64 at = lp_idmap_find(cands, lp_idmap_key(list,k));
                int16 t = (at >= 0) ? tiers[at] : -1;
                if (t < 0) continue;
                if (g->has_min_tier && t < g->min_tier) continue;
                if (g->has_max_tier && t > g->max_tier) continue;
                lp_idmap_put(kept,lp_idmap_key(list,k),NULL);
            }
            lp_idmap_free(list);
            g->next[i].lane[l]=kept;
        }
    }
    pfree(tiers);
    lp_idmap_free(cands);
}

static const enum Lane artery_schedule[] = { PEER, PEER, TESTIMONY, DOWN, PEER, UP };

static bool advance(Graph *g, Neighbors *n, int hop, int descents)
{
    if (descents == n->step.descents) {
        const int nsched = (int)lengthof(artery_schedule);
        for (int t = 0; t < nsched; t++) {
            int slot = n->turn % nsched;
            n->turn = (slot + 1) % nsched;
            enum Lane lane = artery_schedule[slot];
            lp_idmap *ids = n->lane[lane];
            while (n->cursor[lane] < lp_idmap_count(ids)) {
                const lp_id *id = lp_idmap_key(ids,n->cursor[lane]++);
                if (lp_idmap_find(g->nodes, id) >= 0) continue;
                if (n->used >= g->fan || lp_idmap_count(g->nodes) >= (size_t)g->limit) { g->partial = true; return false; }
                /* Keep a mask-confirmed property and its edge. The reverse
                 * set of all bearers does not follow from that assignment. */
                const bool *linked=lp_idmap_lookup(g->assignments,id);
                bool terminal=lane==PEER && linked && !*linked;
                if (lane==DOWN && g->properties && (!linked || !*linked)) {
                    const RelationParts *p=lp_idmap_lookup(g->projections,g->front+(n-g->next));
                    if (p && lp_id_eq(&p->object,id) && !lp_id_eq(&p->subject,id))
                        terminal=local_route(g,p,true);
                }
                /* An inverse testimony supplies provenance. Enumerating
                 * the entire source would join unrelated claims through
                 * a common witness. Explicit witness roots and dedicated
                 * testimony walks still enumerate the verified record DAG. */
                bool provenance=lane==TESTIMONY && !n->witness && (g->family_mask & GF_CONSENSUS);
                *(Step *)lp_idmap_get(g->nodes, id, NULL) = (Step){
                    .hop = hop, .descents = descents+terminal,
                    .collection = n->witness && lane == DOWN, .provenance = provenance
                };
                n->used++;
                return true;
            }
        }
        return false;
    }
    if (descents == n->step.descents + 1) {
        lp_idmap *ids = n->lane[DETAIL];
        while (n->cursor[DETAIL] < lp_idmap_count(ids)) {
            const lp_id *id = lp_idmap_key(ids,n->cursor[DETAIL]++);
            if (lp_idmap_find(g->nodes, id) >= 0) continue;
            if (n->used >= g->fan || lp_idmap_count(g->nodes) >= (size_t)g->limit) { g->partial = true; return false; }
            *(Step *)lp_idmap_get(g->nodes, id, NULL) = (Step){
                .hop = hop, .descents = descents, .collection = false
            };
            n->used++;
            return true;
        }
    }
    return false;
}

static void walk(Graph *g,int hops)
{
    int start=0;
    for (int64 layer=1; layer<=hops; layer++) {
        int hop=(int)layer;
        CHECK_FOR_INTERRUPTS();
        int end=(int)lp_idmap_count(g->nodes);
        if (end==start) break;
        g->n=end-start;
        /* Admission can relocate nodes. Keep the current parents stable
         * while consulting the claim that owns a DOWN occurrence. */
        g->front=palloc_array(lp_id,g->n);
        memcpy(g->front,lp_idmap_keys(g->nodes)+start,g->n*sizeof(lp_id));
        g->next=palloc0_array(Neighbors,g->n);
        int16 *tiers=palloc_array(int16,g->n);
        graph_tiers(g,g->front,g->n,tiers);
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
        g->assignments=lp_idmap_sized(sizeof(bool));
        discover(g);
        filter_tiers(g);
        /* Breadth first. Reserving slots for hypothetical deeper layers
         * loses siblings when those layers are empty. advance() checks a
         * real unseen candidate before reporting an exhausted bound. */
        for (int d=low;d<=high;d++) {
            bool more=true;
            while (more) {
                more=false;
                for (int i=0;i<g->n;i++)
                    if (advance(g,&g->next[order[i].index],hop,d)) more=true;
            }
        }
        for (int i=0; i<g->n; i++)
            for (int j=0; j<LANES; j++) lp_idmap_free(g->next[i].lane[j]);
        lp_idmap_free(g->assignments);
        pfree(order);pfree(g->next);pfree(g->front);
        if (g->partial && lp_idmap_count(g->nodes)>=(size_t)g->limit) break;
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
    ScopedGeo geo=geo_of(path);
    if (lp_pg_phys_mask_w0(mask)&g->claim_bit) project_tuple(g,id,geo.p,lp_pg_phys_mask_w0(mask));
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
static void induced_claim(const PgClaimHit *hit,void *context)
{
    ScopedGeo geo = geo_of(hit->path);
    project_tuple(context,&hit->entity,geo.p,hit->mask);
}

static void induced(Graph *g)
{
    const lp_id *ids=lp_idmap_keys(g->nodes);
    size_t n=lp_idmap_count(g->nodes);
    if (g->family_mask & GF_PATH)
        lp_pg_lookup_paths(ids,n,true,placements,g);
    /* A retired parent scan may have encountered the anchor only in
     * predicate position. Recover those cross-branch edges with BOTH
     * endpoints constrained to the final admitted set. */
    if (lp_idmap_count(g->retired)){
        /* Expanded endpoints were already exhausted in both directions. */
        int count=0;
        lp_id *rest=palloc_array(lp_id,n);
        for(size_t i=0;i<n;i++)
            if(lp_idmap_find(g->expanded,&ids[i])<0)rest[count++]=ids[i];
        if(count)
            lp_pg_claims_each_direct(rest,count,-1,g->claim_bit,NULL,0,1,
                                     lp_idmap_keys(g->retired),(int)lp_idmap_count(g->retired),
                                     3,rest,count,induced_claim,g);
        pfree(rest);
    }
    witness_edges(g,true);
    lp_idmap *claims=lp_idmap_new();
    if (g->family_mask & GF_ATTESTATION)
        for(size_t i=0;i<n;i++) lp_idmap_put(claims,&ids[i],NULL);
    if (g->family_mask & GF_CONSENSUS) {
        for(size_t i=0;i<lp_idmap_count(g->projections);i++) {
            const RelationParts *p=lp_idmap_at(g->projections,i);
            if(lp_idmap_find(g->nodes,&p->subject)>=0 && lp_idmap_find(g->nodes,&p->object)>=0)
                lp_idmap_put(claims,lp_idmap_key(g->projections,i),NULL);
        }
    }
    PgAttrRows a={0};
    if (lp_idmap_count(claims) > 0) {
        missing_standings(g,claims);
        lp_pg_read_attestation_pk(lp_idmap_keys(claims),(int)lp_idmap_count(claims),NULL,&a,NULL);
    }
    if(a.n>1) lp_sort(a.v,a.n,sizeof(*a.v),pair_order);
    for(size_t i=0;i<a.n;i++) {
        if(i && !pair_order(&a.v[i-1],&a.v[i]))continue;
        bool fresh;
        int64 *w=lp_idmap_get(g->counts,&a.v[i].claim,&fresh);
        *w=fresh?1:*w+1;
    }
    if (g->family_mask & GF_ATTESTATION) {
        for(size_t i=0;i<a.n;i++) {
            if(i && !pair_order(&a.v[i-1],&a.v[i]))continue;
            emit(g,&a.v[i].trunk,&a.v[i].claim,"attestation",0,0,0,&a.v[i].claim,NULL);
        }
    }
    if (g->family_mask & GF_CONSENSUS) {
        for(size_t i=0;i<lp_idmap_count(g->projections);i++) {
            const lp_id *id=lp_idmap_key(g->projections,i);
            const PgStandingEntry *s=lp_idmap_lookup(g->standing,id);
            const int64 *w=lp_idmap_lookup(g->counts,id);
            const RelationParts *p=lp_idmap_at(g->projections,i);
            if(s && s->present && w && *w > 0 && *w >= g->min_witnesses)
                emit(g,&p->subject,&p->object,"consensus",0,0,0,id,p->binary?NULL:&p->predicate);
        }
    }
    lp_vec_free(&a);
    lp_idmap_free(claims);
}

static uint32 parse_families(ArrayType *arr)
{
    Datum *elems = NULL;
    bool *nulls = NULL;
    int nelems = 0;
    deconstruct_array(arr, TEXTOID, -1, false, TYPALIGN_INT, &elems, &nulls, &nelems);
    uint32 mask = 0;
    for (int i = 0; i < nelems; i++) {
        if (nulls[i]) continue;
        char *raw = text_to_cstring(DatumGetTextPP(elems[i]));
        char *s = raw;
        while (*s && isspace((unsigned char)*s)) s++;
        size_t len = strlen(s);
        while (len > 0 && isspace((unsigned char)s[len - 1])) s[--len] = '\0';
        for (size_t k = 0; k < len; k++) s[k] = (char)tolower((unsigned char)s[k]);
        if (!strcmp(s, "consensus") || !strcmp(s, "claim") || !strcmp(s, "claims"))
            mask |= GF_CONSENSUS;
        else if (!strcmp(s, "attestation") || !strcmp(s, "attestations"))
            mask |= GF_ATTESTATION;
        else if (!strcmp(s, "path") || !strcmp(s, "paths") || !strcmp(s, "constituent") || !strcmp(s, "constituents") || !strcmp(s, "tuple"))
            mask |= GF_PATH;
        else {
            char bad[64];
            snprintf(bad, sizeof(bad), "%s", s);
            pfree(raw);
            if (elems) pfree(elems);
            if (nulls) pfree(nulls);
            ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                            errmsg("laplace_graph_walk: unknown edge family \"%s\" (expected consensus, attestation, or path)", bad)));
        }
        pfree(raw);
    }
    if (elems) pfree(elems);
    if (nulls) pfree(nulls);
    if (!mask)
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_graph_walk: families array cannot be empty")));
    return mask;
}

PG_FUNCTION_INFO_V1(laplace_graph_walk);
Datum laplace_graph_walk(PG_FUNCTION_ARGS)
{
    Graph g={.family_mask=GF_ALL,.call=fcinfo};
    g.rows=set_begin(fcinfo,"laplace_graph_walk",&g.desc);
    if (PG_ARGISNULL(0) || PG_ARGISNULL(1) || PG_ARGISNULL(2) || PG_ARGISNULL(3))
        PG_RETURN_NULL();
    g.fan=PG_GETARG_INT32(2);
    g.limit=PG_GETARG_INT32(3);
    int hops=PG_GETARG_INT32(1);
    if (PG_NARGS() >= 5 && !PG_ARGISNULL(4))
        g.family_mask = parse_families(PG_GETARG_ARRAYTYPE_P(4));
    if (PG_NARGS() >= 6 && !PG_ARGISNULL(5)) {
        g.has_min_tier = true;
        g.min_tier = PG_GETARG_INT16(5);
    }
    if (PG_NARGS() >= 7 && !PG_ARGISNULL(6)) {
        g.has_max_tier = true;
        g.max_tier = PG_GETARG_INT16(6);
    }
    if (PG_NARGS() >= 8 && !PG_ARGISNULL(7))
        g.min_witnesses = PG_GETARG_INT64(7);
    if (g.has_min_tier && g.min_tier < 0)
        ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),errmsg("laplace_graph_walk: min_tier cannot be negative")));
    if (g.has_max_tier && g.max_tier < 0)
        ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),errmsg("laplace_graph_walk: max_tier cannot be negative")));
    if (g.has_min_tier && g.has_max_tier && g.min_tier > g.max_tier)
        ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),errmsg("laplace_graph_walk: min_tier (%d) cannot exceed max_tier (%d)", g.min_tier, g.max_tier)));
    if (g.min_witnesses < 0)
        ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),errmsg("laplace_graph_walk: min_witnesses cannot be negative")));

    if(hops<0 || g.fan<0 || g.limit<0)
        ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),errmsg("negative graph bound")));
    if(!hops || !g.fan || g.limit<=1) PG_RETURN_NULL();
    g.claim_bit=lp_pg_kind_mask(LP_KIND_CLAIM);
    if (g.family_mask & GF_CONSENSUS) g.properties=lp_pg_routes();
    g.nodes=lp_idmap_sized(sizeof(Step));
    g.retired=lp_idmap_new();
    g.expanded=lp_idmap_new();
    g.projections=lp_idmap_sized(sizeof(RelationParts));
    g.standing=lp_idmap_sized(sizeof(PgStandingEntry));
    g.counts=lp_idmap_sized(sizeof(int64));
    *(Step *)lp_idmap_get(g.nodes,(const lp_id *)PG_GETARG_POINTER(0),NULL)=(Step){0};
    g.branch_tiers=lp_idmap_sized(sizeof(int16));
    g.sources=lp_idmap_new();g.scoped=lp_idmap_new();
    g.projected_budget=Min((size_t)work_mem*1024/(sizeof(RelationParts)+sizeof(PresenceKey)+
                            2*sizeof(lp_id)),MaxAllocSize/sizeof(PresenceKey));
    walk(&g,hops);
    induced(&g);
    lp_pg_routes_free(g.properties);
    lp_idmap_free(g.branch_tiers);
    lp_idmap_free(g.source_claims);
    lp_idmap_free(g.sources);lp_idmap_free(g.scoped);
    lp_idmap_free(g.retired);
    lp_idmap_free(g.expanded);
    lp_idmap_free(g.counts);lp_idmap_free(g.standing);
    lp_idmap_free(g.projections);lp_idmap_free(g.nodes);
    PG_RETURN_NULL();
}
