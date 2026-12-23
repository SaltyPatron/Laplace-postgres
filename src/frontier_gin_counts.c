/* Each count is for one ID or an intersection of two distinct IDs.
 * Strategy 7 uses path membership keys for ALL inputs. Let the access
 * method merge pending, inline and posting-tree entries and deduplicate
 * TIDs. Page predictions and planner row counts are not evidence. */
#include "frontier_gin_internal.h"
#include "access/visibilitymap.h"

/* A single posting list is already ordered by heap TID. Avoid building a
 * large bitmap just to count it. Collect pending TIDs first, then merge
 * them with the inline list or every leaf of the posting tree. Cleanup
 * can move an item between those reads, so count each TID only once. */
typedef lp_vec(ItemPointerData) Pending;
typedef struct {
    Relation table;
    Snapshot snap;
    Buffer vm;
    BlockNumber vm_blk;
    bool vm_all_vis;
    IndexFetchTableData *fetch;
    TupleTableSlot *slot;
    Pending *pending;
    size_t next;
    int64 count;
    int64 limit;
} PostingCount;

static int tid_order(const void *a, const void *b)
{
    return ginCompareItemPointers((ItemPointer)a,(ItemPointer)b);
}

static bool pending_members(GinState *gin, int col, lp_idmap *wanted, Pending *entries)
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
            if (gintuple_get_attrnum(gin,t)!=(OffsetNumber)col) continue;
            GinNullCategory cat=GIN_CAT_NORM_KEY;
            Datum key=gintuple_get_key(gin,t,&cat);
            if (cat!=GIN_CAT_NORM_KEY || VARSIZE_ANY_EXHDR(key)!=1+sizeof(lp_id)) continue;
            const uint8 *b=(const uint8 *)VARDATA_ANY(key);
            if (b[0]) continue;
            lp_id id;
            memcpy(&id,b+1,sizeof(id));
            int64 at=lp_idmap_find(wanted,&id);
            if (at>=0) lp_push(entries+at,t->t_tid);
        }
        blk=GinPageGetOpaque(page)->rightlink;
    }
    UnlockReleaseBuffer(buf);
    return true;
}

static inline bool posting_visible(PostingCount *c, ItemPointer tid)
{
    BlockNumber blk = ItemPointerGetBlockNumber(tid);
    if (blk != c->vm_blk) {
        c->vm_blk = blk;
        c->vm_all_vis = VM_ALL_VISIBLE(c->table, blk, &c->vm);
    }
    if (c->vm_all_vis) return true;
    if (!c->fetch) {
        c->fetch = table_index_fetch_begin(c->table);
        c->slot = table_slot_create(c->table, NULL);
    }
    bool call_again = false;
    bool ok = table_index_fetch_tuple(c->fetch, tid, c->snap, c->slot, &call_again, NULL);
    if (ok) ExecClearTuple(c->slot);
    return ok;
}

static void merge_postings(PostingCount *c, ItemPointer items, int n)
{
    Pending *p=c->pending;
    for (int i=0;i<n;i++) {
        while (c->next<p->n && ginCompareItemPointers(p->v+c->next,items+i)<=0) {
            ItemPointer tid=p->v+c->next++;
            if (!ItemPointerEquals(tid,items+i) && posting_visible(c,tid)) {
                c->count++;
                if (c->limit>0 && c->count>=c->limit) return;
            }
        }
        if (posting_visible(c,items+i)) {
            c->count++;
            if (c->limit>0 && c->count>=c->limit) return;
        }
    }
}

