/* Snapshot-local GIN statistics. Reuse measurements of individual postings,
 * intersections and signed outcomes. No paths, labels, positional weights,
 * nominations, selected rows or prompts are retained. */
#include "frontier_gin_internal.h"
#include "access/parallel.h"
#include "access/transam.h"
#include "access/xact.h"
#include "miscadmin.h"
#include "utils/hsearch.h"
#include "utils/memutils.h"

typedef enum { MEMBERS, INTERSECTION, ALL_LOSS, ENDPOINT_LOSS, EMPTY_MEMBER } Measure;
typedef struct { lp_id a, b; Measure kind; } StatKey;
typedef struct { StatKey key; union { int64 n; double loss; uint64 partitions; } value; } Stat;
typedef struct {
    PgPeerScope scope;
    size_t count;
    struct { lp_id peer; int64 paths; } bins[FLEXIBLE_ARRAY_MEMBER];
} Histogram;
typedef struct {
    MemoryContext memory;
    HTAB *values;
    Oid relation, role;
    TransactionId xmin;
    FullTransactionId xmax;
    TransactionId *running;
    uint32 top_count;
    int32 sub_count;
    uint64 binding;
    const lp_id *excluded;
    int nexcluded;
    Histogram *hist;
} FrontierStats;

static FrontierStats stats;
static uint64 generation;

/* Compare the complete MVCC exclusion lists, including subtransactions.
 * A long-running ingest can span several identical reader snapshots. Its
 * eventual commit can change visibility without advancing either bound.
 * Preserve array order: a different order costs a miss, never a false hit.
 * Local writers, recovery, overflow, SSI and parallelism bypass reuse. */
static bool current_stats(Oid rel)
{
    Snapshot s=GetActiveSnapshot();
    if (!s || s->snapshot_type!=SNAPSHOT_MVCC || s->takenDuringRecovery ||
        s->subxcnt<0 || s->suboverflowed || !TransactionIdIsNormal(s->xmax) ||
        TransactionIdIsValid(GetTopTransactionIdIfAny()) || IsolationIsSerializable() ||
        IsInParallelMode() || IsParallelWorker() || GinFuzzySearchLimit) return false;
    FullTransactionId xmax=FullTransactionIdFromAllowableAt(ReadNextFullTransactionId(),s->xmax);
    elog(DEBUG2,"Laplace measurement snapshot: xmin=%u xmax=" UINT64_FORMAT " completion=" UINT64_FORMAT,
         s->xmin,U64FromFullTransactionId(xmax),s->snapXactCompletionCount);
    Oid role=GetUserId();
    uint64 binding=lp_pg_binding_generation();
    Size top=(Size)s->xcnt*sizeof(TransactionId), sub=(Size)s->subxcnt*sizeof(TransactionId);
    if (top+sub>Min((Size)work_mem*1024,MaxAllocSize)) return false;
    if (stats.values && stats.relation==rel && stats.role==role && stats.binding==binding &&
        stats.xmin==s->xmin && FullTransactionIdEquals(stats.xmax,xmax) &&
        stats.top_count==s->xcnt && stats.sub_count==s->subxcnt &&
        (!top || !memcmp(stats.running,s->xip,top)) &&
        (!sub || !memcmp(stats.running+s->xcnt,s->subxip,sub)) &&
        MemoryContextMemAllocated(stats.memory,true)<=(Size)work_mem*1024) return true;
    if (stats.memory) MemoryContextDelete(stats.memory);
    generation++;
    stats=(FrontierStats){.relation=rel,.role=role,.binding=binding,.xmin=s->xmin,.xmax=xmax};
    stats.memory=AllocSetContextCreate(TopMemoryContext,"Laplace frontier statistics",ALLOCSET_SMALL_SIZES);
    stats.top_count=s->xcnt;
    stats.sub_count=s->subxcnt;
    if (top+sub) {
        stats.running=MemoryContextAlloc(stats.memory,top+sub);
        if (top) memcpy(stats.running,s->xip,top);
        if (sub) memcpy(stats.running+s->xcnt,s->subxip,sub);
    }
    HASHCTL ctl={.keysize=sizeof(StatKey),.entrysize=sizeof(Stat),.hcxt=stats.memory};
    stats.values=hash_create("Laplace measured postings",1,&ctl,HASH_ELEM|HASH_CONTEXT|HASH_BLOBS);
    return true;
}

/* Retain just the most recent complete histogram in the same visibility
 * context as posting facts. Pagination, labels and ranking are downstream
 * and never cached. Copy in scan order to preserve floating point reduction. */
bool lp_pg_peer_counts_read(PgPeerScope *scope,lp_idmap *counts)
{
    if (!current_stats(lp_pg_relation("physicality"))) return false;
    const Histogram *h=stats.hist;
    if (!h || h->scope.ceiling!=scope->ceiling || h->scope.radius!=scope->radius ||
        h->scope.budget!=scope->budget ||
        !lp_id_eq(&h->scope.target,&scope->target)) return false;
    for (size_t i=0;i<h->count;i++) {
        CHECK_FOR_INTERRUPTS();
        PgPeerCount *p=lp_idmap_get(counts,&h->bins[i].peer,NULL);
        *p=(PgPeerCount){.paths=h->bins[i].paths};
    }
    *scope=h->scope;
    return true;
}

