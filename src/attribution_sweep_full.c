/* Zero-edge-array descending-tier full-database orphan sweep kernel
 * (laplace_sweep_orphans(NULL)).
 *
 * Exploits the Merkle DAG tier invariant (parent.tier > child.tier across
 * physicality_t8plus -> t7 -> ... -> t1) with a compact 16-shard SweepIdSet
 * (~24 B/live ID, freed shard-by-shard during entity_0..f scan) and lock-free
 * multi-threaded pure-C EWKB path decoding / shard hashing. Zero edge arrays,
 * zero full-entity pre-scan into RAM, and direct sequential TID deletes with
 * zero B-tree scans on physicality or entity. */
#include "attribution_internal.h"
#include "pg_threads.h"
#include "miscadmin.h"
#include "utils/guc.h"
#include <stdlib.h>
#include <string.h>

#define SWEEP_SHARDS 16
#define SWEEP_MAX_WORKERS 16
#define SWEEP_PATH_BATCH_ROWS 8192u
#define SWEEP_PATH_BATCH_BYTES (16u * 1024u * 1024u)
#define SWEEP_ENT_BATCH_ROWS 16384u
#define SWEEP_T8_BFS_CAP 524288u

/* ---------------------------------------------------------------- compact 16-shard ID set */
typedef struct {
    lp_id  *keys;
    uint32 *next;
    uint32 *heads;
    uint32  n;
    uint32  cap;
    uint32  nbuckets;
    int     oom;
} SweepShard;

typedef struct {
    SweepShard shard[SWEEP_SHARDS];
} SweepIdSet;

static inline int sweep_shard_of(const lp_id *id)
{
    return (int)(id->b[0] >> 4);
}

static inline uint32 sweep_hash_bucket(const lp_id *id, uint32 mask)
{
    uint64_t h;
    memcpy(&h, id->b + 8, sizeof h);
    return (uint32)(h & (uint64_t)mask);
}

static void sweep_shard_free(SweepShard *sh)
{
    free(sh->keys);
    free(sh->next);
    free(sh->heads);
    memset(sh, 0, sizeof *sh);
}

static void sweep_idset_free(SweepIdSet *set)
{
    for (int s = 0; s < SWEEP_SHARDS; s++) sweep_shard_free(&set->shard[s]);
}

static int sweep_shard_rehash(SweepShard *sh, uint32 new_buckets)
{
    uint32 *nh = (uint32 *)calloc(new_buckets, sizeof(uint32));
    if (!nh) { sh->oom = 1; return 0; }
    uint32 mask = new_buckets - 1;
    for (uint32 i = 0; i < sh->n; i++) {
        uint32 b = sweep_hash_bucket(&sh->keys[i], mask);
        sh->next[i] = nh[b];
        nh[b] = i + 1;
    }
    free(sh->heads);
    sh->heads = nh;
    sh->nbuckets = new_buckets;
    return 1;
}

static int sweep_shard_grow(SweepShard *sh)
{
    uint32 ncap;
    if (sh->cap == 0) ncap = 4096u;
    else if (sh->cap < (1u << 20)) ncap = sh->cap * 2u;
    else ncap = sh->cap + (sh->cap >> 1); /* 1.5x growth above 1M avoids 2x RAM spikes */
    if (ncap <= sh->cap || ncap > UINT32_MAX - 1u) { sh->oom = 1; return 0; }

    lp_id *nk = (lp_id *)realloc(sh->keys, (size_t)ncap * sizeof(lp_id));
    if (!nk) { sh->oom = 1; return 0; }
    sh->keys = nk;

    uint32 *nn = (uint32 *)realloc(sh->next, (size_t)ncap * sizeof(uint32));
    if (!nn) { sh->oom = 1; return 0; }
    sh->next = nn;
    sh->cap = ncap;

    if (sh->nbuckets == 0) {
        if (!sweep_shard_rehash(sh, 8192u)) return 0;
    }
    return 1;
}

static inline int sweep_shard_contains(const SweepShard *sh, const lp_id *id)
{
    if (!sh->n || !sh->heads) return 0;
    uint32 b = sweep_hash_bucket(id, sh->nbuckets - 1);
    for (uint32 at = sh->heads[b]; at; at = sh->next[at - 1]) {
        if (lp_id_eq(&sh->keys[at - 1], id)) return 1;
    }
    return 0;
}

