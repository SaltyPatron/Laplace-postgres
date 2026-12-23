#include "chess_roster_internal.h"

/* ---- Witness discovery & deduplicated unfiltered roster waves ---- */



static void roster_witness_visit(const lp_id *id, const lp_id *lineage, double trust, void *ctx)
{
    (void)lineage; (void)trust;
    RosterIds *w = (RosterIds *)ctx;
    lp_push(&w->ids, *id);
}



static void roster_small_path_visit(const lp_id *id, Datum path, Datum mask, void *ctx)
{
    (void)mask;
    RosterPathCollect *c = (RosterPathCollect *)ctx;
    if (!path) return;
    Geo g = geo_of(path);
    bool fresh = false;
    RosterSmallPath *sp = (RosterSmallPath *)lp_idmap_get(c->map, id, &fresh);
    if (!fresh) return;
    if (g.p.n == 0) { sp->n = 0; sp->v = NULL; sp->said = NULL; return; }
    if (g.p.n <= 16) {
        lp_id tmp_v[16];
        uint32 tmp_s[16];
        size_t exp_n = roster_expand_small(g.p, tmp_v, tmp_s, 16);
        if (exp_n > 0 && exp_n <= 16) {
            sp->n = (int)exp_n;
            sp->v = (lp_id *)MemoryContextAlloc(c->ctx, sizeof(lp_id) * exp_n);
            sp->said = (uint32 *)MemoryContextAlloc(c->ctx, sizeof(uint32) * exp_n);
            memcpy(sp->v, tmp_v, sizeof(lp_id) * exp_n);
            memcpy(sp->said, tmp_s, sizeof(uint32) * exp_n);
            return;
        }
    }
    /* Witness container blocks can have thousands of children; store raw Geo vertices */
    size_t n = g.p.n;
    sp->n = (int)n;
    sp->v = (lp_id *)MemoryContextAlloc(c->ctx, sizeof(lp_id) * n);
    sp->said = (uint32 *)MemoryContextAlloc(c->ctx, sizeof(uint32) * n);
    for (size_t i = 0; i < n; i++) {
        sp->v[i] = lp_path_id(g.p, i);
        sp->said[i] = lp_path_said(g.p, i);
    }
}

static bool is_meta_small_path(const RosterSmallPath *sp, const RosterConsts *rc)
{
    return sp && sp->n == 10 && sp->said[0] == LP_SAID_TUPLE && is_result_id(&sp->v[1], rc);
}

