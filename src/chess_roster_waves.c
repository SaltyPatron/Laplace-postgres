#include "chess_roster_internal.h"

/* Start with the packed tuple and one of its four possible result atoms.
 * The variant bank is not a completeness test: raw PGN has no board replay.
 * Keep only the pair ID, then join against the game and its active ancestry.
 * No label, filename, tier or sample size participates in discovery. */
typedef struct { lp_id game, first, pair; int16 tier; } AlternateMeta;
typedef struct {
    const RosterConsts *rc;
    lp_idmap *pairs, *games, *selected_pairs, *prior;
    lp_vec(AlternateMeta) alternatives;
} RosterMetas;
typedef struct { int16 tier; lp_id pair; } RosterEntry;

bool roster_meta_pair(lp_path path, const RosterConsts *rc, lp_id *pair)
{
    lp_id ids[10]; uint32 roles[10];
    if (roster_expand_small(path,ids,roles,lengthof(ids)) != lengthof(ids) ||
        roles[0] != LP_SAID_TUPLE || !is_result_id(ids+1,rc) || lp_id_eq(ids,&rc->dash))
        return false;
    *pair = ids[0];
    return true;
}

static void collect_meta(const PgHolderHit *hit, void *ctx)
{
    RosterMetas *m = ctx;
    if (!hit->path || hit->kind != 0 || hit->hub) return;
    ScopedGeo g = geo_of(hit->path);
    lp_id pair;
    if (roster_meta_pair(g.p,m->rc,&pair) && (!m->selected_pairs ||
        ((hit->form.w[0] & lp_pg_kind_mask(LP_KIND_TUPLE)) && lp_idmap_find(m->selected_pairs,&pair)>=0)))
        *(RosterEntry *)lp_idmap_get(m->pairs,&hit->entity,NULL) = (RosterEntry){hit->tier,pair};
    geo_free(&g);
}

typedef struct { size_t child, next; } RosterLink;
typedef lp_vec(RosterLink) RosterLinks;
typedef struct {
    size_t head; /* one-based index into links */
    bool live;
} RosterNode;
typedef struct {
    lp_idmap *nodes, *current, *next;
    RosterLinks links;
    lp_vec(size_t) roots;
    lp_vec(RosterNode) states;
    lp_idmap *witnesses;
} RosterTrace;

/* Group by the actual physicality partitions. A single shallow item must
 * not make every other item probe partitions below its own occurrence.
 * Both RosterSlots and RosterEntry start with the observed child tier. */
static void roster_parents(lp_idmap *children, lp_pg_holder_visit visit, void *context)
{
    size_t n = lp_idmap_count(children);
    if (!n) return;
    if (n > MaxAllocSize / sizeof(lp_id))
        ereport(ERROR,(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),errmsg("roster frontier exceeds holder ordinal range")));
    const int16 *lo, *hi;
    int parts = lp_pg_canonical_tier_bounds("physicality",&lo,&hi);
    if (!parts || !lo || !hi) ereport(ERROR,(errmsg("roster requires physicality tier bounds")));
    lp_id *keys = palloc_array(lp_id,n);
    for (int p=0; p<parts; p++) {
        int count=0;
        for (size_t i=0; i<n; i++) {
            int16 tier = *(const int16 *)lp_idmap_at(children,i);
            if (tier < hi[p]) keys[count++] = *lp_idmap_key(children,i);
        }
        if (count)
            lp_pg_holders_bounded_direct(keys,count,NULL,0,false,lo[p]-1,hi[p],-1,3,0,0,visit,context);
    }
    pfree(keys);
}

/* Both traversals admit exactly the same occurrence shapes, including
 * [metadata, raw] when a move sequence has no board replay. */
size_t roster_game_metas(lp_path path, lp_id *metas)
{
    lp_id ids[4]; uint32 roles[4];
    size_t n = roster_expand_small(path,ids,roles,lengthof(ids)), found = 0;
    if (n < 2 || n > lengthof(ids)) return 0;
    if (n == 2 && roles[0] == LP_SAID_TUPLE) metas[found++] = ids[0];
    if (roles[1] == LP_SAID_TUPLE) metas[found++] = ids[1];
    return found;
}