static inline int sweep_idset_contains(const SweepIdSet *set, const lp_id *id)
{
    return sweep_shard_contains(&set->shard[sweep_shard_of(id)], id);
}

static int sweep_shard_put(SweepShard *sh, const lp_id *id)
{
    if (sh->oom) return 0;
    if (sh->nbuckets > 0) {
        uint32 b = sweep_hash_bucket(id, sh->nbuckets - 1);
        for (uint32 at = sh->heads[b]; at; at = sh->next[at - 1]) {
            if (lp_id_eq(&sh->keys[at - 1], id)) return 0;
        }
    }
    if (sh->n == sh->cap) {
        if (!sweep_shard_grow(sh)) return 0;
    }
    if (sh->n >= sh->nbuckets) {
        uint32 nb = sh->nbuckets ? sh->nbuckets * 2u : 8192u;
        if (nb <= sh->nbuckets || !sweep_shard_rehash(sh, nb)) return 0;
    }
    uint32 idx = sh->n++;
    sh->keys[idx] = *id;
    uint32 b = sweep_hash_bucket(id, sh->nbuckets - 1);
    sh->next[idx] = sh->heads[b];
    sh->heads[b] = idx + 1;
    return 1;
}

static int sweep_idset_put(SweepIdSet *set, const lp_id *id)
{
    return sweep_shard_put(&set->shard[sweep_shard_of(id)], id);
}

static int sweep_idset_has_oom(const SweepIdSet *set)
{
    for (int s = 0; s < SWEEP_SHARDS; s++) if (set->shard[s].oom) return 1;
    return 0;
}

/* ---------------------------------------------------------------- pure-C growable vectors */
typedef struct {
    lp_id *v;
    size_t n, cap;
    int    oom;
} RawIdVec;

static void raw_idvec_free(RawIdVec *vec)
{
    free(vec->v);
    memset(vec, 0, sizeof *vec);
}

static void raw_idvec_push(RawIdVec *vec, const lp_id *id)
{
    if (vec->oom) return;
    if (vec->n == vec->cap) {
        size_t nc = vec->cap ? vec->cap * 2u : 1024u;
        lp_id *nv = (lp_id *)realloc(vec->v, nc * sizeof(lp_id));
        if (!nv) { vec->oom = 1; return; }
        vec->v = nv;
        vec->cap = nc;
    }
    vec->v[vec->n++] = *id;
}

typedef struct {
    lp_id           id;
    ItemPointerData tid;
} OrphanRef;

typedef struct {
    OrphanRef *v;
    size_t     n, cap;
    int        oom;
} OrphanVec;

static void orphan_vec_free(OrphanVec *vec)
{
    free(vec->v);
    memset(vec, 0, sizeof *vec);
}

static void orphan_vec_push(OrphanVec *vec, const lp_id *id, ItemPointer tid)
{
    if (vec->oom) return;
    if (vec->n == vec->cap) {
        size_t nc = vec->cap ? (vec->cap < (1u << 20) ? vec->cap * 2u : vec->cap + (vec->cap >> 1)) : 4096u;
        OrphanRef *nv = (OrphanRef *)realloc(vec->v, nc * sizeof(OrphanRef));
        if (!nv) { vec->oom = 1; return; }
        vec->v = nv;
        vec->cap = nc;
    }
    vec->v[vec->n].id = *id;
    vec->v[vec->n].tid = *tid;
    vec->n++;
}

/* ---------------------------------------------------------------- parallel EWKB path batch */
typedef struct {
    uint8_t *verts;
    size_t   vlen, vcap; /* in 32-byte vertices */
    RawIdVec tl[SWEEP_MAX_WORKERS][SWEEP_SHARDS];
    int      oom;
} PathBatch;

static void path_batch_free(PathBatch *b)
{
    free(b->verts);
    for (int w = 0; w < SWEEP_MAX_WORKERS; w++)
        for (int s = 0; s < SWEEP_SHARDS; s++)
            raw_idvec_free(&b->tl[w][s]);
    memset(b, 0, sizeof *b);
}

static void path_batch_push_geo(PathBatch *b, const Geo *g)
{
    if (b->oom || !g || g->p.n == 0) return;
    size_t n = g->p.n;
    if (b->vlen + n > b->vcap) {
        size_t nc = b->vcap ? b->vcap * 2u : (SWEEP_PATH_BATCH_BYTES / 32u);
        while (nc < b->vlen + n) nc *= 2u;
        uint8_t *nv = (uint8_t *)realloc(b->verts, nc * 32u);
        if (!nv) { b->oom = 1; return; }
        b->verts = nv;
        b->vcap = nc;
    }
    memcpy(b->verts + b->vlen * 32u, g->p.v, n * 32u);
    b->vlen += n;
}