static int64 count_postings_capped(GinState *gin, int col, Relation table, Snapshot snap,
                                   const lp_id *id, Pending *pending, int64 limit)
{
    if (pending->n>1) {
        lp_sort(pending->v,pending->n,sizeof(ItemPointerData),tid_order);
        size_t unique=1;
        for (size_t i=1;i<pending->n;i++) {
            if (!ItemPointerEquals(pending->v+unique-1,pending->v+i))
                pending->v[unique++]=pending->v[i];
        }
        pending->n=unique;
    }
    PostingCount count={.table=table,.snap=snap,.vm=InvalidBuffer,.vm_blk=InvalidBlockNumber,
                        .vm_all_vis=false,.pending=pending,.limit=limit};
    Datum key=lp_pg_gin_path_member_key(id);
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
    pfree(DatumGetPointer(key));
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
        ItemPointerSetMin(&last);
        for (;;) {
            CHECK_FOR_INTERRUPTS();
            Page page=BufferGetPage(buf);
            n=0;
            items=GinPageIsDeleted(page)?NULL:GinDataLeafPageGetItems(page,&n,last);
            if (items) {
                /* Hold the pin, not the index lock, across visibility
                 * checks. Resume past the last TID even after a split. */
                LockBuffer(buf,GIN_UNLOCK);
                merge_postings(&count,items,n);
                if (n) last=items[n-1];
                pfree(items);
                LockBuffer(buf,GIN_SHARE);
                if (count.limit>0 && count.count>=count.limit) break;
            }
            if (GinPageRightMost(page)) break;
            buf=ginStepRight(buf,gin->index,GIN_SHARE);
        }
        UnlockReleaseBuffer(buf);
    }
    while (count.next<pending->n && !(count.limit>0 && count.count>=count.limit))
        if (posting_visible(&count,pending->v+count.next++)) count.count++;
    if (count.slot) ExecDropSingleTupleTableSlot(count.slot);
    if (count.fetch) table_index_fetch_end(count.fetch);
    if (BufferIsValid(count.vm)) ReleaseBuffer(count.vm);
    return count.count;
}

static int64 count_postings(GinState *gin, int col, Relation table, Snapshot snap,
                            const lp_id *id, Pending *pending)
{
    return count_postings_capped(gin, col, table, snap, id, pending, 0);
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
            Geo g=geo_of(path_datum);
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

int64 lp_pg_member_counts(Oid phys_oid, const lp_id *ids,
                          int nu, int64 *df, const lp_id *variants, int nv, int64 *variant_df,
                          SalPair *pairs, int npairs)
{
    if (GinFuzzySearchLimit)
        ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                       errmsg("salience requires gin_fuzzy_search_limit=0")));
    Oid element=get_atttype(phys_oid,get_attnum(phys_oid,"entity"));
    Oid array_type=get_array_type(element);
    const Oid *parts=NULL, *pks=NULL;
    int ncanon=lp_pg_canonical_partitions("physicality",&parts,&pks,NULL,NULL);
    Snapshot snap=GetActiveSnapshot();
    lp_idmap *wanted=lp_idmap_new();
    for (int i=0;i<nu;i++) lp_idmap_put(wanted,ids+i,NULL);
    for (int i=0;i<nv;i++) lp_idmap_put(wanted,variants+i,NULL);
    int64 total=0;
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
        Relation index=lp_pg_gin_part_index(phys_oid,table,path,array_type,7,NIL,false,p,&col,&operation);
        int64 pending=0;
        if (RelationGetNumberOfBlocks(index)>GIN_METAPAGE_BLKNO) {
            Buffer mbuf=ReadBuffer(index,GIN_METAPAGE_BLKNO);
            LockBuffer(mbuf,GIN_SHARE);
            pending=GinPageGetMeta(BufferGetPage(mbuf))->nPendingHeapTuples;
            UnlockReleaseBuffer(mbuf);
        }
        /* This normalization estimate is separate from every measured df
         * and intersection. Its population is independent of prompt order. */
        total+=lp_pg_gin_part_rows(table,part,ncanon && pks?pks[p]:InvalidOid,pending,snap);
        size_t nkeys=lp_idmap_count(wanted);
        if (nkeys > 0) {
            IndexScanDesc scan=NULL;
            ScanKeyData key;
            GinState gin;
            initGinState(&gin,index);
            Pending *entries=palloc0_array(Pending,nkeys);
            bool direct=pending_members(&gin,col,wanted,entries);
            if (!direct) {
                scan=index_beginscan_bitmap(index,snap,NULL,1);
                ScanKeyEntryInitialize(&key,0,col,7,array_type,index->rd_indcollation[col-1],operation,(Datum)0);
            }
            int64 *here=palloc0_array(int64,nu ? nu : 1);
            for (int i=0;i<nu;i++) {
                /* Tier belongs to a physicality path. A single observed tier
                 * is not a global bound on other uses of this identity. */
                here[i]=direct ? count_postings(&gin,col,table,snap,ids+i,entries+lp_idmap_find(wanted,ids+i))
                               : count_members(table,path,scan,&key,element,ids+i,1);
                df[i]+=here[i];
            }
            for (int i=0;i<nv;i++)
                variant_df[i]+=direct ? count_postings(&gin,col,table,snap,variants+i,entries+lp_idmap_find(wanted,variants+i))
                                      : count_members(table,path,scan,&key,element,variants+i,1);
            for (size_t i=0;i<nkeys;i++) lp_vec_free(entries+i);
            pfree(entries);
            for (int i=0;i<npairs;i++) {
                int a=pairs[i].ua,b=pairs[i].ub;
                if (!here[a] || !here[b]) continue;
                if (!scan) {
                    scan=index_beginscan_bitmap(index,snap,NULL,1);
                    ScanKeyEntryInitialize(&key,0,col,7,array_type,index->rd_indcollation[col-1],operation,(Datum)0);
                }
                lp_id both[]={ids[a],ids[b]};
                pairs[i].co+=count_members(table,path,scan,&key,element,both,2);
            }
            pfree(here);
            if (scan) index_endscan(scan);
        }
        index_close(index,NoLock);
        table_close(table,NoLock);
    }
    lp_idmap_free(wanted);
    return total;
}