bool roster_wrapper(lp_path path)
{
    for (size_t i=1; i<path.n; i++)
        if (lp_path_said(path,i)==LP_SAID_CLAIM) return true;
    return false;
}

static void roster_game(const PgHolderHit *hit, void *context)
{
    RosterMetas *m = context;
    if (!hit->path) return;
    ScopedGeo g = geo_of(hit->path);
    lp_id metas[2];
    size_t n = roster_game_metas(g.p,metas);
    for (size_t i=0; i<n; i++) {
        const RosterEntry *pair = lp_idmap_lookup(m->pairs,metas+i);
        if (!pair) continue;
        if (i && m->prior) {
            /* The first valid metadata vertex wins even when its player
             * falls outside the requested set. Validate it in one batch. */
            lp_push(&m->alternatives,((AlternateMeta){hit->entity,metas[0],pair->pair,hit->tier}));
            *(bool *)lp_idmap_get(m->prior,metas,NULL) = false;
            break;
        }
        *(RosterEntry *)lp_idmap_get(m->games,&hit->entity,NULL) = (RosterEntry){hit->tier,pair->pair};
        break;
    }
    geo_free(&g);
}

/* A record is either the occurrence itself or a provenance wrapper whose
 * first item is the occurrence and whose following items carry claims.
 * Above the RECORD vertex only container and file/group links can lead
 * to the witness. Keep each role separate when an ID occurs in both. */
typedef enum { ROSTER_GAME, ROSTER_WRAPPER, ROSTER_CONTAINER } RosterRole;
typedef struct { int16 tier; size_t slot[3]; } RosterSlots;

static size_t roster_slot(RosterTrace *t, const lp_id *id, RosterRole role, bool *fresh)
{
    RosterSlots *s = lp_idmap_get(t->nodes,id,NULL);
    *fresh = !s->slot[role];
    if (*fresh) {
        RosterNode node = {0};
        lp_push(&t->states,node);
        s->slot[role] = t->states.n;
    }
    return s->slot[role] - 1;
}

static void trace_parent(const PgHolderHit *hit, void *context)
{
    RosterTrace *t = context;
    if (!hit->path) return;
    const lp_id *id = &hit->entity;
    ScopedGeo g = geo_of(hit->path);
    bool wrapper = roster_wrapper(g.p);
    for (size_t i=0; i<g.p.n; i++) {
        lp_id child = lp_path_id(g.p,i);
        const RosterSlots *s = lp_idmap_lookup(t->current,&child);
        if (!s) continue;
        uint32 said = lp_path_said(g.p,i);
        for (int r=ROSTER_GAME; r<=ROSTER_CONTAINER; r++) {
            if (!s->slot[r]) continue;
            RosterRole parent;
            if (r==ROSTER_GAME && i==0 && wrapper) parent=ROSTER_WRAPPER;
            else if (r!=ROSTER_CONTAINER && said==LP_SAID_RECORD) parent=ROSTER_CONTAINER;
            else if (r==ROSTER_CONTAINER && (said==LP_SAID_HOLDS || !said)) parent=ROSTER_CONTAINER;
            else continue;
            bool fresh;
            size_t slot = roster_slot(t,id,parent,&fresh);
            RosterNode *p = t->states.v+slot;
            RosterLink link = {s->slot[r]-1,p->head};
            lp_push(&t->links,link);
            p->head = t->links.n;
            if (!fresh) continue;
            bool *root = parent==ROSTER_CONTAINER ? lp_idmap_lookup(t->witnesses,id) : NULL;
            if (root) {
                *root = true;
                lp_push(&t->roots,slot);
            } else {
                RosterSlots *slots = lp_idmap_get(t->next,id,NULL);
                slots->slot[parent] = slot+1;
                slots->tier = hit->tier;
            }
        }
    }
    geo_free(&g);
}

