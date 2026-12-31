/* A ranked roster is a projection of immutable file trunks. Publish only
 * handle/count rows. The current session still resolves display fields,
 * aliases, titles and labels through its own authorized snapshot. */
#include "chess_roster_internal.h"
#include "access/parallel.h"
#include "access/gin.h"
#include "catalog/pg_class_d.h"
#include "catalog/pg_proc_d.h"
#include "miscadmin.h"
#include "storage/dsm.h"
#include "storage/dsm_registry.h"
#include "storage/lmgr.h"
#include "storage/lwlock.h"
#include "utils/snapmgr.h"

typedef struct {
    RosterKey key;
    size_t count, nfiles;
    dsm_handle handle;
    Size bytes;
} RosterEntry;

/* One projection per authorization scope. Keep the newest complete
 * projections within work_mem, always admitting the current projection.
 * Even empty entries are bounded by the cluster's backend capacity. */
typedef struct {
    LWLock guard;
    int tranche;
    int n;
    Size bytes;
    RosterEntry entries[FLEXIBLE_ARRAY_MEMBER];
} RosterDirectory;

static void roster_directory_init(void *ptr)
{
    RosterDirectory *dir = ptr;
    memset(dir,0,sizeof(*dir));
    dir->tranche = LWLockNewTrancheId();
    LWLockInitialize(&dir->guard,dir->tranche);
}

static RosterDirectory *roster_directory(void)
{
    static RosterDirectory *dir;
    if (!dir) {
        bool found;
        Size bytes = add_size(offsetof(RosterDirectory,entries),mul_size(MaxBackends,sizeof(RosterEntry)));
        dir = GetNamedDSMSegment("laplace.chess.roster.v4",bytes,roster_directory_init,&found);
        LWLockRegisterTranche(dir->tranche,"Laplace roster");
    }
    return dir;
}

bool roster_can_share(void)
{
    Snapshot snap = GetActiveSnapshot();
    return snap && snap->snapshot_type == SNAPSHOT_MVCC && !snap->takenDuringRecovery &&
           !IsParallelWorker() && !TransactionIdIsValid(GetTopTransactionIdIfAny()) && !GinFuzzySearchLimit;
}

/* Read an exact key without a heavyweight lock. Only a serialized publisher
 * can validate a different registration set and replace the projection. */
static bool roster_read(const RosterKey *key, RosterPlayerVec *players,
                        lp_idmap *roots, const RosterConsts *rc, bool *renew)
{
    RosterDirectory *dir = roster_directory();
    LWLockAcquire(&dir->guard,LW_SHARED);
    const RosterEntry *entry = NULL;
    for (int i=dir->n; i>0; i--)
        if (roster_same_scope(key,&dir->entries[i-1].key)) {
            entry=&dir->entries[i-1];
            break;
        }
    if (!entry || (!renew && !roster_same_key(key,&entry->key))) {
        LWLockRelease(&dir->guard);
        return false;
    }
    bool changed = !roster_same_key(key,&entry->key);
    size_t count = entry->count, previous = entry->key.count, nfiles = entry->nfiles;
    dsm_segment *seg = entry->handle ? dsm_attach(entry->handle) : NULL;
    LWLockRelease(&dir->guard);
    if ((count || previous) && !seg)
        ereport(ERROR,(errmsg("Laplace roster projection was detached during access")));

    Size bytes = mul_size(count,sizeof(*players->v));
    const char *data = seg ? dsm_segment_address(seg) : NULL;
    if (changed) {
        const RosterRoot *old = previous ? (const RosterRoot *)(data + bytes) : NULL;
        const lp_id *files = nfiles ? (const lp_id *)(old + previous) : NULL;
        if (!roster_roots_compatible(old, previous, files, nfiles, roots, rc)) {
            if (seg) dsm_detach(seg);
            return false;
        }
        *renew = true;
    }
    if (count) {
        lp_reserve((void **)&players->v,&players->cap,count,sizeof(*players->v));
        memcpy(players->v,data,bytes);
    }
    if (seg) dsm_detach(seg);
    players->n = count;
    elog(DEBUG1,"Laplace roster: reused %zu ranked players across sessions",count);
    return true;
}


bool roster_peek(const RosterKey *key, RosterPlayerVec *players, lp_idmap *roots, const RosterConsts *rc)
{
    return roster_read(key,players,roots,rc,NULL);
}

