/* Shared DSM LRU cache for laplace_chess_player career projections.
 * Keyed on exact MVCC substrate generation + database + role + physicality OID +
 * canonical BLAKE3 digest of (sorted unique name_ids, optional fide_node).
 * Each cached career stores pre-aggregated summaries, sorted rivals/elos/aliases,
 * and sorted game records so paging (offset/limit) and player-audit reads avoid
 * repeating the 4-wave GIN walk. Display labels are always realized live for
 * the caller's snapshot at emit time. */
#include "chess_read_internal.h"
#include "access/gin.h"
#include "access/parallel.h"
#include "access/xact.h"
#include "miscadmin.h"
#include "storage/dsm.h"
#include "storage/dsm_registry.h"
#include "storage/lwlock.h"
#include "utils/snapmgr.h"

#define PLAYER_CACHE_SLOTS 32

typedef struct {
    PlayerCacheKey key;
    dsm_handle handle;
    Size bytes;
    uint64 lru;
} PlayerCacheSlot;

typedef struct {
    LWLock guard;
    int tranche;
    uint64 tick;
    int n;
    Size bytes;
    PlayerCacheSlot slots[PLAYER_CACHE_SLOTS];
} PlayerCacheDirectory;

static void player_cache_dir_init(void *ptr)
{
    PlayerCacheDirectory *dir = (PlayerCacheDirectory *)ptr;
    memset(dir, 0, sizeof(*dir));
    dir->tranche = LWLockNewTrancheId();
    LWLockInitialize(&dir->guard, dir->tranche);
}

static PlayerCacheDirectory *player_cache_dir(void)
{
    static PlayerCacheDirectory *dir;
    if (!dir) {
        bool found;
        dir = (PlayerCacheDirectory *)GetNamedDSMSegment(
            "laplace.chess.player.v1", sizeof(PlayerCacheDirectory),
            player_cache_dir_init, &found);
        LWLockRegisterTranche(dir->tranche, "Laplace chess player");
    }
    return dir;
}

static bool player_cache_can_share(void)
{
    Snapshot snap = GetActiveSnapshot();
    return snap && snap->snapshot_type == SNAPSHOT_MVCC &&
           !snap->takenDuringRecovery && !IsParallelWorker() &&
           !TransactionIdIsValid(GetTopTransactionIdIfAny()) &&
           !GinFuzzySearchLimit;
}

static int cmp_lp_id_asc(const void *a, const void *b)
{
    return lp_id_cmp((const lp_id *)a, (const lp_id *)b);
}

static bool player_cache_same_key(const PlayerCacheKey *a, const PlayerCacheKey *b)
{
    return lp_id_eq(&a->generation, &b->generation) &&
           lp_id_eq(&a->query_hash, &b->query_hash) &&
           a->database == b->database &&
           a->role == b->role &&
           a->paths == b->paths;
}

bool chess_player_cache_key(const lp_id *unique_names, size_t n_names,
                            bool has_fide, const lp_id *fide_node,
                            PlayerCacheKey *out)
{
    memset(out, 0, sizeof(*out));
    if (!player_cache_can_share()) return false;
    if (!lp_pg_read_generation_id(&out->generation)) return false;

    size_t hdr = 2 * sizeof(uint32_t);
    size_t n_ids = n_names + (has_fide ? 1 : 0);
    size_t total = hdr + n_ids * sizeof(lp_id);
    uint8 *buf = (uint8 *)palloc(total);
    uint32_t meta[2] = { (uint32_t)n_names, has_fide ? 1u : 0u };
    memcpy(buf, meta, hdr);
    if (n_names > 0) {
        lp_id *sorted = (lp_id *)(buf + hdr);
        memcpy(sorted, unique_names, n_names * sizeof(lp_id));
        if (n_names > 1)
            lp_sort(sorted, n_names, sizeof(lp_id), cmp_lp_id_asc);
    }
    if (has_fide)
        memcpy(buf + hdr + n_names * sizeof(lp_id), fide_node, sizeof(lp_id));

    bool ok = lp_blake3_128(buf, total, &out->query_hash);
    pfree(buf);
    if (!ok) return false;

    out->database = MyDatabaseId;
    out->role = GetUserId();
    out->paths = lp_pg_relation("physicality");
    return true;
}

dsm_segment *chess_player_cache_attach(const PlayerCacheKey *key,
                                       const PlayerCacheBlob **blob_out)
{
    *blob_out = NULL;
    PlayerCacheDirectory *dir = player_cache_dir();
    dsm_segment *seg = NULL;

    LWLockAcquire(&dir->guard, LW_EXCLUSIVE);
    for (int i = dir->n - 1; i >= 0; i--) {
        if (!player_cache_same_key(key, &dir->slots[i].key)) continue;
        dir->slots[i].lru = ++dir->tick;
        if (dir->slots[i].handle)
            seg = dsm_attach(dir->slots[i].handle);
        break;
    }
    LWLockRelease(&dir->guard);

    if (!seg) return NULL;
    *blob_out = (const PlayerCacheBlob *)dsm_segment_address(seg);
    elog(DEBUG1, "Laplace chess player cache: reused %zu games across sessions",
         (*blob_out)->n_games);
    return seg;
}