static void active_games(lp_idmap *games, lp_idmap *witnesses, lp_idmap *pair_counts)
{
    RosterTrace t = {.witnesses=witnesses,.nodes=lp_idmap_sized(sizeof(RosterSlots)),
                     .current=lp_idmap_sized(sizeof(RosterSlots))};
    for (size_t i=0; i<lp_idmap_count(games); i++) {
        const lp_id *id = lp_idmap_key(games,i);
        bool fresh;
        size_t slot = roster_slot(&t,id,ROSTER_GAME,&fresh);
        RosterSlots *slots = lp_idmap_get(t.current,id,NULL);
        slots->slot[ROSTER_GAME] = slot+1;
        slots->tier = ((RosterEntry *)lp_idmap_at(games,i))->tier;
    }
    while (lp_idmap_count(t.current)) {
        CHECK_FOR_INTERRUPTS();
        t.next = lp_idmap_sized(sizeof(RosterSlots));
        roster_parents(t.current,trace_parent,&t);
        lp_idmap_free(t.current);
        t.current = t.next;
    }
    lp_idmap_free(t.current);
    for (size_t i=0; i<t.roots.n; i++) {
        RosterNode *p = t.states.v+t.roots.v[i];
        if (p->live) continue;
        p->live = true;
        for (size_t h=p->head; h; h=t.links.v[h-1].next) {
            size_t child = t.links.v[h-1].child;
            if (!t.states.v[child].live) lp_push(&t.roots,child);
        }
    }
    /* Game states were inserted first in games map order. Each contributes
     * once even when several wrappers or witnesses share the occurrence. */
    for (size_t i=0; i<lp_idmap_count(games); i++)
        if (t.states.v[i].live)
            (*(int64 *)lp_idmap_get(pair_counts,&((RosterEntry *)lp_idmap_at(games,i))->pair,NULL))++;
    lp_idmap_free(t.nodes);
    lp_vec_free(&t.states);
    lp_vec_free(&t.roots);
    lp_vec_free(&t.links);
}

typedef struct { const lp_idmap *names; lp_idmap *seats, *pairs; } RosterFilter;

static void selected_seat(const PgHolderHit *hit,void *ctx)
{
    if (hit->hub || hit->kind || !hit->path) return;
    RosterFilter *f=ctx;
    ScopedGeo g=geo_of(hit->path);
    lp_id fields[3];
    size_t n=roster_expand_small(g.p,fields,NULL,lengthof(fields));
    if ((n==2 || n==3) && lp_idmap_find(f->names,fields+n-2)>=0)
        *(int16 *)lp_idmap_get(f->seats,&hit->entity,NULL)=hit->tier;
    geo_free(&g);
}

static void selected_pair(const PgHolderHit *hit,void *ctx)
{
    if (hit->hub || hit->kind || !hit->path) return;
    RosterFilter *f=ctx;
    ScopedGeo g=geo_of(hit->path);
    lp_id seats[2];uint32 roles[2];
    if (roster_expand_small(g.p,seats,roles,lengthof(seats))==2 &&
        roles[0]==LP_SAID_TUPLE && roles[1]==LP_SAID_TUPLE &&
        (lp_idmap_find(f->seats,seats)>=0 || lp_idmap_find(f->seats,seats+1)>=0))
        *(int16 *)lp_idmap_get(f->pairs,&hit->entity,NULL)=hit->tier;
    geo_free(&g);
}

static void check_prior(const lp_id *id,Datum path,Datum mask,void *ctx)
{
    RosterMetas *m=ctx;
    if (!path || !(lp_pg_phys_mask256(mask).w[0] & lp_pg_kind_mask(LP_KIND_TUPLE))) return;
    ScopedGeo g=geo_of(path);
    lp_id pair;
    if (roster_meta_pair(g.p,m->rc,&pair)) *(bool *)lp_idmap_get(m->prior,id,NULL)=true;
    geo_free(&g);
}

