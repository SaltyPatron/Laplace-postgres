/* Batch the random entry reads of a sorted set at each GIN level.
 * The downlinks are read-ahead hints only. A concurrent split can change
 * them. GIN still probes every key under the caller's snapshot and owns the
 * pending list, posting trees, predicate locks and exact bitmap rechecks. */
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

static void read_role(GinState *gin,int column,const lp_id *ids,size_t count,uint8 role)
{
    EntryLevel level={.items=palloc_array(EntryRange,count),.count=1};
    EntryRange *children=palloc_array(EntryRange,count);
    level.items[0]=(EntryRange){GIN_ROOT_BLKNO,0,(uint32)count};
    Datum key=lp_pg_gin_path_key(ids,role);
    uint8 *bytes=(uint8 *)VARDATA(DatumGetByteaP(key));
    GinBtreeData tree;
    ginPrepareEntryScan(&tree,(OffsetNumber)column,key,GIN_CAT_NORM_KEY,gin);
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
            if (!GinPageIsLeaf(page) && !GinPageIsDeleted(page) && !GinPageIsData(page) &&
                !GinPageIsList(page) && PageGetMaxOffsetNumber(page)>=FirstOffsetNumber) {
                GinBtreeStack parent={.blkno=range->block,.buffer=buf};
                for (uint32 j=range->begin;j<range->end;j++) {
                    CHECK_FOR_INTERRUPTS();
                    memcpy(bytes+1,ids[j].b,sizeof(lp_id));
                    if (!GinPageRightMost(page) && tree.isMoveRight(&tree,page)) break;
                    BlockNumber child=tree.findChildPage(&tree,&parent);
                    if (n && children[n-1].block==child && children[n-1].end==j)
                        children[n-1].end++;
                    else children[n++]=(EntryRange){child,j,j+1};
                }
            }
            UnlockReleaseBuffer(buf);
        }
        read_stream_end(reads);
        EntryRange *used=level.items;
        level=(EntryLevel){.items=children,.count=n};
        children=used;
    }
    elog(DEBUG1,"Laplace GIN stream %s role=%u keys=%zu blocks=" UINT64_FORMAT,
         RelationGetRelationName(gin->index),role,count,blocks);
    pfree(DatumGetPointer(key));
    pfree(level.items);
    pfree(children);
}

void lp_pg_gin_read_entries(Relation index,int column,const lp_id *ids,size_t count,int endpoint)
{
    if (!count || get_tablespace_io_concurrency(index->rd_rel->reltablespace)<=1) return;
    MemoryContext ctx=AllocSetContextCreate(CurrentMemoryContext,"GIN entry read batches",
                                             ALLOCSET_DEFAULT_SIZES);
    MemoryContext old=MemoryContextSwitchTo(ctx);
    GinState gin;
    initGinState(&gin,index);
    if (!endpoint) read_role(&gin,column,ids,count,PATH_MEMBER);
    if (endpoint&1) read_role(&gin,column,ids,count,PATH_FIRST);
    if (endpoint&2) read_role(&gin,column,ids,count,PATH_LAST);
    MemoryContextSwitchTo(old);
    MemoryContextDelete(ctx);
}
