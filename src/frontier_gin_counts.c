/* Each count is for one ID or an intersection of two distinct IDs.
 * Strategy 7 uses path membership keys for ALL inputs. Let the access
 * method merge pending, inline and posting-tree entries and deduplicate
 * TIDs. Page predictions and planner row counts are not evidence. */
#include "frontier_gin_internal.h"
#include "lib/binaryheap.h"
#include "port/pg_bitutils.h"
#include "frontier_visibility.h"
#include "access/xact.h"
#include "portability/instr_time.h"
#include "storage/read_stream.h"
#include "access/heapam.h"

/* A single posting list is already ordered by heap TID. Avoid building a
 * large bitmap just to count it. Collect pending TIDs first, then merge
 * them with the inline list or every leaf of the posting tree. Cleanup
 * can move an item between those reads, so count each TID only once. */
typedef lp_vec(ItemPointerData) Pending;
typedef struct {
    Relation table;
    Snapshot snap;
    PgVisibilityPins vm;
    BlockNumber vm_blk;
    bool vm_all_vis;
    IndexFetchTableData *fetch;
    TupleTableSlot *slot;
} PostingVis;

typedef struct PostingBatch PostingBatch;
typedef struct {
    PostingVis *vis;
    Pending *pending;
    size_t next;
    int64 count;
    int64 limit;
    PostingBatch *batch;
} PostingCount;

typedef struct { ItemPointerData tid; uint32 key; } PostingCheck;
struct PostingBatch {
    PostingCount *keys;
    PostingCheck *checks;
    size_t n,capacity,cursor;
    uint64 requests,pages,tuples;
    bool heap;
};

static void posting_vis_end(PostingVis *vis)
{
    if (vis->slot) { ExecDropSingleTupleTableSlot(vis->slot); vis->slot = NULL; }
    if (vis->fetch) { table_index_fetch_end(vis->fetch); vis->fetch = NULL; }
    lp_pg_vm_end(&vis->vm);
    vis->vm_blk = InvalidBlockNumber;
    vis->vm_all_vis = false;
}

static int tid_order(const void *a, const void *b)
{
    return ginCompareItemPointers((ItemPointer)a,(ItemPointer)b);
}

typedef struct {
    OffsetNumber column;
    int16 bit;
    bool any_bit;
    int endpoint;
    lp_idmap *partners;
    uint8 partner_role;
    Pending tids;
} PendingMask;

static bool pending_members(GinState *gin, int col, lp_idmap *wanted, Pending *entries,
                            PendingMask *mask, PgGinUnion *out)
{
    Relation index=gin->index;
    Buffer buf=ReadBuffer(index,GIN_METAPAGE_BLKNO);
    LockBuffer(buf,GIN_SHARE);
    BlockNumber blk=GinPageGetMeta(BufferGetPage(buf))->head;
    while (BlockNumberIsValid(blk)) {
        CHECK_FOR_INTERRUPTS();
        Buffer next=ReadBuffer(index,blk);
        LockBuffer(next,GIN_SHARE);
        UnlockReleaseBuffer(buf);
        buf=next;
        Page page=BufferGetPage(buf);
        if (GinPageIsDeleted(page)) {
            UnlockReleaseBuffer(buf);
            return false;
        }
        OffsetNumber end=PageGetMaxOffsetNumber(page);
        for (OffsetNumber i=FirstOffsetNumber;i<=end;i++) {
            IndexTuple t=(IndexTuple)PageGetItem(page,PageGetItemId(page,i));
            OffsetNumber att = gintuple_get_attrnum(gin,t);
            if (att != (OffsetNumber)col && (!mask || att != mask->column)) continue;
            GinNullCategory cat=GIN_CAT_NORM_KEY;
            Datum key=gintuple_get_key(gin,t,&cat);
            if (mask && att == mask->column) {
                if (cat == GIN_CAT_NORM_KEY && (mask->any_bit || DatumGetInt16(key) == mask->bit)
                    && (!mask->tids.n || !ItemPointerEquals(mask->tids.v + mask->tids.n - 1, &t->t_tid)))
                    lp_push(&mask->tids, t->t_tid);
                continue;
            }
            if (cat!=GIN_CAT_NORM_KEY || VARSIZE_ANY_EXHDR(key)!=1+sizeof(lp_id)) continue;
            const uint8 *b=(const uint8 *)VARDATA_ANY(key);
            int endpoint=mask ? mask->endpoint : 0;
            bool other=mask && mask->partners && b[0]==mask->partner_role;
            if (!other && (endpoint ? (b[0]!=PATH_FIRST && b[0]!=PATH_LAST) || !(endpoint & b[0])
                                    : b[0]!=PATH_MEMBER)) continue;
            lp_id id;
            memcpy(&id,b+1,sizeof(id));
            int64 at=lp_idmap_find(other?mask->partners:wanted,&id);
            if (at<0) continue;
            if (other) at+=lp_idmap_count(wanted)*(endpoint==3 ? 2 : 1);
            else if (endpoint==3 && b[0]==PATH_LAST) at+=lp_idmap_count(wanted);
            if (out) {
                tbm_add_tuples(out->bitmap,&t->t_tid,1,false);
                out->nominated++;
            } else lp_push(entries+at,t->t_tid);
        }
        blk=GinPageGetOpaque(page)->rightlink;
    }
    UnlockReleaseBuffer(buf);
    return true;
}

static inline bool posting_all_visible(PostingVis *vis, ItemPointer tid)
{
    BlockNumber blk = ItemPointerGetBlockNumber(tid);
    if (blk != vis->vm_blk) {
        vis->vm_blk = blk;
        vis->vm_all_vis = lp_pg_vm_visible(vis->table, blk, &vis->vm);
    }
    return vis->vm_all_vis;
}

static inline bool posting_visible(PostingVis *vis, ItemPointer tid)
{
    if (posting_all_visible(vis,tid)) return true;
    if (!vis->fetch) {
        vis->fetch = table_index_fetch_begin(vis->table);
        vis->slot = table_slot_create(vis->table, NULL);
    }
    bool call_again = false;
    bool ok = table_index_fetch_tuple(vis->fetch, tid, vis->snap, vis->slot, &call_again, NULL);
    if (ok) ExecClearTuple(vis->slot);
    return ok;
}

/* Read each requested heap block once per window. Reuse a TID's MVCC
 * decision across keys only within this relation and active snapshot.
 * Keep the table AM's HOT-chain and snapshot checks for non-VM pages. */
static BlockNumber next_heap_block(ReadStream *stream,void *context,void *data)
{
    PostingBatch *b=context;
    if (b->cursor==b->n) return InvalidBlockNumber;
    BlockNumber block=ItemPointerGetBlockNumber(&b->checks[b->cursor].tid);
    do { b->cursor++; } while (b->cursor<b->n &&
        ItemPointerGetBlockNumber(&b->checks[b->cursor].tid)==block);
    return block;
}

static int check_order(const void *a,const void *b)
{
    return tid_order(&((const PostingCheck *)a)->tid,&((const PostingCheck *)b)->tid);
}

static void flush_posting_checks(PostingBatch *b)
{
    if (!b->n) return;
    PostingVis *vis=b->keys[b->checks[0].key].vis;
    b->requests+=b->n;
    b->cursor=0;
    lp_sort(b->checks,b->n,sizeof(PostingCheck),check_order);
    ReadStream *stream=read_stream_begin_relation(READ_STREAM_FULL|READ_STREAM_USE_BATCHING,
                         NULL,vis->table,MAIN_FORKNUM,next_heap_block,b,0);
    for (size_t i=0;i<b->n;) {
        CHECK_FOR_INTERRUPTS();
        BlockNumber block=ItemPointerGetBlockNumber(&b->checks[i].tid);
        Buffer buf=read_stream_next_buffer(stream,NULL);
        if (!BufferIsValid(buf) || BufferGetBlockNumber(buf)!=block)
            elog(ERROR,"unexpected posting visibility heap block");
        b->pages++;
        LockBuffer(buf,BUFFER_LOCK_SHARE);
        do {
            ItemPointer tid=&b->checks[i].tid;
            /* HOT lookup can change the TID to the visible successor.
             * Preserve the index TID for the grouped fan-out below. */
            ItemPointerData probe=*tid;
            HeapTupleData tuple;
            bool visible=heap_hot_search_buffer(&probe,vis->table,buf,vis->snap,&tuple,NULL,true);
            b->tuples++;
            do {
                if (visible) b->keys[b->checks[i].key].count++;
                i++;
            } while (i<b->n && ItemPointerEquals(tid,&b->checks[i].tid));
        } while (i<b->n && ItemPointerGetBlockNumber(&b->checks[i].tid)==block);
        UnlockReleaseBuffer(buf);
    }
    read_stream_end(stream);
    b->n=0;
}

static inline bool count_visible(PostingCount *c,ItemPointer tid)
{
    PostingBatch *b=c->batch;
    if (!b || !b->heap) return posting_visible(c->vis,tid);
    if (posting_all_visible(c->vis,tid)) return true;
    if (!b->checks) b->checks=palloc_array(PostingCheck,b->capacity);
    b->checks[b->n++]=(PostingCheck){*tid,(uint32)(c-b->keys)};
    if (b->n==b->capacity) flush_posting_checks(b);
    return false;
}

/* Exact MVCC proof that every heap block in [lo_blk, hi_blk] has
 * VISIBILITYMAP_ALL_VISIBLE set. Bounded to one VM page span so sparse keys
 * never scan wide VM ranges; any unverified or non-all-visible block falls
 * back to per-TID verification. */