void roster_played_pairs(const RosterConsts *rc, lp_idmap *witnesses, lp_idmap *pair_counts,
                         const lp_idmap *names)
{
    RosterMetas m = {.rc=rc,.pairs=lp_idmap_sized(sizeof(RosterEntry)),.games=lp_idmap_sized(sizeof(RosterEntry))};
    if (names) {
        RosterFilter f={names,lp_idmap_sized(sizeof(int16)),lp_idmap_sized(sizeof(int16))};
        if (lp_idmap_count(names)>INT_MAX) elog(ERROR,"Roster name set exceeds holder ordinal range");
        lp_pg_holders_direct(lp_idmap_keys(names),(int)lp_idmap_count(names),NULL,0,false,-1,-1,2,
                             0,0,selected_seat,&f);
        roster_parents(f.seats,selected_pair,&f);
        elog(DEBUG1,"Laplace roster: %zu requested names, %zu seats, %zu pairs",
             lp_idmap_count(names),lp_idmap_count(f.seats),lp_idmap_count(f.pairs));
        lp_idmap_free(f.seats);
        m.selected_pairs=f.pairs;
        m.prior=lp_idmap_sized(sizeof(bool));
        roster_parents(f.pairs,collect_meta,&m);
        lp_idmap_free(f.pairs);
        m.selected_pairs=NULL;
    } else {
        const lp_id results[] = {rc->one,rc->zero,rc->eq,rc->star};
        lp_pg_holders_direct(results,lengthof(results),NULL,0,false,-1,-1,2,
                             lp_pg_kind_mask(LP_KIND_TUPLE),0,collect_meta,&m);
    }
    roster_parents(m.pairs,roster_game,&m);
    lp_idmap_free(m.pairs);
    if (m.prior) {
        if (m.alternatives.n)
            lp_pg_lookup_paths(lp_idmap_keys(m.prior),lp_idmap_count(m.prior),false,check_prior,&m);
        for (size_t i=0;i<m.alternatives.n;i++) {
            CHECK_FOR_INTERRUPTS();
            AlternateMeta *a=m.alternatives.v+i;
            if (!*(const bool *)lp_idmap_lookup(m.prior,&a->first))
                *(RosterEntry *)lp_idmap_get(m.games,&a->game,NULL)=(RosterEntry){a->tier,a->pair};
        }
        lp_idmap_free(m.prior);
        lp_vec_free(&m.alternatives);
    }
    active_games(m.games,witnesses,pair_counts);
    lp_idmap_free(m.games);
}

void pair_to_seat_visit(const lp_id *id, Datum path, Datum mask, void *ctx)
{
    (void)mask;
    PairToSeatCtx *c = (PairToSeatCtx *)ctx;
    if (!path) return;
    const int64 *pc = (const int64 *)lp_idmap_lookup(c->pair_counts, id);
    if (!pc || *pc <= 0) return;
    ScopedGeo g = geo_of(path);
    lp_id ids[2];
    uint32 saids[2];
    if (roster_expand_small(g.p, ids, saids, 2) != 2 ||
        saids[0] != LP_SAID_TUPLE || saids[1] != LP_SAID_TUPLE) return;
    RosterPairEntry pe = { ids[0], ids[1], *pc };
    lp_push(c->pairs, pe);
    lp_idmap_put(c->seat_set, &ids[0], NULL);
    lp_idmap_put(c->seat_set, &ids[1], NULL);
}


void seat_decode_visit(const lp_id *id, Datum path, Datum mask, void *ctx)
{
    (void)mask;
    SeatDecodeCtx *c = (SeatDecodeCtx *)ctx;
    if (!path) return;
    ScopedGeo g = geo_of(path);
    lp_id ids[3];
    size_t n = roster_expand_small(g.p, ids, NULL, 3);
    if (n != 2 && n != 3) return;
    size_t ni = (n == 3) ? 1 : 0;
    if (lp_id_eq(&ids[ni], &c->rc->dash) || lp_id_eq(&ids[ni], &c->rc->qmark)) return;
    RosterSeatName *sn = (RosterSeatName *)lp_idmap_get(c->seat_names, id, NULL);
    sn->name = ids[ni];
    sn->has_name = 1;
    sn->has_fide = (n == 3) ? 1 : 0;
}

