#ifndef LAPLACE_CHESS_READ_INTERNAL_H
#define LAPLACE_CHESS_READ_INTERNAL_H
/* Zero-SPI Native C chess player aggregation & game page operator:
 *   - laplace_chess_player: 4-wave in-process buffer-pool GIN walk
 *     (name/fide -> seat -> seat_pair -> meta -> game_rec) with zero downward
 *     re-walk, exact date/elo/rival/alias aggregation, and bounded label
 *     realization strictly for emitted opponents and page games.
 */
#include "pg_core.h"
#include "geo.h"
#include "catalog/pg_type.h"
#include "lib/stringinfo.h"
#include "storage/dsm.h"
#include "utils/builtins.h"
#include "utils/timestamp.h"
#include <limits.h>
#include <string.h>

/* ---------------------------------------------------------------- shared helpers */

typedef struct {
    lp_id dash;
    lp_id qmark;
    lp_id one;
    lp_id zero;
    lp_id eq;
    lp_id star;
} ChessCodepoints;

static inline void chess_codepoints_init(ChessCodepoints *cp)
{
    lp_id_codepoint('-', &cp->dash);
    lp_id_codepoint('?', &cp->qmark);
    lp_id_codepoint('1', &cp->one);
    lp_id_codepoint('0', &cp->zero);
    lp_id_codepoint('=', &cp->eq);
    lp_id_codepoint('*', &cp->star);
}

static inline uint32_t chess_result_cp(const lp_id *id, const ChessCodepoints *cp)
{
    if (lp_id_eq(id, &cp->one))  return '1';
    if (lp_id_eq(id, &cp->zero)) return '0';
    if (lp_id_eq(id, &cp->eq))   return '=';
    if (lp_id_eq(id, &cp->star)) return '*';
    return 0;
}

static inline const char *chess_result_str(uint32_t res_cp)
{
    if (res_cp == '1') return "1-0";
    if (res_cp == '0') return "0-1";
    if (res_cp == '=') return "1/2-1/2";
    return "*";
}

/* Expand RLE-compressed path vertices onto a caller-owned stack buffer.
 * Returns expanded vertex count, or (cap + 1) immediately on overflow. */
static inline size_t expand_small_path(lp_path p, lp_id *ids, uint32 *saids, size_t cap)
{
    size_t n = lp_path_expand_saids(p, ids, saids, cap);
    return n > cap ? cap + 1 : n;
}

static inline bool parse_uint_slice(const char *s, int len, unsigned *out)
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

static inline lp_id *parse_chess_name_ids(ArrayType *arr, int *out_n)
{
    return lp_pg_parse_bytea_ids(arr, out_n, "laplace_chess_player", false, false);
}

static inline void json_append_cstr_len(StringInfo out, const char *s, int len)
{
    lp_pg_append_json_escaped(out, s, len);
}

static inline void json_append_cstr(StringInfo out, const char *s)
{
    if (!s) appendStringInfoString(out, "null");
    else json_append_cstr_len(out, s, (int)strlen(s));
}

static inline void json_append_id_hex(StringInfo out, const lp_id *id)
{
    char hex[33];
    lp_id_hex(id, hex);
    appendStringInfoChar(out, '"');
    appendBinaryStringInfo(out, hex, 32);
    appendStringInfoChar(out, '"');
}

/* ---------------------------------------------------------------- domain structures */

typedef struct {
    lp_id fide_node;
    lp_id name;
    lp_id elo;
    uint8_t has_fide;
    uint8_t has_name;
    uint8_t has_elo;
} ChessSeat;

typedef struct {
    lp_id seat[2];
    int16 tier;
    uint8_t side_mask; /* bit 0 = White is ours, bit 1 = Black is ours */
} ChessPair;

typedef struct {
    int32_t pair_idx;
    uint32_t res_cp;
    lp_id date_id;
    lp_id event_id;
    lp_id eco_id;
    uint32_t date_rank;
    uint32_t date_off;
    const char *date_str;
    int16 tier;
    uint8_t has_date;
    uint8_t has_event;
    uint8_t has_eco;
} ChessMeta;

typedef struct {
    lp_id rec;
    lp_id line;
    int32_t meta_idx;
    uint32_t date_rank;
    uint8_t has_line;
    uint8_t replays;
    uint8_t side; /* 0 = White, 1 = Black, 2 = Both (self-play) */
} ChessGame;

typedef struct {
    int64 games;
    int64 wins;
    int64 draws;
    int64 losses;
    int64 unscored;
} ChessRecord;

typedef struct {
    lp_id name;
    ChessRecord r;
} ChessRival;

typedef struct {
    int rating;
    int64 games;
} ChessElo;

typedef struct {
    lp_id id;
    int64 games;
} ChessAliasCount;

typedef struct {
    lp_id part[3];
    bool has_parts;
    char *str;
    uint32_t rank;
    uint32_t blob_off;
} ChessDateInfo;

static inline bool decode_seat_ids(const lp_id *ids, size_t n, const lp_id *id_dash, ChessSeat *out)
{
    memset(out, 0, sizeof(*out));
    if (n != 2 && n != 3) return false;
    size_t ni = (n == 3) ? 1 : 0;
    size_t ei = (n == 3) ? 2 : 1;
    if (n == 3) {
        out->fide_node = ids[0];
        out->has_fide = 1;
    }
    out->name = ids[ni];
    out->has_name = !lp_id_eq(&ids[ni], id_dash);
    if (!lp_id_eq(&ids[ei], id_dash)) {
        out->elo = ids[ei];
        out->has_elo = 1;
    }
    return true;
}