void discover_chess_trunks_direct(const RosterConsts *rc, MemoryContext work_ctx, RosterIdVec *out_trunks)
{
    RosterIds wits = { { 0 } };
    lp_pg_scan_all_witnesses(roster_witness_visit, &wits);
    if (wits.ids.n == 0) return;

    size_t nw = wits.ids.n;
    RosterIds *front = (RosterIds *)palloc0(sizeof(RosterIds) * nw);
    RosterIds *recs = (RosterIds *)palloc0(sizeof(RosterIds) * nw);
    for (size_t i = 0; i < nw; i++) lp_push(&front[i].ids, wits.ids.v[i]);

    for (int depth = 0; depth < 12; depth++) {
        lp_idmap *ask = lp_idmap_new();
        for (size_t i = 0; i < nw; i++) {
            if (recs[i].ids.n >= 8 || front[i].ids.n == 0) continue;
            for (size_t j = 0; j < front[i].ids.n; j++) lp_idmap_put(ask, &front[i].ids.v[j], NULL);
        }
        if (lp_idmap_count(ask) == 0) { lp_idmap_free(ask); break; }
        lp_idmap *pmap = lp_idmap_sized(sizeof(RosterSmallPath));
        RosterPathCollect pc = { pmap, work_ctx };
        lp_pg_lookup_paths(lp_idmap_keys(ask), lp_idmap_count(ask), false, roster_small_path_visit, &pc);
        lp_idmap_free(ask);

        for (size_t i = 0; i < nw; i++) {
            if (recs[i].ids.n >= 8 || front[i].ids.n == 0) continue;
            RosterIds next = { { 0 } };
            for (size_t j = 0; j < front[i].ids.n && recs[i].ids.n < 8; j++) {
                const RosterSmallPath *sp = (const RosterSmallPath *)lp_idmap_lookup(pmap, &front[i].ids.v[j]);
                if (!sp || sp->n == 0) continue;
                for (int k = 0; k < sp->n && recs[i].ids.n < 8; k++) {
                    if (sp->said[k] == LP_SAID_RECORD) {
                        lp_push(&recs[i].ids, sp->v[k]);
                    } else if ((sp->said[k] == LP_SAID_HOLDS || (sp->said[k] == 0 && depth < 3)) && next.ids.n < 8) {
                        lp_push(&next.ids, sp->v[k]);
                    }
                }
            }
            lp_vec_free(&front[i].ids);
            front[i] = next;
        }
        lp_idmap_free(pmap);
    }

    lp_idmap *sample = lp_idmap_new();
    for (size_t i = 0; i < nw; i++)
        for (size_t j = 0; j < recs[i].ids.n; j++)
            lp_idmap_put(sample, &recs[i].ids.v[j], NULL);

    if (lp_idmap_count(sample) > 0) {
        lp_idmap *sp = lp_idmap_sized(sizeof(RosterSmallPath));
        RosterPathCollect pc = { sp, work_ctx };
        lp_pg_lookup_paths(lp_idmap_keys(sample), lp_idmap_count(sample), false, roster_small_path_visit, &pc);

        lp_idmap *inner = lp_idmap_new();
        for (size_t i = 0; i < nw; i++) {
            for (size_t j = 0; j < recs[i].ids.n; j++) {
                const RosterSmallPath *v = (const RosterSmallPath *)lp_idmap_lookup(sp, &recs[i].ids.v[j]);
                bool has_cl = false;
                if (v) for (int k = 1; k < v->n; k++) if (v->said[k] == LP_SAID_CLAIM) { has_cl = true; break; }
                if (has_cl && v && v->n > 0) {
                    recs[i].ids.v[j] = v->v[0];
                    lp_idmap_put(inner, &v->v[0], NULL);
                }
            }
        }
        if (lp_idmap_count(inner) > 0)
            lp_pg_lookup_paths(lp_idmap_keys(inner), lp_idmap_count(inner), false, roster_small_path_visit, &pc);
        lp_idmap_free(inner);

        lp_idmap *metas = lp_idmap_new();
        for (size_t i = 0; i < nw; i++) {
            for (size_t j = 0; j < recs[i].ids.n; j++) {
                const RosterSmallPath *gv = (const RosterSmallPath *)lp_idmap_lookup(sp, &recs[i].ids.v[j]);
                if (gv && gv->n >= 2 && gv->said[0] == LP_SAID_TUPLE) lp_idmap_put(metas, &gv->v[0], NULL);
                if (gv && gv->n >= 2 && gv->said[1] == LP_SAID_TUPLE) lp_idmap_put(metas, &gv->v[1], NULL);
            }
        }
        if (lp_idmap_count(metas) > 0)
            lp_pg_lookup_paths(lp_idmap_keys(metas), lp_idmap_count(metas), false, roster_small_path_visit, &pc);
        lp_idmap_free(metas);

        for (size_t i = 0; i < nw; i++) {
            bool is_chess = false;
            for (size_t j = 0; j < recs[i].ids.n && !is_chess; j++) {
                const RosterSmallPath *gv = (const RosterSmallPath *)lp_idmap_lookup(sp, &recs[i].ids.v[j]);
                const RosterSmallPath *m0 = (gv && gv->n == 2 && gv->said[0] == LP_SAID_TUPLE) ? lp_idmap_lookup(sp, &gv->v[0]) : NULL;
                const RosterSmallPath *m1 = (gv && gv->n >= 2 && gv->n <= 4 && gv->said[1] == LP_SAID_TUPLE) ? lp_idmap_lookup(sp, &gv->v[1]) : NULL;
                if (is_meta_small_path(m0, rc) || is_meta_small_path(m1, rc)) is_chess = true;
            }
            if (is_chess) lp_push(out_trunks, wits.ids.v[i]);
        }
        lp_idmap_free(sp);
    }
    lp_idmap_free(sample);
    for (size_t i = 0; i < nw; i++) { lp_vec_free(&front[i].ids); lp_vec_free(&recs[i].ids); }
    pfree(front); pfree(recs);
    lp_vec_free(&wits.ids);
}


