/* Reuse just the ordered selection's claim IDs between identical MVCC
 * substrate generations. The caller reads the visible standings, paths,
 * testimony and labels anew. A missed or ineligible selection always runs
 * the full join. */
#include "read_ops_internal.h"
#include "access/parallel.h"
#include "access/transam.h"
#include "storage/dsm_registry.h"
#include "storage/spin.h"

#define BAND_FRONTIER_SLOTS 16

typedef struct {
    lp_id generation;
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
    uint64 lru;
    PgBandFrontier page;
} BandSlot;

typedef struct {
    slock_t lock;
    uint64 tick;
    BandSlot slots[BAND_FRONTIER_SLOTS];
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
        shared=GetNamedDSMSegment("laplace.band-frontier.v2",sizeof(*shared),init_page,&found);
    }
    return shared;
}

static bool band_key_same_scope(const BandKey *a, const BandKey *b)
{
    return lp_id_eq(&a->generation,&b->generation) &&
           a->database==b->database && a->role==b->role && a->fn==b->fn &&
           a->paths==b->paths && a->consensus==b->consensus &&
           a->minimum==b->minimum && a->tier==b->tier &&
           a->by_matches==b->by_matches && a->bands==b->bands &&
           a->predicates==b->predicates;
}

PgBandFrontier *lp_pg_band_frontier(Oid fn,const int *bands,int n,lp_idmap *predicates,
                                    int tier,int64 minimum,bool by_matches,size_t need)
{
    /* Key on the exact MVCC substrate read generation (visible per-writer
     * revision vector across entity/physicality/attestation/consensus) so
     * concurrent reads and writes to unrelated databases never disable or
     * thrash the frontier, while writer, recovery and fuzzy snapshots stay
     * strictly excluded. */
    Snapshot s=GetActiveSnapshot();
    if (GinFuzzySearchLimit || !s || s->snapshot_type!=SNAPSHOT_MVCC || s->takenDuringRecovery ||
        IsParallelWorker() || TransactionIdIsValid(GetTopTransactionIdIfAny())) return NULL;
    lp_id generation;
    if (!lp_pg_read_generation_id(&generation)) return NULL;
    size_t np=lp_idmap_count(predicates);
    PgBandFrontier *page;
    if (!n || np>=lengthof(page->members) || need>(lengthof(page->members)-np)/(size_t)n)
        return NULL;
    page=palloc0_object(PgBandFrontier);
    BandKey *key=&page->key;
    key->generation=generation;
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
    bool hit=false;
    SpinLockAcquire(&shared->lock);
    int best=-1;
    for (int i=0;i<BAND_FRONTIER_SLOTS;i++) {
        BandSlot *slot=&shared->slots[i];
        if (!slot->page.count || slot->page.key.need<page->key.need) continue;
        if (!band_key_same_scope(&page->key,&slot->page.key)) continue;
        if (memcmp(page->members,slot->page.members,np*sizeof(BandMember))!=0) continue;
        if (best<0 || slot->page.key.need<shared->slots[best].page.key.need) best=i;
    }
    if (best>=0) {
        shared->slots[best].lru=++shared->tick;
        memcpy(page,&shared->slots[best].page,sizeof(*page));
        hit=true;
    }
    SpinLockRelease(&shared->lock);
    if (!hit) return false;
    for (size_t i=np;i<np+page->count;i++) {
        const BandMember *m=page->members+i;
        *(uint32 *)lp_idmap_get(claims,&m->id,NULL)|=m->mask;
    }
    elog(DEBUG1,"Laplace ranked frontier: %zu claim IDs reused (need=%zu)",
         page->count,page->key.need);
    return true;
}

void lp_pg_band_publish(PgBandFrontier *page,const StandingRowVec *rows,int n)
{
    if (!page || page->count || TransactionIdIsValid(GetTopTransactionIdIfAny())) return;
    lp_id current;
    if (!lp_pg_read_generation_id(&current) || !lp_id_eq(&current,&page->key.generation)) return;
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
    int target=-1;
    int stale=-1;
    int oldest=0;
    for (int i=0;i<BAND_FRONTIER_SLOTS;i++) {
        BandSlot *slot=&shared->slots[i];
        if (!slot->page.count) {
            if (target<0) target=i;
            continue;
        }
        if (band_key_same_scope(&page->key,&slot->page.key) &&
            !memcmp(page->members,slot->page.members,np*sizeof(BandMember))) {
            /* Never downgrade a wider cached prefix for the same scope. */
            if (slot->page.key.need>page->key.need) {
                slot->lru=++shared->tick;
                SpinLockRelease(&shared->lock);
                return;
            }
            target=i;
            break;
        }
        if (!lp_id_eq(&slot->page.key.generation,&page->key.generation) &&
            (stale<0 || slot->lru<shared->slots[stale].lru))
            stale=i;
        if (slot->lru<shared->slots[oldest].lru) oldest=i;
    }
    if (target<0) target=(stale>=0) ? stale : oldest;
    shared->slots[target].lru=++shared->tick;
    memcpy(&shared->slots[target].page,page,sizeof(*page));
    SpinLockRelease(&shared->lock);
    elog(DEBUG1,"Laplace ranked frontier: %zu claim IDs retained in slot %d (need=%zu)",
         page->count,target,page->key.need);
}
