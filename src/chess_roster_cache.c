/* A ranked roster is a projection of immutable file trunks. Publish only
 * handle/count rows. The current session still resolves display fields,
 * aliases, titles and labels through its own authorized snapshot. */
#include "chess_roster_internal.h"
#include "access/parallel.h"
#include "access/gin.h"
#include "catalog/pg_proc_d.h"
#include "storage/dsm.h"
#include "storage/dsm_registry.h"
#include "storage/lmgr.h"
#include "storage/lwlock.h"
#include "utils/snapmgr.h"

typedef struct {
    LWLock guard;
    int tranche;
    RosterKey key;
    size_t count, nfiles;
    dsm_handle handle;
    bool valid;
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
        dir = GetNamedDSMSegment("laplace.chess.roster.v3",sizeof(*dir),roster_directory_init,&found);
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
    if (!dir->valid || !roster_same_scope(key,&dir->key) ||
        (!renew && !roster_same_key(key,&dir->key))) {
        LWLockRelease(&dir->guard);
        return false;
    }
    bool changed = !roster_same_key(key,&dir->key);
    size_t count = dir->count, previous = dir->key.count, nfiles = dir->nfiles;
    dsm_segment *seg = dir->handle ? dsm_attach(dir->handle) : NULL;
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


/* Serialize cold readers on the function, not on substrate relations.
 * PostgreSQL releases the transaction lock on cancellation or ERROR.
 * No LWLock is held while probing, ranking or allocating the projection. */
bool roster_acquire(const RosterKey *key, RosterPlayerVec *players, lp_idmap *roots, const RosterConsts *rc)
{
    if (roster_read(key,players,roots,rc,NULL)) return true;
    LockDatabaseObject(ProcedureRelationId,key->function,0,ShareUpdateExclusiveLock);
    bool renew = false;
    if (!roster_read(key,players,roots,rc,&renew)) return false;
    if (renew) roster_publish(key,players,roots);
    else UnlockDatabaseObject(ProcedureRelationId,key->function,0,ShareUpdateExclusiveLock);
    return true;
}

void roster_publish(const RosterKey *key, const RosterPlayerVec *players, lp_idmap *roots)
{
    RosterDirectory *dir = roster_directory();
    dsm_handle next = 0;
    size_t nfiles = 0;
    if (key->count != lp_idmap_count(roots)) ereport(ERROR,(errmsg("inconsistent roster witness set")));
    if (players->n || key->count) {
        Size bytes = mul_size(players->n,sizeof(*players->v));
        lp_idmap *files = roster_file_containers(roots);
        nfiles = lp_idmap_count(files);
        Size file_bytes = mul_size(nfiles,sizeof(lp_id));
        Size total = add_size(add_size(bytes, mul_size(key->count,sizeof(RosterRoot))),file_bytes);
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
    LWLockAcquire(&dir->guard,LW_EXCLUSIVE);
    dsm_handle old = dir->handle;
    bool release = dir->valid && old != 0;
    dir->key = *key;
    dir->handle = next;
    dir->count = players->n;
    dir->nfiles = nfiles;
    dir->valid = true;
    LWLockRelease(&dir->guard);
    if (release) dsm_unpin_segment(old);
    UnlockDatabaseObject(ProcedureRelationId,key->function,0,ShareUpdateExclusiveLock);
}