/* ---- Filtered search helpers ---- */


void superstring_holder_hit(const PgHolderHit *hit, void *ctx)
{
    SuperstringCollect *c = (SuperstringCollect *)ctx;
    if (hit->hub || hit->kind != 0 || !hit->path) return;
    ScopedGeo g = geo_of(hit->path);
    if (g.p.n < 2) return;
    for (size_t j = 0; j < g.p.n; j++) {
        if (lp_path_said(g.p, j) != 0) return;
    }
    bool fresh = false;
    lp_idmap_put(c->val_once, &hit->entity, &fresh);
    if (fresh) lp_push(c->values, hit->entity);
    if (hit->tier > c->max_tier) c->max_tier = hit->tier;
}


void fide_reverse_hit(const PgClaimHit *hit, void *ctx)
{
    FideReverseCollect *c = (FideReverseCollect *)ctx;
    int src = (int)hit->i - 1;
    if (src < 0 || src >= c->n_base || !hit->path) return;
    ScopedGeo g = geo_of(hit->path);
    lp_id ids[3]; uint32 saids[3];
    if (roster_expand_small(g.p, ids, saids, 3) != 3) return;
    if ((saids[0] == 0 || saids[0] == LP_SAID_TUPLE) && saids[1] == 0 && saids[2] == 0 &&
        lp_id_eq(&ids[2], &c->base_vals[src])) {
        bool fr = false;
        lp_idmap_put(c->cand_seen, &ids[0], &fr);
        if (fr) lp_push(c->cand_fnodes, ids[0]);
    }
}


void verify_fnode_visit(const lp_id *id, Datum path, Datum mask, void *ctx)
{
    (void)mask;
    VerifyFnodeCtx *c = (VerifyFnodeCtx *)ctx;
    if (!path) return;
    ScopedGeo g = geo_of(path);
    lp_id ids[2];
    if (roster_expand_small(g.p, ids, NULL, 2) == 2 && lp_id_eq(&ids[0], &c->fide_tag)) {
        *(lp_id *)lp_idmap_get(c->valid_fn, id, NULL) = ids[1];
    }
}


void fnode_expand_hit(const PgClaimHit *hit, void *ctx)
{
    FnodeExpandCtx *c = (FnodeExpandCtx *)ctx;
    int src = (int)hit->i - 1;
    if (src < 0 || src >= c->n_fnodes || !hit->path) return;
    ScopedGeo g = geo_of(hit->path);
    lp_id ids[3]; uint32 saids[3];
    if (roster_expand_small(g.p, ids, saids, 3) != 3) return;
    if ((saids[0] == 0 || saids[0] == LP_SAID_TUPLE) && saids[1] == 0 && saids[2] == 0 &&
        lp_id_eq(&ids[0], &c->fnodes[src])) {
        bool is_fide_nm = lp_id_eq(&ids[1], &c->rc->fide_name);
        bool is_handle = is_fide_nm || lp_id_eq(&ids[1], &c->rc->chesscom_user) || lp_id_eq(&ids[1], &c->rc->lichess_user);
        if (is_handle && !lp_id_eq(&ids[2], &c->rc->qmark) && !lp_id_eq(&ids[2], &c->rc->dash)) {
            if (c->val_once && c->values) {
                bool fr = false;
                lp_idmap_put(c->val_once, &ids[2], &fr);
                if (fr) lp_push(c->values, ids[2]);
            }
            if (is_fide_nm) {
                bool nf = false;
                size_t slot = lp_idmap_put(c->by_name, &ids[2], &nf);
                if (nf) {
                    *(int *)lp_idmap_at(c->by_name, slot) = (int)c->roster->n;
                    RosterPlayer *pe = lp_vec_add(c->roster);
                    memset(pe, 0, sizeof(*pe));
                    pe->name = ids[2];
                }
                c->roster->v[*(int *)lp_idmap_at(c->by_name, slot)].has_fide = 1;
            }
        }
    }
}

