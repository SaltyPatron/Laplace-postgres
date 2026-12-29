/* Batch the random entry reads of a sorted set at each GIN level.
 * For an ordinary member union also consume the inline postings while the
 * exact leaf is locked. Counts retain the per-key lists separately until
 * MVCC verification. A split that invalidates any routed range forces
 * a complete access-method rescan. Other callers only request read-ahead. */
#include "frontier_gin_internal.h"
#include "storage/read_stream.h"
#include "utils/spccache.h"

typedef struct {
    BlockNumber block;
    uint32 begin, end;
} EntryRange;

typedef struct {
    EntryRange *items;
    size_t cursor, count;
} EntryLevel;

/* No locks or further I/O in the PG18 AIO batching callback. */
static BlockNumber entry_block(ReadStream *stream,void *state,void *data)
{
    EntryLevel *level=state;
    return level->cursor<level->count ? level->items[level->cursor++].block : InvalidBlockNumber;
}

static bool read_role(GinState *gin,int column,const lp_id *ids,size_t count,uint8 role,PgGinUnion *out)
{
    EntryLevel level={.items=palloc_array(EntryRange,count),.count=1};
    EntryRange *children=palloc_array(EntryRange,count);
    level.items[0]=(EntryRange){GIN_ROOT_BLKNO,0,(uint32)count};
    Datum key=lp_pg_gin_path_key(ids,role);
    uint8 *bytes=(uint8 *)VARDATA(DatumGetByteaP(key));
    GinBtreeData tree;
    ginPrepareEntryScan(&tree,(OffsetNumber)column,key,GIN_CAT_NORM_KEY,gin);
    bool complete=true;
    uint64 blocks=0;
    while (level.count) {
        size_t n=0;
        ReadStream *reads=read_stream_begin_relation(READ_STREAM_FULL|READ_STREAM_USE_BATCHING,
                            NULL,gin->index,MAIN_FORKNUM,entry_block,&level,0);
        for (size_t i=0;i<level.count;i++) {
            CHECK_FOR_INTERRUPTS();
            Buffer buf=read_stream_next_buffer(reads,NULL);
            if (!BufferIsValid(buf)) ereport(ERROR,(errmsg("short GIN entry read stream")));
            blocks++;
            const EntryRange *range=level.items+i;
            LockBuffer(buf,GIN_SHARE);
            Page page=BufferGetPage(buf);
            bool leaf=GinPageIsLeaf(page);
            if (GinPageIsDeleted(page) || GinPageIsData(page) || GinPageIsList(page) ||
                PageGetMaxOffsetNumber(page)<FirstOffsetNumber) {
                if (out) complete=false;
            } else if (!leaf || out) {
                GinBtreeStack parent={.blkno=range->block,.buffer=buf};
                for (uint32 j=range->begin;j<range->end;j++) {
                    CHECK_FOR_INTERRUPTS();
                    memcpy(bytes+1,ids[j].b,sizeof(lp_id));
                    /* Downlinks only move right on split. Never certify
                     * absence from a leaf whose high key no longer covers
                     * this range. The caller discards the partial bitmap. */
                    if (!GinPageRightMost(page) && tree.isMoveRight(&tree,page)) {
                        if (out) complete=false;
                        break;
                    }
                    if (leaf) {
                        if (!tree.findItem(&tree,&parent)) {
                            if (out->absent) out->absent[j]=true;
                            continue;
                        }
                        IndexTuple t=(IndexTuple)PageGetItem(page,PageGetItemId(page,parent.off));
                        if (out->postings) {
                            PgGinPosting *posting=out->postings+j;
                            if (GinIsPostingTree(t)) posting->root=GinGetPostingTree(t);
                            else if (GinGetNPosting(t))
                                posting->items=ginReadTuple(gin,(OffsetNumber)column,t,&posting->n);
                        } else if (GinIsPostingTree(t)) {
                            /* Read large posting trees after releasing the
                             * entry page. Retain the key, never a page pointer. */
                            out->trees[out->ntrees++]=ids[j];
                        } else if (GinGetNPosting(t)) {
                            int ntids=0;
                            ItemPointer tids=ginReadTuple(gin,(OffsetNumber)column,t,&ntids);
                            tbm_add_tuples(out->bitmap,tids,ntids,false);
                            out->nominated+=ntids;
                            pfree(tids);
                        }
                        continue;
                    }
                    BlockNumber child=tree.findChildPage(&tree,&parent);
                    if (n && children[n-1].block==child && children[n-1].end==j)
                        children[n-1].end++;
                    else children[n++]=(EntryRange){child,j,j+1};
                }
            }
            UnlockReleaseBuffer(buf);
        }
        read_stream_end(reads);
        if (!complete) break;
        EntryRange *used=level.items;
        level=(EntryLevel){.items=children,.count=n};
        children=used;
    }
    elog(DEBUG1,"Laplace GIN stream %s role=%u keys=%zu blocks=" UINT64_FORMAT,
         RelationGetRelationName(gin->index),role,count,blocks);
    pfree(DatumGetPointer(key));
    pfree(level.items);
    pfree(children);
    return complete;
}

