/* Zero-SPI Native C chess roster & game-altitude continuation operators:
 *   - laplace_chess_players: unified unfiltered + filtered player roster & FIDE
 *     identity resolution directly in PostgreSQL shared buffers, deduplicating
 *     record -> meta -> seat_pair -> seat in 4 level-wide waves.
 *   - laplace_chess_continuations: game-altitude [P0..Pn] GIN trajectory
 *     intersection for position -> legal child position standings.
 */
#include "pg_core.h"
#include "geo.h"
#include "frontier_gin_internal.h"
#include "catalog/pg_type.h"
#include "lib/stringinfo.h"
#include "utils/builtins.h"
#include <string.h>

static const char *const ROSTER_FIDE_TITLES[] = {
    "GM", "IM", "FM", "CM", "WGM", "WIM", "WFM", "WCM", "WH", "HGM", "AGM", "AIM", "AFM", "ACM"
};
#define N_ROSTER_TITLES ((int)lengthof(ROSTER_FIDE_TITLES))

typedef struct {
    lp_id dash, qmark, one, zero, eq, star;
    lp_id fide, fide_name, chesscom_user, lichess_user;
    lp_id titles[N_ROSTER_TITLES];
    bool has_fide_lex;
} RosterConsts;

static void roster_consts_init(RosterConsts *rc)
{
    memset(rc, 0, sizeof(*rc));
    lp_id_codepoint('-', &rc->dash);
    lp_id_codepoint('?', &rc->qmark);
    lp_id_codepoint('1', &rc->one);
    lp_id_codepoint('0', &rc->zero);
    lp_id_codepoint('=', &rc->eq);
    lp_id_codepoint('*', &rc->star);

    lp_text *tx = lp_pg_text_context();
    if (!tx) return;
    if (!lp_text_id(tx, "FIDE", 4, &rc->fide)) return;
    if (!lp_text_id(tx, "FIDE registered player name", 27, &rc->fide_name)) return;
    if (!lp_text_id(tx, "Chess.com username", 18, &rc->chesscom_user)) return;
    if (!lp_text_id(tx, "Lichess username", 16, &rc->lichess_user)) return;
    for (int i = 0; i < N_ROSTER_TITLES; i++) {
        if (!lp_text_id(tx, ROSTER_FIDE_TITLES[i], strlen(ROSTER_FIDE_TITLES[i]), &rc->titles[i]))
            return;
    }
    rc->has_fide_lex = true;
}

static inline bool is_result_id(const lp_id *id, const RosterConsts *rc)
{
    return lp_id_eq(id, &rc->one) || lp_id_eq(id, &rc->zero) ||
           lp_id_eq(id, &rc->eq)  || lp_id_eq(id, &rc->star);
}

static size_t roster_expand_small(lp_path p, lp_id *ids, uint32 *saids, size_t cap)
{
    size_t total = 0;
    for (size_t i = 0; i < p.n; i++) {
        uint32 run = lp_path_run(p, i);
        if (run == 0) run = 1;
        if (total + (size_t)run > cap) return cap + 1;
        lp_id id = lp_path_id(p, i);
        uint32 said = saids ? lp_path_said(p, i) : 0;
        for (uint32 k = 0; k < run; k++) {
            ids[total] = id;
            if (saids) saids[total] = said;
            total++;
        }
    }
    return total;
}

static bool roster_parse_uint(const char *s, int len, unsigned *out)
{
    if (!s || len <= 0 || len > 9) return false;
    unsigned v = 0;
    for (int i = 0; i < len; i++) {
        if (s[i] < '0' || s[i] > '9') return false;
        v = v * 10u + (unsigned)(s[i] - '0');
    }
    *out = v;
    return true;
}

static bool roster_ascii_lower(const char *s, size_t len, char *out)
{
    bool changed = false;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c >= 'A' && c <= 'Z') { out[i] = (char)(c + 32); changed = true; }
        else out[i] = (char)c;
    }
    out[len] = '\0';
    return changed;
}

static bool roster_ascii_title(const char *s, size_t len, char *out)
{
    bool changed = false;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (i == 0 && c >= 'a' && c <= 'z') { out[i] = (char)(c - 32); changed = true; }
        else if (i > 0 && c >= 'A' && c <= 'Z') { out[i] = (char)(c + 32); changed = true; }
        else out[i] = (char)c;
    }
    out[len] = '\0';
    return changed;
}

static bool roster_ascii_upper(const char *s, size_t len, char *out)
{
    bool changed = false;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c >= 'a' && c <= 'z') { out[i] = (char)(c - 32); changed = true; }
        else out[i] = (char)c;
    }
    out[len] = '\0';
    return changed;
}

static void roster_json_cstr(StringInfo out, const char *s, int len)
{
    if (!s) {
        appendStringInfoString(out, "null");
        return;
    }
    appendStringInfoChar(out, '"');
    for (int i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        switch (c) {
            case '"':  appendStringInfoString(out, "\\\""); break;
            case '\\': appendStringInfoString(out, "\\\\"); break;
            case '\b': appendStringInfoString(out, "\\b"); break;
            case '\f': appendStringInfoString(out, "\\f"); break;
            case '\n': appendStringInfoString(out, "\\n"); break;
            case '\r': appendStringInfoString(out, "\\r"); break;
            case '\t': appendStringInfoString(out, "\\t"); break;
            default:
                if (c < 0x20u) appendStringInfo(out, "\\u%04x", (unsigned)c);
                else appendStringInfoChar(out, (char)c);
                break;
        }
    }
    appendStringInfoChar(out, '"');
}

typedef struct {
    lp_id name;
    int64 games;
    uint8_t capped;
    uint8_t has_fide;
} RosterPlayer;

static int cmp_roster_player(const void *a, const void *b)
{
    const RosterPlayer *x = (const RosterPlayer *)a, *y = (const RosterPlayer *)b;
    if (x->games != y->games) return x->games > y->games ? -1 : 1;
    return memcmp(x->name.b, y->name.b, sizeof(lp_id));
}

/* ---- Witness discovery & deduplicated unfiltered roster waves ---- */

typedef lp_vec(lp_id) RosterIdVec;
typedef lp_vec(int) RosterIntVec;
typedef lp_vec(RosterPlayer) RosterPlayerVec;

typedef struct { RosterIdVec ids; } RosterIds;

static void roster_witness_visit(const lp_id *id, const lp_id *lineage, double trust, void *ctx)
{
    (void)lineage; (void)trust;
    RosterIds *w = (RosterIds *)ctx;
    lp_push(&w->ids, *id);
}

typedef struct {
    lp_id *v;
    uint32 *said;
    int n;
} RosterSmallPath;

typedef struct {
    lp_idmap *map;
    MemoryContext ctx;
} RosterPathCollect;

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