static bool vm_range_all_visible(PostingVis *vis, BlockNumber lo_blk, BlockNumber hi_blk)
{
    if (hi_blk < lo_blk || (hi_blk - lo_blk) > LP_VM_BLOCKS_PER_PAGE)
        return false;
    vis->vm_blk = InvalidBlockNumber;
    vis->vm_all_vis = false;
    BlockNumber cur = lo_blk;
    while (cur <= hi_blk) {
        Buffer *pin = lp_pg_vm_pin(&vis->vm,cur);
        uint8 st = visibilitymap_get_status(vis->table, cur, pin);
        if (!(st & VISIBILITYMAP_ALL_VISIBLE) || !BufferIsValid(*pin))
            return false;
        BlockNumber page_idx = cur / LP_VM_BLOCKS_PER_PAGE;
        BlockNumber page_end = (page_idx + 1) * LP_VM_BLOCKS_PER_PAGE - 1;
        if (page_end < cur) page_end = InvalidBlockNumber - 1;
        BlockNumber seg_hi = hi_blk < page_end ? hi_blk : page_end;
        if (!visibilitymap_pin_ok(seg_hi, *pin))
            return false;
        const uint8 *map = (const uint8 *)PageGetContents(BufferGetPage(*pin));
        uint32 rel_lo = cur % LP_VM_BLOCKS_PER_PAGE;
        uint32 rel_hi = seg_hi % LP_VM_BLOCKS_PER_PAGE;
        uint32 b_lo = rel_lo >> 2;
        uint32 b_hi = rel_hi >> 2;
        if (b_lo == b_hi) {
            uint8 need = 0;
            for (uint32 k = (rel_lo & 3u); k <= (rel_hi & 3u); k++)
                need |= (uint8)(VISIBILITYMAP_ALL_VISIBLE << (k * BITS_PER_HEAPBLOCK));
            if ((map[b_lo] & need) != need) return false;
        } else {
            uint8 need_lo = 0;
            for (uint32 k = (rel_lo & 3u); k < 4u; k++)
                need_lo |= (uint8)(VISIBILITYMAP_ALL_VISIBLE << (k * BITS_PER_HEAPBLOCK));
            if ((map[b_lo] & need_lo) != need_lo) return false;
            uint32 b = b_lo + 1u;
            while (b + 8u <= b_hi) {
                uint64 w;
                memcpy(&w, map + b, sizeof(w));
                if ((w & UINT64_C(0x5555555555555555)) != UINT64_C(0x5555555555555555))
                    return false;
                b += 8u;
            }
            while (b < b_hi) {
                if ((map[b] & 0x55u) != 0x55u) return false;
                b++;
            }
            uint8 need_hi = 0;
            for (uint32 k = 0; k <= (rel_hi & 3u); k++)
                need_hi |= (uint8)(VISIBILITYMAP_ALL_VISIBLE << (k * BITS_PER_HEAPBLOCK));
            if ((map[b_hi] & need_hi) != need_hi) return false;
        }
        if (seg_hi == hi_blk) break;
        cur = seg_hi + 1;
    }
    return true;
}

static void merge_postings(PostingCount *c, ItemPointer items, int n)
{
    Pending *p=c->pending;
    for (int i=0;i<n;i++) {
        while (c->next<p->n && ginCompareItemPointers(p->v+c->next,items+i)<=0) {
            CHECK_FOR_INTERRUPTS();
            ItemPointer tid=p->v+c->next++;
            if (!ItemPointerEquals(tid,items+i) && count_visible(c,tid)) {
                c->count++;
                if (c->limit>0 && c->count>=c->limit) return;
            }
        }
        if (count_visible(c,items+i)) {
            c->count++;
            if (c->limit>0 && c->count>=c->limit) return;
        }
    }
}

/* For a leaf disjoint from pending TIDs, the next segment's first
 * block bounds the preceding segment. A single recently modified heap
 * page must not force per-TID visibility probes for the whole leaf.
 * Decode only runs of segments whose visibility is not proved. */
static void count_compressed(PostingCount *c, GinPostingList *seg, Size size, BlockNumber hi,
                             PgPairSeries *series)
{
    GinPostingList *end = (GinPostingList *)((char *)seg + size);
    bool all = vm_range_all_visible(c->vis, GinItemPointerGetBlockNumber(&seg->first), hi);
    if (series) lp_pg_pair_capture(series,seg,size,all);
    GinPostingList *unverified = NULL;
    while (seg < end) {
        CHECK_FOR_INTERRUPTS();
        GinPostingList *next = GinNextPostingListSegment(seg);
        BlockNumber upper = next < end ? GinItemPointerGetBlockNumber(&next->first) : hi;
        bool visible = all || vm_range_all_visible(c->vis, GinItemPointerGetBlockNumber(&seg->first), upper);
        if (visible) {
            /* The initial TID is stored in full. Each varbyte delta
             * contributes exactly one byte with its high bit clear. */
            int n=1+seg->nbytes-(int)pg_popcount_masked((const char *)seg->bytes,seg->nbytes,0x80);
            c->count += n;
            if (c->limit > 0 && c->count >= c->limit) {
                c->count = c->limit;
                return;
            }
        } else {
            if (!unverified) unverified = seg;
            if (next < end) {
                seg = next;
                continue;
            }
        }
        if (unverified) {
            GinPostingList *until = visible ? seg : next;
            int n;
            ItemPointer items = ginPostingListDecodeAllSegments(unverified,
                                     (int)((char *)until - (char *)unverified), &n);
            merge_postings(c, items, n);
            pfree(items);
            unverified = NULL;
            if (c->limit > 0 && c->count >= c->limit) return;
        }
        seg = next;
    }
}

static void measure_posting_leaf(void *ctx,uint32 key,GinPostingList *list,Size bytes,BlockNumber hi,
                                 PgPairSeries *series)
{
    PostingCount *c=((PostingBatch *)ctx)->keys+key;
    Pending *p=c->pending;
    /* A cleanup can copy pending TIDs into the tree while we read it.
     * Decode only leaves whose fence may overlap the sorted pending tail. */
    if (c->next<p->n && ItemPointerGetBlockNumber(p->v+c->next)<=hi) {
        int n;
        ItemPointer items=ginPostingListDecodeAllSegments(list,(int)bytes,&n);
        merge_postings(c,items,n);
        pfree(items);
    } else count_compressed(c,list,bytes,hi,series);
}

static void sort_pending(Pending *pending)
{
    if (pending->n>1) {
        lp_sort(pending->v,pending->n,sizeof(ItemPointerData),tid_order);
        size_t unique=1;
        for (size_t i=1;i<pending->n;i++) {
            CHECK_FOR_INTERRUPTS();
            if (!ItemPointerEquals(pending->v+unique-1,pending->v+i))
                pending->v[unique++]=pending->v[i];
        }
        pending->n=unique;
    }
}

static int64 count_detached_postings(GinState *gin,PostingVis *vis,Pending *pending,int64 limit,
                                      BlockNumber root,ItemPointer items,int n)
{
    sort_pending(pending);
    PostingCount count={.vis=vis,.pending=pending,.limit=limit};
    if (items) {
        merge_postings(&count,items,n);
        pfree(items);
    }
    if (BlockNumberIsValid(root) && !(count.limit>0 && count.count>=count.limit)) {
        GinBtreeData tree;
        GinBtreeStack *stack=ginScanBeginPostingTree(&tree,gin->index,root);
        Buffer buf=stack->buffer;
        IncrBufferRefCount(buf);
        freeGinBtreeStack(stack);
        ItemPointerData last;
        GinPostingList *scratch = NULL;
        ItemPointerSetMin(&last);
        for (;;) {
            CHECK_FOR_INTERRUPTS();
            Page page=BufferGetPage(buf);
            if (!GinPageIsDeleted(page) && GinPageIsCompressed(page) && !GinPageRightMost(page)) {
                GinPostingList *list=GinDataLeafPageGetPostingList(page);
                Size size=GinDataLeafPageGetPostingListSize(page);
                if (size>GinDataPageMaxDataSize) elog(ERROR,"salience: invalid posting leaf size");
                if (!size) {
                    buf=ginStepRight(buf,gin->index,GIN_SHARE);
                    continue;
                }
                ItemPointerData bound=*GinDataPageGetRightBound(page);
                BlockNumber hi_blk=GinItemPointerGetBlockNumber(&bound);
                bool after_last=ItemPointerIsMin(&last) || ginCompareItemPointers(&list->first,&last)>0;
                bool pending_disjoint=(count.next>=pending->n) ||
                                      (ginCompareItemPointers(pending->v+count.next,&bound)>0);
                if (after_last && pending_disjoint && hi_blk!=InvalidBlockNumber) {
                    /* Hold no GIN buffer lock during VM or heap reads.
                     * Retain the pin and the inclusive fence across splits. */
                    if (!scratch) scratch=palloc(GinDataPageMaxDataSize);
                    memcpy(scratch,list,size);
                    LockBuffer(buf,GIN_UNLOCK);
                    count_compressed(&count,scratch,size,hi_blk,NULL);
                    last=bound;
                    LockBuffer(buf,GIN_SHARE);
                    if (count.limit>0 && count.count>=count.limit) break;
                    buf=ginStepRight(buf,gin->index,GIN_SHARE);
                    continue;
                }
            }
            n=0;
            items=GinPageIsDeleted(page)?NULL:GinDataLeafPageGetItems(page,&n,last);
            if (items) {
                /* Hold the pin, not the index lock, across visibility
                 * checks. Resume past the last TID even after a split. */
                LockBuffer(buf,GIN_UNLOCK);
                /* Compression can return the surrounding segment when
                 * a concurrent split overlaps the previously read leaf. */
                int start=0;
                while (start<n && ginCompareItemPointers(items+start,&last)<=0) start++;
                if (start<n) {
                    merge_postings(&count,items+start,n-start);
                    last=items[n-1];
                }
                pfree(items);
                LockBuffer(buf,GIN_SHARE);
                if (count.limit>0 && count.count>=count.limit) break;
            }
            if (GinPageRightMost(page)) break;
            buf=ginStepRight(buf,gin->index,GIN_SHARE);
        }
        UnlockReleaseBuffer(buf);
        if (scratch) pfree(scratch);
    }
    while (count.next<pending->n && !(count.limit>0 && count.count>=count.limit)) {
        CHECK_FOR_INTERRUPTS();
        if (posting_visible(vis,pending->v+count.next++)) count.count++;
    }
    return count.count;
}