bool lp_pg_gin_union_leaves(GinState *gin,int column,const lp_id *ids,size_t count,PgGinUnion *out)
{
    return read_role(gin,column,ids,count,PATH_MEMBER,out);
}

/* The masked reader keeps a separate pending list per input and role.
 * Route the distinct keys in byte order, then return ownership of each
 * list in the original order. On a concurrent split discard the entire
 * partial traversal before the caller uses the ordinary GIN descent. */
typedef struct { lp_id id; size_t index; } RoleOrdinal;

static int compare_role_id(const void *a,const void *b)
{
    const RoleOrdinal *x=a,*y=b;
    return lp_id_cmp(&x->id,&y->id);
}

bool lp_pg_gin_role_postings(GinState *gin,int column,const lp_id *ids,size_t count,
                             uint8 role,PgGinPosting *postings)
{
    if (!count) return true;
    RoleOrdinal *order=palloc_array(RoleOrdinal,count);
    lp_id *keys=palloc_array(lp_id,count);
    PgGinPosting *sorted=palloc0_array(PgGinPosting,count);
    for (size_t i=0;i<count;i++) order[i]=(RoleOrdinal){ids[i],i};
    lp_sort(order,count,sizeof *order,compare_role_id);
    for (size_t i=0;i<count;i++) {
        keys[i]=order[i].id;
        sorted[i].root=InvalidBlockNumber;
    }
    PgGinUnion read={.postings=sorted};
    bool complete=read_role(gin,column,keys,count,role,&read);
    for (size_t i=0;i<count;i++) {
        CHECK_FOR_INTERRUPTS();
        if (complete) postings[order[i].index]=sorted[i];
        else if (sorted[i].items) pfree(sorted[i].items);
    }
    pfree(sorted);
    pfree(keys);
    pfree(order);
    return complete;
}

void lp_pg_gin_read_entries(Relation index,int column,const lp_id *ids,size_t count,int endpoint)
{
    if (!count || get_tablespace_io_concurrency(index->rd_rel->reltablespace)<=1) return;
    MemoryContext ctx=AllocSetContextCreate(CurrentMemoryContext,"GIN entry read batches",
                                             ALLOCSET_DEFAULT_SIZES);
    MemoryContext old=MemoryContextSwitchTo(ctx);
    GinState gin;
    initGinState(&gin,index);
    if (!endpoint) read_role(&gin,column,ids,count,PATH_MEMBER,NULL);
    if (endpoint&1) read_role(&gin,column,ids,count,PATH_FIRST,NULL);
    if (endpoint&2) read_role(&gin,column,ids,count,PATH_LAST,NULL);
    MemoryContextSwitchTo(old);
    MemoryContextDelete(ctx);
}