typedef struct {
    PathBatch  *batch;
    SweepIdSet *live;
    int         nworkers;
    uint64_t    added[SWEEP_MAX_WORKERS];
} PathFlushCtx;

static void path_decode_worker(int w, void *arg)
{
    PathFlushCtx *ctx = (PathFlushCtx *)arg;
    PathBatch *b = ctx->batch;
    for (int s = 0; s < SWEEP_SHARDS; s++) b->tl[w][s].n = 0;

    size_t n = b->vlen;
    size_t i0 = (n * (size_t)w) / (size_t)ctx->nworkers;
    size_t i1 = (n * (size_t)(w + 1)) / (size_t)ctx->nworkers;
    if (i1 > i0) {
        lp_path p = lp_path_block(b->verts + i0 * 32u, i1 - i0);
        for (size_t k = 0; k < p.n; k++) {
            lp_id child = lp_path_id(p, k);
            int s = sweep_shard_of(&child);
            raw_idvec_push(&b->tl[w][s], &child);
        }
    }
}

static void path_merge_worker(int w, void *arg)
{
    PathFlushCtx *ctx = (PathFlushCtx *)arg;
    PathBatch *b = ctx->batch;
    uint64_t fresh = 0;
    for (int s = w; s < SWEEP_SHARDS; s += ctx->nworkers) {
        SweepShard *sh = &ctx->live->shard[s];
        for (int u = 0; u < ctx->nworkers; u++) {
            const RawIdVec *src = &b->tl[u][s];
            for (size_t i = 0; i < src->n; i++) {
                if (sweep_shard_put(sh, &src->v[i])) fresh++;
            }
        }
    }
    ctx->added[w] = fresh;
}

static uint64_t path_batch_flush(SweepIdSet *live, PathBatch *batch, int nworkers)
{
    if (batch->vlen == 0) return 0;
    int w = nworkers;
    if (batch->vlen < 512u) w = 1;
    if (w > SWEEP_MAX_WORKERS) w = SWEEP_MAX_WORKERS;

    PathFlushCtx ctx;
    ctx.batch = batch;
    ctx.live = live;
    ctx.nworkers = w;
    memset(ctx.added, 0, sizeof ctx.added);

    /* Phase A: parallel vertex -> child ID decode into thread-local 16-shard buffers. */
    lp_pg_parallel_run(w, path_decode_worker, &ctx);
    /* Phase B: lock-free parallel shard merge (each shard owned by s % w). */
    lp_pg_parallel_run(w, path_merge_worker, &ctx);

    for (int u = 0; u < w; u++)
        for (int s = 0; s < SWEEP_SHARDS; s++)
            if (batch->tl[u][s].oom) batch->oom = 1;

    uint64_t total = 0;
    for (int u = 0; u < w; u++) total += ctx.added[u];
    batch->vlen = 0;
    if (batch->oom || sweep_idset_has_oom(live))
        ereport(ERROR, (errcode(ERRCODE_OUT_OF_MEMORY), errmsg("laplace_sweep_orphans: out of memory")));
    return total;
}

/* ---------------------------------------------------------------- parallel entity probe batch */
typedef struct {
    lp_id           id;
    ItemPointerData tid;
    uint8_t         is_orphan;
} EntCheckItem;

typedef struct {
    const SweepIdSet *live;
    EntCheckItem     *items;
    size_t            n;
    int               nworkers;
} EntCheckCtx;

static void ent_check_worker(int w, void *arg)
{
    EntCheckCtx *ctx = (EntCheckCtx *)arg;
    size_t i0 = (ctx->n * (size_t)w) / (size_t)ctx->nworkers;
    size_t i1 = (ctx->n * (size_t)(w + 1)) / (size_t)ctx->nworkers;
    for (size_t i = i0; i < i1; i++) {
        ctx->items[i].is_orphan = sweep_idset_contains(ctx->live, &ctx->items[i].id) ? 0 : 1;
    }
}