static void discover_chess_trunks_direct(const RosterConsts *rc, MemoryContext work_ctx, RosterIdVec *out_trunks)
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

typedef struct {
    int depth;
    lp_idmap *seen;
    RosterIdVec *next;
    RosterIdVec *held_recs;
} WalkContainerCtx;

static void walk_container_visit(const lp_id *id, Datum path, Datum mask, void *ctx)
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

typedef struct {
    lp_idmap *rec_once;
    RosterIdVec *direct_games;
    RosterIdVec *wrapped_games;
} UnwrapRecCtx;

static void unwrap_rec_visit(const lp_id *id, Datum path, Datum mask, void *ctx)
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

typedef struct {
    lp_idmap *meta_counts; /* meta_cand_id -> int64 count */
} GameToMetaCtx;

static void game_to_meta_visit(const lp_id *id, Datum path, Datum mask, void *ctx)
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

typedef struct {
    const RosterConsts *rc;
    lp_idmap *meta_counts;
    lp_idmap *pair_counts; /* pair_id -> int64 count */
} MetaToPairCtx;

static void meta_to_pair_visit(const lp_id *id, Datum path, Datum mask, void *ctx)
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

typedef struct { lp_id s0, s1; int64 count; } RosterPairEntry;
typedef lp_vec(RosterPairEntry) RosterPairEntryVec;
typedef struct {
    lp_idmap *pair_counts;
    RosterPairEntryVec *pairs;
    lp_idmap *seat_set;
} PairToSeatCtx;

static void pair_to_seat_visit(const lp_id *id, Datum path, Datum mask, void *ctx)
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

typedef struct { lp_id name; uint8_t has_name, has_fide; } RosterSeatName;
typedef struct {
    const RosterConsts *rc;
    lp_idmap *seat_names;
} SeatDecodeCtx;

static void seat_decode_visit(const lp_id *id, Datum path, Datum mask, void *ctx)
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

typedef struct {
    lp_idmap *val_once;
    RosterIdVec *values;
} SuperstringCollect;

static void superstring_holder_hit(const PgHolderHit *hit, void *ctx)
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

typedef struct {
    const lp_id *base_vals;
    int n_base;
    lp_id rel;
    lp_idmap *cand_seen;
    RosterIdVec *cand_fnodes;
} FideReverseCollect;