/* Exact MVCC observation-hub pre-retirement for laplace_forward_holders.
 * Pass 1 already counted exact visible claims (held[1]) per key. Because claims
 * and observations partition physicality, any key whose visible total postings
 * exceed cap + held[1] has strictly > cap observations. Stopping count_postings
 * at cap + 1 + held[1] retires million-posting stopwords in ~0.1 ms instead of
 * building and discarding multi-million-TID GIN bitmaps during Pass 2. */
void lp_pg_pre_retire_obs_hubs(Oid phys_oid, lp_idmap *wanted, int64 cap,
                               uint64 *saturated_out, uint64 *retired_out)
{
    size_t nkeys=lp_idmap_count(wanted);
    if (!nkeys || cap<0 || GinFuzzySearchLimit) return;
    Oid element=get_atttype(phys_oid,get_attnum(phys_oid,"entity"));
    Oid array_type=get_array_type(element);
    const Oid *parts=NULL;
    int ncanon=lp_pg_canonical_partitions("physicality",&parts,NULL,NULL,NULL);
    Snapshot snap=GetActiveSnapshot();
    int64 *seen=palloc0_array(int64,nkeys);
    size_t active=0;
    for (size_t i=0;i<nkeys;i++) {
        HolderKey *hk=lp_idmap_at(wanted,i);
        if (hk->held[0]<=(uint64)cap) active++;
    }
    const lp_id *keys=lp_idmap_keys(wanted);
    for (int p=0;p<(ncanon?ncanon:1) && active>0;p++) {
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
        Relation index=lp_pg_gin_part_index(phys_oid,table,path,array_type,7,NIL,false,p,&col,&operation);
        GinState gin;
        initGinState(&gin,index);
        Pending *entries=palloc0_array(Pending,nkeys);
        if (pending_members(&gin,col,wanted,entries)) {
            for (size_t i=0;i<nkeys;i++) {
                HolderKey *hk=lp_idmap_at(wanted,i);
                if (hk->held[0]>(uint64)cap) continue;
                int64 target=cap+1+(int64)hk->held[1];
                int64 rem=target-seen[i];
                if (rem<=0) continue;
                seen[i]+=count_postings_capped(&gin,col,table,snap,keys+i,entries+i,rem);
                if (seen[i]>=target) {
                    hk->held[0]=(uint64)cap+1;
                    (*saturated_out)++;
                    (*retired_out)++;
                    active--;
                }
            }
        }
        for (size_t i=0;i<nkeys;i++) lp_vec_free(entries+i);
        pfree(entries);
        index_close(index,NoLock);
        table_close(table,NoLock);
    }
    pfree(seen);
}