static inline void record_tally(ChessRecord *r, uint32_t res_cp, uint8_t side)
{
    r->games++;
    if (res_cp == '=') {
        r->draws++;
    } else if (res_cp == '1' || res_cp == '0') {
        if ((res_cp == '1') == (side == 0)) r->wins++;
        else r->losses++;
    } else {
        r->unscored++;
    }
}

static inline void record_tally_both(ChessRecord *r, uint32_t res_cp)
{
    r->games++;
    if (res_cp == '=') r->draws++;
    else r->unscored++;
}

static inline void json_append_record(StringInfo out, const char *key, const ChessRecord *r)
{
    int64 scored = r->wins + r->draws + r->losses;
    appendStringInfo(out, ",\"%s\":{\"games\":" INT64_FORMAT ",\"wins\":" INT64_FORMAT
                          ",\"draws\":" INT64_FORMAT ",\"losses\":" INT64_FORMAT
                          ",\"unscored\":" INT64_FORMAT ",\"score\":",
                     key, r->games, r->wins, r->draws, r->losses, r->unscored);
    if (scored > 0)
        appendStringInfo(out, "%.6g}", ((double)r->wins + (double)r->draws / 2.0) / (double)scored);
    else
        appendStringInfoString(out, "null}");
}


void wave1_seat_hit(const PgHolderHit *hit, void *context);
void wave2_pair_hit(const PgHolderHit *hit, void *context);
void opp_seat_visit(const lp_id *id, Datum path, Datum mask, void *context);
void wave3_meta_hit(const PgHolderHit *hit, void *context);
void wave4_game_hit(const PgHolderHit *hit, void *context);
void date_path_visit(const lp_id *id, Datum path, Datum mask, void *context);
int cmp_chess_game(const void *a, const void *b);
int cmp_chess_elo_desc(const void *a, const void *b);
int cmp_chess_rival(const void *a, const void *b);
int cmp_chess_alias(const void *a, const void *b);
int cmp_date_sort_item(const void *a, const void *b);
typedef struct {
    const lp_idmap *name_key_set;
    bool has_fide_node;
    lp_id fide_node;
    const ChessCodepoints *cp;
    lp_idmap *own_seats;  /* seat_id -> uint8_t */
    lp_idmap *all_seats;  /* seat_id -> ChessSeat */
    int16 min_tier;
    int16 max_tier;
} Wave1SeatCtx;

typedef struct {
    const lp_idmap *own_seats;
    lp_idmap *all_seats;
    lp_idmap *missing_seats;
    lp_idmap *pair_map; /* pair_id -> ChessPair */
    int16 min_tier;
    int16 max_tier;
} Wave2PairCtx;

typedef struct {
    const ChessCodepoints *cp;
    lp_idmap *all_seats;
} OppSeatCtx;

typedef struct {
    const ChessCodepoints *cp;
    const lp_idmap *pair_map;
    lp_idmap *meta_map; /* meta_id -> ChessMeta */
    int16 min_tier;
    int16 max_tier;
} Wave3MetaCtx;

typedef lp_vec(ChessGame) ChessGameVec;

typedef struct {
    lp_idmap *pair_map;
    lp_idmap *meta_map;
    lp_idmap *seen_recs;
    ChessGameVec *games;
} Wave4GameCtx;

typedef struct {
    lp_idmap *date_map;
    lp_idmap *part_req;
} DatePathCtx;

typedef struct {
    size_t idx;
    const char *str;
} DateSortItem;

/* ---------------------------------------------------------------- DSM career cache */

#define CG_FLAG_HAS_LINE  (1u << 0)
#define CG_FLAG_REPLAYS   (1u << 1)
#define CG_FLAG_HAS_WHITE (1u << 2)
#define CG_FLAG_HAS_BLACK (1u << 3)
#define CG_FLAG_HAS_EVENT (1u << 4)
#define CG_FLAG_HAS_ECO   (1u << 5)
#define CG_FLAG_HAS_DATE  (1u << 6)

typedef struct {
    lp_id rec;
    lp_id line;
    lp_id white_name;
    lp_id black_name;
    lp_id event_id;
    lp_id eco_id;
    uint32_t res_cp;
    uint32_t date_off;
    uint8_t flags;
    uint8_t side;
    uint8_t pad[6];
} CachedChessGame;

typedef struct {
    lp_id generation;
    lp_id query_hash;
    Oid database;
    Oid role;
    Oid paths;
} PlayerCacheKey;

typedef struct {
    ChessRecord overall;
    ChessRecord by_side[2];
    size_t n_elos;
    size_t n_rivals;
    size_t n_aliases;
    size_t n_games;
    size_t dates_bytes;
} PlayerCacheBlob;

bool chess_player_cache_key(const lp_id *unique_names, size_t n_names,
                            bool has_fide, const lp_id *fide_node,
                            PlayerCacheKey *out);
dsm_segment *chess_player_cache_attach(const PlayerCacheKey *key,
                                       const PlayerCacheBlob **blob_out);
void chess_player_cache_publish(const PlayerCacheKey *key,
                                const ChessRecord *overall,
                                const ChessRecord by_side[2],
                                const ChessElo *elos, size_t n_elos,
                                const ChessRival *rivals, size_t n_rivals,
                                const ChessAliasCount *aliases, size_t n_aliases,
                                const CachedChessGame *games, size_t n_games,
                                const char *dates, size_t dates_bytes);

#endif