static int64 count_key_postings(GinState *gin, int col, PostingVis *vis,
                                Datum key, Pending *pending, int64 limit)
{
    GinBtreeData entry;
    ginPrepareEntryScan(&entry,(OffsetNumber)col,key,GIN_CAT_NORM_KEY,gin);
    GinBtreeStack *es=ginFindLeafPage(&entry,true,false);
    BlockNumber root=InvalidBlockNumber;
    ItemPointer items=NULL;
    int n=0;
    if (entry.findItem(&entry,es)) {
        Page page=BufferGetPage(es->buffer);
        IndexTuple tuple=(IndexTuple)PageGetItem(page,PageGetItemId(page,es->off));
        if (GinIsPostingTree(tuple)) root=GinGetPostingTree(tuple);
        else if (GinGetNPosting(tuple)) items=ginReadTuple(gin,(OffsetNumber)col,tuple,&n);
    }
    LockBuffer(es->buffer,GIN_UNLOCK);
    freeGinBtreeStack(es);
    return count_detached_postings(gin,vis,pending,limit,root,items,n);
}

static int64 count_postings_capped(GinState *gin, int col, PostingVis *vis,
                                   const lp_id *id, Pending *pending, int64 limit)
{
    Datum key = lp_pg_gin_path_member_key(id);
    int64 n = count_key_postings(gin, col, vis, key, pending, limit);
    pfree(DatumGetPointer(key));
    return n;
}

/* A missing ROM sentinel cannot prove absence of mask data. Inspect the
 * pending list before the main tree so concurrent cleanup cannot hide a
 * visible row. Only non-null, nonempty mask keys qualify. */
bool lp_pg_gin_has_mask(Relation table, Relation index, AttrNumber column, int bits)
{
    GinState gin;
    initGinState(&gin, index);
    PostingVis vis = {.table=table, .snap=GetActiveSnapshot(), .vm_blk=InvalidBlockNumber};
    PendingMask mask = {.column=(OffsetNumber)column, .any_bit=true};
    while (!pending_members(&gin, 0, NULL, NULL, &mask, NULL)) {
        CHECK_FOR_INTERRUPTS();
        mask.tids.n = 0;
    }
    bool found = false;
    for (size_t i = 0; i < mask.tids.n && !found; i++) {
        CHECK_FOR_INTERRUPTS();
        found = posting_visible(&vis, mask.tids.v+i);
    }
    lp_vec_free(&mask.tids);
    Pending empty = {0};
    for (int bit = 0; bit < bits && !found; bit++) {
        CHECK_FOR_INTERRUPTS();
        found = count_key_postings(&gin, column, &vis, Int16GetDatum(bit), &empty, 1) > 0;
    }
    posting_vis_end(&vis);
    return found;
}

static int64 count_postings(GinState *gin, int col, PostingVis *vis,
                            const lp_id *id, Pending *pending)
{
    return count_postings_capped(gin, col, vis, id, pending, 0);
}

/* Grow by at most one PostgreSQL batch of pages. No path pointer or leaf
 * escapes this backend's partition-local arena. */
static Size lp_pg_pair_block_size(void)
{
    return Max((Size)ALLOCSET_DEFAULT_INITSIZE,(Size)BLCKSZ*DEFAULT_IO_COMBINE_LIMIT);
}

/* Count a window of distinct keys after one routed descent per page at
 * each entry-tree level. Keep pending lists separate until MVCC recheck:
 * cleanup can move entries to the tree during the read. Choose the window
 * from the worst case of one uncompressed TID per encoded delta byte. */
static void count_member_set(GinState *gin,int col,PostingVis *vis,lp_idmap *wanted,
                             const lp_id *sorted,Pending *pending,int64 *counts,PgPairSeries *series,
                             const lp_id *ids,const SalPair *pairs,int npairs)
{
    size_t n=lp_idmap_count(wanted);
    size_t per=sizeof(PgGinPosting)+sizeof(PostingCount)+(BLCKSZ+1)*sizeof(ItemPointerData);
    /* The two posting-page levels reserve half the workspace. The other
     * half is shared between detached entries and reusable leaves. Reserve
     * only the actual transfer width, including worst-case inline TIDs. */
    Size workspace=(Size)work_mem*1024/2;
    Size proof_bytes=Min(workspace/2,(Size)Max(1,effective_io_concurrency)*
                         MaxHeapTuplesPerPage*sizeof(PostingCheck));
    workspace-=proof_bytes;
    Size entries_budget=series ? workspace/2 : workspace;
    size_t width=Min(n,Min(frontier_window_ids(),Max((size_t)1,entries_budget/per)));
    if (series) {
        Size reserved=width*per+lp_pg_pair_block_size();
        Size retained=workspace>reserved ? workspace-reserved : 0;
        for (size_t i=0;i<n;i++) series[i].max_allocated=retained;
    }
    PgGinPosting *entries=palloc_array(PgGinPosting,width);
    PostingBatch batch={.keys=palloc_array(PostingCount,width),
                        .heap=vis->table->rd_tableam==GetHeapamTableAmRoutine(),
                        .capacity=Max((Size)1,proof_bytes/sizeof(PostingCheck))};
    size_t trees=0,lists=0,replayed=0;
    for (size_t start=0;start<n;start+=width) {
        size_t len=Min(width,n-start);
        bool routed=false;
        if (len>1 && !IsolationIsSerializable()) {
            PgGinUnion read={.postings=entries};
            for (size_t j=0;j<len;j++) entries[j]=(PgGinPosting){.root=InvalidBlockNumber};
            routed=lp_pg_gin_union_leaves(gin,col,sorted+start,len,&read);
            if (!routed) {
                /* Never combine an incomplete routing with the new descent. */
                for (size_t j=0;j<len;j++) if (entries[j].items) pfree(entries[j].items);
                replayed+=len;
            } else {
                /* When every key is routed in this pass, a partition with
                 * just one side of a pair needs only the count. Never save
                 * its leaves for a partner that cannot consume them. */
                PgGinPosting **ordinals=series && len==n ? palloc0_array(PgGinPosting *,n) : NULL;
                for (size_t j=0;j<len;j++) {
                    int64 pos=lp_idmap_find(wanted,sorted+start+j);
                    if (pos<0) elog(ERROR,"GIN tree lost member ordinal");
                    sort_pending(pending+pos);
                    batch.keys[j]=(PostingCount){.vis=vis,.pending=pending+pos,.batch=&batch};
                    if (!BlockNumberIsValid(entries[j].root)) continue;
                    entries[j].streamed=true;
                    /* Compressed pair reuse does not include pending TIDs. */
                    if (series && !pending[pos].n && series[pos].memory) {
                        if (ordinals) ordinals[pos]=entries+j;
                        else entries[j].series=series+pos;
                    }
                }
                if (ordinals) {
                    for (int i=0;i<npairs;i++) {
                        CHECK_FOR_INTERRUPTS();
                        size_t a=lp_idmap_find(wanted,ids+pairs[i].ua);
                        size_t b=lp_idmap_find(wanted,ids+pairs[i].ub);
                        if (!ordinals[a] || !ordinals[b]) continue;
                        ordinals[a]->series=series+a;
                        ordinals[b]->series=series+b;
                    }
                    pfree(ordinals);
                }
                lp_pg_gin_measure_trees(gin->index,entries,len,measure_posting_leaf,&batch);
                for (size_t j=0;j<len;j++) {
                    PostingCount *c=batch.keys+j;
                    if (!BlockNumberIsValid(entries[j].root)) {
                        if (entries[j].items) {
                            merge_postings(c,entries[j].items,entries[j].n);
                            pfree(entries[j].items);
                            entries[j].items=NULL;
                            lists++;
                        }
                        entries[j].streamed=true;
                    }
                    if (!entries[j].streamed) { replayed++; continue; }
                    while (c->next<c->pending->n) {
                        CHECK_FOR_INTERRUPTS();
                        if (count_visible(c,c->pending->v+c->next++)) c->count++;
                    }
                }
                flush_posting_checks(&batch);
            }
        }
        for (size_t j=0;j<len;j++) {
            CHECK_FOR_INTERRUPTS();
            const lp_id *id=sorted+start+j;
            int64 pos=lp_idmap_find(wanted,id);
            if (pos<0) elog(ERROR,"GIN count lost member ordinal");
            if (routed) {
                PgGinPosting *entry=entries+j;
                if (entry->series)
                    entry->series->complete=entry->streamed && entry->series->memory!=NULL;
                trees+=BlockNumberIsValid(entry->root);
                /* A replay starts from the original pending list and discards
                 * every partial count, including deferred heap decisions. */
                counts[pos]=entry->streamed ? batch.keys[j].count :
                    count_detached_postings(gin,vis,pending+pos,0,entry->root,entry->items,entry->n);
            } else counts[pos]=count_postings(gin,col,vis,id,pending+pos);
        }
    }
    if (batch.checks) pfree(batch.checks);
    pfree(batch.keys);
    pfree(entries);
    elog(DEBUG1,"Laplace GIN counts %s keys=%zu trees=%zu inline=%zu replayed=%zu"
         " heap_requests=" UINT64_FORMAT " heap_tids=" UINT64_FORMAT " heap_pages=" UINT64_FORMAT,
         RelationGetRelationName(gin->index),n,trees,lists,replayed,batch.requests,batch.tuples,batch.pages);
}

