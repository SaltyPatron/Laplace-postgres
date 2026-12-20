/* Bounded Explore walk. The path, testimony and consensus planes share IDs.
 * Discovery drops duplicate vertices, never ordered placements. The final
 * induced read also returns links across branches and back to earlier hops. */
#include "pg_core.h"
#include "geo.h"
#include "catalog/pg_type.h"
#include "utils/array.h"
#include "utils/builtins.h"
#include <ctype.h>

#define GF_CONSENSUS   1u
#define GF_ATTESTATION 2u
#define GF_PATH        4u
#define GF_ALL         (GF_CONSENSUS | GF_ATTESTATION | GF_PATH)

typedef lp_vec(lp_id) IdList;
enum Lane { PEER, DOWN, TESTIMONY, UP, DETAIL, LANES };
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

static inline size_t lane_cap(const Graph *g)
{
    if (g->has_min_tier || g->has_max_tier) {
        size_t expanded = (size_t)g->fan * 4u;
        return expanded > 32u ? expanded : 32u;
    }
    return (size_t)g->fan;
}

static void offer(Graph *g, int i, enum Lane lane, lp_id id)
{
    if (lp_idmap_find(g->nodes, &id) >= 0) return;
    IdList *list = &g->next[i].lane[lane];
    for (size_t k=0; k<list->n; k++) if (lp_id_eq(&list->v[k], &id)) return;
    if (list->n >= lane_cap(g)) { g->partial = true; return; }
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

static bool has_semantic_records(lp_path path)
{
    size_t scan = path.n < 64 ? path.n : 64;
    for (size_t k=0;k<scan;k++) if (semantic_role(lp_path_said(path,k))) return true;
    return false;
}

static bool is_holds_vein(lp_path path)
{
    bool has_holds = false, has_meta = false;
    size_t scan = path.n < 64 ? path.n : 64;
    for (size_t k=0;k<scan;k++) {
        uint32 r = lp_path_said(path,k);
        if (r == LP_SAID_HOLDS) has_holds = true;
        else if (r == LP_SAID_METADATA) has_meta = true;
    }
    return has_holds && !has_meta;
}

static bool has_metadata_role(lp_path path)
{
    size_t scan = path.n < 16 ? path.n : 16;
    for (size_t k=0;k<scan;k++) if (lp_path_said(path,k)==LP_SAID_METADATA) return true;
    return false;
}

static bool semantic_walk(const Graph *g)
{
    return (g->family_mask & (GF_CONSENSUS | GF_ATTESTATION)) != 0;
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
    bool sem = semantic_walk(g);
    lp_idmap *candidate=lp_idmap_new();
    for (size_t k=0;k<fan;k++) {
        size_t at=(size_t)((uint64)k*path.n/fan);
        size_t pos[]={at,k,path.n-1-k};
        for (size_t j=0;j<lengthof(pos);j++) {
            uint32 r = lp_path_said(path,pos[j]);
            bool ok = sem ? semantic_role(r) : record_role(r);
            if (!collection && !ok) continue;
            lp_id child=lp_path_id(path,pos[j]);
            lp_idmap_put(candidate,&child,NULL);
        }
    }
    if (!collection) {
        for (size_t k=0;k<path.n;k++) {
            uint32 role=lp_path_said(path,k);
            bool ok = sem ? semantic_role(role) : record_role(role);
            if (ok && lp_idmap_count(candidate)<fan) {
                lp_id child=lp_path_id(path,k);
                lp_idmap_put(candidate,&child,NULL);
            } else if (!ok && g->next[i].lane[DETAIL].n<fan)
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
    bool sem = semantic_walk(g);
    /* Anonymous LP_SAID_HOLDS storage-sharding buckets are internal storage veins,
     * not semantic arteries. When consensus or attestation families are active,
     * keep a small strided sample in DETAIL (capillary) so they never burn DOWN slots. */
    if (sem && is_holds_vein(geo.p)) {
        size_t take = width < (size_t)g->fan ? width : (size_t)g->fan;
        for (size_t k = 0; k < take; k++) {
            size_t at = (width > take) ? (size_t)((uint64)k * width / take) : k;
            offer(g, i, DETAIL, lp_path_id(geo.p, at));
        }
        if (width > take) g->partial = true;
        return;
    }
    if (width>(size_t)g->fan && (n->step.collection || has_records(geo.p))) {
        branches(g,i,geo.p,n->step.collection);
        g->partial=true;
        return;
    }
    for (size_t j=0; j<width; j++) {
        uint32 role=lp_path_said(geo.p,j);
        bool role_artery = sem ? semantic_role(role) : record_role(role);
        bool structural = role_artery || n->step.collection ||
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
    bool demote_detail = false;
    if (hit->path) {
        lp_path p=geo_of(hit->path).p;
        uint64 len=lp_path_len(p);
        if (hit->kind && (len==2 || len==3)) {
            /* Claims are discovered directly via lp_pg_claims_each_direct (GF_CONSENSUS);
             * never add reified [subject · relation · object] tuple hubs into UP. */
            if ((g->family_mask & GF_CONSENSUS) && g->min_witnesses == 0)
                project_tuple(g,&hit->entity,p);
            return;
        }
        if (semantic_walk(g)) {
            /* Skip anonymous LP_SAID_HOLDS storage-sharding veins when climbing UP. */
            if (is_holds_vein(p)) return;
            /* Large flat plain-text documents (no metadata, no claim/record roles)
             * belong at capillary priority so concise containers and trunks win UP. */
            if (len > 256 && !has_metadata_role(p) && !has_semantic_records(p))
                demote_detail = true;
        }
    }
    if (g->family_mask & GF_PATH) offer(g,i,demote_detail ? DETAIL : UP,hit->entity);
}

/* Seek candidate claim IDs below a registered source without materializing
 * the whole corpus. Follow the same stored role bits as the record reader:
 * LP_SAID_CLAIM and mask-flagged claim nodes fill s->claims; LP_SAID_RECORD
 * vertices descend into s->next AND are tracked separately in s->rec_claims
 * so wrapper AST records (Lean/TeX/Wikidata) never stop descent early while
 * directly-attested LP_SAID_RECORD corpora (e.g. ATOMIC10X) are also found.
 * Only a matching primary-index testimony row can admit a witness link. */
typedef struct {
    lp_idmap *next, *plain, *claims, *rec_claims;
    lp_mask claim_bit;
    size_t fan, claim_cap, depth;
    bool partial, collection;
} Seek;
static void seek_path(const lp_id *id, Datum path, Datum mask, void *ctx)
{
    Seek *s=ctx;
    Geo geo=geo_of(path);
    /* If this descendant itself carries the claim kind bit, collect it directly
     * and never descend into its surface text words or codepoints. */
    if (s->depth > 0 && mask && (lp_pg_phys_mask_w0(mask) & s->claim_bit) != 0) {
        if (lp_idmap_count(s->claims) < s->claim_cap)
            lp_idmap_put(s->claims, id, NULL);
        else
            s->partial = true;
        return;
    }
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
    /* When marked record/claim/holds roles are present, collect only the marked
     * vertex indices first so unmarked source-code lines (role == 0) never cause
     * strided sampling to skip past actual LP_SAID_CLAIM vertices. */
    if (records) {
        size_t n_marked = 0;
        for (size_t k = 0; k < width; k++) {
            uint32 r = lp_path_said(geo.p, k);
            if (record_role(r)) n_marked++;
        }
        if (n_marked > s->claim_cap) {
            size_t *mpos = palloc_array(size_t, n_marked);
            size_t m = 0;
            for (size_t k = 0; k < width; k++) {
                if (record_role(lp_path_said(geo.p, k))) mpos[m++] = k;
            }
            for (size_t j = 0; j < s->claim_cap; j++) {
                size_t k = mpos[(size_t)((uint64)j * n_marked / s->claim_cap)];
                uint32 role = lp_path_said(geo.p, k);
                lp_id child = lp_path_id(geo.p, k);
                if (role == LP_SAID_CLAIM) {
                    if (lp_idmap_count(s->claims) < s->claim_cap) lp_idmap_put(s->claims, &child, NULL);
                    else s->partial = true;
                } else if (role == LP_SAID_RECORD) {
                    if (lp_idmap_count(s->rec_claims) < s->claim_cap) lp_idmap_put(s->rec_claims, &child, NULL);
                    if (lp_idmap_count(s->next) < s->fan) lp_idmap_put(s->next, &child, NULL);
                    else s->partial = true;
                } else {
                    if (lp_idmap_count(s->next) < s->fan) lp_idmap_put(s->next, &child, NULL);
                    else s->partial = true;
                }
            }
            pfree(mpos);
            s->partial = true;
            return;
        }
    }
    for (size_t k=0; k<width; k++) {
        uint32 role=lp_path_said(geo.p,k);
        if (role==LP_SAID_METADATA || role==LP_SAID_VOICE || role==LP_SAID_TUPLE) continue;
        if (!role && records) continue;
        lp_id child=lp_path_id(geo.p,k);
        if (role == LP_SAID_CLAIM) {
            if (lp_idmap_count(s->claims) >= s->claim_cap) { s->partial = true; break; }
            lp_idmap_put(s->claims, &child, NULL);
        } else if (role == LP_SAID_RECORD) {
            if (lp_idmap_count(s->rec_claims) < s->claim_cap) lp_idmap_put(s->rec_claims, &child, NULL);
            if (lp_idmap_count(s->next) < s->fan) lp_idmap_put(s->next, &child, NULL);
            else s->partial = true;
        } else {
            lp_idmap *dst = role ? s->next : s->plain;
            if (lp_idmap_count(dst) >= s->fan) {
                s->partial = true;
                if (!records) break;
            } else lp_idmap_put(dst, &child, NULL);
        }
    }
}

static void seek_witness(const lp_id *id,const lp_id *lineage,double trust,void *ctx)
{
    Graph *g=ctx;
    int i=front_index(g,id);
    (void)lineage; (void)trust;
    if (i<0) return;
    g->next[i].witness=true;
    size_t claim_cap = Max((size_t)g->fan * 4u, (size_t)48u);
    Seek s={.claims=lp_idmap_new(),.rec_claims=lp_idmap_new(),.claim_bit=g->claim_bit,.fan=(size_t)g->fan,.claim_cap=claim_cap};
    lp_idmap *level=lp_idmap_new(), *visited=lp_idmap_new();
    lp_idmap_put(level,id,NULL);
    for (size_t depth=0; depth<64 && lp_idmap_count(level) && lp_idmap_count(s.claims)<s.claim_cap; depth++) {
        CHECK_FOR_INTERRUPTS();
        s.depth=depth;
        s.collection=depth==1;
        s.next=lp_idmap_new();
        s.plain=lp_idmap_new();
        lp_pg_lookup_paths(lp_idmap_keys(level),lp_idmap_count(level),true,seek_path,&s);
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
    for (size_t k = 0; k < lp_idmap_count(s.rec_claims); k++)
        lp_idmap_put(s.claims, lp_idmap_key(s.rec_claims, k), NULL);
    PgAttrRows a={0};
    if (lp_idmap_count(s.claims) > 0)
        lp_pg_read_attestation_pk(lp_idmap_keys(s.claims),(int)lp_idmap_count(s.claims),NULL,&a,NULL);
    lp_idmap *verified = lp_idmap_new();
    for (size_t k=0; k<a.n; k++) {
        if (lp_id_eq(&a.v[k].trunk,id))
            lp_idmap_put(verified, &a.v[k].claim, NULL);
    }
    size_t nv = lp_idmap_count(verified);
    if (nv > 0) {
        /* Project verified claims and give each distinct predicate a first turn
         * before filling remaining TESTIMONY slots. */
        lp_pg_lookup_paths(lp_idmap_keys(verified), nv, true, branch_tuple, g);
        lp_idmap *seen_pred = lp_idmap_new();
        static const lp_id bin_key = {{0}};
        for (size_t k = 0; k < nv; k++) {
            const lp_id *cid = lp_idmap_key(verified, k);
            const RelationParts *p = lp_idmap_lookup(g->projections, cid);
            if (!p) continue;
            const lp_id *pkey = p->binary ? &bin_key : &p->predicate;
            bool fresh = false;
            lp_idmap_put(seen_pred, pkey, &fresh);
            if (fresh) offer(g, i, TESTIMONY, *cid);
        }
        lp_idmap_free(seen_pred);
        for (size_t k = 0; k < nv; k++)
            offer(g, i, TESTIMONY, *lp_idmap_key(verified, k));
    }
    lp_idmap_free(verified);
    lp_vec_free(&a);
    lp_idmap_free(visited);lp_idmap_free(level);lp_idmap_free(s.rec_claims);lp_idmap_free(s.claims);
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
    lp_path p = geo_of(hit->path).p;
    uint64 len = lp_path_len(p);
    if (len != 2 && len != 3) return;
    lp_id subject = lp_path_id(p, 0);
    lp_id object = lp_path_id(p, p.n - 1);
    const lp_id *anchor = &pc->g->front[i];
    lp_id peer;
    if (lp_id_eq(&subject, anchor) && !lp_id_eq(&object, anchor)) peer = object;
    else if (lp_id_eq(&object, anchor) && !lp_id_eq(&subject, anchor)) peer = subject;
    else return;
    PeerHit *ph = lp_vec_add(&pc->hits);
    ph->front_idx = i;
    ph->claim = hit->entity;
    ph->peer = peer;
    ph->parts.subject = subject;
    ph->parts.object = object;
    ph->parts.binary = (len == 2);
    if (len == 3) ph->parts.predicate = lp_path_id(p, lp_path_run(p, 0) > 1 ? 0 : 1);
    else memset(&ph->parts.predicate, 0, sizeof(lp_id));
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

static void discover(Graph *g)
{
    if (g->family_mask & GF_ATTESTATION)
        lp_pg_lookup_witnesses(g->front,g->n,false,seek_witness,g);
    if (g->family_mask & GF_PATH)
        lp_pg_lookup_paths(g->front,g->n,true,children,g);

    lp_id *up_ids=palloc_array(lp_id,g->n);
    int *up_map=palloc_array(int,g->n);
    int n_up=0;
    for (int i=0; i<g->n; i++) {
        /* Never boomerang UP from a descended glyph/constituent into unrelated holders or claims. */
        if (g->next[i].step.descents>0) continue;
        up_ids[n_up]=g->front[i];
        up_map[n_up++]=i;
    }
    if (n_up>0 && (g->family_mask & GF_PATH)) {
        UpCtx u={.g=g,.map=up_map,.n=n_up};
        int64 holder_fan = (g->has_min_tier || g->has_max_tier)
            ? Max((int64)g->fan * 4, (int64)32)
            : (int64)g->fan + 1;
        lp_pg_preview_holders(up_ids,n_up,holder_fan,parents,&u);
    }
    if (n_up>0 && (g->family_mask & GF_CONSENSUS)) {
        PeerCtx pc={.g=g,.map=up_map,.n=n_up};
        int64 claim_fan = (g->has_min_tier || g->has_max_tier || g->min_witnesses > 0)
            ? Max((int64)g->fan * 6, (int64)64)
            : Max((int64)g->fan * 2, (int64)24);
        lp_pg_claims_each_direct(up_ids, n_up, claim_fan, g->claim_bit,
                                 NULL, 0, 0, NULL, 0, 0, NULL, 0,
                                 claim_peer_hit, &pc);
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
        for (size_t k = 0; k < pc.hits.n; k++) {
            const PeerHit *ph = &pc.hits.v[k];
            if (g->min_witnesses > 0) {
                const int64 *wc = wit_counts ? lp_idmap_lookup(wit_counts, &ph->claim) : NULL;
                if (!wc || *wc < g->min_witnesses) continue;
            }
            *(RelationParts *)lp_idmap_get(g->projections, &ph->claim, NULL) = ph->parts;
            *(PgStandingEntry *)lp_idmap_get(g->standing, &ph->claim, NULL) = ph->standing;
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
}

static void filter_tiers(Graph *g)
{
    if (!g->has_min_tier && !g->has_max_tier) return;
    lp_idmap *cands = lp_idmap_new();
    for (int i = 0; i < g->n; i++) {
        for (int l = 0; l < LANES; l++) {
            IdList *list = &g->next[i].lane[l];
            for (size_t k = 0; k < list->n; k++)
                lp_idmap_put(cands, &list->v[k], NULL);
        }
    }
    size_t nc = lp_idmap_count(cands);
    if (!nc) { lp_idmap_free(cands); return; }
    const lp_id *keys = lp_idmap_keys(cands);
    int16 *tiers = palloc_array(int16, nc);
    lp_pg_lookup_entity_tiers(keys, nc, tiers);
    const lp_tier0_record *t0 = lp_pg_tier0();
    for (size_t k = 0; k < nc; k++) {
        if (lp_tier0_codepoint(t0, &keys[k]) >= 0)
            tiers[k] = 0;
    }
    for (int i = 0; i < g->n; i++) {
        for (int l = 0; l < LANES; l++) {
            IdList *list = &g->next[i].lane[l];
            size_t out = 0;
            for (size_t k = 0; k < list->n; k++) {
                int64 at = lp_idmap_find(cands, &list->v[k]);
                int16 t = (at >= 0) ? tiers[at] : -1;
                if (t < 0) continue;
                if (g->has_min_tier && t < g->min_tier) continue;
                if (g->has_max_tier && t > g->max_tier) continue;
                if (out >= (size_t)g->fan) { g->partial = true; break; }
                list->v[out++] = list->v[k];
            }
            list->n = out;
        }
    }
    pfree(tiers);
    lp_idmap_free(cands);
}

static const enum Lane artery_schedule[] = { PEER, PEER, TESTIMONY, DOWN, PEER, UP };

static bool advance(Graph *g, Neighbors *n, int hop, int descents)
{
    (void)hop;
    if (descents == n->step.descents) {
        const int nsched = (int)lengthof(artery_schedule);
        for (int t = 0; t < nsched; t++) {
            int slot = n->turn % nsched;
            n->turn = (slot + 1) % nsched;
            enum Lane lane = artery_schedule[slot];
            IdList *ids = &n->lane[lane];
            while (n->cursor[lane] < ids->n) {
                const lp_id *id = &ids->v[n->cursor[lane]++];
                if (lp_idmap_find(g->nodes, id) >= 0) continue;
                if (n->used >= g->fan) { g->partial = true; return false; }
                *(Step *)lp_idmap_get(g->nodes, id, NULL) = (Step){
                    .hop = hop, .descents = descents, .collection = n->witness && lane == DOWN
                };
                n->used++;
                return true;
            }
        }
        return false;
    }
    if (descents == n->step.descents + 1) {
        IdList *ids = &n->lane[DETAIL];
        while (n->cursor[DETAIL] < ids->n) {
            const lp_id *id = &ids->v[n->cursor[DETAIL]++];
            if (lp_idmap_find(g->nodes, id) >= 0) continue;
            if (n->used >= g->fan) { g->partial = true; return false; }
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
        filter_tiers(g);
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
            /* At hop 1, arteries (d=0) fill first and DETAIL (d=1) only uses
             * remaining unused fanout. At deeper hops, once arteries saturate
             * or truncate, preserve budget for the next hop instead of expanding
             * capillaries or storage-shard veins. */
            if (hop > 1 && g->partial && budget < before && hop < hops) break;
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
    if (g->family_mask & GF_PATH)
        lp_pg_lookup_paths(ids,n,true,placements,g);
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
        lp_pg_lookup_standings(lp_idmap_keys(claims),lp_idmap_count(claims),g->standing);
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
    if (PG_ARGISNULL(0) || PG_ARGISNULL(1) || PG_ARGISNULL(2) || PG_ARGISNULL(3))
        PG_RETURN_NULL();
    Graph g={.fan=PG_GETARG_INT32(2),.limit=PG_GETARG_INT32(3),.family_mask=GF_ALL,.call=fcinfo};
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

    g.rows=set_begin(fcinfo,"laplace_graph_walk",&g.desc);
    if(hops<0 || g.fan<0 || g.limit<0)
        ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),errmsg("negative graph bound")));
    if(!hops || !g.fan || g.limit<=1) PG_RETURN_NULL();
    g.claim_bit=lp_pg_kind_mask(LP_KIND_CLAIM);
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