/* ---- Page FIDE link & title resolution ---- */



void page_fide_cand_hit(const PgClaimHit *hit, void *ctx)
{
    PageFideCandCtx *c = (PageFideCandCtx *)ctx;
    int src = (int)hit->i - 1;
    if (src < 0 || src >= c->nnames || !hit->path) return;
    ScopedGeo g = geo_of(hit->path);
    lp_id ids[3]; uint32 saids[3];
    if (roster_expand_small(g.p, ids, saids, 3) != 3) return;
    if ((saids[0] == 0 || saids[0] == LP_SAID_TUPLE) && saids[1] == 0 && saids[2] == 0 &&
        lp_id_eq(&ids[1], &c->rel) && lp_id_eq(&ids[2], &c->names[src])) {
        int out_src = c->src_map ? c->src_map[src] : src;
        PageFideCand pc = { out_src, ids[0] };
        lp_push(c->hits, pc);
        lp_idmap_put(c->cand_seen, &ids[0], NULL);
    }
}

void page_title_hit(const PgClaimHit *hit, void *ctx)
{
    PageTitleCtx *c = (PageTitleCtx *)ctx;
    int src = (int)hit->i - 1;
    if (src < 0 || src >= c->n_ufnodes || !hit->path) return;
    ScopedGeo g = geo_of(hit->path);
    lp_id ids[2]; uint32 saids[2];
    if (roster_expand_small(g.p, ids, saids, 2) != 2) return;
    if ((saids[0] == 0 || saids[0] == LP_SAID_TUPLE) && saids[1] == 0 && lp_id_eq(&ids[0], &c->u_fnodes[src])) {
        int ti = -1;
        for (int k = 0; k < N_ROSTER_TITLES; k++) {
            if (lp_id_eq(&ids[1], &c->rc->titles[k])) { ti = k; break; }
        }
        if (ti < 0) return;
        BestTitleEntry *cur = &c->best[src];
        bool better = !cur->has ||
                      (hit->rating != cur->rating ? hit->rating > cur->rating :
                       (hit->matches != cur->matches ? hit->matches > cur->matches : ti < cur->rank));
        if (better) {
            cur->has = 1;
            cur->rating = hit->rating;
            cur->matches = hit->matches;
            cur->rank = ti;
        }
    }
}

/* Also pull top FIDE players when unfiltered and 0 PGN trunks exist */

void unfiltered_fide_hit(const PgClaimHit *hit, void *ctx)
{
    UnfilteredFideCtx *c = (UnfilteredFideCtx *)ctx;
    if (!hit->path) return;
    ScopedGeo g = geo_of(hit->path);
    lp_id ids[3]; uint32 saids[3];
    if (roster_expand_small(g.p, ids, saids, 3) != 3) return;
    if ((saids[0] == 0 || saids[0] == LP_SAID_TUPLE) && saids[1] == 0 && saids[2] == 0 &&
        lp_id_eq(&ids[1], &c->rc->fide_name) &&
        !lp_id_eq(&ids[2], &c->rc->qmark) && !lp_id_eq(&ids[2], &c->rc->dash)) {
        bool nf = false;
        size_t slot = lp_idmap_put(c->by_name, &ids[2], &nf);
        if (nf) {
            *(int *)lp_idmap_at(c->by_name, slot) = (int)c->roster->n;
            RosterPlayer *pe = lp_vec_add(c->roster);
            memset(pe, 0, sizeof(*pe));
            pe->name = ids[2];
        }
        c->roster->v[*(int *)lp_idmap_at(c->by_name, slot)].has_fide = 1;
    }
}