void lp_pg_peer_counts_store(const PgPeerScope *scope,lp_idmap *counts)
{
    size_t n=lp_idmap_count(counts);
    if (!current_stats(lp_pg_relation("physicality"))) return;
    if (stats.hist) { pfree(stats.hist); stats.hist=NULL; }
    Size bytes=add_size(offsetof(Histogram,bins),mul_size(n,sizeof(stats.hist->bins[0])));
    if (bytes>MaxAllocSize || bytes+MemoryContextMemAllocated(stats.memory,true)>(Size)work_mem*1024) return;
    Histogram *h=MemoryContextAlloc(stats.memory,bytes);
    h->scope=*scope;
    h->count=n;
    for (size_t i=0;i<n;i++) {
        CHECK_FOR_INTERRUPTS();
        h->bins[i].peer=*lp_idmap_key(counts,i);
        h->bins[i].paths=((const PgPeerCount *)lp_idmap_at(counts,i))->paths;
    }
    stats.hist=h;
}

static Stat *measure(Measure kind,const lp_id *a,const lp_id *b,HASHACTION action)
{
    StatKey key={.a=*a,.kind=kind};
    if (b) {
        if (kind==INTERSECTION && lp_id_cmp(a,b)>0) { key.a=*b; key.b=*a; }
        else key.b=*b;
    }
    return hash_search(stats.values,&key,action,NULL);
}

/* A path may belong to a parent at an unexpected tier. Only an exact
 * member-key miss in this partition can omit the lookup. Never publish
 * misses from a partial index, a pending hit or an inconclusive descent.
 * One partition bitmap per ID stores no paths, testimony or visibility
 * decisions. The lookup still checks the current pending list first. */
void lp_pg_gin_entry_batch(Relation index,int column,const lp_id *sorted,size_t count,
                            PgGinEntryBatch *batch)
{
    if (count>frontier_window_ids() || column<1 || column>index->rd_index->indnkeyatts ||
        RelationGetIndexPredicate(index)!=NIL) return;
    Oid table=index->rd_index->indrelid;
    if (index->rd_index->indkey.values[column-1]!=get_attnum(table,"path")) return;
    const Oid *parts=NULL;
    int n=lp_pg_canonical_partitions("physicality",&parts,NULL,NULL,NULL);
    if (n<=0 || (size_t)n>sizeof(batch->partition)*CHAR_BIT) return;
    int p=0;
    while (p<n && parts[p]!=table) p++;
    if (p==n || !current_stats(lp_pg_relation("physicality"))) return;
    batch->partition=UINT64_C(1)<<p;
    batch->binding=stats.binding;
    batch->ids=palloc_array(lp_id,count);
    for (size_t i=0;i<count;i++) {
        CHECK_FOR_INTERRUPTS();
        Stat *hit=measure(EMPTY_MEMBER,sorted+i,NULL,HASH_FIND);
        if (!hit || !(hit->value.partitions & batch->partition))
            batch->ids[batch->count++]=sorted[i];
    }
    batch->absent=palloc0_array(bool,batch->count);
    elog(DEBUG1,"Laplace GIN absence %s: %zu/%zu member keys to scan",
         RelationGetRelationName(index),batch->count,count);
}

void lp_pg_gin_entry_finish(PgGinEntryBatch *batch,bool complete)
{
    if (!batch->ids) return;
    if (complete && stats.binding==batch->binding && lp_pg_binding_generation()==batch->binding) {
        for (size_t i=0;i<batch->count;i++) {
            CHECK_FOR_INTERRUPTS();
            if (!batch->absent[i]) continue;
            Stat *hit=measure(EMPTY_MEMBER,batch->ids+i,NULL,HASH_FIND);
            if (!hit) {
                if (MemoryContextMemAllocated(stats.memory,true)>=(Size)work_mem*1024) break;
                hit=measure(EMPTY_MEMBER,batch->ids+i,NULL,HASH_ENTER);
                hit->value.partitions=0;
            }
            hit->value.partitions|=batch->partition;
        }
    }
    pfree(batch->absent);
    pfree(batch->ids);
}

/* Reduce misses through the very same partition walk. A missing pair
 * needs both per-partition degrees even if the global degrees are known.
 * The normalizing population is always refreshed from the live relations. */