static void fide_reverse_hit(const PgClaimHit *hit, void *ctx)
{
    FideReverseCollect *c = (FideReverseCollect *)ctx;
    int src = (int)hit->i - 1;
    if (src < 0 || src >= c->n_base || !hit->path || c->cand_fnodes->n >= 256) return;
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

typedef struct {
    lp_id fide_tag;
    lp_idmap *valid_fn; /* fnode -> digits_id */
} VerifyFnodeCtx;

static void verify_fnode_visit(const lp_id *id, Datum path, Datum mask, void *ctx)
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

typedef struct {
    const RosterConsts *rc;
    const lp_id *fnodes;
    int n_fnodes;
    lp_idmap *val_once;
    RosterIdVec *values;
    lp_idmap *by_name;
    RosterPlayerVec *roster;
} FnodeExpandCtx;

static void fnode_expand_hit(const PgClaimHit *hit, void *ctx)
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

typedef struct {
    const RosterConsts *rc;
    const lp_id *values;
    int n_values;
    lp_idmap *valid_fn;
    lp_idmap *by_name;
    RosterPlayerVec *roster;
    lp_idmap *seat_owners; /* seat_id -> bitmask or linked list index */
    RosterIdVec *seat_ids;
    RosterIntVec *seat_owner;
} SearchSeatCtx;

static void search_seat_hit(const PgHolderHit *hit, void *ctx)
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

typedef struct { lp_id pair; int owner; } PairOwner;
typedef lp_vec(PairOwner) PairOwnerVec;
typedef struct {
    lp_idmap *seat_owners;
    PairOwnerVec *pairs;
} SearchPairCtx;

static void search_pair_hit(const PgHolderHit *hit, void *ctx)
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

typedef struct { lp_id meta; int u_pair; } MetaUPair;
typedef lp_vec(MetaUPair) MetaUPairVec;
typedef struct {
    const RosterConsts *rc;
    lp_idmap *pair_idx;
    MetaUPairVec *metas;
} SearchMetaCtx;

static void search_meta_hit(const PgHolderHit *hit, void *ctx)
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

typedef struct { lp_id rec; int u_meta; } GameUMeta;
typedef lp_vec(GameUMeta) GameUMetaVec;
typedef struct {
    lp_idmap *meta_idx;
    GameUMetaVec *games;
} SearchGameCtx;

static void search_game_hit(const PgHolderHit *hit, void *ctx)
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

typedef struct {
    uint8_t has_fide;
    lp_id fnode;
    char digits[32];
    const char *title;
} PageFideLink;

typedef struct { int src; lp_id fnode; } PageFideCand;
typedef lp_vec(PageFideCand) PageFideCandVec;
typedef struct {
    const lp_id *names;
    const int *src_map;
    int nnames;
    lp_id rel;
    PageFideCandVec *hits;
    lp_idmap *cand_seen;
} PageFideCandCtx;

static void page_fide_cand_hit(const PgClaimHit *hit, void *ctx)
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

typedef struct {
    uint8_t has;
    double rating;
    int64 matches;
    int rank;
} BestTitleEntry;

typedef struct {
    const RosterConsts *rc;
    const lp_id *u_fnodes;
    int n_ufnodes;
    BestTitleEntry *best;
} PageTitleCtx;

static void page_title_hit(const PgClaimHit *hit, void *ctx)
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
typedef struct {
    const RosterConsts *rc;
    lp_idmap *by_name;
    RosterPlayerVec *roster;
} UnfilteredFideCtx;

static void unfiltered_fide_hit(const PgClaimHit *hit, void *ctx)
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
typedef struct {
    RosterPlayer player;
    char *label;
    int label_len;
} CachedRosterItem;

static MemoryContext g_roster_cache_ctx = NULL;
static lp_id g_roster_trunk_sig = { { 0 } };
static size_t g_roster_trunk_count = 0;
static CachedRosterItem *g_roster_items = NULL;
static size_t g_roster_nitems = 0;
static bool g_roster_valid = false;

static lp_id compute_trunks_sig(const lp_id *trunks, size_t n)
{
    lp_id zero = { { 0 } };
    if (n == 0) return zero;
    if (n == 1) return trunks[0];
    lp_id *tmp = (lp_id *)palloc(sizeof(lp_id) * n);
    memcpy(tmp, trunks, sizeof(lp_id) * n);
    size_t u = lp_ids_unique(tmp, n);
    lp_id sig = { { 0 } };
    if (u == 1) sig = tmp[0];
    else lp_id_compose(tmp, u, &sig);
    pfree(tmp);
    return sig;
}

static bool roster_ci_contains(const char *hay, int hlen, const char *ndl, int nlen)
{
    if (!hay || !ndl || nlen <= 0 || hlen < nlen) return false;
    for (int i = 0; i <= hlen - nlen; i++) {
        if (pg_strncasecmp(hay + i, ndl, (size_t)nlen) == 0)
            return true;
    }
    return false;
}

static void ensure_trunk_roster_cached(const RosterConsts *rc, const RosterIdVec *trunks, MemoryContext work_ctx)
{
    lp_id sig = compute_trunks_sig(trunks->v, trunks->n);
    if (g_roster_valid && g_roster_trunk_count == trunks->n && lp_id_eq(&g_roster_trunk_sig, &sig))
        return;

    if (g_roster_cache_ctx) {
        MemoryContextDelete(g_roster_cache_ctx);
        g_roster_cache_ctx = NULL;
    }
    g_roster_items = NULL;
    g_roster_nitems = 0;
    g_roster_valid = false;

    RosterPlayerVec tmp_roster = { 0 };
    lp_idmap *tmp_by_name = lp_idmap_sized(sizeof(int));

    if (trunks->n > 0) {
        RosterIdVec level = { 0 };
        RosterIdVec held_recs = { 0 };
        lp_idmap *seen = lp_idmap_new();
        for (size_t i = 0; i < trunks->n; i++) {
            bool fr = false;
            lp_idmap_put(seen, &trunks->v[i], &fr);
            if (fr) lp_push(&level, trunks->v[i]);
        }
        for (int depth = 0; depth < 12 && level.n > 0; depth++) {
            CHECK_FOR_INTERRUPTS();
            RosterIdVec next = { 0 };
            WalkContainerCtx wcc = { depth, seen, &next, &held_recs };
            lp_pg_lookup_paths(level.v, level.n, false, walk_container_visit, &wcc);
            lp_vec_free(&level);
            level = next;
        }
        lp_vec_free(&level);
        lp_idmap_free(seen);

        if (held_recs.n > 0) {
            lp_idmap *rec_once = lp_idmap_new();
            RosterIdVec direct_meta_cands = { 0 };
            RosterIdVec wrapped_games = { 0 };
            UnwrapRecCtx urc = { rec_once, &direct_meta_cands, &wrapped_games };
            lp_pg_lookup_paths(held_recs.v, held_recs.n, false, unwrap_rec_visit, &urc);
            lp_idmap_free(rec_once);

            lp_idmap *meta_counts = lp_idmap_sized(sizeof(int64));
            for (size_t i = 0; i < direct_meta_cands.n; i++)
                (*(int64 *)lp_idmap_get(meta_counts, &direct_meta_cands.v[i], NULL))++;
            lp_vec_free(&direct_meta_cands);

            if (wrapped_games.n > 0) {
                GameToMetaCtx gmc = { meta_counts };
                lp_pg_lookup_paths(wrapped_games.v, wrapped_games.n, false, game_to_meta_visit, &gmc);
            }
            lp_vec_free(&wrapped_games);

            if (lp_idmap_count(meta_counts) > 0) {
                lp_idmap *pair_counts = lp_idmap_sized(sizeof(int64));
                MetaToPairCtx mpc = { rc, meta_counts, pair_counts };
                lp_pg_lookup_paths(lp_idmap_keys(meta_counts), lp_idmap_count(meta_counts), false, meta_to_pair_visit, &mpc);

                if (lp_idmap_count(pair_counts) > 0) {
                    RosterPairEntryVec pairs = { 0 };
                    lp_idmap *seat_set = lp_idmap_new();
                    PairToSeatCtx psc = { pair_counts, &pairs, seat_set };
                    lp_pg_lookup_paths(lp_idmap_keys(pair_counts), lp_idmap_count(pair_counts), false, pair_to_seat_visit, &psc);

                    lp_idmap *seat_names = lp_idmap_sized(sizeof(RosterSeatName));
                    if (lp_idmap_count(seat_set) > 0) {
                        SeatDecodeCtx sdc = { rc, seat_names };
                        lp_pg_lookup_paths(lp_idmap_keys(seat_set), lp_idmap_count(seat_set), false, seat_decode_visit, &sdc);
                    }
                    lp_idmap_free(seat_set);

                    for (size_t i = 0; i < pairs.n; i++) {
                        const RosterSeatName *s0 = (const RosterSeatName *)lp_idmap_lookup(seat_names, &pairs.v[i].s0);
                        const RosterSeatName *s1 = (const RosterSeatName *)lp_idmap_lookup(seat_names, &pairs.v[i].s1);
                        if (s0 && s0->has_name) {
                            bool nf = false;
                            size_t slot = lp_idmap_put(tmp_by_name, &s0->name, &nf);
                            if (nf) {
                                *(int *)lp_idmap_at(tmp_by_name, slot) = (int)tmp_roster.n;
                                RosterPlayer *pe = lp_vec_add(&tmp_roster);
                                memset(pe, 0, sizeof(*pe));
                                pe->name = s0->name;
                            }
                            RosterPlayer *p0 = &tmp_roster.v[*(int *)lp_idmap_at(tmp_by_name, slot)];
                            p0->games += pairs.v[i].count;
                            p0->has_fide |= s0->has_fide;
                        }
                        if (s1 && s1->has_name && !(s0 && s0->has_name && lp_id_eq(&s0->name, &s1->name))) {
                            bool nf = false;
                            size_t slot = lp_idmap_put(tmp_by_name, &s1->name, &nf);
                            if (nf) {
                                *(int *)lp_idmap_at(tmp_by_name, slot) = (int)tmp_roster.n;
                                RosterPlayer *pe = lp_vec_add(&tmp_roster);
                                memset(pe, 0, sizeof(*pe));
                                pe->name = s1->name;
                            }
                            RosterPlayer *p1 = &tmp_roster.v[*(int *)lp_idmap_at(tmp_by_name, slot)];
                            p1->games += pairs.v[i].count;
                            p1->has_fide |= s1->has_fide;
                        }
                    }
                    lp_idmap_free(seat_names);
                    lp_vec_free(&pairs);
                }
                lp_idmap_free(pair_counts);
            }
            lp_idmap_free(meta_counts);
        }
        lp_vec_free(&held_recs);
    }

    if (tmp_roster.n > 1)
        lp_sort(tmp_roster.v, tmp_roster.n, sizeof(RosterPlayer), cmp_roster_player);

    lp_idmap *lbls = lp_idmap_sized(sizeof(PgLabelEntry));
    if (tmp_roster.n > 0) {
        lp_id *nids = (lp_id *)palloc(sizeof(lp_id) * tmp_roster.n);
        for (size_t i = 0; i < tmp_roster.n; i++) nids[i] = tmp_roster.v[i].name;
        lp_pg_realize_text_map(nids, tmp_roster.n, 256, work_ctx, lbls);
        pfree(nids);
    }

    g_roster_cache_ctx = AllocSetContextCreate(TopMemoryContext, "laplace_chess_roster_cache", ALLOCSET_DEFAULT_SIZES);
    if (tmp_roster.n > 0) {
        g_roster_items = (CachedRosterItem *)MemoryContextAllocZero(g_roster_cache_ctx, sizeof(CachedRosterItem) * tmp_roster.n);
        for (size_t i = 0; i < tmp_roster.n; i++) {
            g_roster_items[i].player = tmp_roster.v[i];
            const PgLabelEntry *le = (const PgLabelEntry *)lp_idmap_lookup(lbls, &tmp_roster.v[i].name);
            if (le && le->text && le->len > 0) {
                g_roster_items[i].label = (char *)MemoryContextAlloc(g_roster_cache_ctx, (Size)(le->len + 1));
                memcpy(g_roster_items[i].label, le->text, (Size)le->len);
                g_roster_items[i].label[le->len] = '\0';
                g_roster_items[i].label_len = le->len;
            }
        }
    }
    g_roster_nitems = tmp_roster.n;
    g_roster_trunk_sig = sig;
    g_roster_trunk_count = trunks->n;
    g_roster_valid = true;

    lp_idmap_free(lbls);
    lp_idmap_free(tmp_by_name);
    lp_vec_free(&tmp_roster);
}

PG_FUNCTION_INFO_V1(laplace_chess_players);
Datum laplace_chess_players(PG_FUNCTION_ARGS)
{
    char *search = "";
    int search_len = 0;
    if (PG_NARGS() > 0 && !PG_ARGISNULL(0)) {
        text *st = PG_GETARG_TEXT_PP(0);
        search_len = VARSIZE_ANY_EXHDR(st);
        if (search_len > 0) search = pnstrdup(VARDATA_ANY(st), (Size)search_len);
    }
    int32 lim = (PG_NARGS() > 1 && !PG_ARGISNULL(1)) ? PG_GETARG_INT32(1) : 25;
    int32 off = (PG_NARGS() > 2 && !PG_ARGISNULL(2)) ? PG_GETARG_INT32(2) : 0;
    if (lim < 1 || lim > 200)
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_chess_players: lim must be between 1 and 200 (got %d)", lim)));
    if (off < 0)
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_chess_players: off must be >= 0 (got %d)", off)));

    RosterConsts rc;
    roster_consts_init(&rc);
    const lp_mask tuple_bits = UINT64_C(1) << LP_KIND_TUPLE;
    const lp_mask claim_bits = UINT64_C(1) << LP_KIND_CLAIM;

    MemoryContext caller_ctx = CurrentMemoryContext;
    MemoryContext work_ctx = AllocSetContextCreate(caller_ctx, "laplace_chess_players", ALLOCSET_DEFAULT_SIZES);
    MemoryContext old_ctx = MemoryContextSwitchTo(work_ctx);

    RosterPlayerVec roster = { 0 };
    lp_idmap *by_name = lp_idmap_sized(sizeof(int));
    text *result_text = NULL;

    PG_TRY();
    {
        if (search_len > 0) {
            lp_id sid;
            if (!lp_text_id(lp_pg_text_context(), search, (size_t)search_len, &sid)) {
                StringInfoData err;
                initStringInfo(&err);
                appendStringInfoString(&err, "{\"error\":\"search: no text\"}");
                MemoryContextSwitchTo(caller_ctx);
                result_text = cstring_to_text_with_len(err.data, err.len);
            } else {
                RosterIdVec values = { 0 };
                lp_idmap *val_once = lp_idmap_new();
                lp_id sids[4];
                int nsids = 0;
                sids[nsids++] = sid;
                lp_idmap_put(val_once, &sid, NULL);
                lp_push(&values, sid);
                if (search_len <= 128) {
                    char vbuf[129];
                    lp_id vid;
                    if (roster_ascii_lower(search, (size_t)search_len, vbuf) &&
                        lp_text_id(lp_pg_text_context(), vbuf, (size_t)search_len, &vid)) {
                        bool fr = false;
                        lp_idmap_put(val_once, &vid, &fr);
                        if (fr && nsids < 4) { sids[nsids++] = vid; lp_push(&values, vid); }
                    }
                    if (roster_ascii_title(search, (size_t)search_len, vbuf) &&
                        lp_text_id(lp_pg_text_context(), vbuf, (size_t)search_len, &vid)) {
                        bool fr = false;
                        lp_idmap_put(val_once, &vid, &fr);
                        if (fr && nsids < 4) { sids[nsids++] = vid; lp_push(&values, vid); }
                    }
                    if (search_len <= 16 && roster_ascii_upper(search, (size_t)search_len, vbuf) &&
                        lp_text_id(lp_pg_text_context(), vbuf, (size_t)search_len, &vid)) {
                        bool fr = false;
                        lp_idmap_put(val_once, &vid, &fr);
                        if (fr && nsids < 4) { sids[nsids++] = vid; lp_push(&values, vid); }
                    }
                }

                SuperstringCollect sc = { val_once, &values };
                lp_pg_holders_direct(sids, nsids, NULL, 0, true, -1, 20000, 2, 0, 0, superstring_holder_hit, &sc);

                RosterIdVec cand_fnodes = { 0 };
                lp_idmap *cand_seen = lp_idmap_new();
                unsigned fide_q = 0;
                if (rc.has_fide_lex && roster_parse_uint(search, search_len, &fide_q) && fide_q > 0) {
                    lp_id fk[2] = { rc.fide, sid }, fnode;
                    lp_id_compose(fk, 2, &fnode);
                    bool fr = false;
                    lp_idmap_put(val_once, &fnode, &fr);
                    if (fr) lp_push(&values, fnode);
                    lp_idmap_put(cand_seen, &fnode, &fr);
                    if (fr) lp_push(&cand_fnodes, fnode);
                }

                if (rc.has_fide_lex) {
                    const lp_id rels[3] = { rc.fide_name, rc.chesscom_user, rc.lichess_user };
                    int base_n = (int)values.n;
                    for (int r = 0; r < 3 && cand_fnodes.n < 256; r++) {
                        FideReverseCollect frc = { values.v, base_n, rels[r], cand_seen, &cand_fnodes };
                        lp_pg_claims_each_direct(values.v, base_n, 32, claim_bits,
                                                 NULL, 0, 2, &rels[r], 1, 3, NULL, 0,
                                                 fide_reverse_hit, &frc);
                    }
                }
                lp_idmap_free(cand_seen);

                lp_idmap *valid_fn = lp_idmap_sized(sizeof(lp_id));
                if (cand_fnodes.n > 0 && rc.has_fide_lex) {
                    VerifyFnodeCtx vfc = { rc.fide, valid_fn };
                    lp_pg_lookup_paths(cand_fnodes.v, cand_fnodes.n, false, verify_fnode_visit, &vfc);
                    size_t n_valid = lp_idmap_count(valid_fn);
                    if (n_valid > 0) {
                        const lp_id *fn_keys = lp_idmap_keys(valid_fn);
                        for (size_t i = 0; i < n_valid; i++) {
                            bool fr = false;
                            lp_idmap_put(val_once, &fn_keys[i], &fr);
                            if (fr) lp_push(&values, fn_keys[i]);
                        }
                        FnodeExpandCtx fec = { &rc, fn_keys, (int)n_valid, val_once, &values, by_name, &roster };
                        lp_pg_claims_each_direct(fn_keys, (int)n_valid, 64, claim_bits,
                                                 NULL, 0, 1, NULL, 0, 3, NULL, 0,
                                                 fnode_expand_hit, &fec);
                    }
                }
                lp_vec_free(&cand_fnodes);

                RosterIdVec trunks = { 0 };
                discover_chess_trunks_direct(&rc, work_ctx, &trunks);
                if (trunks.n > 0) {
                    /* Match both FIDE-expanded handles (val_once) and case-insensitive substrings directly against cached trunk roster */
                    ensure_trunk_roster_cached(&rc, &trunks, work_ctx);
                    for (size_t i = 0; i < g_roster_nitems; i++) {
                        const CachedRosterItem *ci = &g_roster_items[i];
                        bool matched = (lp_idmap_find(val_once, &ci->player.name) >= 0) ||
                                       roster_ci_contains(ci->label, ci->label_len, search, search_len);
                        if (!matched) continue;
                        bool nf = false;
                        size_t slot = lp_idmap_put(by_name, &ci->player.name, &nf);
                        if (nf) {
                            *(int *)lp_idmap_at(by_name, slot) = (int)roster.n;
                            lp_push(&roster, ci->player);
                        } else {
                            RosterPlayer *ex = &roster.v[*(int *)lp_idmap_at(by_name, slot)];
                            if (ci->player.games > ex->games) ex->games = ci->player.games;
                            ex->has_fide |= ci->player.has_fide;
                        }
                    }
                    lp_idmap_free(valid_fn);
                    lp_vec_free(&values);
                    lp_idmap_free(val_once);
                } else {
                    lp_idmap_free(val_once);
                    RosterIdVec seat_ids = { 0 };
                    RosterIntVec seat_owner = { 0 };
                    lp_idmap *seat_owners = lp_idmap_sized(sizeof(int));
                    if (values.n > 0) {
                        SearchSeatCtx ssc = { &rc, values.v, (int)values.n, valid_fn, by_name, &roster, seat_owners, &seat_ids, &seat_owner };
                        lp_pg_holders_direct(values.v, (int)values.n, NULL, 0, true, -1, 50000, 2, tuple_bits, 0, search_seat_hit, &ssc);
                    }
                    lp_idmap_free(valid_fn);
                    lp_vec_free(&values);

                    if (seat_ids.n > 0 && roster.n > 0) {
                        PairOwnerVec pairs = { 0 };
                        SearchPairCtx spc = { seat_owners, &pairs };
                        lp_pg_holders_direct(seat_ids.v, (int)seat_ids.n, NULL, 0, false, -1, -1, 2, tuple_bits, 0, search_pair_hit, &spc);
                        if (pairs.n > 0) {
                            RosterIdVec u_pairs = { 0 };
                            RosterIntVec pair_head = { 0 };
                            int *pair_next = (int *)palloc(sizeof(int) * pairs.n);
                            lp_idmap *pair_idx = lp_idmap_sized(sizeof(int));
                            for (size_t i = 0; i < pairs.n; i++) {
                                bool fr = false;
                                size_t at = lp_idmap_put(pair_idx, &pairs.v[i].pair, &fr);
                                int u;
                                if (fr) {
                                    u = (int)u_pairs.n;
                                    *(int *)lp_idmap_at(pair_idx, at) = u;
                                    lp_push(&u_pairs, pairs.v[i].pair);
                                    lp_push(&pair_head, -1);
                                } else {
                                    u = *(int *)lp_idmap_at(pair_idx, at);
                                }
                                pair_next[i] = pair_head.v[u];
                                pair_head.v[u] = (int)i;
                            }
                            MetaUPairVec metas = { 0 };
                            SearchMetaCtx smc = { &rc, pair_idx, &metas };
                            lp_pg_holders_direct(u_pairs.v, (int)u_pairs.n, NULL, 0, false, -1, -1, 2, tuple_bits, 1, search_meta_hit, &smc);
                            if (metas.n > 0) {
                                RosterIdVec u_metas = { 0 };
                                RosterIntVec meta_head = { 0 };
                                int *meta_next = (int *)palloc(sizeof(int) * metas.n);
                                lp_idmap *meta_idx = lp_idmap_sized(sizeof(int));
                                for (size_t i = 0; i < metas.n; i++) {
                                    bool fr = false;
                                    size_t at = lp_idmap_put(meta_idx, &metas.v[i].meta, &fr);
                                    int um;
                                    if (fr) {
                                        um = (int)u_metas.n;
                                        *(int *)lp_idmap_at(meta_idx, at) = um;
                                        lp_push(&u_metas, metas.v[i].meta);
                                        lp_push(&meta_head, -1);
                                    } else {
                                        um = *(int *)lp_idmap_at(meta_idx, at);
                                    }
                                    meta_next[i] = meta_head.v[um];
                                    meta_head.v[um] = (int)i;
                                }
                                GameUMetaVec games = { 0 };
                                SearchGameCtx sgc = { meta_idx, &games };
                                lp_pg_holders_direct(u_metas.v, (int)u_metas.n, NULL, 0, false, -1, -1, 2, 0, 0, search_game_hit, &sgc);
                                lp_strmap *og_seen = lp_strmap_sized(1);
                                for (size_t i = 0; i < games.n; i++) {
                                    for (int mi = meta_head.v[games.v[i].u_meta]; mi >= 0; mi = meta_next[mi]) {
                                        int up = metas.v[mi].u_pair;
                                        for (int pi = pair_head.v[up]; pi >= 0; pi = pair_next[pi]) {
                                            int owner = pairs.v[pi].owner;
                                            uint8_t key[20];
                                            memcpy(key, games.v[i].rec.b, 16);
                                            memcpy(key + 16, &owner, 4);
                                            bool fr = false;
                                            lp_strmap_put(og_seen, key, sizeof(key), &fr);
                                            if (fr) roster.v[owner].games++;
                                        }
                                    }
                                }
                                lp_strmap_free(og_seen);
                                lp_vec_free(&games);
                                lp_idmap_free(meta_idx);
                                lp_vec_free(&meta_head);
                                lp_vec_free(&u_metas);
                            }
                            lp_vec_free(&metas);
                            lp_idmap_free(pair_idx);
                            lp_vec_free(&pair_head);
                            lp_vec_free(&u_pairs);
                        }
                        lp_vec_free(&pairs);
                    }
                    lp_idmap_free(seat_owners);
                    lp_vec_free(&seat_ids);
                    lp_vec_free(&seat_owner);
                }
                lp_vec_free(&trunks);

                size_t keep = 0;
                for (size_t i = 0; i < roster.n; i++) {
                    if (roster.v[i].games > 0 || roster.v[i].has_fide || roster.v[i].capped)
                        roster.v[keep++] = roster.v[i];
                }
                roster.n = keep;
            }
        } else {
            /* Unfiltered roster: trunk-signature-verified cache over chess witness trunks */
            RosterIdVec trunks = { 0 };
            discover_chess_trunks_direct(&rc, work_ctx, &trunks);
            if (trunks.n > 0) {
                ensure_trunk_roster_cached(&rc, &trunks, work_ctx);
                for (size_t i = 0; i < g_roster_nitems; i++)
                    lp_push(&roster, g_roster_items[i].player);
            }
            lp_vec_free(&trunks);

            /* Also include FIDE registered players when no played PGN trunks exist yet */
            if (roster.n == 0 && rc.has_fide_lex) {
                UnfilteredFideCtx ufc = { &rc, by_name, &roster };
                lp_pg_claims_each_direct(&rc.fide_name, 1, 50000, claim_bits,
                                         NULL, 0, 0, NULL, 0, 3, NULL, 0,
                                         unfiltered_fide_hit, &ufc);
            }
        }

        if (!result_text) {
            if (roster.n > 1)
                lp_sort(roster.v, roster.n, sizeof(RosterPlayer), cmp_roster_player);

            size_t from = (size_t)off < roster.n ? (size_t)off : roster.n;
            size_t to = from + (size_t)lim < roster.n ? from + (size_t)lim : roster.n;
            size_t nshown = to - from;

            lp_vec(lp_id) shown = { 0 };
            for (size_t i = from; i < to; i++) lp_push(&shown, roster.v[i].name);

            lp_idmap *name_labels = lp_idmap_sized(sizeof(PgLabelEntry));
            if (nshown > 0)
                lp_pg_realize_text_map(shown.v, nshown, 512, work_ctx, name_labels);

            PageFideLink *page_fide = (PageFideLink *)palloc0(sizeof(PageFideLink) * (nshown ? nshown : 1));
            if (nshown > 0 && rc.has_fide_lex) {
                PageFideCandVec cand_hits = { 0 };
                lp_idmap *cand_seen = lp_idmap_new();
                const lp_id rels[3] = { rc.fide_name, rc.chesscom_user, rc.lichess_user };
                RosterIdVec online_names = { 0 };
                RosterIntVec online_src = { 0 };
                for (size_t i = 0; i < nshown; i++) {
                    lp_push(&online_names, shown.v[i]);
                    lp_push(&online_src, (int)i);
                    const PgLabelEntry *lbl = (const PgLabelEntry *)lp_idmap_lookup(name_labels, &shown.v[i]);
                    if (lbl && lbl->text && lbl->len > 0 && lbl->len <= 128) {
                        char low[129];
                        lp_id low_id;
                        if (roster_ascii_lower(lbl->text, (size_t)lbl->len, low) &&
                            lp_text_id(lp_pg_text_context(), low, (size_t)lbl->len, &low_id) &&
                            !lp_id_eq(&low_id, &shown.v[i])) {
                            lp_push(&online_names, low_id);
                            lp_push(&online_src, (int)i);
                        }
                    }
                }
                for (int r = 0; r < 3; r++) {
                    const lp_id *qnames = (r == 0) ? shown.v : online_names.v;
                    const int *qmap = (r == 0) ? NULL : online_src.v;
                    int qn = (r == 0) ? (int)nshown : (int)online_names.n;
                    PageFideCandCtx pfcc = { qnames, qmap, qn, rels[r], &cand_hits, cand_seen };
                    lp_pg_claims_each_direct(qnames, qn, 64, claim_bits,
                                             NULL, 0, 2, &rels[r], 1, 3, NULL, 0,
                                             page_fide_cand_hit, &pfcc);
                }
                lp_vec_free(&online_names);
                lp_vec_free(&online_src);
                if (lp_idmap_count(cand_seen) > 0) {
                    lp_idmap *valid_fn = lp_idmap_sized(sizeof(lp_id));
                    VerifyFnodeCtx vfc = { rc.fide, valid_fn };
                    lp_pg_lookup_paths(lp_idmap_keys(cand_seen), lp_idmap_count(cand_seen), false, verify_fnode_visit, &vfc);

                    if (lp_idmap_count(valid_fn) > 0) {
                        lp_idmap *digit_req = lp_idmap_new();
                        for (size_t i = 0; i < lp_idmap_count(valid_fn); i++)
                            lp_idmap_put(digit_req, (const lp_id *)lp_idmap_at(valid_fn, i), NULL);
                        lp_idmap *digit_lbls = lp_idmap_sized(sizeof(PgLabelEntry));
                        lp_pg_realize_text_map(lp_idmap_keys(digit_req), lp_idmap_count(digit_req), 32, work_ctx, digit_lbls);
                        lp_idmap_free(digit_req);

                        uint8_t *state = (uint8_t *)palloc0(nshown);
                        for (size_t i = 0; i < cand_hits.n; i++) {
                            int s = cand_hits.v[i].src;
                            if (state[s] == 2) continue;
                            const lp_id *did = (const lp_id *)lp_idmap_lookup(valid_fn, &cand_hits.v[i].fnode);
                            if (!did) continue;
                            const PgLabelEntry *dl = (const PgLabelEntry *)lp_idmap_lookup(digit_lbls, did);
                            unsigned num = 0;
                            if (dl && dl->text && roster_parse_uint(dl->text, dl->len, &num) && num > 0) {
                                if (state[s] == 0) {
                                    state[s] = 1;
                                    page_fide[s].has_fide = 1;
                                    page_fide[s].fnode = cand_hits.v[i].fnode;
                                    int cp_len = dl->len < 31 ? dl->len : 31;
                                    memcpy(page_fide[s].digits, dl->text, (size_t)cp_len);
                                    page_fide[s].digits[cp_len] = '\0';
                                } else if (!lp_id_eq(&page_fide[s].fnode, &cand_hits.v[i].fnode)) {
                                    state[s] = 2;
                                    page_fide[s].has_fide = 0;
                                    page_fide[s].digits[0] = '\0';
                                }
                            }
                        }
                        lp_idmap_free(digit_lbls);

                        lp_vec(lp_id) u_fnodes = { 0 };
                        lp_idmap *u_map = lp_idmap_sized(sizeof(int));
                        for (size_t i = 0; i < nshown; i++) {
                            if (!page_fide[i].has_fide) continue;
                            bool fr = false;
                            size_t at = lp_idmap_put(u_map, &page_fide[i].fnode, &fr);
                            if (fr) {
                                *(int *)lp_idmap_at(u_map, at) = (int)u_fnodes.n;
                                lp_push(&u_fnodes, page_fide[i].fnode);
                            }
                        }
                        if (u_fnodes.n > 0) {
                            BestTitleEntry *best = (BestTitleEntry *)palloc0(sizeof(BestTitleEntry) * u_fnodes.n);
                            PageTitleCtx ptc = { &rc, u_fnodes.v, (int)u_fnodes.n, best };
                            lp_pg_claims_each_direct(u_fnodes.v, (int)u_fnodes.n, 64, claim_bits,
                                                     NULL, 0, 1, NULL, 0, 2, NULL, 0,
                                                     page_title_hit, &ptc);
                            for (size_t i = 0; i < nshown; i++) {
                                if (!page_fide[i].has_fide) continue;
                                const int *ui = (const int *)lp_idmap_lookup(u_map, &page_fide[i].fnode);
                                if (ui && best[*ui].has)
                                    page_fide[i].title = ROSTER_FIDE_TITLES[best[*ui].rank];
                            }
                        }
                        lp_idmap_free(u_map);
                        lp_vec_free(&u_fnodes);
                    }
                    lp_idmap_free(valid_fn);
                }
                lp_idmap_free(cand_seen);
                lp_vec_free(&cand_hits);
            }

            StringInfoData out;
            initStringInfo(&out);
            appendStringInfoString(&out, "{\"search\":");
            roster_json_cstr(&out, search, search_len);
            appendStringInfo(&out, ",\"offset\":%d,\"total\":%zu,\"players\":[", off, roster.n);
            for (size_t i = 0; i < nshown; i++) {
                const RosterPlayer *pe = &roster.v[from + i];
                const PageFideLink *fl = &page_fide[i];
                const PgLabelEntry *nl = (const PgLabelEntry *)lp_idmap_lookup(name_labels, &pe->name);
                appendStringInfo(&out, "%s{\"name\":", i > 0 ? "," : "");
                if (nl && nl->text) roster_json_cstr(&out, nl->text, nl->len);
                else roster_json_cstr(&out, "", 0);
                appendStringInfo(&out, ",\"games\":" INT64_FORMAT ",\"games_complete\":%s,\"fide_id\":",
                                 pe->games, pe->capped ? "false" : "true");
                if (fl->has_fide && fl->digits[0]) roster_json_cstr(&out, fl->digits, (int)strlen(fl->digits));
                else appendStringInfoString(&out, "null");
                appendStringInfoString(&out, ",\"title\":");
                if (fl->has_fide && fl->title) roster_json_cstr(&out, fl->title, (int)strlen(fl->title));
                else appendStringInfoString(&out, "null");
                appendStringInfoChar(&out, '}');
            }
            appendStringInfoString(&out, "]}");

            MemoryContextSwitchTo(caller_ctx);
            result_text = cstring_to_text_with_len(out.data, out.len);
        }
    }
    PG_FINALLY();
    {
        MemoryContextSwitchTo(old_ctx);
        lp_idmap_free(by_name);
        lp_vec_free(&roster);
        MemoryContextDelete(work_ctx);
        if (search_len > 0) pfree(search);
    }
    PG_END_TRY();

    PG_RETURN_TEXT_P(result_text);
}

/* ---------------------------------------------------------------- laplace_chess_continuations
 * Unbiased game-altitude [P0..Pn] GIN trajectory continuation standings for legal moves
 * P_parent -> P_child[i] (tier 5..6, LP_KIND_CLAIM, GIN posting order — zero rating DESC bias). */

typedef struct {
    lp_id game_id;
    int child_idx;
} ChessContSample;

typedef struct {
    lp_id parent;
    lp_id child;
    int child_idx;
    int32 cap;
    int32 collected;
    AttrNumber a_id, a_path, a_tier, a_mask;
    lp_mask claim_bits;
    ChessContSample *samples;
    size_t nsamples, cap_samples;
} ChessContScanCtx;

static bool chess_cont_gin_visit(TupleTableSlot *slot, void *ctx)
{
    ChessContScanCtx *c = (ChessContScanCtx *)ctx;
    if (c->collected >= c->cap) return false;

    bool missing = true;
    Datum dm = slot_getattr(slot, c->a_mask, &missing);
    if (missing || (lp_pg_phys_mask_w0(dm) & c->claim_bits) != c->claim_bits) return true;

    Datum dt = slot_getattr(slot, c->a_tier, &missing);
    if (missing) return true;
    int16 tier = DatumGetInt16(dt);
    if (tier < 5 || tier > 6) return true;

    Datum dp = slot_getattr(slot, c->a_path, &missing);
    if (missing) return true;
    bytea *det = (bytea *)PG_DETOAST_DATUM(dp);
    Geo g = geo_of(PointerGetDatum(det));
    bool adjacent = false;
    if (g.p.n >= 2) {
        lp_id prev = lp_path_id(g.p, 0);
        if (lp_path_run(g.p, 0) > 1 && lp_id_eq(&prev, &c->parent) && lp_id_eq(&prev, &c->child)) {
            adjacent = true;
        } else {
            for (size_t k = 1; k < g.p.n; k++) {
                lp_id cur = lp_path_id(g.p, k);
                if (lp_id_eq(&prev, &c->parent) && lp_id_eq(&cur, &c->child)) {
                    adjacent = true;
                    break;
                }
                if (lp_path_run(g.p, k) > 1 && lp_id_eq(&cur, &c->parent) && lp_id_eq(&cur, &c->child)) {
                    adjacent = true;
                    break;
                }
                prev = cur;
            }
        }
    }
    if ((Pointer)det != DatumGetPointer(dp)) pfree(det);
    if (!adjacent) return true;

    Datum di = slot_getattr(slot, c->a_id, &missing);
    if (missing) return true;
    if (c->nsamples == c->cap_samples) {
        c->cap_samples = c->cap_samples ? c->cap_samples * 2 : 256;
        c->samples = (ChessContSample *)repalloc(c->samples, c->cap_samples * sizeof(ChessContSample));
    }
    ChessContSample *s = &c->samples[c->nsamples++];
    memcpy(s->game_id.b, DatumGetPointer(di), sizeof(lp_id));
    s->child_idx = c->child_idx;
    c->collected++;
    return c->collected < c->cap;
}

typedef struct {
    int64 games;
    double weighted_rating;
    double weighted_dev;
    double weight_sum;
} ChessContAcc;

PG_FUNCTION_INFO_V1(laplace_chess_continuations);
Datum laplace_chess_continuations(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_chess_continuations", &td);

    if (PG_ARGISNULL(0) || PG_ARGISNULL(1))
        PG_RETURN_NULL();

    bytea *pb = PG_GETARG_BYTEA_PP(0);
    if (VARSIZE_ANY_EXHDR(pb) != sizeof(lp_id))
        ereport(ERROR, (errcode(ERRCODE_INVALID_BINARY_REPRESENTATION),
                        errmsg("laplace_chess_continuations: parent_pos must be 16 bytes")));
    lp_id parent;
    memcpy(parent.b, VARDATA_ANY(pb), sizeof(lp_id));

    ArrayType *ca = PG_GETARG_ARRAYTYPE_P(1);
    if (ARR_NDIM(ca) > 1)
        ereport(ERROR, (errcode(ERRCODE_ARRAY_SUBSCRIPT_ERROR),
                        errmsg("laplace_chess_continuations: child_positions must be 1-D bytea[]")));
    Datum *elems = NULL; bool *nulls = NULL; int n = 0;
    deconstruct_array(ca, BYTEAOID, -1, false, TYPALIGN_INT, &elems, &nulls, &n);
    if (n <= 0) {
        if (elems) pfree(elems);
        if (nulls) pfree(nulls);
        PG_RETURN_NULL();
    }

    int32 cap = (PG_NARGS() > 2 && !PG_ARGISNULL(2)) ? PG_GETARG_INT32(2) : 64;
    if (cap < 1)
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_chess_continuations: cap must be >= 1")));
    if (cap > 512) cap = 512;

    lp_id *children = (lp_id *)palloc(sizeof(lp_id) * (Size)n);
    for (int i = 0; i < n; i++) {
        if (nulls[i]) {
            pfree(children); pfree(elems); pfree(nulls);
            ereport(ERROR, (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
                            errmsg("laplace_chess_continuations: child_positions cannot contain NULL")));
        }
        bytea *cb = DatumGetByteaPP(elems[i]);
        if (VARSIZE_ANY_EXHDR(cb) != sizeof(lp_id)) {
            pfree(children); pfree(elems); pfree(nulls);
            ereport(ERROR, (errcode(ERRCODE_INVALID_BINARY_REPRESENTATION),
                            errmsg("laplace_chess_continuations: child position must be 16 bytes")));
        }
        memcpy(children[i].b, VARDATA_ANY(cb), sizeof(lp_id));
    }
    pfree(elems);
    pfree(nulls);

    const char *cols[4] = { "entity", "path", "tier", "mask" };
    const char *id_col = NULL;
    Relation phys = lp_pg_read_parent(lp_pg_relation("physicality"), &id_col, cols, 4);
    ChessContScanCtx sctx;
    memset(&sctx, 0, sizeof sctx);
    sctx.parent = parent;
    sctx.cap = cap;
    sctx.a_id = get_attnum(RelationGetRelid(phys), "entity");
    sctx.a_path = get_attnum(RelationGetRelid(phys), "path");
    sctx.a_tier = get_attnum(RelationGetRelid(phys), "tier");
    sctx.a_mask = get_attnum(RelationGetRelid(phys), "mask");
    sctx.claim_bits = UINT64_C(1) << LP_KIND_CLAIM;
    sctx.cap_samples = (size_t)n * 32u;
    if (sctx.cap_samples < 256u) sctx.cap_samples = 256u;
    sctx.samples = (ChessContSample *)palloc(sctx.cap_samples * sizeof(ChessContSample));

    lp_idmap *req_map = lp_idmap_sized(sizeof(uint64));
    bool fresh = false;
    *(uint64 *)lp_idmap_at(req_map, lp_idmap_put(req_map, &parent, &fresh)) = 0;

    PG_TRY(); {
        for (int i = 0; i < n; i++) {
            lp_idmap *want_map = lp_idmap_sized(sizeof(uint64));
            *(uint64 *)lp_idmap_at(want_map, lp_idmap_put(want_map, &children[i], &fresh)) = 0;
            sctx.child = children[i];
            sctx.child_idx = i;
            sctx.collected = 0;
            lp_pg_gin_scan_container_rows(phys, id_col, want_map, LP_PG_GIN_EXACT_OVERLAPS,
                                          req_map, false, 0, NULL, sctx.claim_bits, false,
                                          0, 4, 6, chess_cont_gin_visit, &sctx);
            lp_idmap_free(want_map);
        }
    } PG_FINALLY(); {
        lp_idmap_free(req_map);
        table_close(phys, AccessShareLock);
    } PG_END_TRY();

    ChessContAcc *acc = (ChessContAcc *)palloc0(sizeof(ChessContAcc) * (Size)n);
    if (sctx.nsamples > 0) {
        lp_idmap *uniq = lp_idmap_new();
        for (size_t k = 0; k < sctx.nsamples; k++) lp_idmap_put(uniq, &sctx.samples[k].game_id, NULL);
        size_t nu = lp_idmap_count(uniq);
        lp_idmap *standings = lp_idmap_sized(sizeof(PgStandingEntry));
        if (nu > 0) lp_pg_lookup_standings(lp_idmap_keys(uniq), nu, standings);
        lp_idmap_free(uniq);

        for (size_t k = 0; k < sctx.nsamples; k++) {
            const PgStandingEntry *st = (const PgStandingEntry *)lp_idmap_lookup(standings, &sctx.samples[k].game_id);
            if (!st || !st->present || st->matches <= 0) continue;
            int idx = sctx.samples[k].child_idx;
            double w = (double)st->matches;
            acc[idx].games += st->matches;
            acc[idx].weighted_rating += st->rating * w;
            acc[idx].weighted_dev += st->deviation * w;
            acc[idx].weight_sum += w;
        }
        lp_idmap_free(standings);
    }

    for (int i = 0; i < n; i++) {
        if (acc[i].games <= 0 || acc[i].weight_sum <= 0.0) continue;
        double rating = acc[i].weighted_rating / acc[i].weight_sum;
        double dev = acc[i].weighted_dev / acc[i].weight_sum;
        lp_rating gr = { rating, dev, 0.06 };
        double conf = lp_confidence(&gr, 2.0);
        bytea *cid = bytes_datum(children[i].b, sizeof(lp_id));
        Datum v[6] = {
            Int32GetDatum(i + 1),
            PointerGetDatum(cid),
            Int64GetDatum(acc[i].games),
            Float8GetDatum(rating),
            Float8GetDatum(dev),
            Float8GetDatum(conf)
        };
        bool nl[6] = { false, false, false, false, false, false };
        set_put(fcinfo, ts, td, v, nl);
        pfree(cid);
    }

    pfree(acc);
    pfree(sctx.samples);
    pfree(children);
    PG_RETURN_NULL();
}
