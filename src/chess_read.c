#include "chess_read_internal.h"

/* ---------------------------------------------------------------- Wave 1..4 callbacks */


void wave1_seat_hit(const PgHolderHit *hit, void *context)
{
    Wave1SeatCtx *c = (Wave1SeatCtx *)context;
    if (hit->hub || hit->kind != 0 || !hit->path) return;
    ScopedGeo g = geo_of(hit->path);
    lp_id ids[3];
    uint32 saids[3];
    size_t n = expand_small_path(g.p, ids, saids, 3);
    bool match = false;
    if (n == 2 && saids[0] == 0 && saids[1] == 0) {
        match = lp_idmap_find(c->name_key_set, &ids[0]) >= 0;
    } else if (n == 3 && (saids[0] == 0 || saids[0] == LP_SAID_TUPLE) && saids[1] == 0 && saids[2] == 0) {
        if (c->has_fide_node) match = lp_id_eq(&ids[0], &c->fide_node);
        else match = lp_idmap_find(c->name_key_set, &ids[1]) >= 0;
    }
    if (!match) return;

    bool fresh = false;
    lp_idmap_put(c->own_seats, &hit->entity, &fresh);
    if (fresh) {
        ChessSeat *st = (ChessSeat *)lp_idmap_get(c->all_seats, &hit->entity, NULL);
        decode_seat_ids(ids, n, &c->cp->dash, st);
        if (hit->tier >= 0) {
            if (c->min_tier < 0 || hit->tier < c->min_tier) c->min_tier = hit->tier;
            if (hit->tier > c->max_tier) c->max_tier = hit->tier;
        }
    }
}


void wave2_pair_hit(const PgHolderHit *hit, void *context)
{
    Wave2PairCtx *c = (Wave2PairCtx *)context;
    if (hit->hub || hit->kind != 0 || !hit->path) return;
    ScopedGeo g = geo_of(hit->path);
    lp_id ids[2];
    uint32 saids[2];
    if (expand_small_path(g.p, ids, saids, 2) != 2) return;
    if (saids[0] != LP_SAID_TUPLE || saids[1] != LP_SAID_TUPLE) return;

    uint8_t mask = 0;
    if (lp_idmap_find(c->own_seats, &ids[0]) >= 0) mask |= 1u;
    if (lp_idmap_find(c->own_seats, &ids[1]) >= 0) mask |= 2u;
    if (mask == 0) return;

    bool fresh = false;
    ChessPair *pi = (ChessPair *)lp_idmap_get(c->pair_map, &hit->entity, &fresh);
    if (fresh) {
        pi->seat[0] = ids[0];
        pi->seat[1] = ids[1];
        pi->tier = hit->tier;
        pi->side_mask = mask;
        if (hit->tier >= 0) {
            if (c->min_tier < 0 || hit->tier < c->min_tier) c->min_tier = hit->tier;
            if (hit->tier > c->max_tier) c->max_tier = hit->tier;
        }
        if (lp_idmap_find(c->all_seats, &ids[0]) < 0) lp_idmap_put(c->missing_seats, &ids[0], NULL);
        if (lp_idmap_find(c->all_seats, &ids[1]) < 0) lp_idmap_put(c->missing_seats, &ids[1], NULL);
    } else {
        pi->side_mask |= mask;
        if (hit->tier >= 0 && (pi->tier < 0 || hit->tier < pi->tier)) pi->tier = hit->tier;
    }
}


void opp_seat_visit(const lp_id *id, Datum path, Datum mask, void *context)
{
    (void)mask;
    OppSeatCtx *c = (OppSeatCtx *)context;
    if (!path) return;
    ScopedGeo g = geo_of(path);
    lp_id ids[3];
    size_t n = expand_small_path(g.p, ids, NULL, 3);
    if (n != 2 && n != 3) return;
    ChessSeat *st = (ChessSeat *)lp_idmap_get(c->all_seats, id, NULL);
    decode_seat_ids(ids, n, &c->cp->dash, st);
}


void wave3_meta_hit(const PgHolderHit *hit, void *context)
{
    Wave3MetaCtx *c = (Wave3MetaCtx *)context;
    if (hit->hub || hit->kind != 0 || !hit->path) return;
    ScopedGeo g = geo_of(hit->path);
    lp_id ids[10];
    uint32 saids[10];
    if (expand_small_path(g.p, ids, saids, 10) != 10) return;
    if (saids[0] != LP_SAID_TUPLE) return;
    uint32_t res_cp = chess_result_cp(&ids[1], c->cp);
    if (!res_cp) return;
    int64_t pair_idx = lp_idmap_find(c->pair_map, &ids[0]);
    if (pair_idx < 0) return;

    bool fresh = false;
    ChessMeta *mi = (ChessMeta *)lp_idmap_get(c->meta_map, &hit->entity, &fresh);
    if (fresh) {
        mi->pair_idx = (int32_t)pair_idx;
        mi->res_cp = res_cp;
        mi->date_id = ids[2];
        mi->tier = hit->tier;
        mi->has_date = !lp_id_eq(&ids[2], &c->cp->dash);
        mi->event_id = ids[3];
        mi->has_event = !lp_id_eq(&ids[3], &c->cp->dash);
        mi->eco_id = ids[6];
        mi->has_eco = !lp_id_eq(&ids[6], &c->cp->dash);
        if (hit->tier >= 0) {
            if (c->min_tier < 0 || hit->tier < c->min_tier) c->min_tier = hit->tier;
            if (hit->tier > c->max_tier) c->max_tier = hit->tier;
        }
    } else if (hit->tier >= 0 && (mi->tier < 0 || hit->tier < mi->tier)) {
        mi->tier = hit->tier;
    }
}