/* ---------------------------------------------------------------- GUC helpers */
static int sweep_configured_workers(void)
{
    const char *v = GetConfigOptionByName("laplace.sweep_workers", NULL, true);
    if (v && *v) {
        char *end = NULL;
        long n = strtol(v, &end, 10);
        if (end && *end == '\0' && n >= 1) {
            return n > SWEEP_MAX_WORKERS ? SWEEP_MAX_WORKERS : (int)n;
        }
    }
    return lp_pg_default_workers();
}

static bool sweep_configured_dry(void)
{
    const char *v = GetConfigOptionByName("laplace.sweep_dry", NULL, true);
    if (!v || !*v) return false;
    return strcmp(v, "on") == 0 || strcmp(v, "true") == 0 || strcmp(v, "1") == 0;
}

/* ---------------------------------------------------------------- witness root seeder */
typedef struct {
    SweepIdSet *live;
    RawIdVec   *wave;
} SeedCtx;

static void sweep_seed_witness_cb(const lp_id *id, const lp_id *lineage, double trust, void *arg)
{
    (void)trust;
    SeedCtx *ctx = (SeedCtx *)arg;
    if (sweep_idset_put(ctx->live, id)) raw_idvec_push(ctx->wave, id);
    if (lineage && sweep_idset_put(ctx->live, lineage)) raw_idvec_push(ctx->wave, lineage);
}

/* ---------------------------------------------------------------- direct TID deleter */
static int64 sweep_delete_tids_direct(Oid partOid, const OrphanVec *orphans)
{
    if (!orphans || orphans->n == 0) return 0;
    PgRelWriter w;
    lp_pg_attr_writer_open(&w, partOid, false);
    int64 deleted = 0;
    for (size_t i = 0; i < orphans->n; i++) {
        CHECK_FOR_INTERRUPTS();
        if (lp_pg_attr_writer_delete_tid(&w, (ItemPointer)&orphans->v[i].tid))
            deleted++;
    }
    lp_pg_attr_writer_close(&w);
    return deleted;
}