/* Serialize cold readers on a single database-scoped object tag shared across
 * both roster overloads, not on substrate relation locks. PostgreSQL releases
 * the transaction lock on cancellation or ERROR. No LWLock is held while
 * probing, ranking or allocating the projection. */
bool roster_acquire(const RosterKey *key, RosterPlayerVec *players, lp_idmap *roots, const RosterConsts *rc)
{
    if (roster_read(key,players,roots,rc,NULL)) return true;
    LockDatabaseObject(RelationRelationId,key->paths,1,ShareUpdateExclusiveLock);
    bool renew = false;
    if (!roster_read(key,players,roots,rc,&renew)) return false;
    if (renew) roster_publish(key,players,roots);
    else UnlockDatabaseObject(RelationRelationId,key->paths,1,ShareUpdateExclusiveLock);
    return true;
}

void roster_publish(const RosterKey *key, const RosterPlayerVec *players, lp_idmap *roots)
{
    RosterDirectory *dir = roster_directory();
    dsm_handle next = 0;
    dsm_handle *retired = palloc_array(dsm_handle,MaxBackends);
    int nretired=0;
    Size total=0;
    size_t nfiles = 0;
    if (key->count != lp_idmap_count(roots)) ereport(ERROR,(errmsg("inconsistent roster witness set")));
    if (players->n || key->count) {
        Size bytes = mul_size(players->n,sizeof(*players->v));
        lp_idmap *files = roster_file_containers(roots);
        nfiles = lp_idmap_count(files);
        Size file_bytes = mul_size(nfiles,sizeof(lp_id));
        total = add_size(add_size(bytes, mul_size(key->count,sizeof(RosterRoot))),file_bytes);
        dsm_segment *seg = dsm_create(total,0);
        char *data = dsm_segment_address(seg);
        if (bytes) memcpy(data,players->v,bytes);
        RosterRoot *origins = (RosterRoot *)(data + bytes);
        size_t contributors = 0;
        for (size_t i=0; i<key->count; i++) {
            origins[i].id = *lp_idmap_key(roots,i);
            origins[i].supplies_games = *(const bool *)lp_idmap_at(roots,i);
            contributors += origins[i].supplies_games;
        }
        if (nfiles) memcpy(origins + key->count,lp_idmap_keys(files),file_bytes);
        lp_idmap_free(files);
        elog(DEBUG1,"Laplace roster: %zu of %zu roots supply played records, %zu file containers",
             contributors,key->count,nfiles);
        next = dsm_segment_handle(seg);
        dsm_pin_segment(seg);
        dsm_detach(seg);
    }
    Size budget = (Size)work_mem * 1024;
    Size spare = budget - Min(total,budget);
    LWLockAcquire(&dir->guard,LW_EXCLUSIVE);
    /* Remove the prior generation before computing space for eviction.
     * Readers attach under the same lock, so they retain their snapshot
     * even after the directory releases its pin. */
    for (int i=0;i<dir->n;i++) {
        RosterEntry *e=dir->entries+i;
        if (!roster_same_scope(key,&e->key)) continue;
        if (e->handle) retired[nretired++]=e->handle;
        dir->bytes-=e->bytes;
        dir->n--;
        memmove(e,e+1,(dir->n-i)*sizeof(*e));
        break;
    }
    int drop=0;
    while (dir->n-drop>=MaxBackends || dir->bytes>spare) {
        RosterEntry *e=dir->entries+drop++;
        if (e->handle) retired[nretired++]=e->handle;
        dir->bytes-=e->bytes;
    }
    if (drop) {
        dir->n-=drop;
        memmove(dir->entries,dir->entries+drop,dir->n*sizeof(RosterEntry));
    }
    dir->entries[dir->n++]=(RosterEntry){*key,players->n,nfiles,next,total};
    dir->bytes+=total;
    LWLockRelease(&dir->guard);
    for (int i=0;i<nretired;i++) dsm_unpin_segment(retired[i]);
    pfree(retired);
    UnlockDatabaseObject(RelationRelationId,key->paths,1,ShareUpdateExclusiveLock);
}

/* ---- Cross-backend DSM LRU cache for filtered player searches (PG#63) ---- */
#define ROSTER_SEARCH_SLOTS 64

typedef struct {
    RosterSearchKey key;
    size_t count;
    dsm_handle handle;
    Size bytes;
    uint64 lru;
} RosterSearchSlot;

typedef struct {
    LWLock guard;
    int tranche;
    uint64 tick;
    int n;
    Size bytes;
    RosterSearchSlot slots[ROSTER_SEARCH_SLOTS];
} RosterSearchDirectory;