void wave4_game_hit(const PgHolderHit *hit, void *context)
{
    Wave4GameCtx *c = (Wave4GameCtx *)context;
    if (hit->hub || hit->kind != 0 || !hit->path) return;
    ScopedGeo g = geo_of(hit->path);
    lp_id ids[4];
    uint32 saids[4];
    size_t n = expand_small_path(g.p, ids, saids, 4);
    if (n < 2 || n > 4) return;

    int64_t midx = -1;
    uint8_t replays = 0;
    uint8_t has_line = 0;
    lp_id line_id = { { 0 } };

    /* Exact precedence matching api_chess_games.c: [meta, raw] (replays=0) before [line, meta(, clocks, notes)]. */
    if (n == 2 && saids[0] == LP_SAID_TUPLE) {
        midx = lp_idmap_find(c->meta_map, &ids[0]);
    }
    if (midx >= 0) {
        replays = 0;
        has_line = 0;
    } else if (saids[1] == LP_SAID_TUPLE) {
        midx = lp_idmap_find(c->meta_map, &ids[1]);
        if (midx >= 0) {
            replays = 1;
            has_line = 1;
            line_id = ids[0];
        }
    }
    if (midx < 0) return;

    const ChessMeta *mi = (const ChessMeta *)lp_idmap_at(c->meta_map, (size_t)midx);
    const ChessPair *pi = (const ChessPair *)lp_idmap_at(c->pair_map, (size_t)mi->pair_idx);
    uint8_t sm = pi->side_mask;
    if (!sm) return;

    bool fresh = false;
    lp_idmap_put(c->seen_recs, &hit->entity, &fresh);
    if (!fresh) return;

    /* One canonical game entity emits exactly one row. Self-play (both seats belong to this
     * player) records side = 2 so overall/opponents/total count the unique game once while
     * as_white and as_black each reflect participation on that side. */
    ChessGame *cg = lp_vec_add(c->games);
    cg->rec = hit->entity;
    cg->line = line_id;
    cg->meta_idx = (int32_t)midx;
    cg->date_rank = 0;
    cg->has_line = has_line;
    cg->replays = replays;
    cg->side = (sm == 3u) ? 2u : ((sm & 1u) ? 0u : 1u);
}


void date_path_visit(const lp_id *id, Datum path, Datum mask, void *context)
{
    (void)mask;
    DatePathCtx *c = (DatePathCtx *)context;
    if (!path) return;
    ChessDateInfo *di = (ChessDateInfo *)lp_idmap_lookup(c->date_map, id);
    if (!di) return;
    ScopedGeo g = geo_of(path);
    lp_id parts[3];
    if (expand_small_path(g.p, parts, NULL, 3) == 3) {
        di->has_parts = true;
        for (int k = 0; k < 3; k++) {
            di->part[k] = parts[k];
            lp_idmap_put(c->part_req, &parts[k], NULL);
        }
    }
}

/* ---------------------------------------------------------------- comparators (stateless, PARALLEL SAFE) */

int cmp_chess_game(const void *a, const void *b)
{
    const ChessGame *x = (const ChessGame *)a;
    const ChessGame *y = (const ChessGame *)b;
    if (x->date_rank != y->date_rank)
        return (y->date_rank > x->date_rank) ? 1 : -1;
    int r = memcmp(x->rec.b, y->rec.b, sizeof(lp_id));
    if (r != 0) return r;
    return (x->side > y->side) - (x->side < y->side);
}

int cmp_chess_elo_desc(const void *a, const void *b)
{
    const ChessElo *x = (const ChessElo *)a;
    const ChessElo *y = (const ChessElo *)b;
    return (y->rating > x->rating) - (y->rating < x->rating);
}

int cmp_chess_rival(const void *a, const void *b)
{
    const ChessRival *x = (const ChessRival *)a;
    const ChessRival *y = (const ChessRival *)b;
    if (x->r.games != y->r.games) return x->r.games > y->r.games ? -1 : 1;
    return memcmp(x->name.b, y->name.b, sizeof(lp_id));
}

int cmp_chess_alias(const void *a, const void *b)
{
    const ChessAliasCount *x = (const ChessAliasCount *)a;
    const ChessAliasCount *y = (const ChessAliasCount *)b;
    if (x->games != y->games) return x->games > y->games ? -1 : 1;
    return memcmp(x->id.b, y->id.b, sizeof(lp_id));
}


int cmp_date_sort_item(const void *a, const void *b)
{
    const DateSortItem *x = (const DateSortItem *)a;
    const DateSortItem *y = (const DateSortItem *)b;
    const char *sx = x->str ? x->str : "";
    const char *sy = y->str ? y->str : "";
    return strcmp(sx, sy);
}