/* Lock-free (between leaf loads) sorted TID stream over one GIN key's
 * pending list + inline/posting-tree entries. Skips whole compressed leaf
 * pages whose right bound precedes the seek target without unpacking them,
 * and proves leaf-wide visibility via vm_range_all_visible outside any
 * GIN buffer lock. */
typedef struct {
    Relation        index;
    GinBtreeData    tree;
    uint64          seeks, steps;
    Pending        *pending;
    size_t          pnext;
    Buffer          buf;
    ItemPointer     items;
    int             nitems;
    int             idx;
    ItemPointerData last_leaf;
    bool            rightmost;
    bool            tree_done;
    bool            leaf_all_vis;
    bool            done;
    bool            has_prev;
    ItemPointerData prev;
    ItemPointerData cur;
    bool            cur_all_vis;
} PostingStream;

static void posting_stream_end(PostingStream *s)
{
    if (s->items) { pfree(s->items); s->items = NULL; }
    if (BufferIsValid(s->buf)) { ReleaseBuffer(s->buf); s->buf = InvalidBuffer; }
    s->done = true;
}

static void posting_stream_check_vm(PostingStream *s, PostingVis *vis)
{
    if (!vis || s->nitems <= 0) { s->leaf_all_vis = false; return; }
    BlockNumber lo = ItemPointerGetBlockNumber(&s->items[0]);
    BlockNumber hi = ItemPointerGetBlockNumber(&s->items[s->nitems - 1]);
    s->leaf_all_vis = (hi != InvalidBlockNumber && vm_range_all_visible(vis, lo, hi));
}

static void posting_stream_load_tree(PostingStream *s, PostingVis *vis,
                                     const ItemPointerData *seek_target, bool already_locked)
{
    if (s->tree_done) return;
    if (s->items) { pfree(s->items); s->items = NULL; s->nitems = 0; s->idx = 0; }
    if (!BufferIsValid(s->buf)) { s->tree_done = true; return; }
    if (!already_locked) {
        CHECK_FOR_INTERRUPTS();
        if (s->rightmost) {
            ReleaseBuffer(s->buf);
            s->buf = InvalidBuffer;
            s->tree_done = true;
            return;
        }
        /* The other posting supplies an inclusive lower bound, unlike
         * ginget.c's exclusive advancePast. A sparse intersection must
         * not walk the intervening leaves of a dense mask. The pending
         * cursor stays independent and is merged by posting_stream_advance. */
        if (seek_target && ginCompareItemPointers((ItemPointer)seek_target,&s->last_leaf)>0) {
            ReleaseBuffer(s->buf);
            s->tree.fullScan=false;
            s->tree.itemptr=*seek_target;
            GinBtreeStack *stack=ginFindLeafPage(&s->tree,true,false);
            s->buf=stack->buffer;
            IncrBufferRefCount(s->buf);
            freeGinBtreeStack(stack);
            s->seeks++;
        } else {
            LockBuffer(s->buf, GIN_SHARE);
            s->buf = ginStepRight(s->buf, s->index, GIN_SHARE);
            s->steps++;
        }
    }
    for (;;) {
        CHECK_FOR_INTERRUPTS();
        Page page = BufferGetPage(s->buf);
        bool rm = GinPageRightMost(page);
        if (!GinPageIsDeleted(page) && seek_target && !rm) {
            ItemPointer rb = GinDataPageGetRightBound(page);
            if (ginCompareItemPointers(rb, (ItemPointer)seek_target) < 0) {
                s->last_leaf = *rb;
                s->buf = ginStepRight(s->buf, s->index, GIN_SHARE);
                s->steps++;
                continue;
            }
        }
        int n = 0;
        ItemPointer items = GinPageIsDeleted(page) ? NULL : GinDataLeafPageGetItems(page, &n, s->last_leaf);
        LockBuffer(s->buf, GIN_UNLOCK);
        /* A GIN fence key need not be live. A seek into the gap between
         * the last item and the page's upper bound can return the page
         * just consumed. The decoder also returns an overlapping prefix
         * of the last compressed segment. In both cases keep stepping
         * right under this cursor instead of descending to that gap again. */
        if (items && n>0 &&
            (!ItemPointerIsValid(&s->last_leaf) ||
             ginCompareItemPointers(items+n-1,&s->last_leaf)>0) &&
            (!seek_target || ginCompareItemPointers(items+n-1,(ItemPointer)seek_target)>=0)) {
            s->items = items;
            s->nitems = n;
            s->idx = 0;
            while (s->idx < n && ginCompareItemPointers(items+s->idx, &s->last_leaf) <= 0)
                s->idx++;
            s->last_leaf = items[n - 1];
            s->rightmost = rm;
            if (rm) { ReleaseBuffer(s->buf); s->buf = InvalidBuffer; }
            posting_stream_check_vm(s, vis);
            return;
        }
        if (items) pfree(items);
        if (rm) {
            ReleaseBuffer(s->buf);
            s->buf = InvalidBuffer;
            s->rightmost = true;
            s->tree_done = true;
            return;
        }
        CHECK_FOR_INTERRUPTS();
        LockBuffer(s->buf, GIN_SHARE);
        s->buf = ginStepRight(s->buf, s->index, GIN_SHARE);
        s->steps++;
    }
}

static void posting_stream_advance(PostingStream *s, PostingVis *vis, const ItemPointerData *seek_target)
{
    for (;;) {
        CHECK_FOR_INTERRUPTS();
        if (seek_target) {
            while (s->pnext < s->pending->n &&
                   ginCompareItemPointers(s->pending->v + s->pnext, (ItemPointer)seek_target) < 0) {
                CHECK_FOR_INTERRUPTS();
                s->pnext++;
            }
        }
        while (!s->tree_done) {
            if (!s->items || s->idx >= s->nitems) {
                posting_stream_load_tree(s, vis, seek_target, false);
                continue;
            }
            if (seek_target && ginCompareItemPointers(s->items + s->idx, (ItemPointer)seek_target) < 0) {
                if (ginCompareItemPointers(s->items + (s->nitems - 1), (ItemPointer)seek_target) < 0) {
                    s->idx = s->nitems;
                    continue;
                }
                int lo = s->idx, hi = s->nitems - 1;
                while (lo < hi) {
                    int mid = lo + ((hi - lo) >> 1);
                    if (ginCompareItemPointers(s->items + mid, (ItemPointer)seek_target) < 0) lo = mid + 1;
                    else hi = mid;
                }
                s->idx = lo;
            }
            break;
        }
        bool has_p = s->pnext < s->pending->n;
        bool has_t = (!s->tree_done && s->items && s->idx < s->nitems);
        if (!has_p && !has_t) {
            s->done = true;
            return;
        }
        ItemPointerData cand;
        bool cand_vis = false;
        if (has_p && has_t) {
            int c = ginCompareItemPointers(s->pending->v + s->pnext, s->items + s->idx);
            if (c < 0) {
                cand = s->pending->v[s->pnext++];
                cand_vis = false;
            } else if (c > 0) {
                cand = s->items[s->idx++];
                cand_vis = s->leaf_all_vis;
            } else {
                cand = s->items[s->idx++];
                s->pnext++;
                cand_vis = s->leaf_all_vis;
            }
        } else if (has_p) {
            cand = s->pending->v[s->pnext++];
            cand_vis = false;
        } else {
            cand = s->items[s->idx++];
            cand_vis = s->leaf_all_vis;
        }
        if (s->has_prev && ItemPointerEquals(&cand, &s->prev)) continue;
        s->prev = cand;
        s->has_prev = true;
        s->cur = cand;
        s->cur_all_vis = cand_vis;
        return;
    }
}

static void posting_stream_open(PostingStream *s,GinState *gin,PostingVis *vis,
                                Pending *pending,PgGinPosting data)
{
    memset(s,0,sizeof *s);
    s->index=gin->index;
    s->pending=pending;
    s->buf=InvalidBuffer;
    ItemPointerSetMin(&s->last_leaf);
    s->items=data.items;
    s->nitems=data.n;
    BlockNumber root=data.root;
    if (s->items && s->nitems > 0) {
        s->rightmost = true;
        posting_stream_check_vm(s, vis);
    } else if (BlockNumberIsValid(root)) {
        GinBtreeStack *stack = ginScanBeginPostingTree(&s->tree, gin->index, root);
        s->buf = stack->buffer;
        IncrBufferRefCount(s->buf);
        freeGinBtreeStack(stack);
        posting_stream_load_tree(s, vis, NULL, true);
    } else {
        s->tree_done = true;
    }
    posting_stream_advance(s, vis, NULL);
}

static void posting_stream_key(PostingStream *s, GinState *gin, int col, PostingVis *vis,
                               Datum key, Pending *pending)
{
    PgGinPosting data={.root=InvalidBlockNumber};
    GinBtreeData entry;
    ginPrepareEntryScan(&entry, (OffsetNumber)col, key, GIN_CAT_NORM_KEY, gin);
    GinBtreeStack *es = ginFindLeafPage(&entry, true, false);
    if (entry.findItem(&entry, es)) {
        Page page = BufferGetPage(es->buffer);
        IndexTuple tuple = (IndexTuple)PageGetItem(page, PageGetItemId(page, es->off));
        if (GinIsPostingTree(tuple)) data.root = GinGetPostingTree(tuple);
        else if (GinGetNPosting(tuple)) data.items = ginReadTuple(gin, (OffsetNumber)col, tuple, &data.n);
    }
    LockBuffer(es->buffer, GIN_UNLOCK);
    freeGinBtreeStack(es);
    posting_stream_open(s,gin,vis,pending,data);
}