/* ---------------------------------------------------------------- main full-DB sweep kernel */
int64 lp_pg_attr_sweep_full_descending(Oid native_id)
{
    int nworkers = sweep_configured_workers();
    bool dry = sweep_configured_dry();

    const Oid *path_parts = NULL, *path_pks = NULL;
    const int16 *path_min_t = NULL, *path_max_t = NULL;
    int n_path = lp_pg_canonical_partitions("physicality", &path_parts, &path_pks, NULL, NULL);
    (void)lp_pg_canonical_tier_bounds("physicality", &path_min_t, &path_max_t);

    const Oid *ent_parts = NULL;
    int n_ent = lp_pg_canonical_partitions("entity", &ent_parts, NULL, NULL, NULL);

    SweepIdSet live;
    memset(&live, 0, sizeof live);
    PathBatch batch;
    memset(&batch, 0, sizeof batch);
    RawIdVec wave = {0}, next_wave = {0};
    OrphanVec *orphan_phys = NULL;
    uint8_t *t8_expanded = NULL;
    EntCheckItem *ent_batch = NULL;
    OrphanVec ent_orphans = {0};
    RawIdVec cons_orphans = {0};
    int64 total_deleted = 0;
    volatile bool snap_pushed = false;

    if (n_path > 0) {
        orphan_phys = (OrphanVec *)calloc((size_t)n_path, sizeof(OrphanVec));
        if (!orphan_phys)
            ereport(ERROR, (errcode(ERRCODE_OUT_OF_MEMORY), errmsg("laplace_sweep_orphans: out of memory")));
    }

    PushActiveSnapshot(GetTransactionSnapshot());
    snap_pushed = true;
    MemoryContext old_ctx = CurrentMemoryContext;
    MemoryContext row_ctx = AllocSetContextCreate(old_ctx, "laplace_sweep_full_row", ALLOCSET_DEFAULT_SIZES);

    PG_TRY(); {
        Snapshot snap = GetActiveSnapshot();

        /* 0. Seed live set from all registered witnesses + lineages (~500 IDs). */
        SeedCtx sctx = { .live = &live, .wave = &wave };
        lp_pg_scan_all_witnesses(sweep_seed_witness_cb, &sctx);
        if (wave.oom || sweep_idset_has_oom(&live))
            ereport(ERROR, (errcode(ERRCODE_OUT_OF_MEMORY), errmsg("laplace_sweep_orphans: out of memory")));

        /* Sort physicality partitions strictly descending by min_t (t8plus -> t7 -> ... -> t0). */
        int part_order[64];
        int n_ord = n_path < 64 ? n_path : 64;
        for (int i = 0; i < n_ord; i++) part_order[i] = i;
        for (int i = 0; i < n_ord; i++) {
            for (int j = i + 1; j < n_ord; j++) {
                int16 ti = path_min_t ? path_min_t[part_order[i]] : (int16)part_order[i];
                int16 tj = path_min_t ? path_min_t[part_order[j]] : (int16)part_order[j];
                if (tj > ti) { int tmp = part_order[i]; part_order[i] = part_order[j]; part_order[j] = tmp; }
            }
        }

        /* 1. Expand physicality_t8plus (multi-tier >= 8) to exact fixpoint. */
        int t8_idx = -1;
        for (int oi = 0; oi < n_ord; oi++) {
            int p = part_order[oi];
            if (path_min_t && path_min_t[p] >= 8) { t8_idx = p; break; }
        }
        if (t8_idx >= 0) {
            Relation part = table_open(path_parts[t8_idx], AccessShareLock);
            if (RelationGetNumberOfBlocks(part) > 0) {
                AttrNumber ae = get_attnum(path_parts[t8_idx], "entity");
                AttrNumber ap = get_attnum(path_parts[t8_idx], "path");
                Oid pkOid = OidIsValid(path_pks[t8_idx]) ? path_pks[t8_idx] : RelationGetPrimaryKeyIndex(part, false);

                /* Wave BFS via PK index while wave is small (trunks -> files -> chunks). */
                if (OidIsValid(pkOid) && wave.n > 0) {
                    Relation idx = index_open(pkOid, AccessShareLock);
                    Oid eq_op = get_opfamily_member(idx->rd_opfamily[0], native_id, native_id, BTEqualStrategyNumber);
                    RegProcedure eq_proc = get_opcode(eq_op);
                    TupleTableSlot *slot = table_slot_create(part, NULL);
                    IndexScanDesc scan = index_beginscan(part, idx, snap, NULL, 1, 0);
                    size_t chunk_cap = Min((MaxAllocSize - ARR_OVERHEAD_NONULLS(1)) / sizeof(lp_id), (size_t)65536u);

                    while (wave.n > 0 && wave.n <= SWEEP_T8_BFS_CAP) {
                        next_wave.n = 0;
                        for (size_t off = 0; off < wave.n; off += chunk_cap) {
                            CHECK_FOR_INTERRUPTS();
                            size_t len = Min(chunk_cap, wave.n - off);
                            Datum *vals = palloc(sizeof(Datum) * len);
                            for (size_t k = 0; k < len; k++) vals[k] = PointerGetDatum(&wave.v[off + k]);
                            ArrayType *wanted = construct_array(vals, (int)len, native_id, sizeof(lp_id), false, TYPALIGN_CHAR);
                            pfree(vals);

                            ScanKeyData sk;
                            ScanKeyEntryInitialize(&sk, SK_SEARCHARRAY, 1, BTEqualStrategyNumber, native_id,
                                                   idx->rd_indcollation[0], eq_proc, PointerGetDatum(wanted));
                            index_rescan(scan, &sk, 1, NULL, 0);
                            while (index_getnext_slot(scan, ForwardScanDirection, slot)) {
                                CHECK_FOR_INTERRUPTS();
                                bool np = false;
                                Datum dp = slot_getattr(slot, ap, &np);
                                if (!np) {
                                    MemoryContextSwitchTo(row_ctx);
                                    ScopedGeo g = geo_of(dp);
                                    for (size_t k = 0; k < g.p.n; k++) {
                                        lp_id child = lp_path_id(g.p, k);
                                        if (sweep_idset_put(&live, &child))
                                            raw_idvec_push(&next_wave, &child);
                                    }
                                    geo_free(&g);
                                    MemoryContextSwitchTo(old_ctx);
                                    MemoryContextReset(row_ctx);
                                }
                                ExecClearTuple(slot);
                            }
                            pfree(wanted);
                            if (next_wave.oom || sweep_idset_has_oom(&live))
                                ereport(ERROR, (errcode(ERRCODE_OUT_OF_MEMORY), errmsg("laplace_sweep_orphans: out of memory")));
                        }
                        RawIdVec tmp = wave; wave = next_wave; next_wave = tmp;
                    }
                    index_endscan(scan);
                    ExecDropSingleTupleTableSlot(slot);
                    index_close(idx, NoLock);
                }

                /* If BFS hit the wave cap, finish t8plus fixpoint via sequential passes with an expanded bitset. */
                if (wave.n > SWEEP_T8_BFS_CAP) {
                    size_t exp_cap = 0;
                    for (;;) {
                        uint64_t added_pass = 0;
                        size_t row_idx = 0;
                        TableScanDesc scan = table_beginscan(part, snap, 0, NULL);
                        TupleTableSlot *slot = table_slot_create(part, NULL);
                        while (table_scan_getnextslot(scan, ForwardScanDirection, slot)) {
                            CHECK_FOR_INTERRUPTS();
                            size_t byte_i = row_idx >> 3;
                            uint8_t bit_m = (uint8_t)(1u << (row_idx & 7u));
                            if (byte_i >= exp_cap) {
                                size_t nc = exp_cap ? exp_cap * 2u : (1u << 20);
                                while (nc <= byte_i) nc *= 2u;
                                uint8_t *ne_buf = (uint8_t *)realloc(t8_expanded, nc);
                                if (!ne_buf) ereport(ERROR, (errcode(ERRCODE_OUT_OF_MEMORY), errmsg("laplace_sweep_orphans: out of memory")));
                                memset(ne_buf + exp_cap, 0, nc - exp_cap);
                                t8_expanded = ne_buf;
                                exp_cap = nc;
                            }
                            if (!(t8_expanded[byte_i] & bit_m)) {
                                bool ne = false;
                                Datum de = slot_getattr(slot, ae, &ne);
                                if (!ne && sweep_idset_contains(&live, (const lp_id *)DatumGetPointer(de))) {
                                    t8_expanded[byte_i] |= bit_m;
                                    bool np = false;
                                    Datum dp = slot_getattr(slot, ap, &np);
                                    if (!np) {
                                        MemoryContextSwitchTo(row_ctx);
                                        ScopedGeo g = geo_of(dp);
                                        path_batch_push_geo(&batch, &g);
                                        geo_free(&g);
                                        MemoryContextSwitchTo(old_ctx);
                                        MemoryContextReset(row_ctx);
                                        if (batch.vlen * 32u >= SWEEP_PATH_BATCH_BYTES)
                                            added_pass += path_batch_flush(&live, &batch, nworkers);
                                    }
                                }
                            }
                            row_idx++;
                            ExecClearTuple(slot);
                        }
                        ExecDropSingleTupleTableSlot(slot);
                        table_endscan(scan);
                        added_pass += path_batch_flush(&live, &batch, nworkers);
                        if (added_pass == 0) break;
                    }
                    free(t8_expanded);
                    t8_expanded = NULL;
                }

                /* Collect orphan TIDs in physicality_t8plus in one sequential scan. */
                {
                    TableScanDesc scan = table_beginscan(part, snap, 0, NULL);
                    TupleTableSlot *slot = table_slot_create(part, NULL);
                    while (table_scan_getnextslot(scan, ForwardScanDirection, slot)) {
                        CHECK_FOR_INTERRUPTS();
                        bool ne = false;
                        Datum de = slot_getattr(slot, ae, &ne);
                        if (!ne) {
                            const lp_id *ent = (const lp_id *)DatumGetPointer(de);
                            if (!sweep_idset_contains(&live, ent))
                                orphan_vec_push(&orphan_phys[t8_idx], ent, &slot->tts_tid);
                        }
                        ExecClearTuple(slot);
                    }
                    ExecDropSingleTupleTableSlot(slot);
                    table_endscan(scan);
                    if (orphan_phys[t8_idx].oom)
                        ereport(ERROR, (errcode(ERRCODE_OUT_OF_MEMORY), errmsg("laplace_sweep_orphans: out of memory")));
                }
            }
            table_close(part, NoLock);
        }
        raw_idvec_free(&wave);
        raw_idvec_free(&next_wave);

        /* 2. Single descending sequential pass across physicality_t7 -> ... -> physicality_t0. */
        for (int oi = 0; oi < n_ord; oi++) {
            int p = part_order[oi];
            if (p == t8_idx) continue;
            CHECK_FOR_INTERRUPTS();
            Relation part = table_open(path_parts[p], AccessShareLock);
            if (RelationGetNumberOfBlocks(part) == 0) {
                table_close(part, NoLock);
                continue;
            }
            AttrNumber ae = get_attnum(path_parts[p], "entity");
            AttrNumber ap = get_attnum(path_parts[p], "path");
            TableScanDesc scan = table_beginscan(part, snap, 0, NULL);
            TupleTableSlot *slot = table_slot_create(part, NULL);
            while (table_scan_getnextslot(scan, ForwardScanDirection, slot)) {
                CHECK_FOR_INTERRUPTS();
                bool ne = false;
                Datum de = slot_getattr(slot, ae, &ne);
                if (!ne) {
                    const lp_id *ent = (const lp_id *)DatumGetPointer(de);
                    if (sweep_idset_contains(&live, ent)) {
                        bool np = false;
                        Datum dp = slot_getattr(slot, ap, &np);
                        if (!np) {
                            MemoryContextSwitchTo(row_ctx);
                            ScopedGeo g = geo_of(dp);
                            path_batch_push_geo(&batch, &g);
                            geo_free(&g);
                            MemoryContextSwitchTo(old_ctx);
                            MemoryContextReset(row_ctx);
                            if (batch.vlen * 32u >= SWEEP_PATH_BATCH_BYTES)
                                (void)path_batch_flush(&live, &batch, nworkers);
                        }
                    } else {
                        orphan_vec_push(&orphan_phys[p], ent, &slot->tts_tid);
                    }
                }
                ExecClearTuple(slot);
            }
            ExecDropSingleTupleTableSlot(slot);
            table_endscan(scan);
            table_close(part, NoLock);
            (void)path_batch_flush(&live, &batch, nworkers);
            if (orphan_phys[p].oom)
                ereport(ERROR, (errcode(ERRCODE_OUT_OF_MEMORY), errmsg("laplace_sweep_orphans: out of memory")));
        }

        /* 2b. Exact multi-tier / inverted-tier fixpoint guard: if any tentative
         *     orphan became live via a lower-tier parent, expand its path by
         *     direct TID fetch and remove it from orphan_phys[p]. */
        for (;;) {
            uint64_t revived = 0;
            for (int oi = 0; oi < n_ord; oi++) {
                int p = part_order[oi];
                OrphanVec *ov = &orphan_phys[p];
                if (ov->n == 0) continue;
                /* Fast check before opening relation: skip partitions with zero revived items. */
                bool any_revived = false;
                for (size_t i = 0; i < ov->n; i++) {
                    if (sweep_idset_contains(&live, &ov->v[i].id)) { any_revived = true; break; }
                }
                if (!any_revived) continue;

                Relation part = table_open(path_parts[p], AccessShareLock);
                AttrNumber ap = get_attnum(path_parts[p], "path");
                TupleTableSlot *slot = table_slot_create(part, NULL);
                size_t kept = 0;
                for (size_t i = 0; i < ov->n; i++) {
                    CHECK_FOR_INTERRUPTS();
                    if (sweep_idset_contains(&live, &ov->v[i].id)) {
                        ExecClearTuple(slot);
                        if (table_tuple_fetch_row_version(part, &ov->v[i].tid, snap, slot)) {
                            bool np = false;
                            Datum dp = slot_getattr(slot, ap, &np);
                            if (!np) {
                                MemoryContextSwitchTo(row_ctx);
                                ScopedGeo g = geo_of(dp);
                                path_batch_push_geo(&batch, &g);
                                geo_free(&g);
                                MemoryContextSwitchTo(old_ctx);
                                MemoryContextReset(row_ctx);
                                if (batch.vlen * 32u >= SWEEP_PATH_BATCH_BYTES)
                                    revived += path_batch_flush(&live, &batch, nworkers);
                            }
                        }
                    } else {
                        ov->v[kept++] = ov->v[i];
                    }
                }
                ov->n = kept;
                ExecDropSingleTupleTableSlot(slot);
                table_close(part, NoLock);
                revived += path_batch_flush(&live, &batch, nworkers);
            }
            if (revived == 0) break;
        }
        path_batch_free(&batch);

        /* 3. Direct sequential TID deletes on physicality (zero B-tree index probes). */
        for (int oi = 0; oi < n_ord; oi++) {
            int p = part_order[oi];
            if (!dry && orphan_phys[p].n > 0)
                lp_pg_posting_delta(-sweep_delete_tids_direct(path_parts[p], &orphan_phys[p]));
            orphan_vec_free(&orphan_phys[p]);
        }
        free(orphan_phys);
        orphan_phys = NULL;

        /* 4. Sequential scan + parallel live-set lookup + direct TID delete on
         *    entity_0..f and consensus_0..f, freeing each hex shard immediately. */
        ent_batch = (EntCheckItem *)malloc(SWEEP_ENT_BATCH_ROWS * sizeof(EntCheckItem));
        if (!ent_batch)
            ereport(ERROR, (errcode(ERRCODE_OUT_OF_MEMORY), errmsg("laplace_sweep_orphans: out of memory")));

        for (int ep = 0; ep < n_ent; ep++) {
            CHECK_FOR_INTERRUPTS();
            Relation part = table_open(ent_parts[ep], AccessShareLock);
            if (RelationGetNumberOfBlocks(part) == 0) {
                table_close(part, NoLock);
                continue;
            }
            AttrNumber aid = get_attnum(ent_parts[ep], "id");
            TableScanDesc scan = table_beginscan(part, snap, 0, NULL);
            TupleTableSlot *slot = table_slot_create(part, NULL);

            ent_orphans.n = 0;
            cons_orphans.n = 0;
            size_t bn = 0;
            int single_shard = -2;

            for (;;) {
                bool got = table_scan_getnextslot(scan, ForwardScanDirection, slot);
                if (got) {
                    CHECK_FOR_INTERRUPTS();
                    bool nul = false;
                    Datum dv = slot_getattr(slot, aid, &nul);
                    if (!nul) {
                        const lp_id *id = (const lp_id *)DatumGetPointer(dv);
                        int sh = sweep_shard_of(id);
                        if (single_shard == -2) single_shard = sh;
                        else if (single_shard != sh) single_shard = -1;
                        ent_batch[bn].id = *id;
                        ent_batch[bn].tid = slot->tts_tid;
                        ent_batch[bn].is_orphan = 0;
                        bn++;
                    }
                    ExecClearTuple(slot);
                }
                if (bn > 0 && (!got || bn == SWEEP_ENT_BATCH_ROWS)) {
                    int w = (bn >= 256u) ? nworkers : 1;
                    EntCheckCtx ectx = { .live = &live, .items = ent_batch, .n = bn, .nworkers = w };
                    lp_pg_parallel_run(w, ent_check_worker, &ectx);
                    for (size_t i = 0; i < bn; i++) {
                        if (ent_batch[i].is_orphan) {
                            orphan_vec_push(&ent_orphans, &ent_batch[i].id, &ent_batch[i].tid);
                            if (!dry) raw_idvec_push(&cons_orphans, &ent_batch[i].id);
                        }
                    }
                    if (ent_orphans.oom || cons_orphans.oom)
                        ereport(ERROR, (errcode(ERRCODE_OUT_OF_MEMORY), errmsg("laplace_sweep_orphans: out of memory")));
                    bn = 0;
                }
                if (!got) break;
            }
            ExecDropSingleTupleTableSlot(slot);
            table_endscan(scan);
            table_close(part, NoLock);

            /* Release this hex shard immediately so RSS shrinks linearly to 0. */
            if (single_shard >= 0 && single_shard < SWEEP_SHARDS)
                sweep_shard_free(&live.shard[single_shard]);

            if (ent_orphans.n > 0) {
                if (dry) {
                    total_deleted += (int64)ent_orphans.n;
                } else {
                    lp_pg_attr_delete_ids_from_partitioned("consensus", "claim", native_id,
                                                           cons_orphans.v, cons_orphans.n);
                    total_deleted += sweep_delete_tids_direct(ent_parts[ep], &ent_orphans);
                }
            }
        }
    } PG_FINALLY(); {
        MemoryContextSwitchTo(old_ctx);
        MemoryContextDelete(row_ctx);
        if (snap_pushed) PopActiveSnapshot();
        free(ent_batch);
        orphan_vec_free(&ent_orphans);
        raw_idvec_free(&cons_orphans);
        free(t8_expanded);
        if (orphan_phys) {
            for (int p = 0; p < n_path; p++) orphan_vec_free(&orphan_phys[p]);
            free(orphan_phys);
        }
        raw_idvec_free(&wave);
        raw_idvec_free(&next_wave);
        path_batch_free(&batch);
        sweep_idset_free(&live);
    } PG_END_TRY();

    return total_deleted;
}