void walk_container_visit(const lp_id *id, Datum path, Datum mask, void *ctx)
{
    (void)id; (void)mask;
    WalkContainerCtx *c = (WalkContainerCtx *)ctx;
    if (!path) return;
    Geo g = geo_of(path);
    for (size_t k = 0; k < g.p.n; k++) {
        uint32 s = lp_path_said(g.p, k);
        if (s != LP_SAID_RECORD && s != LP_SAID_HOLDS && !(s == 0 && c->depth < 3)) continue;
        lp_id cid = lp_path_id(g.p, k);
        bool fresh = false;
        lp_idmap_put(c->seen, &cid, &fresh);
        if (!fresh) continue;
        if (s == LP_SAID_RECORD) lp_push(c->held_recs, cid);
        else lp_push(c->next, cid);
    }
}


void unwrap_rec_visit(const lp_id *id, Datum path, Datum mask, void *ctx)
{
    (void)mask;
    UnwrapRecCtx *c = (UnwrapRecCtx *)ctx;
    if (!path) return;
    Geo g = geo_of(path);
    bool has_claim = false;
    for (size_t k = 1; k < g.p.n; k++) {
        if (lp_path_said(g.p, k) == LP_SAID_CLAIM) { has_claim = true; break; }
    }
    if (has_claim && g.p.n > 0) {
        lp_id gid = lp_path_id(g.p, 0);
        bool fresh = false;
        lp_idmap_put(c->rec_once, &gid, &fresh);
        if (fresh) lp_push(c->wrapped_games, gid);
    } else {
        bool fresh = false;
        lp_idmap_put(c->rec_once, id, &fresh);
        if (fresh) {
            /* id itself is the game occurrence; inspect its meta candidates directly */
            if (g.p.n >= 2 && lp_path_said(g.p, 0) == LP_SAID_TUPLE)
                lp_push(c->direct_games, lp_path_id(g.p, 0));
            if (g.p.n >= 2 && g.p.n <= 4 && lp_path_said(g.p, 1) == LP_SAID_TUPLE)
                lp_push(c->direct_games, lp_path_id(g.p, 1));
        }
    }
}


void game_to_meta_visit(const lp_id *id, Datum path, Datum mask, void *ctx)
{
    (void)id; (void)mask;
    GameToMetaCtx *c = (GameToMetaCtx *)ctx;
    if (!path) return;
    Geo g = geo_of(path);
    if (g.p.n == 2 && lp_path_said(g.p, 0) == LP_SAID_TUPLE) {
        lp_id m0 = lp_path_id(g.p, 0);
        (*(int64 *)lp_idmap_get(c->meta_counts, &m0, NULL))++;
    }
    if (g.p.n >= 2 && g.p.n <= 4 && lp_path_said(g.p, 1) == LP_SAID_TUPLE) {
        lp_id m1 = lp_path_id(g.p, 1);
        (*(int64 *)lp_idmap_get(c->meta_counts, &m1, NULL))++;
    }
}


void meta_to_pair_visit(const lp_id *id, Datum path, Datum mask, void *ctx)
{
    (void)mask;
    MetaToPairCtx *c = (MetaToPairCtx *)ctx;
    if (!path) return;
    const int64 *mc = (const int64 *)lp_idmap_lookup(c->meta_counts, id);
    if (!mc || *mc <= 0) return;
    Geo g = geo_of(path);
    lp_id ids[10];
    uint32 saids[10];
    if (roster_expand_small(g.p, ids, saids, 10) != 10) return;
    if (saids[0] != LP_SAID_TUPLE || !is_result_id(&ids[1], c->rc)) return;
    if (lp_id_eq(&ids[0], &c->rc->dash)) return;
    (*(int64 *)lp_idmap_get(c->pair_counts, &ids[0], NULL)) += *mc;
}