static void posting_stream_begin(PostingStream *s, GinState *gin, int col, PostingVis *vis,
                                 const lp_id *id, Pending *pending)
{
    Datum key = lp_pg_gin_path_member_key(id);
    posting_stream_key(s, gin, col, vis, key, pending);
    pfree(DatumGetPointer(key));
}

static inline uint64 tid_u64(const ItemPointerData *t)
{
    return ((uint64)GinItemPointerGetBlockNumber(t) << 16) |
           (uint64)GinItemPointerGetOffsetNumber(t);
}

/* Seek within a decoded posting leaf. Adjacent TIDs are common, and a
 * selective conjunct can skip most of a dense leaf in one search. */
static inline int leaf_seek(const ItemPointerData *items, int i, int end, uint64 target)
{
    int step = 1;
    while (i + step < end && tid_u64(items + i + step) < target) {
        i += step;
        step *= 2;
    }
    int hi = Min(end, i + step);
    for (i++; i < hi;) {
        int mid = i + (hi - i) / 2;
        if (tid_u64(items + mid) < target) i = mid + 1;
        else hi = mid;
    }
    return i;
}

/* An inline/tree run ends at the next pending TID. The shared advance
 * routine then merges pending entries and handles duplicates from cleanup. */
typedef struct { ItemPointer items; int count; } PostingSpan;

static PostingSpan posting_span(PostingStream *s)
{
    if (!s->items || !s->idx || !ItemPointerEquals(s->items + s->idx - 1, &s->cur))
        return (PostingSpan){&s->cur, 1};
    PostingSpan span = {s->items + s->idx - 1, s->nitems - s->idx + 1};
    if (s->pnext < s->pending->n) {
        uint64 pending = tid_u64(s->pending->v + s->pnext);
        if (pending <= tid_u64(span.items + span.count - 1))
            span.count = leaf_seek(span.items, 0, span.count, pending);
    }
    return span;
}

static void posting_consume(PostingStream *s, PostingSpan span, int used, ItemPointer target)
{
    if (span.items != &s->cur) s->idx += used - 1;
    posting_stream_advance(s, NULL, target);
}

/* Exact union. Pending entries are read first, as for the masked merge.
 * The bitmap deduplicates TIDs moved by cleanup. Heap visibility, HOT
 * chains and lossy-page rechecks remain with the normal holder reader.
 * Keep deterministic key order and bound I/O workspace per read batch. */
bool lp_pg_gin_union_members(Relation index,int column,const lp_id *sorted,lp_idmap *wanted,
                             TIDBitmap *bitmap,uint64 *nominated)
{
    size_t count=lp_idmap_count(wanted);
    size_t width=Min(count,Min((size_t)NBuffers,frontier_window_ids()));
    if (IsolationIsSerializable() || !width) return false;
    GinState gin;
    initGinState(&gin,index);
    PgGinUnion out={.bitmap=bitmap};
    if (!pending_members(&gin,column,wanted,NULL,NULL,&out)) return false;
    PgGinEntryBatch batch={0};
    if (!out.nominated) lp_pg_gin_entry_batch(index,column,sorted,count,&batch);
    if (batch.ids) { sorted=batch.ids; count=batch.count; }
    out.trees=palloc_array(lp_id,Min(width,count));
    for (size_t pos=0;pos<count;pos+=width) {
        out.ntrees=0;
        out.absent=batch.absent ? batch.absent+pos : NULL;
        if (!lp_pg_gin_union_leaves(&gin,column,sorted+pos,Min(width,count-pos),&out)) {
            pfree(out.trees);
            lp_pg_gin_entry_finish(&batch,false);
            return false;
        }
        for (size_t i=0;i<out.ntrees;i++) {
            CHECK_FOR_INTERRUPTS();
            Pending empty={0};
            PostingStream tree;
            posting_stream_begin(&tree,&gin,column,NULL,out.trees+i,&empty);
            while (!tree.done) {
                PostingSpan span=posting_span(&tree);
                tbm_add_tuples(bitmap,span.items,span.count,false);
                out.nominated+=span.count;
                posting_consume(&tree,span,span.count,NULL);
            }
            posting_stream_end(&tree);
        }
    }
    pfree(out.trees);
    lp_pg_gin_entry_finish(&batch,true);
    *nominated=out.nominated;
    return true;
}

static int earlier_posting(bh_node_type a, bh_node_type b, void *arg)
{
    PostingStream *x=(PostingStream *)DatumGetPointer(a);
    PostingStream *y=(PostingStream *)DatumGetPointer(b);
    return ginCompareItemPointers(&y->cur,&x->cur);
}

/* One ordered stream per distinct handle. A singleton can seek straight
 * to the next stream's current TID. Pending rows are merged with their main
 * tree before voting, so pending cleanup never supplies a second vote.
 * A lossy bitmap is still rechecked on the packed trajectory. */
bool lp_pg_gin_joint_members(Relation index,int column,lp_idmap *wanted,TIDBitmap *bitmap,uint64 *nominated)
{
    size_t n=lp_idmap_count(wanted);
    size_t budget=(Size)work_mem*1024;
    if(IsolationIsSerializable() || n<2 ||
       n>Min(budget,MaxAllocSize)/(sizeof(PostingStream)+sizeof(Pending)+BLCKSZ*sizeof(ItemPointerData)))
        return false;
    GinState gin;
    initGinState(&gin,index);
    Pending *entries=palloc0_array(Pending,n);
    bool complete=pending_members(&gin,column,wanted,entries,NULL,NULL);
    if(complete){
        binaryheap *active=binaryheap_allocate((int)n,earlier_posting,NULL);
        PostingStream *streams=palloc_array(PostingStream,n);
        for(size_t k=0;k<n;k++){
            sort_pending(entries+k);
            posting_stream_begin(streams+k,&gin,column,NULL,lp_idmap_key(wanted,k),entries+k);
            if(!streams[k].done)binaryheap_add_unordered(active,PointerGetDatum(streams+k));
        }
        binaryheap_build(active);
        ItemPointerData last;
        ItemPointerSetInvalid(&last);
        while(!binaryheap_empty(active)){
            PostingStream *first=(PostingStream *)DatumGetPointer(binaryheap_remove_first(active));
            if(binaryheap_empty(active))break;
            PostingStream *second=(PostingStream *)DatumGetPointer(binaryheap_first(active));
            if(ItemPointerEquals(&first->cur,&second->cur) &&
               (!ItemPointerIsValid(&last) || !ItemPointerEquals(&first->cur,&last))){
                last=first->cur;
                tbm_add_tuples(bitmap,&last,1,false);
                (*nominated)++;
            }
            posting_stream_advance(first,NULL,&second->cur);
            if(!first->done)binaryheap_add(active,PointerGetDatum(first));
        }
        for(size_t k=0;k<n;k++)posting_stream_end(streams+k);
        pfree(streams);
        binaryheap_free(active);
    }
    for(size_t k=0;k<n;k++)lp_vec_free(entries+k);
    pfree(entries);
    return complete;
}

/* Intersect a union of role postings with a mask leaf. A paired
 * operation requires both sides on the same TID before nomination. */
static void intersect_leaf(binaryheap *active,PostingSpan bits,uint8 *seen,uint8 side,
                           uint8 needed,TIDBitmap *bitmap,uint64 *nominated)
{
    uint64 last = tid_u64(bits.items + bits.count - 1);
    /* Only streams that overlap this mask leaf can contribute. */
    while (!binaryheap_empty(active)) {
        PostingStream *s=(PostingStream *)DatumGetPointer(binaryheap_first(active));
        if (tid_u64(&s->cur)>last) break;
        int j = 0;
        while (!s->done && tid_u64(&s->cur) <= last) {
            PostingSpan members = posting_span(s);
            int i = 0;
            while (i < members.count && j < bits.count) {
                uint64 a = tid_u64(members.items + i), b = tid_u64(bits.items + j);
                if (a < b) i = leaf_seek(members.items, i, members.count, b);
                else if (b < a) j = leaf_seek(bits.items, j, bits.count, a);
                else {
                    uint8 prior=seen[j];
                    seen[j]|=side;
                    if (prior!=needed && seen[j]==needed) {
                        tbm_add_tuples(bitmap, bits.items + j, 1, false);
                        (*nominated)++;
                    }
                    i++; j++;
                }
            }
            posting_consume(s, members, i, bits.items);
        }
        if (s->done) binaryheap_remove_first(active);
        else binaryheap_replace_first(active,PointerGetDatum(s));
    }
}

/* Between mask leaves both unions have consumed every TID through the
 * previous mask bound. Seek only the earlier union toward the later one.
 * Its head strictly advances, even when a pending item duplicates a leaf.
 * A TID missing from either side cannot require a mask-tree descent. */
static ItemPointer next_overlap(binaryheap *active,binaryheap *other,uint64 *alignments)
{
    while (!binaryheap_empty(active)) {
        PostingStream *a=(PostingStream *)DatumGetPointer(binaryheap_first(active));
        if (!other) return &a->cur;
        if (binaryheap_empty(other)) return NULL;
        PostingStream *b=(PostingStream *)DatumGetPointer(binaryheap_first(other));
        uint64 x=tid_u64(&a->cur),y=tid_u64(&b->cur);
        if (x==y) return &a->cur;
        CHECK_FOR_INTERRUPTS();
        binaryheap *queue=x<y ? active : other;
        PostingStream *s=x<y ? a : b;
        ItemPointer goal=x<y ? &b->cur : &a->cur;
        PostingSpan span=posting_span(s);
        int at=leaf_seek(span.items,0,span.count,Max(x,y));
        if (at<span.count) {
            /* The span ends before any pending item. */
            s->idx+=at;
            s->cur=s->prev=span.items[at];
            s->has_prev=true;
            s->cur_all_vis=s->leaf_all_vis;
        } else posting_consume(s,span,span.count,goal);
        if (s->done) binaryheap_remove_first(queue);
        else binaryheap_replace_first(queue,PointerGetDatum(s));
        (*alignments)++;
    }
    return NULL;
}

