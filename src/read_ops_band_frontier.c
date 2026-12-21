/* Reuse just the ordered selection's claim IDs between identical MVCC
 * snapshots. The caller reads the visible standings, paths, testimony and
 * labels anew. A missed or ineligible selection always runs the full join. */
#include "read_ops_internal.h"
#include "access/parallel.h"
#include "access/transam.h"
#include "storage/dsm_registry.h"
#include "storage/spin.h"

typedef struct {
    uint64 next;
    Oid database, role, fn, paths, consensus;
    int64 minimum;
    int tier;
    bool by_matches;
    uint32 bands;
    size_t need, predicates;
} BandKey;

typedef struct { lp_id id; uint32 mask; } BandMember;
struct PgBandFrontier {
    BandKey key;
    size_t count;
    /* One page of storage. Larger selections retain the full read path. */
    BandMember members[(BLCKSZ-sizeof(BandKey)-sizeof(size_t))/sizeof(BandMember)];
};

typedef struct {
    slock_t lock;
    PgBandFrontier page;
} SharedBandFrontier;

static void init_page(void *ptr)
{
    SharedBandFrontier *shared=ptr;
    memset(shared,0,sizeof(*shared));
    SpinLockInit(&shared->lock);
}

static SharedBandFrontier *shared_page(void)
{
    static SharedBandFrontier *shared;
    if (!shared) {
        bool found;
        shared=GetNamedDSMSegment("laplace.band-frontier.v1",sizeof(*shared),init_page,&found);
    }
    return shared;
}

PgBandFrontier *lp_pg_band_frontier(Oid fn,const int *bands,int n,lp_idmap *predicates,
                                    int tier,int64 minimum,bool by_matches,size_t need)
{
    /* xmin=xmax with no in-progress IDs means every earlier transaction
     * has finished. Requiring xmax to equal the full allocation frontier
     * also excludes an older snapshot or a transaction above xmax. Never
     * publish a writer's own changes, imported worker or recovery snapshots. */
    Snapshot s=GetActiveSnapshot();
    if (GinFuzzySearchLimit || !s || s->snapshot_type!=SNAPSHOT_MVCC || s->takenDuringRecovery ||
        s->xmin!=s->xmax || s->xcnt || s->subxcnt || s->suboverflowed ||
        IsParallelWorker() || TransactionIdIsValid(GetTopTransactionIdIfAny())) return NULL;
    FullTransactionId next=ReadNextFullTransactionId();
    if (s->xmax!=XidFromFullTransactionId(next)) return NULL;
    size_t np=lp_idmap_count(predicates);
    PgBandFrontier *page;
    if (!n || np>=lengthof(page->members) || need>(lengthof(page->members)-np)/(size_t)n)
        return NULL;
    page=palloc0_object(PgBandFrontier);
    BandKey *key=&page->key;
    key->next=U64FromFullTransactionId(next);
    key->database=MyDatabaseId;
    key->role=GetUserId();
    key->fn=fn;
    key->paths=lp_pg_relation("physicality");
    key->consensus=lp_pg_relation("consensus");
    key->minimum=minimum;
    key->tier=tier;
    key->by_matches=by_matches;
    key->need=need;
    key->predicates=np;
    for (int i=0;i<n;i++) key->bands|=1u<<bands[i];
    for (size_t i=0;i<np;i++) {
        page->members[i].id=*lp_idmap_key(predicates,i);
        page->members[i].mask=*(const uint32 *)lp_idmap_at(predicates,i);
    }
    return page;
}

bool lp_pg_band_restore(PgBandFrontier *page,lp_idmap *claims)
{
    if (!page) return false;
    SharedBandFrontier *shared=shared_page();
    size_t np=page->key.predicates;
    SpinLockAcquire(&shared->lock);
    bool hit=shared->page.count && !memcmp(&page->key,&shared->page.key,sizeof(BandKey)) &&
        !memcmp(page->members,shared->page.members,np*sizeof(BandMember));
    if (hit) memcpy(page,&shared->page,sizeof(*page));
    SpinLockRelease(&shared->lock);
    if (!hit) return false;
    for (size_t i=np;i<np+page->count;i++) {
        const BandMember *m=page->members+i;
        *(uint32 *)lp_idmap_get(claims,&m->id,NULL)|=m->mask;
    }
    elog(DEBUG1,"Laplace ranked frontier: %zu claim IDs reused at xid " UINT64_FORMAT,
         page->count,page->key.next);
    return true;
}

void lp_pg_band_publish(PgBandFrontier *page,const StandingRowVec *rows,int n)
{
    if (!page || page->count || TransactionIdIsValid(GetTopTransactionIdIfAny()) ||
        U64FromFullTransactionId(ReadNextFullTransactionId())!=page->key.next) return;
    size_t np=page->key.predicates;
    for (int i=0;i<n;i++) {
        for (size_t j=0;j<rows[i].n;j++) {
            if (np+page->count>=lengthof(page->members)) return;
            BandMember *m=page->members+np+page->count++;
            m->id=rows[i].v[j].claim;
            m->mask=1u<<i;
        }
    }
    if (!page->count) return;
    SharedBandFrontier *shared=shared_page();
    SpinLockAcquire(&shared->lock);
    memcpy(&shared->page,page,sizeof(*page));
    SpinLockRelease(&shared->lock);
    elog(DEBUG1,"Laplace ranked frontier: %zu claim IDs retained at xid " UINT64_FORMAT,
         page->count,page->key.next);
}