static void roster_search_dir_init(void *ptr)
{
    RosterSearchDirectory *dir = (RosterSearchDirectory *)ptr;
    memset(dir, 0, sizeof(*dir));
    dir->tranche = LWLockNewTrancheId();
    LWLockInitialize(&dir->guard, dir->tranche);
}

static RosterSearchDirectory *roster_search_dir(void)
{
    static RosterSearchDirectory *dir;
    if (!dir) {
        bool found;
        dir = (RosterSearchDirectory *)GetNamedDSMSegment(
            "laplace.chess.search.v1", sizeof(RosterSearchDirectory),
            roster_search_dir_init, &found);
        LWLockRegisterTranche(dir->tranche, "Laplace chess search");
    }
    return dir;
}

static int cmp_search_id(const void *a, const void *b)
{
    return lp_id_cmp((const lp_id *)a, (const lp_id *)b);
}

static bool roster_search_same_key(const RosterSearchKey *a, const RosterSearchKey *b)
{
    return lp_id_eq(&a->generation, &b->generation) &&
           lp_id_eq(&a->query_hash, &b->query_hash) &&
           a->database == b->database &&
           a->role == b->role &&
           a->function == b->function &&
           a->paths == b->paths &&
           a->testimony == b->testimony;
}

bool roster_search_key(Oid function, const lp_id *sids, int nsids, const lp_id *fnode,
                       const char *search, int search_len, RosterSearchKey *out)
{
    memset(out, 0, sizeof(*out));
    if (!roster_can_share()) return false;
    if (!lp_pg_read_generation_id(&out->generation)) return false;

    uint32_t meta[3] = {
        (uint32_t)(nsids > 0 ? nsids : 0),
        fnode ? 1u : 0u,
        (uint32_t)(search && search_len > 0 ? search_len : 0)
    };
    size_t n_ids = (size_t)meta[0] + (size_t)meta[1];
    size_t total = sizeof(meta) + n_ids * sizeof(lp_id) + (size_t)meta[2];
    uint8 *buf = (uint8 *)palloc(total);
    size_t off = 0;
    memcpy(buf + off, meta, sizeof(meta));
    off += sizeof(meta);
    if (meta[0] > 0) {
        lp_id *sorted = (lp_id *)(buf + off);
        memcpy(sorted, sids, (size_t)meta[0] * sizeof(lp_id));
        if (meta[0] > 1)
            lp_sort(sorted, (size_t)meta[0], sizeof(lp_id), cmp_search_id);
        off += (size_t)meta[0] * sizeof(lp_id);
    }
    if (fnode) {
        memcpy(buf + off, fnode, sizeof(lp_id));
        off += sizeof(lp_id);
    }
    if (meta[2] > 0) {
        /* Case-insensitive search key matches roster_ci_contains ASCII folding. */
        for (uint32_t i = 0; i < meta[2]; i++) {
            unsigned char c = (unsigned char)search[i];
            buf[off + i] = (c >= 'A' && c <= 'Z') ? (uint8)(c + 32) : c;
        }
    }
    bool ok = lp_blake3_128(buf, total, &out->query_hash);
    pfree(buf);
    if (!ok) return false;

    out->database = MyDatabaseId;
    out->role = GetUserId();
    out->function = function;
    out->paths = lp_pg_relation("physicality");
    out->testimony = lp_pg_relation("attestation");
    return true;
}

bool roster_search_lookup(const RosterSearchKey *key, RosterPlayerVec *roster)
{
    RosterSearchDirectory *dir = roster_search_dir();
    bool hit = false;
    size_t count = 0;
    dsm_segment *seg = NULL;

    LWLockAcquire(&dir->guard, LW_EXCLUSIVE);
    for (int i = dir->n - 1; i >= 0; i--) {
        if (!roster_search_same_key(key, &dir->slots[i].key)) continue;
        dir->slots[i].lru = ++dir->tick;
        count = dir->slots[i].count;
        if (count > 0) {
            if (dir->slots[i].handle)
                seg = dsm_attach(dir->slots[i].handle);
            hit = (seg != NULL);
        } else {
            hit = true;
        }
        break;
    }
    LWLockRelease(&dir->guard);

    if (!hit) return false;
    if (count > 0) {
        Size bytes = mul_size(count, sizeof(*roster->v));
        lp_reserve((void **)&roster->v, &roster->cap, count, sizeof(*roster->v));
        memcpy(roster->v, dsm_segment_address(seg), bytes);
        roster->n = count;
        dsm_detach(seg);
    }
    elog(DEBUG1, "Laplace roster search cache: reused %zu matched players across sessions", count);
    return true;
}