static bool masked_slice(GinState *gin, int path_col, int mask_col, Datum mask_key,
                         int endpoint, const lp_id *ids, size_t count, Pending *entries,
                         size_t first, size_t primary, const lp_id *other_ids, Pending *other_entries,
                         size_t partners, uint8 partner_role, Pending *mask_tids,
                         TIDBitmap *bitmap, uint64 *nominated, size_t recheck_keys)
{
    size_t n = primary + partners;
    PostingStream *paths = palloc_array(PostingStream, n);
    PostingStream gate;
    binaryheap *active=binaryheap_allocate((int)primary,earlier_posting,NULL);
    binaryheap *other=NULL;
    bool packed_recheck=false;
    uint64 upper=0;
    size_t run_end=0,batched=0,replayed=0;
    PgGinPosting *postings=palloc_array(PgGinPosting,n);
    bool routed=false;
    for (size_t k = 0; k < n; k++) {
        CHECK_FOR_INTERRUPTS();
        if (k==primary) {
            /* An opposite key needs at least one entry lookup. If even the
             * unmasked upper bound costs fewer heap visits, intersect the
             * entire primary union with the mask once. The visitor verifies
             * the opposite packed vertex against the full map before rank. */
            if (upper<recheck_keys) {
                packed_recheck=true;
                n=primary;
                break;
            }
            other=binaryheap_allocate((int)partners,earlier_posting,NULL);
        }
        uint8 role=endpoint==3 ? (first+k<count ? PATH_FIRST : PATH_LAST) : (uint8)endpoint;
        bool partner=k>=primary;
        if (partner) role=partner_role;
        const lp_id *id=partner ? other_ids+(k-primary) : ids+((first+k)%count);
        Pending *pending=partner ? other_entries+(k-primary) : entries+first+k;
        /* A slice can straddle FIRST and LAST. The pending-list ordinal
         * belongs to the unsorted role run, not the entry-tree order.
         * Delay opening partners until the upper-bound test above. */
        if (k==run_end) {
            run_end=partner ? n : Min(primary,k+count-((first+k)%count));
            size_t len=run_end-k;
            routed=len>1 && lp_pg_gin_role_postings(gin,path_col,id,len,role,postings+k);
            if (routed) batched+=len;
            else if (len>1) replayed+=len;
        }
        if (routed) posting_stream_open(paths+k,gin,NULL,pending,postings[k]);
        else {
            Datum key=lp_pg_gin_path_key(id,role);
            posting_stream_key(paths+k,gin,path_col,NULL,key,pending);
            pfree(DatumGetPointer(key));
        }
        if (!partner && upper<recheck_keys) {
            /* The first loaded leaf is an upper bound only when it is
             * also the last. Count pending duplicates conservatively. */
            const PostingStream *s=paths+k;
            if (!s->rightmost && !s->tree_done) upper=recheck_keys;
            else upper+=(uint64)s->nitems+s->pending->n;
        }
        if (!paths[k].done) binaryheap_add_unordered(partner?other:active,PointerGetDatum(paths+k));
    }
    pfree(postings);
    binaryheap_build(active);
    if (other) binaryheap_build(other);
    uint64 alignments=0;
    bool opened=!binaryheap_empty(active) && (!other || !binaryheap_empty(other));
    if (opened)
        posting_stream_key(&gate,gin,mask_col,NULL,mask_key,mask_tids);
    uint8 *seen = NULL;
    int capacity = 0;
    while (opened && !gate.done) {
        CHECK_FOR_INTERRUPTS();
        PostingSpan bits = posting_span(&gate);
        if (bits.count > capacity) {
            if (seen) pfree(seen);
            capacity = bits.count;
            seen = palloc_array(uint8, capacity);
        }
        memset(seen, 0, bits.count);
        intersect_leaf(active,bits,seen,1,other?3:1,bitmap,nominated);
        if (other) intersect_leaf(other,bits,seen,2,3,bitmap,nominated);
        ItemPointer next=next_overlap(active,other,&alignments);
        if (!next) break;
        posting_consume(&gate,bits,bits.count,next);
    }
    if (seen) pfree(seen);
    if (message_level_is_interesting(DEBUG1)) {
        uint64 steps=0,seeks=0;
        for(size_t k=0;k<n;k++) {
            steps+=paths[k].steps;
            seeks+=paths[k].seeks;
        }
        elog(DEBUG1,"Laplace masked %s endpoint=%d streams=%zu batched=%zu replayed=%zu steps=" UINT64_FORMAT
             " seeks=" UINT64_FORMAT " mask_steps=" UINT64_FORMAT " mask_seeks=" UINT64_FORMAT
             " alignments=" UINT64_FORMAT,
             RelationGetRelationName(gin->index),endpoint,n,batched,replayed,steps,seeks,
             opened?gate.steps:(uint64)0,opened?gate.seeks:(uint64)0,alignments);
    }
    if (opened) posting_stream_end(&gate);
    binaryheap_free(active);
    if (other) binaryheap_free(other);
    for (size_t k=0;k<n;k++) posting_stream_end(paths+k);
    pfree(paths);
    return packed_recheck;
}

/* Distribute intersection over union when a posting frontier is wider
 * than work_mem. Keep the smaller union whole. Read the pending list once,
 * before any main-tree stream, and union the exact candidate TIDs before
 * MVCC and packed-position rechecks. No slice determines rank or fan. */
bool lp_pg_gin_masked_paths(Relation index, int path_col, int mask_col, Datum mask_key,
                            int endpoint, lp_idmap *wanted, lp_idmap *partners_map, uint8 partner_role,
                            TIDBitmap *bitmap, uint64 *nominated, bool *packed_recheck)
{
    size_t count=lp_idmap_count(wanted);
    size_t primary=count*(endpoint==3 ? 2 : 1);
    size_t partners=partners_map ? lp_idmap_count(partners_map) : 0;
    size_t n=primary+partners;
    Assert(!partners || (endpoint && !(partner_role & endpoint)));
    /* One decoded leaf per stream, including the mask. Use the access
     * method for serializable predicate locking or two oversized arms. */
    size_t budget=(Size)work_mem*1024;
    if (IsolationIsSerializable() || !primary || n>Min(budget,MaxAllocSize)/sizeof(Pending))
        return false;
    size_t slots=Min((budget-n*sizeof(Pending))/(sizeof(PostingStream)+sizeof(PgGinPosting)+BLCKSZ*sizeof(ItemPointerData)),
                     MaxAllocSize/sizeof(PostingStream));
    bool split_other=partners>primary;
    size_t fixed=Min(primary,partners), total=Max(primary,partners);
    if (slots<=fixed+1) return false;
    size_t width=slots-fixed-1;
    GinState gin;
    initGinState(&gin,index);
    Pending *entries=palloc0_array(Pending,n);
    PendingMask mask={.column=(OffsetNumber)mask_col,.bit=DatumGetInt16(mask_key),
                      .endpoint=endpoint,.partners=partners_map,.partner_role=partner_role};
    bool complete=pending_members(&gin,path_col,wanted,entries,&mask,NULL);
    if (complete) {
        const lp_id *other=partners ? lp_idmap_keys(partners_map) : NULL;
        for (size_t i=0;i<n;i++) sort_pending(entries+i);
        sort_pending(&mask.tids);
        for (size_t at=0;at<total;at+=width) {
            size_t len=Min(width,total-at);
            size_t off=split_other ? at : 0;
            /* Only the first slice with every primary key may retire the
             * partner union. Required member postings remain conjunctive. */
            size_t recheck_keys=!at && split_other && partner_role!=PATH_MEMBER ? partners : 0;
            *packed_recheck=masked_slice(&gin,path_col,mask_col,mask_key,endpoint,lp_idmap_keys(wanted),count,entries,
                         split_other ? 0 : at,split_other ? primary : len,
                         other ? other+off : NULL,entries+primary+off,
                         split_other ? len : partners,partner_role,&mask.tids,bitmap,nominated,recheck_keys);
            if (*packed_recheck) break;
        }
    }
    lp_vec_free(&mask.tids);
    for (size_t k=0;k<n;k++) lp_vec_free(entries+k);
    pfree(entries);
    return complete;
}

static bool pair_visible(void *ctx, ItemPointer tid)
{
    return posting_visible(ctx,tid);
}