void pair_to_seat_visit(const lp_id *id, Datum path, Datum mask, void *ctx)
{
    (void)mask;
    PairToSeatCtx *c = (PairToSeatCtx *)ctx;
    if (!path) return;
    const int64 *pc = (const int64 *)lp_idmap_lookup(c->pair_counts, id);
    if (!pc || *pc <= 0) return;
    Geo g = geo_of(path);
    lp_id ids[2];
    uint32 saids[2];
    if (roster_expand_small(g.p, ids, saids, 2) != 2) return;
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
    Geo g = geo_of(path);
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
    Geo g = geo_of(hit->path);
    if (g.p.n < 2) return;
    for (size_t j = 0; j < g.p.n; j++) {
        if (lp_path_said(g.p, j) != 0) return;
    }
    bool fresh = false;
    lp_idmap_put(c->val_once, &hit->entity, &fresh);
    if (fresh) lp_push(c->values, hit->entity);
}


void fide_reverse_hit(const PgClaimHit *hit, void *ctx)
{
    FideReverseCollect *c = (FideReverseCollect *)ctx;
    int src = (int)hit->i - 1;
    if (src < 0 || src >= c->n_base || !hit->path) return;
    Geo g = geo_of(hit->path);
    lp_id ids[3]; uint32 saids[3];
    if (roster_expand_small(g.p, ids, saids, 3) != 3) return;
    if ((saids[0] == 0 || saids[0] == LP_SAID_TUPLE) && saids[1] == 0 && saids[2] == 0 &&
        lp_id_eq(&ids[1], &c->rel) && lp_id_eq(&ids[2], &c->base_vals[src])) {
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
    Geo g = geo_of(path);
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
    Geo g = geo_of(hit->path);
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


void search_seat_hit(const PgHolderHit *hit, void *ctx)
{
    SearchSeatCtx *c = (SearchSeatCtx *)ctx;
    int src = (int)hit->ordinal - 1;
    if (src < 0 || src >= c->n_values) return;
    if (hit->hub) {
        if (src == 0 && !lp_id_eq(&c->values[0], &c->rc->qmark) && !lp_id_eq(&c->values[0], &c->rc->dash)) {
            bool nf = false;
            size_t slot = lp_idmap_put(c->by_name, &c->values[0], &nf);
            if (nf) {
                *(int *)lp_idmap_at(c->by_name, slot) = (int)c->roster->n;
                RosterPlayer *pe = lp_vec_add(c->roster);
                memset(pe, 0, sizeof(*pe));
                pe->name = c->values[0];
            }
            c->roster->v[*(int *)lp_idmap_at(c->by_name, slot)].capped = 1;
        }
        return;
    }
    if (hit->kind != 0 || !hit->path) return;
    Geo g = geo_of(hit->path);
    lp_id ids[3]; uint32 saids[3];
    size_t n = roster_expand_small(g.p, ids, saids, 3);
    if (n != 2 && n != 3) return;
    bool plain = (n == 2 && saids[0] == 0 && saids[1] == 0) ||
                 (n == 3 && (saids[0] == 0 || saids[0] == LP_SAID_TUPLE) && saids[1] == 0 && saids[2] == 0);
    if (!plain) return;
    size_t ni = (n == 3) ? 1 : 0;
    bool matched = lp_id_eq(&ids[ni], &c->values[src]) || (n == 3 && lp_id_eq(&ids[0], &c->values[src]));
    if (!matched || lp_id_eq(&ids[ni], &c->rc->qmark) || lp_id_eq(&ids[ni], &c->rc->dash)) return;

    bool nf = false;
    size_t slot = lp_idmap_put(c->by_name, &ids[ni], &nf);
    if (nf) {
        *(int *)lp_idmap_at(c->by_name, slot) = (int)c->roster->n;
        RosterPlayer *pe = lp_vec_add(c->roster);
        memset(pe, 0, sizeof(*pe));
        pe->name = ids[ni];
    }
    int owner = *(int *)lp_idmap_at(c->by_name, slot);
    if (n == 3 && c->valid_fn && lp_idmap_find(c->valid_fn, &ids[0]) >= 0)
        c->roster->v[owner].has_fide = 1;

    bool sf = false;
    int *prev_owner = (int *)lp_idmap_get(c->seat_owners, &hit->entity, &sf);
    if (sf || *prev_owner != owner) {
        *prev_owner = owner;
        lp_push(c->seat_ids, hit->entity);
        lp_push(c->seat_owner, owner);
    }
}


void search_pair_hit(const PgHolderHit *hit, void *ctx)
{
    SearchPairCtx *c = (SearchPairCtx *)ctx;
    if (hit->hub || hit->kind != 0 || !hit->path) return;
    Geo g = geo_of(hit->path);
    lp_id ids[2]; uint32 saids[2];
    if (roster_expand_small(g.p, ids, saids, 2) != 2) return;
    if (saids[0] != LP_SAID_TUPLE || saids[1] != LP_SAID_TUPLE) return;
    const int *o0 = (const int *)lp_idmap_lookup(c->seat_owners, &ids[0]);
    const int *o1 = (const int *)lp_idmap_lookup(c->seat_owners, &ids[1]);
    if (o0) {
        PairOwner po = { hit->entity, *o0 };
        lp_push(c->pairs, po);
    }
    if (o1 && (!o0 || *o1 != *o0)) {
        PairOwner po = { hit->entity, *o1 };
        lp_push(c->pairs, po);
    }
}


void search_meta_hit(const PgHolderHit *hit, void *ctx)
{
    SearchMetaCtx *c = (SearchMetaCtx *)ctx;
    if (hit->hub || hit->kind != 0 || !hit->path) return;
    Geo g = geo_of(hit->path);
    lp_id ids[10]; uint32 saids[10];
    if (roster_expand_small(g.p, ids, saids, 10) != 10) return;
    if (saids[0] == LP_SAID_TUPLE && is_result_id(&ids[1], c->rc)) {
        const int *up = (const int *)lp_idmap_lookup(c->pair_idx, &ids[0]);
        if (up) {
            MetaUPair mu = { hit->entity, *up };
            lp_push(c->metas, mu);
        }
    }
}


void search_game_hit(const PgHolderHit *hit, void *ctx)
{
    SearchGameCtx *c = (SearchGameCtx *)ctx;
    if (hit->hub || hit->kind != 0 || !hit->path) return;
    Geo g = geo_of(hit->path);
    lp_id ids[4]; uint32 saids[4];
    size_t n = roster_expand_small(g.p, ids, saids, 4);
    const int *um = NULL;
    if (n >= 2 && n <= 4 && saids[1] == LP_SAID_TUPLE)
        um = (const int *)lp_idmap_lookup(c->meta_idx, &ids[1]);
    if (!um && n == 2 && saids[0] == LP_SAID_TUPLE)
        um = (const int *)lp_idmap_lookup(c->meta_idx, &ids[0]);
    if (um) {
        GameUMeta gu = { hit->entity, *um };
        lp_push(c->games, gu);
    }
}

/* ---- Page FIDE link & title resolution ---- */



void page_fide_cand_hit(const PgClaimHit *hit, void *ctx)
{
    PageFideCandCtx *c = (PageFideCandCtx *)ctx;
    int src = (int)hit->i - 1;
    if (src < 0 || src >= c->nnames || !hit->path) return;
    Geo g = geo_of(hit->path);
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
    Geo g = geo_of(hit->path);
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
    Geo g = geo_of(hit->path);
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

/* Content-addressed backend roster cache keyed by exact BLAKE3 trunk signature of chess witnesses */
