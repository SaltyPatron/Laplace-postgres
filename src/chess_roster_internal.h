#ifndef LAPLACE_CHESS_ROSTER_INTERNAL_H
#define LAPLACE_CHESS_ROSTER_INTERNAL_H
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

static inline void roster_consts_init(RosterConsts *rc)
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

static inline size_t roster_expand_small(lp_path p, lp_id *ids, uint32 *saids, size_t cap)
{
    size_t n = lp_path_expand_saids(p, ids, saids, cap);
    return n > cap ? cap + 1 : n;
}

static inline bool roster_parse_uint(const char *s, int len, unsigned *out)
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

static inline bool roster_ascii_lower(const char *s, size_t len, char *out)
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

static inline bool roster_ascii_title(const char *s, size_t len, char *out)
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

static inline bool roster_ascii_upper(const char *s, size_t len, char *out)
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

static inline void roster_json_cstr(StringInfo out, const char *s, int len)
{
    lp_pg_append_json_escaped(out, s, len);
}

typedef struct {
    lp_id name;
    int64 games;
    uint8_t capped;
    uint8_t has_fide;
} RosterPlayer;

static inline int cmp_roster_player(const void *a, const void *b)
{
    const RosterPlayer *x = (const RosterPlayer *)a, *y = (const RosterPlayer *)b;
    if (x->games != y->games) return x->games > y->games ? -1 : 1;
    return memcmp(x->name.b, y->name.b, sizeof(lp_id));
}


typedef lp_vec(lp_id) RosterIdVec;

typedef lp_vec(int) RosterIntVec;

typedef lp_vec(RosterPlayer) RosterPlayerVec;

typedef struct { RosterIdVec ids; } RosterIds;

typedef struct {
    lp_id *v;
    uint32 *said;
    int n;
} RosterSmallPath;

typedef struct {
    lp_idmap *map;
    MemoryContext ctx;
} RosterPathCollect;

typedef struct {
    int depth;
    lp_idmap *seen;
    RosterIdVec *next;
    RosterIdVec *held_recs;
} WalkContainerCtx;

typedef struct {
    lp_idmap *rec_once;
    RosterIdVec *direct_games;
    RosterIdVec *wrapped_games;
} UnwrapRecCtx;

typedef struct {
    lp_idmap *meta_counts; /* meta_cand_id -> int64 count */
} GameToMetaCtx;

typedef struct {
    const RosterConsts *rc;
    lp_idmap *meta_counts;
    lp_idmap *pair_counts; /* pair_id -> int64 count */
} MetaToPairCtx;

typedef struct { lp_id s0, s1; int64 count; } RosterPairEntry;

typedef lp_vec(RosterPairEntry) RosterPairEntryVec;

typedef struct {
    lp_idmap *pair_counts;
    RosterPairEntryVec *pairs;
    lp_idmap *seat_set;
} PairToSeatCtx;

typedef struct { lp_id name; uint8_t has_name, has_fide; } RosterSeatName;

typedef struct {
    const RosterConsts *rc;
    lp_idmap *seat_names;
} SeatDecodeCtx;

typedef struct {
    lp_idmap *val_once;
    RosterIdVec *values;
} SuperstringCollect;

typedef struct {
    const lp_id *base_vals;
    int n_base;
    lp_id rel;
    lp_idmap *cand_seen;
    RosterIdVec *cand_fnodes;
} FideReverseCollect;

typedef struct {
    lp_id fide_tag;
    lp_idmap *valid_fn; /* fnode -> digits_id */
} VerifyFnodeCtx;

typedef struct {
    const RosterConsts *rc;
    const lp_id *fnodes;
    int n_fnodes;
    lp_idmap *val_once;
    RosterIdVec *values;
    lp_idmap *by_name;
    RosterPlayerVec *roster;
} FnodeExpandCtx;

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

typedef struct { lp_id pair; int owner; } PairOwner;

typedef lp_vec(PairOwner) PairOwnerVec;

typedef struct {
    lp_idmap *seat_owners;
    PairOwnerVec *pairs;
} SearchPairCtx;

typedef struct { lp_id meta; int u_pair; } MetaUPair;

typedef lp_vec(MetaUPair) MetaUPairVec;

typedef struct {
    const RosterConsts *rc;
    lp_idmap *pair_idx;
    MetaUPairVec *metas;
} SearchMetaCtx;

typedef struct { lp_id rec; int u_meta; } GameUMeta;

typedef lp_vec(GameUMeta) GameUMetaVec;

typedef struct {
    lp_idmap *meta_idx;
    GameUMetaVec *games;
} SearchGameCtx;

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

typedef struct {
    const RosterConsts *rc;
    lp_idmap *by_name;
    RosterPlayerVec *roster;
} UnfilteredFideCtx;

void discover_chess_trunks_direct(const RosterConsts *rc, MemoryContext work_ctx, RosterIdVec *out_trunks);
void walk_container_visit(const lp_id *id, Datum path, Datum mask, void *ctx);
void unwrap_rec_visit(const lp_id *id, Datum path, Datum mask, void *ctx);
void game_to_meta_visit(const lp_id *id, Datum path, Datum mask, void *ctx);
void meta_to_pair_visit(const lp_id *id, Datum path, Datum mask, void *ctx);
void pair_to_seat_visit(const lp_id *id, Datum path, Datum mask, void *ctx);
void seat_decode_visit(const lp_id *id, Datum path, Datum mask, void *ctx);
void superstring_holder_hit(const PgHolderHit *hit, void *ctx);
void fide_reverse_hit(const PgClaimHit *hit, void *ctx);
void verify_fnode_visit(const lp_id *id, Datum path, Datum mask, void *ctx);
void fnode_expand_hit(const PgClaimHit *hit, void *ctx);
void search_seat_hit(const PgHolderHit *hit, void *ctx);
void search_pair_hit(const PgHolderHit *hit, void *ctx);
void search_meta_hit(const PgHolderHit *hit, void *ctx);
void search_game_hit(const PgHolderHit *hit, void *ctx);
void page_fide_cand_hit(const PgClaimHit *hit, void *ctx);
void page_title_hit(const PgClaimHit *hit, void *ctx);
void unfiltered_fide_hit(const PgClaimHit *hit, void *ctx);
#endif