static int64 count_pair_postings(GinState *gin, int col, PostingVis *vis,
                                 const lp_id *id_a, Pending *pend_a,
                                 const lp_id *id_b, Pending *pend_b)
{
    PostingStream sa, sb;
    posting_stream_begin(&sa, gin, col, vis, id_a, pend_a);
    if (sa.done) { posting_stream_end(&sa); return 0; }
    posting_stream_begin(&sb, gin, col, vis, id_b, pend_b);
    int64 matches = 0;
    while (!sa.done && !sb.done) {
        CHECK_FOR_INTERRUPTS();
        /* Fast bit-identical leaf-vs-leaf 64-bit integer merge when no pending
         * entries remain on either stream. Eliminates per-TID stream dispatch
         * and external ginCompareItemPointers calls on multi-million posting trees. */
        if (sa.pnext >= sa.pending->n && sb.pnext >= sb.pending->n &&
            !sa.tree_done && !sb.tree_done && sa.items && sb.items &&
            sa.idx >= 1 && sa.idx <= sa.nitems &&
            sb.idx >= 1 && sb.idx <= sb.nitems &&
            ItemPointerEquals(&sa.items[sa.idx - 1], &sa.cur) &&
            ItemPointerEquals(&sb.items[sb.idx - 1], &sb.cur)) {
            int ia = sa.idx - 1, na = sa.nitems;
            int ib = sb.idx - 1, nb = sb.nitems;
            const ItemPointerData *pa = sa.items;
            const ItemPointerData *pb = sb.items;
            bool both_vis = sa.leaf_all_vis || sb.leaf_all_vis;
            uint64 a_val = tid_u64(&pa[ia]);
            uint64 b_val = tid_u64(&pb[ib]);
            uint64 a_hi = tid_u64(&pa[na - 1]);
            uint64 b_hi = tid_u64(&pb[nb - 1]);

            if (a_hi < b_val) {
                ia = na;
            } else if (b_hi < a_val) {
                ib = nb;
            } else {
                while (ia < na && ib < nb) {
                    if (a_val == b_val) {
                        if (both_vis || posting_visible(vis, (ItemPointer)&pa[ia]))
                            matches++;
                        uint64 pv = a_val;
                        do { ia++; } while (ia < na && (a_val = tid_u64(&pa[ia])) == pv);
                        do { ib++; } while (ib < nb && (b_val = tid_u64(&pb[ib])) == pv);
                    } else if (a_val < b_val) {
                        ia = leaf_seek(pa, ia, na, b_val);
                        if (ia < na) a_val = tid_u64(pa + ia);
                    } else {
                        ib = leaf_seek(pb, ib, nb, a_val);
                        if (ib < nb) b_val = tid_u64(pb + ib);
                    }
                }
            }

            if (ia < na) {
                sa.cur = pa[ia];
                sa.prev = pa[ia];
                sa.has_prev = true;
                sa.cur_all_vis = sa.leaf_all_vis;
                sa.idx = ia + 1;
            } else {
                sa.prev = pa[na - 1];
                sa.has_prev = true;
                sa.idx = na;
            }
            if (ib < nb) {
                sb.cur = pb[ib];
                sb.prev = pb[ib];
                sb.has_prev = true;
                sb.cur_all_vis = sb.leaf_all_vis;
                sb.idx = ib + 1;
            } else {
                sb.prev = pb[nb - 1];
                sb.has_prev = true;
                sb.idx = nb;
            }
            if (ia >= na) posting_stream_advance(&sa, vis, ib < nb ? &sb.cur : NULL);
            if (!sa.done && ib >= nb) posting_stream_advance(&sb, vis, &sa.cur);
            continue;
        }

        int cmp = ginCompareItemPointers(&sa.cur, &sb.cur);
        if (cmp == 0) {
            if (sa.cur_all_vis || sb.cur_all_vis || posting_visible(vis, &sa.cur))
                matches++;
            posting_stream_advance(&sa, vis, NULL);
            if (!sa.done) posting_stream_advance(&sb, vis, &sa.cur);
        } else if (cmp < 0) {
            posting_stream_advance(&sa, vis, &sb.cur);
        } else {
            posting_stream_advance(&sb, vis, &sa.cur);
        }
    }
    posting_stream_end(&sb);
    posting_stream_end(&sa);
    return matches;
}

static int64 recheck_bitmap(Relation table, AttrNumber path, TIDBitmap *bitmap,
                            const lp_id *ids, int n, Snapshot snap)
{
    TableScanDesc heap=table_beginscan_bm(table,snap,0,NULL);
    heap->st.rs_tbmiterator=tbm_begin_iterate(bitmap,NULL,InvalidDsaPointer);
    TupleTableSlot *slot=table_slot_create(table,NULL);
    bool recheck;
    uint64 lossy=0,exact=0;
    int64 count=0;
    while (table_scan_bitmap_next_tuple(heap,slot,&recheck,&lossy,&exact)) {
        CHECK_FOR_INTERRUPTS();
        if (!recheck) count++;
        else {
            bool missing=false;
            Datum path_datum=slot_getattr(slot,path,&missing);
            if (missing) elog(ERROR,"salience: missing physicality path");
            ScopedGeo g=geo_of(path_datum);
            if (lp_path_holds(g.p,ids,(size_t)n,true)) count++;
            geo_free(&g);
        }
        ExecClearTuple(slot);
    }
    ExecDropSingleTupleTableSlot(slot);
    tbm_end_iterate(&heap->st.rs_tbmiterator);
    table_endscan(heap);
    return count;
}

static int64 count_members(Relation table, AttrNumber path, IndexScanDesc scan,
                           ScanKeyData *key, Oid element, const lp_id *ids, int n)
{
    ArrayType *members=id_array_of(element,ids,n);
    key->sk_argument=PointerGetDatum(members);
    index_rescan(scan,key,1,NULL,0);
    TIDBitmap *bitmap=tbm_create((Size)work_mem*1024,NULL);
    index_getbitmap(scan,bitmap);
    int64 count=0;
    if (!tbm_is_empty(bitmap)) {
        OffsetNumber offsets[TBM_MAX_TUPLES_PER_PAGE];
        TBMPrivateIterator *it=tbm_begin_private_iterate(bitmap);
        TBMIterateResult page;
        Buffer vm=InvalidBuffer;
        IndexFetchTableData *fetch=NULL;
        TupleTableSlot *slot=NULL;
        bool recheck=false;
        while (tbm_private_iterate(it,&page)) {
            CHECK_FOR_INTERRUPTS();
            if (page.lossy || page.recheck) {
                recheck=true;
                break;
            }
            int tuples=tbm_extract_page_tuple(&page,offsets,lengthof(offsets));
            if (VM_ALL_VISIBLE(table,page.blockno,&vm)) count+=tuples;
            else {
                /* A GIN posting alone does not prove snapshot visibility.
                 * An uncommitted insert, a delete or a HOT chain must be
                 * resolved before this TID can change any weight. Reuse one
                 * index-fetch descriptor so consecutive TIDs on the same page
                 * keep the heap buffer pinned instead of re-reading per tuple. */
                if (!fetch) {
                    fetch=table_index_fetch_begin(table);
                    slot=table_slot_create(table,NULL);
                }
                for (int i=0;i<tuples;i++) {
                    ItemPointerData tid;
                    ItemPointerSet(&tid,page.blockno,offsets[i]);
                    bool call_again=false;
                    if (table_index_fetch_tuple(fetch,&tid,scan->xs_snapshot,slot,&call_again,NULL)) {
                        count++;
                        ExecClearTuple(slot);
                    }
                }
            }
        }
        if (slot) ExecDropSingleTupleTableSlot(slot);
        if (fetch) table_index_fetch_end(fetch);
        if (BufferIsValid(vm)) ReleaseBuffer(vm);
        tbm_end_private_iterate(it);
        /* A lossy page stores no tuple count. Re-evaluate the complete
         * bitmap with the same snapshot instead of guessing its density. */
        if (recheck) count=recheck_bitmap(table,path,bitmap,ids,n,scan->xs_snapshot);
    }
    tbm_free(bitmap);
    pfree(members);
    return count;
}

