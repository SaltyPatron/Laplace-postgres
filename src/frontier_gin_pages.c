/* Read posting trees in level order for exact, unbounded member counts.
 * Only follow downlinks copied under the parent lock. The sibling links
 * certify that each level is complete, never supply an unlocked descent.
 * Vacuum marks deleted pages until older readers are gone. A deletion,
 * unrepresented split or over-budget level replays the entire affected
 * key through the ordinary GIN cursor, discarding its partial reduction. */
#include "frontier_gin_internal.h"
#include "storage/read_stream.h"

typedef struct {
    BlockNumber block;
    uint32 key;
} PostingPage;

typedef struct {
    PostingPage *pages;
    size_t n, cursor, capacity;
} PostingLevel;

static BlockNumber next_downlink(ReadStream *stream,void *context,void *data)
{
    PostingLevel *l=context;
    return l->cursor<l->n ? l->pages[l->cursor++].block : InvalidBlockNumber;
}

static bool append_children(PostingLevel *children,Page page,uint32 key,size_t limit)
{
    OffsetNumber n=GinPageGetOpaque(page)->maxoff;
    if (!n || n>GinDataPageMaxDataSize/sizeof(PostingItem) || n>limit-children->n)
        return false;
    size_t need=children->n+n;
    if (need>children->capacity) {
        children->capacity=Min(limit,Max(need,children->capacity*2));
        children->pages=repalloc_array(children->pages,PostingPage,children->capacity);
    }
    for (OffsetNumber i=FirstOffsetNumber;i<=n;i++) {
        BlockNumber b=PostingItemGetBlockNumber(GinDataPageGetPostingItem(page,i));
        if (!BlockNumberIsValid(b)) return false;
        children->pages[children->n++]=(PostingPage){b,key};
    }
    return true;
}

void lp_pg_gin_measure_trees(Relation index,PgGinPosting *entries,size_t count,
                             PgGinMeasureLeaf measure,void *ctx)
{
    size_t n=0;
    for (size_t i=0;i<count;i++) n+=entries[i].streamed;
    if (!n) return;
    /* The other half of work_mem covers detached entry lists. Both
     * levels are bounded independently, including on very large trees. */
    size_t limit=Min(MaxAllocSize,(size_t)work_mem*1024/4)/sizeof(PostingPage);
    if (n>limit) {
        for (size_t i=0;i<count;i++) entries[i].streamed=false;
        return;
    }
    PostingLevel current={.pages=palloc_array(PostingPage,n),.capacity=n};
    PostingLevel next={.pages=palloc_array(PostingPage,n),.capacity=n};
    for (size_t i=0;i<count;i++) if (entries[i].streamed)
        current.pages[current.n++]=(PostingPage){entries[i].root,(uint32)i};
    GinPostingList *scratch=palloc(GinDataPageMaxDataSize);
    uint64 visited=0,leaves=0,discarded=0;
    while (current.n) {
        ReadStream *reads=read_stream_begin_relation(READ_STREAM_FULL|READ_STREAM_USE_BATCHING,
                          NULL,index,MAIN_FORKNUM,next_downlink,&current,0);
        for (size_t i=0;i<current.n;i++) {
            CHECK_FOR_INTERRUPTS();
            Buffer buf=read_stream_next_buffer(reads,NULL);
            if (!BufferIsValid(buf)) elog(ERROR,"short GIN posting read stream");
            uint32 k=current.pages[i].key;
            PgGinPosting *tree=entries+k;
            visited++;
            if (!tree->streamed) { ReleaseBuffer(buf); continue; }
            BlockNumber sibling=i+1<current.n && current.pages[i+1].key==k ?
                                current.pages[i+1].block : InvalidBlockNumber;
            BlockNumber hi=InvalidBlockNumber;
            Size bytes=0;
            LockBuffer(buf,GIN_SHARE);
            Page page=BufferGetPage(buf);
            if (!GinPageIsData(page) || GinPageIsDeleted(page) ||
                GinPageGetOpaque(page)->rightlink!=sibling) {
                tree->streamed=false;
            } else if (!GinPageIsLeaf(page)) {
                tree->streamed=append_children(&next,page,k,limit);
            } else if (!GinPageIsCompressed(page)) {
                tree->streamed=false;
            } else {
                leaves++;
                bytes=GinDataLeafPageGetPostingListSize(page);
                if (bytes>GinDataPageMaxDataSize) elog(ERROR,"invalid GIN posting leaf length");
                if (bytes) memcpy(scratch,GinDataLeafPageGetPostingList(page),bytes);
                if (!GinPageRightMost(page))
                    hi=GinItemPointerGetBlockNumber(GinDataPageGetRightBound(page));
            }
            UnlockReleaseBuffer(buf);
            /* Never open the VM or fetch a heap tuple under a GIN lock.
             * The last page has no upper fence. Its last segment must
             * use exact per-TID visibility. */
            if (!tree->streamed) discarded++;
            else if (bytes) tree->measured+=measure(ctx,scratch,bytes,hi,tree->series);
        }
        read_stream_end(reads);
        PostingLevel used=current;
        current=next;
        next=used;
        next.n=next.cursor=0;
    }
    elog(DEBUG1,"Laplace posting pages %s trees=%zu reads=" UINT64_FORMAT
         " leaves=" UINT64_FORMAT " replayed=" UINT64_FORMAT,
         RelationGetRelationName(index),n,visited,leaves,discarded);
    pfree(scratch);
    pfree(current.pages);
    pfree(next.pages);
}