void chess_player_cache_publish(const PlayerCacheKey *key,
                                const ChessRecord *overall,
                                const ChessRecord by_side[2],
                                const ChessElo *elos, size_t n_elos,
                                const ChessRival *rivals, size_t n_rivals,
                                const ChessAliasCount *aliases, size_t n_aliases,
                                const CachedChessGame *games, size_t n_games,
                                const char *dates, size_t dates_bytes)
{
    if (!player_cache_can_share()) return;
    lp_id cur_gen;
    if (!lp_pg_read_generation_id(&cur_gen) || !lp_id_eq(&cur_gen, &key->generation))
        return;

    Size off_elos    = sizeof(PlayerCacheBlob);
    Size sz_elos     = mul_size(n_elos, sizeof(ChessElo));
    Size off_rivals  = add_size(off_elos, sz_elos);
    Size sz_rivals   = mul_size(n_rivals, sizeof(ChessRival));
    Size off_aliases = add_size(off_rivals, sz_rivals);
    Size sz_aliases  = mul_size(n_aliases, sizeof(ChessAliasCount));
    Size off_games   = add_size(off_aliases, sz_aliases);
    Size sz_games    = mul_size(n_games, sizeof(CachedChessGame));
    Size off_dates   = add_size(off_games, sz_games);
    Size total       = add_size(off_dates, dates_bytes);

    Size budget = (Size)work_mem * 1024;
    if (total > budget) {
        elog(DEBUG1, "Laplace chess player cache: skip publish (%zu bytes > work_mem %zu)",
             (size_t)total, (size_t)budget);
        return;
    }

    dsm_segment *seg = dsm_create(total, DSM_CREATE_NULL_IF_MAXSEGMENTS);
    if (!seg) return;

    char *dst = (char *)dsm_segment_address(seg);
    PlayerCacheBlob *hdr = (PlayerCacheBlob *)dst;
    hdr->overall = *overall;
    hdr->by_side[0] = by_side[0];
    hdr->by_side[1] = by_side[1];
    hdr->n_elos = n_elos;
    hdr->n_rivals = n_rivals;
    hdr->n_aliases = n_aliases;
    hdr->n_games = n_games;
    hdr->dates_bytes = dates_bytes;

    if (sz_elos)    memcpy(dst + off_elos, elos, sz_elos);
    if (sz_rivals)  memcpy(dst + off_rivals, rivals, sz_rivals);
    if (sz_aliases) memcpy(dst + off_aliases, aliases, sz_aliases);
    if (sz_games)   memcpy(dst + off_games, games, sz_games);
    if (dates_bytes) memcpy(dst + off_dates, dates, dates_bytes);

    dsm_handle next = dsm_segment_handle(seg);
    dsm_pin_segment(seg);
    dsm_detach(seg);

    dsm_handle retired[PLAYER_CACHE_SLOTS + 1];
    int nretired = 0;

    PlayerCacheDirectory *dir = player_cache_dir();
    Size spare = budget - Min(total, budget);

    LWLockAcquire(&dir->guard, LW_EXCLUSIVE);
    /* If another backend already published the exact same key, discard ours. */
    for (int i = 0; i < dir->n; i++) {
        if (player_cache_same_key(key, &dir->slots[i].key)) {
            dir->slots[i].lru = ++dir->tick;
            LWLockRelease(&dir->guard);
            dsm_unpin_segment(next);
            return;
        }
    }

    /* Evict stale-generation entries first, then LRU entries, until within slot & memory budget. */
    while (dir->n >= PLAYER_CACHE_SLOTS || dir->bytes > spare) {
        int victim = -1;
        for (int i = 0; i < dir->n; i++) {
            bool is_stale = !lp_id_eq(&dir->slots[i].key.generation, &key->generation);
            if (victim < 0) {
                victim = i;
            } else {
                bool v_stale = !lp_id_eq(&dir->slots[victim].key.generation, &key->generation);
                if (is_stale && !v_stale) victim = i;
                else if (is_stale == v_stale && dir->slots[i].lru < dir->slots[victim].lru) victim = i;
            }
        }
        if (victim < 0) break;
        if (dir->slots[victim].handle)
            retired[nretired++] = dir->slots[victim].handle;
        dir->bytes -= dir->slots[victim].bytes;
        dir->n--;
        if (victim < dir->n)
            memmove(&dir->slots[victim], &dir->slots[victim + 1],
                    (size_t)(dir->n - victim) * sizeof(PlayerCacheSlot));
    }

    dir->slots[dir->n++] = (PlayerCacheSlot){
        .key = *key,
        .handle = next,
        .bytes = total,
        .lru = ++dir->tick
    };
    dir->bytes += total;
    LWLockRelease(&dir->guard);

    for (int i = 0; i < nretired; i++)
        dsm_unpin_segment(retired[i]);
}