int64 lp_pg_count_members_uncached(Oid phys_oid, const lp_id *ids,
                          int nu, int64 *df, const lp_id *variants, int nv, int64 *variant_df,
                          SalPair *pairs, int npairs)
{
    if (GinFuzzySearchLimit)
        ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                       errmsg("salience requires gin_fuzzy_search_limit=0")));
    Oid element=get_atttype(phys_oid,get_attnum(phys_oid,"entity"));
    Oid array_type=get_array_type(element);
    const Oid *parts=NULL;
    int ncanon=lp_pg_canonical_partitions("physicality",&parts,NULL,NULL,NULL);
    Snapshot snap=GetActiveSnapshot();
    lp_idmap *wanted=lp_idmap_new();
    for (int i=0;i<nu;i++) {
        CHECK_FOR_INTERRUPTS();
        lp_idmap_put(wanted,ids+i,NULL);
    }
    for (int i=0;i<nv;i++) {
        CHECK_FOR_INTERRUPTS();
        lp_idmap_put(wanted,variants+i,NULL);
    }
    size_t nkeys=lp_idmap_count(wanted);
    lp_id *sorted=nkeys ? palloc_array(lp_id,nkeys) : NULL;
    int64 *partition=nkeys ? palloc_array(int64,nkeys) : NULL;
    if (nkeys) memcpy(sorted,lp_idmap_keys(wanted),nkeys*sizeof *sorted);
    if (nkeys>1) lp_sort(sorted,nkeys,sizeof *sorted,lp_id_cmp);
    int64 total=lp_pg_posting_population();
    if (!nkeys) {
        lp_idmap_free(wanted);
        return total;
    }
    for (int p=0;p<(ncanon?ncanon:1);p++) {
        CHECK_FOR_INTERRUPTS();
        Oid part=ncanon?parts[p]:phys_oid;
        Relation table=table_open(part,AccessShareLock);
        if (table->rd_rel->relkind==RELKIND_PARTITIONED_TABLE || !RelationGetNumberOfBlocks(table)) {
            table_close(table,NoLock);
            continue;
        }
        AttrNumber path=get_attnum(part,"path");
        int col=0;
        Oid operation=InvalidOid;
        Relation index=lp_pg_gin_part_index(phys_oid,table,path,array_type,7,NIL,false,p,&col,&operation,NULL);
        if (nkeys > 0) {
            IndexScanDesc scan=NULL;
            ScanKeyData key;
            GinState gin;
            initGinState(&gin,index);
            Pending *entries=palloc0_array(Pending,nkeys);
            bool direct=pending_members(&gin,col,wanted,entries,NULL,NULL);
            if (!direct) {
                scan=index_beginscan_bitmap(index,snap,NULL,1);
                ScanKeyEntryInitialize(&key,0,col,7,array_type,index->rd_indcollation[col-1],operation,(Datum)0);
            }
            int64 *here=palloc0_array(int64,nu ? nu : 1);
            PostingVis vis={.table=table,.snap=snap,.vm=lp_pg_vm_pins(table,direct && nkeys>1),.vm_blk=InvalidBlockNumber};
            MemoryContext reuse=NULL;
            PgPairSeries *series=NULL;
            if (direct && npairs && !IsolationIsSerializable() &&
                nkeys<=Min(MaxAllocSize,(Size)work_mem*1024/4)/sizeof *series) {
                /* Leaves live exactly as long as this partition. Bump
                 * allocation packs their variable lengths without rounding
                 * each to a power-of-two chunk. Reserve a block of growth
                 * above the capture watermark in count_member_set. */
                reuse=BumpContextCreate(CurrentMemoryContext,"Laplace GIN pair leaves",
                                         0,ALLOCSET_DEFAULT_INITSIZE,lp_pg_pair_block_size());
                series=MemoryContextAllocZero(reuse,nkeys*sizeof *series);
                for (int i=0;i<npairs;i++) {
                    CHECK_FOR_INTERRUPTS();
                    series[lp_idmap_find(wanted,ids+pairs[i].ua)].memory=reuse;
                    series[lp_idmap_find(wanted,ids+pairs[i].ub)].memory=reuse;
                }
            }
            instr_time start,measured,done;
            bool profile=npairs && message_level_is_interesting(DEBUG1);
            if (profile) INSTR_TIME_SET_CURRENT(start);
            if (direct) count_member_set(&gin,col,&vis,wanted,sorted,entries,partition,series,ids,pairs,npairs);
            for (int i=0;i<nu;i++) {
                CHECK_FOR_INTERRUPTS();
                /* Tier belongs to a physicality path. A single observed tier
                 * is not a global bound on other uses of this identity. */
                here[i]=direct ? partition[lp_idmap_find(wanted,ids+i)]
                               : count_members(table,path,scan,&key,element,ids+i,1);
                df[i]+=here[i];
            }
            for (int i=0;i<nv;i++) {
                CHECK_FOR_INTERRUPTS();
                variant_df[i]+=direct ? partition[lp_idmap_find(wanted,variants+i)]
                                      : count_members(table,path,scan,&key,element,variants+i,1);
            }
            if (profile) INSTR_TIME_SET_CURRENT(measured);
            int intersected=0,cursors=0;
            for (int i=0;i<npairs;i++) {
                CHECK_FOR_INTERRUPTS();
                int a=pairs[i].ua,b=pairs[i].ub;
                if (!here[a] || !here[b]) continue;
                if (direct) {
                    int pa=(here[a]<=here[b]) ? a : b;
                    int pb=(here[a]<=here[b]) ? b : a;
                    size_t ia=lp_idmap_find(wanted,ids+pa),ib=lp_idmap_find(wanted,ids+pb);
                    if (series && series[ia].complete && series[ib].complete) {
                        pairs[i].co+=lp_pg_pair_intersection(series+ia,series+ib,pair_visible,&vis);
                        intersected++;
                    } else {
                        pairs[i].co+=count_pair_postings(&gin,col,&vis,ids+pa,entries+ia,ids+pb,entries+ib);
                        cursors++;
                    }
                } else {
                    if (!scan) {
                        scan=index_beginscan_bitmap(index,snap,NULL,1);
                        ScanKeyEntryInitialize(&key,0,col,7,array_type,index->rd_indcollation[col-1],operation,(Datum)0);
                    }
                    lp_id both[]={ids[a],ids[b]};
                    pairs[i].co+=count_members(table,path,scan,&key,element,both,2);
                }
            }
            if (profile) {
                INSTR_TIME_SET_CURRENT(done);
                INSTR_TIME_SUBTRACT(done,measured);
                INSTR_TIME_SUBTRACT(measured,start);
                elog(DEBUG1,"Laplace posting pairs %s compressed=%d cursors=%d bytes=%zu counts_ms=%.3f pairs_ms=%.3f",
                    RelationGetRelationName(index),intersected,cursors,reuse ? MemoryContextMemAllocated(reuse,true) : (Size)0,
                    INSTR_TIME_GET_MILLISEC(measured),INSTR_TIME_GET_MILLISEC(done));
            }
            if (reuse) MemoryContextDelete(reuse);
            posting_vis_end(&vis);
            for (size_t i=0;i<nkeys;i++) lp_vec_free(entries+i);
            pfree(entries);
            pfree(here);
            if (scan) index_endscan(scan);
        }
        index_close(index,NoLock);
        table_close(table,NoLock);
    }
    if (partition) pfree(partition);
    if (sorted) pfree(sorted);
    lp_idmap_free(wanted);
    return total;
}

/* When the caller did not request claims, there is no complete claim
 * census to subtract. Merge the exact claim-bit postings with the member
 * stream and prove cap+1 visible observations before retiring this key. */
static bool enough_observations(GinState *gin,int col,PostingVis *vis,const lp_id *key,
                                Pending *pending,PendingMask *claims,int64 target)
{
    sort_pending(pending);
    PostingStream members,mask;
    posting_stream_begin(&members,gin,col,vis,key,pending);
    if(members.done || ((members.tree_done || members.rightmost) &&
       (uint64)members.nitems+pending->n<(uint64)target)){
        posting_stream_end(&members);
        return false;
    }
    posting_stream_key(&mask,gin,claims->column,NULL,Int16GetDatum(claims->bit),&claims->tids);
    while(!members.done && target>0){
        ItemPointerData tid=members.cur;
        if(!mask.done && ginCompareItemPointers(&mask.cur,&tid)<0)
            posting_stream_advance(&mask,NULL,&tid);
        if((mask.done || !ItemPointerEquals(&mask.cur,&tid)) &&
           (members.cur_all_vis || posting_visible(vis,&tid)))target--;
        posting_stream_advance(&members,vis,NULL);
    }
    posting_stream_end(&mask);
    posting_stream_end(&members);
    return !target;
}

/* Within one single-tier partition each visible posting is a distinct
 * entity. Subtract the complete global claim count as an upper bound.
 * Counts pooled across tiers could count the same holder twice. */
void lp_pg_pre_retire_obs_hubs(Oid phys_oid, lp_idmap *wanted, int64 cap, bool bounded_claims, bool observations_only,
                               uint64 *saturated_out, uint64 *retired_out)
{
    size_t nkeys=lp_idmap_count(wanted);
    if (!nkeys || cap<0 || GinFuzzySearchLimit || IsolationIsSerializable()) return;
    Oid element=get_atttype(phys_oid,get_attnum(phys_oid,"entity"));
    Oid array_type=get_array_type(element);
    const Oid *parts=NULL;
    int ncanon=lp_pg_canonical_partitions("physicality",&parts,NULL,NULL,NULL);
    Snapshot snap=GetActiveSnapshot();
    const int16 *lo=NULL,*hi=NULL;
    if(!ncanon || lp_pg_canonical_tier_bounds("physicality",&lo,&hi)!=ncanon)return;
    size_t active=0;
    for (size_t i=0;i<nkeys;i++) {
        HolderKey *hk=lp_idmap_at(wanted,i);
        if (hk->held[0]<=(uint64)cap && (!bounded_claims || hk->held[1]<=(uint64)cap)) active++;
    }
    const lp_id *keys=lp_idmap_keys(wanted);
    for (int p=0;p<ncanon && active>0;p++) {
        CHECK_FOR_INTERRUPTS();
        if(lo[p]!=hi[p])continue;
        Oid part=parts[p];
        Relation table=table_open(part,AccessShareLock);
        if (table->rd_rel->relkind==RELKIND_PARTITIONED_TABLE || !RelationGetNumberOfBlocks(table)) {
            table_close(table,NoLock);
            continue;
        }
        AttrNumber path=get_attnum(part,"path");
        int col=0;
        Oid operation=InvalidOid;
        Relation index=lp_pg_gin_part_index(phys_oid,table,path,array_type,7,NIL,false,p,&col,&operation,NULL);
        GinState gin;
        initGinState(&gin,index);
        Pending *entries=palloc0_array(Pending,nkeys);
        PendingMask claims={.bit=0};
        if(observations_only){
            AttrNumber mask=get_attnum(part,"mask");
            for(int k=0;k<index->rd_index->indnkeyatts;k++)
                if(index->rd_index->indkey.values[k]==mask)claims.column=(OffsetNumber)(k+1);
        }
        if ((!observations_only || claims.column) &&
            pending_members(&gin,col,wanted,entries,observations_only?&claims:NULL,NULL)) {
            sort_pending(&claims.tids);
            PostingVis vis={.table=table,.snap=snap,.vm=lp_pg_vm_pins(table,nkeys>1),.vm_blk=InvalidBlockNumber};
            for (size_t i=0;i<nkeys;i++) {
                HolderKey *hk=lp_idmap_at(wanted,i);
                CHECK_FOR_INTERRUPTS();
                if (hk->held[0]>(uint64)cap || (bounded_claims && hk->held[1]>(uint64)cap)) continue;
                int64 target=cap+1+(int64)hk->held[1];
                if (observations_only ? enough_observations(&gin,col,&vis,keys+i,entries+i,&claims,target)
                                      : count_postings_capped(&gin,col,&vis,keys+i,entries+i,target)>=target) {
                    hk->held[0]=(uint64)cap+1;
                    (*saturated_out)++;
                    (*retired_out)++;
                    active--;
                }
            }
            posting_vis_end(&vis);
        }
        lp_vec_free(&claims.tids);
        for (size_t i=0;i<nkeys;i++) lp_vec_free(entries+i);
        pfree(entries);
        index_close(index,NoLock);
        table_close(table,NoLock);
    }
}