int64 lp_pg_member_counts(Oid phys,const lp_id *ids,int n,int64 *df,const lp_id *variants,
                          int nv,int64 *variant_df,SalPair *pairs,int npairs)
{
    if (nv || !n || !current_stats(phys))
        return lp_pg_count_members_uncached(phys,ids,n,df,variants,nv,variant_df,pairs,npairs);
    int *slot=palloc_array(int,n);
    int *pair_slot=palloc_array(int,npairs);
    lp_id *remaining=palloc_array(lp_id,n);
    int64 *counts=palloc0_array(int64,n);
    SalPair *needed=palloc_array(SalPair,npairs);
    int m=0,k=0;
    for (int i=0;i<n;i++) {
        CHECK_FOR_INTERRUPTS();
        Stat *hit=measure(MEMBERS,ids+i,NULL,HASH_FIND);
        slot[i]=hit ? -1 : 0;
        if (hit) counts[i]=hit->value.n;
    }
    for (int i=0;i<npairs;i++) {
        CHECK_FOR_INTERRUPTS();
        int a=pairs[i].ua,b=pairs[i].ub;
        Stat *hit=measure(INTERSECTION,ids+a,ids+b,HASH_FIND);
        if (hit) {
            pairs[i].co+=hit->value.n;
            pair_slot[i]=-1;
        } else {
            slot[a]=slot[b]=0;
            pair_slot[i]=k++;
        }
    }
    for (int i=0;i<n;i++) {
        CHECK_FOR_INTERRUPTS();
        if (slot[i]<0) df[i]+=counts[i];
        else {
            remaining[m]=ids[i];
            counts[m]=0;
            slot[i]=m++;
        }
    }
    for (int i=0;i<npairs;i++) if (pair_slot[i]>=0)
        needed[pair_slot[i]]=(SalPair){slot[pairs[i].ua],slot[pairs[i].ub],0,pairs[i].stored};
    int64 total=lp_pg_count_members_uncached(phys,remaining,m,counts,NULL,0,NULL,needed,k);
    /* Publish only completed measurements. Errors and cancellation leave
     * no partial count. Do not exceed the backend's working memory budget. */
    for (int i=0;i<n;i++) if (slot[i]>=0) {
        CHECK_FOR_INTERRUPTS();
        int64 count=counts[slot[i]];
        df[i]+=count;
        if (MemoryContextMemAllocated(stats.memory,true)<(Size)work_mem*1024)
            measure(MEMBERS,ids+i,NULL,HASH_ENTER)->value.n=count;
    }
    for (int i=0;i<npairs;i++) if (pair_slot[i]>=0) {
        CHECK_FOR_INTERRUPTS();
        int64 count=needed[pair_slot[i]].co;
        pairs[i].co+=count;
        if (MemoryContextMemAllocated(stats.memory,true)<(Size)work_mem*1024)
            measure(INTERSECTION,ids+pairs[i].ua,ids+pairs[i].ub,HASH_ENTER)->value.n=count;
    }
    elog(DEBUG1,"Laplace posting statistics: %d/%d keys and %d/%d pairs scanned",m,n,k,npairs);
    pfree(needed); pfree(counts); pfree(remaining); pfree(pair_slot); pfree(slot);
    return total;
}

void lp_pg_salience_loss(Oid phys,const lp_id *ids,int n,const int64 *df,
                         const lp_id *scope,int nscope,const lp_id *exclude,int nexclude,
                         bool endpoints,double *contrast)
{
    /* Scoped testimony always goes through its authorization walk. The
     * unscoped policy key compares every excluded predicate byte-for-byte. */
    Size len=(Size)nexclude*sizeof(lp_id);
    if (scope || nscope || !n || !current_stats(phys) || len>(Size)work_mem*1024 ||
        (nexclude && stats.excluded && (stats.nexcluded!=nexclude || memcmp(stats.excluded,exclude,len)))) {
        lp_pg_loss_uncached(phys,ids,n,df,scope,nscope,exclude,nexclude,endpoints,contrast);
        return;
    }
    if (nexclude && !stats.excluded) {
        lp_id *copy=MemoryContextAlloc(stats.memory,len);
        memcpy(copy,exclude,len);
        stats.nexcluded=nexclude;
        stats.excluded=copy;
    }
    Measure kind=endpoints ? ENDPOINT_LOSS : ALL_LOSS;
    lp_id policy={{0}};
    policy.b[0]=nexclude!=0;
    int64 *missing=palloc0_array(int64,n);
    int m=0;
    for (int i=0;i<n;i++) {
        CHECK_FOR_INTERRUPTS();
        if (!df[i]) continue;
        Stat *hit=measure(kind,ids+i,&policy,HASH_FIND);
        if (hit) contrast[i]=hit->value.loss;
        else { missing[i]=df[i]; m++; }
    }
    if (m) {
        double *computed=palloc0_array(double,n);
        uint64 initial=generation;
        lp_pg_loss_uncached(phys,ids,n,missing,NULL,0,exclude,nexclude,endpoints,computed);
        for (int i=0;i<n;i++) if (missing[i]) {
            CHECK_FOR_INTERRUPTS();
            contrast[i]=computed[i];
            if (generation==initial && MemoryContextMemAllocated(stats.memory,true)<(Size)work_mem*1024)
                measure(kind,ids+i,&policy,HASH_ENTER)->value.loss=computed[i];
        }
        pfree(computed);
    }
    elog(DEBUG1,"Laplace loss statistics: %d/%d keys scanned",m,n);
    pfree(missing);
}
