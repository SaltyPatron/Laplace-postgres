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
void roster_match_keys(Oid function, const RosterConsts *rc, const lp_id *sids,
                       int nsids, const lp_id *fnode, lp_idmap *by_name,
                       RosterPlayerVec *roster, const char *search, int search_len,
                       MemoryContext work_ctx);
bool roster_unfiltered(Oid function, const RosterConsts *rc, lp_idmap *by_name, RosterPlayerVec *roster);
size_t roster_size(bool cached, const RosterPlayerVec *roster);
const RosterPlayer *roster_at(bool cached, const RosterPlayerVec *roster, size_t index);
typedef struct {
    lp_id signature;
    size_t count;
    Oid database, role, function, paths, testimony;
} RosterKey;
static inline bool roster_same_scope(const RosterKey *a, const RosterKey *b)
{
    return a->database==b->database && a->role==b->role &&
           a->paths==b->paths && a->testimony==b->testimony;
}
static inline bool roster_same_key(const RosterKey *a, const RosterKey *b)
{
    return a->count==b->count && roster_same_scope(a,b) && lp_id_eq(&a->signature,&b->signature);
}
typedef struct { lp_id id; bool supplies_games; } RosterRoot;
bool roster_can_share(void);
bool roster_peek(const RosterKey *key, RosterPlayerVec *players, lp_idmap *roots, const RosterConsts *rc);
bool roster_acquire(const RosterKey *key, RosterPlayerVec *players, lp_idmap *roots, const RosterConsts *rc);
void roster_publish(const RosterKey *key, const RosterPlayerVec *players, lp_idmap *roots);
typedef struct {
    lp_id generation, query_hash;
    Oid database, role, function, paths, testimony;
} RosterSearchKey;
bool roster_search_key(Oid function, const lp_id *sids, int nsids, const lp_id *fnode,
                       const char *search, int search_len, RosterSearchKey *out);
bool roster_search_lookup(const RosterSearchKey *key, RosterPlayerVec *roster);
void roster_search_publish(const RosterSearchKey *key, const RosterPlayerVec *roster);
bool roster_labels_lookup(const RosterKey *key, size_t count, MemoryContext dst_ctx,
                          char **labels_out, int *lens_out);
void roster_labels_publish(const RosterKey *key, size_t count,
                           const char *const *labels, const int *lens);
lp_idmap *roster_file_containers(lp_idmap *roots);
bool roster_roots_compatible(const RosterRoot *previous, size_t count, const lp_id *files,
                             size_t nfiles, lp_idmap *roots, const RosterConsts *rc);
bool roster_meta_pair(lp_path path, const RosterConsts *rc, lp_id *pair);
size_t roster_game_metas(lp_path path, lp_id *metas);
bool roster_wrapper(lp_path path);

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
    int16 max_tier;
} SuperstringCollect;

typedef struct {
    const lp_id *base_vals;
    int n_base;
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
    uint8_t has_fide;
    lp_id fnode;
    char digits[32];
    const char *title;
    lp_id digits_id, title_id;
} PageFideLink;
void roster_page_links(const RosterConsts *rc, const lp_id *shown, size_t nshown,
                       lp_idmap *name_labels, MemoryContext work_ctx, PageFideLink *page_fide);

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

void roster_played_pairs(const RosterConsts *rc, lp_idmap *witnesses, lp_idmap *pair_counts,
                         const lp_idmap *names);
void pair_to_seat_visit(const lp_id *id, Datum path, Datum mask, void *ctx);
void seat_decode_visit(const lp_id *id, Datum path, Datum mask, void *ctx);
void superstring_holder_hit(const PgHolderHit *hit, void *ctx);
void fide_reverse_hit(const PgClaimHit *hit, void *ctx);
void verify_fnode_visit(const lp_id *id, Datum path, Datum mask, void *ctx);
void fnode_expand_hit(const PgClaimHit *hit, void *ctx);
void page_fide_cand_hit(const PgClaimHit *hit, void *ctx);
void page_title_hit(const PgClaimHit *hit, void *ctx);
void unfiltered_fide_hit(const PgClaimHit *hit, void *ctx);
#endif