void roster_search_publish(const RosterSearchKey *key, const RosterPlayerVec *roster)
{
    if (!roster_can_share()) return;
    lp_id cur_gen;
    if (!lp_pg_read_generation_id(&cur_gen) || !lp_id_eq(&cur_gen, &key->generation))
        return;

    Size bytes = roster->n ? mul_size(roster->n, sizeof(*roster->v)) : 0;
    Size budget = (Size)work_mem * 1024;
    if (bytes > budget) return;

    dsm_handle handle = 0;
    if (bytes > 0) {
        dsm_segment *seg = dsm_create(bytes, 0);
        memcpy(dsm_segment_address(seg), roster->v, bytes);
        handle = dsm_segment_handle(seg);
        dsm_pin_segment(seg);
        dsm_detach(seg);
    }

    RosterSearchDirectory *dir = roster_search_dir();
    dsm_handle retired[ROSTER_SEARCH_SLOTS + 1];
    int nretired = 0;

    LWLockAcquire(&dir->guard, LW_EXCLUSIVE);
    for (int i = 0; i < dir->n; i++) {
        if (!roster_search_same_key(key, &dir->slots[i].key)) continue;
        if (dir->slots[i].handle) retired[nretired++] = dir->slots[i].handle;
        dir->bytes -= dir->slots[i].bytes;
        dir->n--;
        memmove(&dir->slots[i], &dir->slots[i + 1], (size_t)(dir->n - i) * sizeof(RosterSearchSlot));
        break;
    }
    Size spare = budget - bytes;
    while (dir->n >= ROSTER_SEARCH_SLOTS || dir->bytes > spare) {
        if (dir->n == 0) break;
        int victim = 0;
        for (int i = 1; i < dir->n; i++)
            if (dir->slots[i].lru < dir->slots[victim].lru) victim = i;
        if (dir->slots[victim].handle) retired[nretired++] = dir->slots[victim].handle;
        dir->bytes -= dir->slots[victim].bytes;
        dir->n--;
        memmove(&dir->slots[victim], &dir->slots[victim + 1],
                (size_t)(dir->n - victim) * sizeof(RosterSearchSlot));
    }
    dir->slots[dir->n++] = (RosterSearchSlot){
        .key = *key,
        .count = roster->n,
        .handle = handle,
        .bytes = bytes,
        .lru = ++dir->tick
    };
    dir->bytes += bytes;
    LWLockRelease(&dir->guard);

    for (int i = 0; i < nretired; i++)
        if (retired[i]) dsm_unpin_segment(retired[i]);
}

/* ---- Cross-backend DSM cache for realized roster labels (PG#63) ---- */
typedef struct {
    RosterKey key;
    size_t count;
    Size str_bytes;
    dsm_handle handle;
    Size bytes;
} RosterLabelEntry;

typedef struct {
    LWLock guard;
    int tranche;
    int n;
    Size bytes;
    RosterLabelEntry entries[FLEXIBLE_ARRAY_MEMBER];
} RosterLabelDirectory;

static void roster_label_dir_init(void *ptr)
{
    RosterLabelDirectory *dir = (RosterLabelDirectory *)ptr;
    memset(dir, 0, sizeof(*dir));
    dir->tranche = LWLockNewTrancheId();
    LWLockInitialize(&dir->guard, dir->tranche);
}

static RosterLabelDirectory *roster_label_dir(void)
{
    static RosterLabelDirectory *dir;
    if (!dir) {
        bool found;
        Size bytes = add_size(offsetof(RosterLabelDirectory, entries),
                              mul_size(MaxBackends, sizeof(RosterLabelEntry)));
        dir = (RosterLabelDirectory *)GetNamedDSMSegment(
            "laplace.chess.labels.v1", bytes, roster_label_dir_init, &found);
        LWLockRegisterTranche(dir->tranche, "Laplace chess labels");
    }
    return dir;
}

