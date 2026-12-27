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
    size_t count;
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
        dir = GetNamedDSMSegment("laplace.chess.roster.v1",sizeof(*dir),roster_directory_init,&found);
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

static bool roster_read(const RosterKey *key, RosterPlayerVec *players)
{
    RosterDirectory *dir = roster_directory();
    LWLockAcquire(&dir->guard,LW_SHARED);
    if (!dir->valid || !roster_same_key(key,&dir->key)) {
        LWLockRelease(&dir->guard);
        return false;
    }
    size_t count = dir->count;
    dsm_segment *seg = count ? dsm_attach(dir->handle) : NULL;
    LWLockRelease(&dir->guard);
    if (count && !seg) ereport(ERROR,(errmsg("Laplace roster projection was detached during access")));
    if (count) {
        lp_reserve((void **)&players->v,&players->cap,count,sizeof(*players->v));
        memcpy(players->v,dsm_segment_address(seg),count*sizeof(*players->v));
        dsm_detach(seg);
    }
    players->n = count;
    elog(DEBUG1,"Laplace roster: reused %zu ranked players across sessions",count);
    return true;
}

/* Serialize cold readers on the function, not on substrate relations.
 * PostgreSQL releases the transaction lock on cancellation or ERROR.
 * No LWLock is held while probing, ranking or allocating the projection. */
bool roster_acquire(const RosterKey *key, RosterPlayerVec *players)
{
    if (roster_read(key,players)) return true;
    LockDatabaseObject(ProcedureRelationId,key->function,0,ShareUpdateExclusiveLock);
    if (!roster_read(key,players)) return false;
    UnlockDatabaseObject(ProcedureRelationId,key->function,0,ShareUpdateExclusiveLock);
    return true;
}

void roster_publish(const RosterKey *key, const RosterPlayerVec *players)
{
    RosterDirectory *dir = roster_directory();
    dsm_handle next = 0;
    if (players->n) {
        Size bytes = mul_size(players->n,sizeof(*players->v));
        dsm_segment *seg = dsm_create(bytes,0);
        memcpy(dsm_segment_address(seg),players->v,bytes);
        next = dsm_segment_handle(seg);
        dsm_pin_segment(seg);
        dsm_detach(seg);
    }
    LWLockAcquire(&dir->guard,LW_EXCLUSIVE);
    dsm_handle old = dir->handle;
    bool release = dir->valid && dir->count;
    dir->key = *key;
    dir->handle = next;
    dir->count = players->n;
    dir->valid = true;
    LWLockRelease(&dir->guard);
    if (release) dsm_unpin_segment(old);
    UnlockDatabaseObject(ProcedureRelationId,key->function,0,ShareUpdateExclusiveLock);
}