bool roster_labels_lookup(const RosterKey *key, size_t count, MemoryContext dst_ctx,
                          char **labels_out, int *lens_out)
{
    if (!roster_can_share() || count == 0) return false;
    RosterLabelDirectory *dir = roster_label_dir();
    dsm_segment *seg = NULL;
    Size str_bytes = 0;

    LWLockAcquire(&dir->guard, LW_SHARED);
    for (int i = dir->n - 1; i >= 0; i--) {
        const RosterLabelEntry *e = &dir->entries[i];
        if (!roster_same_key(key, &e->key) || e->count != count) continue;
        str_bytes = e->str_bytes;
        if (e->handle) seg = dsm_attach(e->handle);
        break;
    }
    LWLockRelease(&dir->guard);

    if (!seg) return false;

    const char *base = (const char *)dsm_segment_address(seg);
    const uint32_t *offs = (const uint32_t *)base;
    const uint32_t *lens = offs + count;
    const char *src_strs = (const char *)(lens + count);

    char *dst_buf = str_bytes > 0 ? (char *)MemoryContextAlloc(dst_ctx, str_bytes) : NULL;
    if (dst_buf && str_bytes > 0)
        memcpy(dst_buf, src_strs, str_bytes);

    for (size_t i = 0; i < count; i++) {
        if (offs[i] == UINT32_MAX) {
            labels_out[i] = NULL;
            lens_out[i] = 0;
        } else {
            labels_out[i] = dst_buf + offs[i];
            lens_out[i] = (int)lens[i];
        }
    }
    dsm_detach(seg);
    elog(DEBUG1, "Laplace roster labels cache: reused %zu labels (%zu bytes) across sessions",
         count, (size_t)str_bytes);
    return true;
}

void roster_labels_publish(const RosterKey *key, size_t count,
                           const char *const *labels, const int *lens)
{
    if (!roster_can_share() || count == 0) return;

    Size str_bytes = 0;
    for (size_t i = 0; i < count; i++) {
        if (labels[i] && lens[i] > 0)
            str_bytes = add_size(str_bytes, (Size)lens[i] + 1);
    }
    Size hdr_bytes = mul_size(count, 2 * sizeof(uint32_t));
    Size total = add_size(hdr_bytes, str_bytes);
    Size budget = (Size)work_mem * 1024;
    if (total > budget || str_bytes >= (Size)UINT32_MAX) return;

    dsm_segment *seg = dsm_create(total, 0);
    char *base = (char *)dsm_segment_address(seg);
    uint32_t *offs = (uint32_t *)base;
    uint32_t *out_lens = offs + count;
    char *dst_strs = (char *)(out_lens + count);
    uint32_t pos = 0;

    for (size_t i = 0; i < count; i++) {
        if (labels[i] && lens[i] > 0) {
            offs[i] = pos;
            out_lens[i] = (uint32_t)lens[i];
            memcpy(dst_strs + pos, labels[i], (size_t)lens[i]);
            dst_strs[pos + (uint32_t)lens[i]] = '\0';
            pos += (uint32_t)lens[i] + 1;
        } else {
            offs[i] = UINT32_MAX;
            out_lens[i] = 0;
        }
    }
    dsm_handle handle = dsm_segment_handle(seg);
    dsm_pin_segment(seg);
    dsm_detach(seg);

    RosterLabelDirectory *dir = roster_label_dir();
    dsm_handle *retired = palloc_array(dsm_handle, MaxBackends);
    int nretired = 0;
    Size spare = budget - total;

    LWLockAcquire(&dir->guard, LW_EXCLUSIVE);
    for (int i = 0; i < dir->n; i++) {
        RosterLabelEntry *e = &dir->entries[i];
        if (!roster_same_scope(key, &e->key)) continue;
        if (e->handle) retired[nretired++] = e->handle;
        dir->bytes -= e->bytes;
        dir->n--;
        memmove(e, e + 1, (size_t)(dir->n - i) * sizeof(*e));
        break;
    }
    int drop = 0;
    while (dir->n - drop >= MaxBackends || dir->bytes > spare) {
        RosterLabelEntry *e = &dir->entries[drop++];
        if (e->handle) retired[nretired++] = e->handle;
        dir->bytes -= e->bytes;
    }
    if (drop) {
        dir->n -= drop;
        memmove(dir->entries, dir->entries + drop, (size_t)dir->n * sizeof(*dir->entries));
    }
    dir->entries[dir->n++] = (RosterLabelEntry){ *key, count, str_bytes, handle, total };
    dir->bytes += total;
    LWLockRelease(&dir->guard);

    for (int i = 0; i < nretired; i++)
        if (retired[i]) dsm_unpin_segment(retired[i]);
    pfree(retired);
}
