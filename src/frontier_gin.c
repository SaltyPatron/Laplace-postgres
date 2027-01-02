/* Shared GIN containment scanner and container/holder frontier queries
 * (lp_pg_lookup_containers, laplace_containers, laplace_holders,
 *  laplace_holder_counts, laplace_holders_with_standings). */
#include "frontier_gin_internal.h"
#include "portability/instr_time.h"

/* Only dense tiers intentionally omit the assertion partial index.
 * Authorize heap role rechecks by the actual partition bound, including
 * when the caller cannot supply a cache slot. */
static bool dense_assertion_partition(Relation table)
{
    const Oid *parts;
    const int16 *lower;
    int count = lp_pg_canonical_partitions("physicality", &parts, NULL, NULL, NULL);
    if (lp_pg_canonical_tier_bounds("physicality", &lower, NULL) != count) return false;
    for (int i = 0; i < count; i++)
        if (parts[i] == RelationGetRelid(table)) return lower[i] >= 5;
    return false;
}

/* GIN is the retained containment access contract, just as the primary index
 * is the retained identity access contract. Unknown SPI array sizes can
 * otherwise make the planner scan every physicality at each sparse DAG hop. */
Relation lp_pg_gin_container_index(Relation table,AttrNumber path,Oid array_type,StrategyNumber strategy,List *predicate,int *column,Oid *operation,bool *predicate_matched,Oid *cached_id,int *cached_col,bool *cached_pred){
    bool can_recheck = predicate != NIL && dense_assertion_partition(table);
    if(cached_id && OidIsValid(*cached_id)){
        Relation index=try_relation_open(*cached_id,AccessShareLock);
        if(index && (can_recheck || (cached_pred && *cached_pred)) &&
           index->rd_rel->relam==GIN_AM_OID && index->rd_index && index->rd_index->indrelid==RelationGetRelid(table) &&
           index->rd_index->indisvalid && index->rd_index->indisready && index->rd_index->indislive &&
           (!index->rd_index->indcheckxmin || TransactionIdPrecedes(HeapTupleHeaderGetXmin(index->rd_indextuple->t_data),TransactionXmin)) &&
           *cached_col>=1 && *cached_col<=index->rd_index->indnkeyatts && index->rd_index->indkey.values[*cached_col-1]==path){
            Oid op=get_opfamily_member(index->rd_opfamily[*cached_col-1],get_atttype(RelationGetRelid(table),path),array_type,strategy);
            if(OidIsValid(op)){
                *column=*cached_col;*operation=get_opcode(op);
                if(predicate_matched)*predicate_matched=cached_pred?*cached_pred:(predicate==NIL);
                return index;
            }
        }
        if(index)index_close(index,NoLock);*cached_id=InvalidOid;
    }
    List *indexes=RelationGetIndexList(table);
    Relation found=NULL, fallback=NULL;
    int fb_col=0; Oid fb_op=InvalidOid;
    ListCell *lc;
    foreach(lc,indexes){
        Oid index_id=lfirst_oid(lc);Relation index=index_open(index_id,AccessShareLock);
        if(index->rd_rel->relam==GIN_AM_OID && index->rd_index->indisvalid && index->rd_index->indisready && index->rd_index->indislive &&
           (!index->rd_index->indcheckxmin || TransactionIdPrecedes(HeapTupleHeaderGetXmin(index->rd_indextuple->t_data),TransactionXmin))){
            bool no_pred=heap_attisnull(index->rd_indextuple,Anum_pg_index_indpred,NULL);
            bool exact_pred=(predicate==NIL)?no_pred:(!no_pred && equal(RelationGetIndexPredicate(index),predicate));
            if(exact_pred || (can_recheck && no_pred && !fallback)){
                for(int i=0;i<index->rd_index->indnkeyatts;i++)if(index->rd_index->indkey.values[i]==path){
                    Oid op=get_opfamily_member(index->rd_opfamily[i],get_atttype(RelationGetRelid(table),path),array_type,strategy);
                    if(OidIsValid(op)){
                        if(exact_pred){*column=i+1;*operation=get_opcode(op);found=index;}
                        else{fb_col=i+1;fb_op=get_opcode(op);fallback=index;}
                        break;
                    }
                }
            }
        }
        if(found)break;
        if(index!=fallback)index_close(index,NoLock);
    }
    list_free(indexes);
    if(found){
        if(fallback)index_close(fallback,NoLock);
        if(predicate_matched)*predicate_matched=true;
        if(cached_id){*cached_id=RelationGetRelid(found);*cached_col=*column;if(cached_pred)*cached_pred=true;}
        return found;
    }
    if(fallback){
        *column=fb_col;*operation=fb_op;
        if(predicate_matched)*predicate_matched=false;
        if(cached_id){*cached_id=RelationGetRelid(fallback);*cached_col=*column;if(cached_pred)*cached_pred=false;}
        return fallback;
    }
    ereport(ERROR,(errcode(ERRCODE_UNDEFINED_OBJECT),
        errmsg("Native containment requires a complete %sGIN path index on %s",predicate?"assertion ":"",RelationGetRelationName(table))));
    return NULL;
}

Relation lp_pg_gin_part_index(Oid parent_oid, Relation table, AttrNumber path, Oid array_type,
                              StrategyNumber strategy, List *predicate, bool assertions,
                              int part_idx, int *column, Oid *operation, bool *predicate_matched)
{
    static Oid cached_parent[2] = { InvalidOid, InvalidOid };
    static Oid cached_idx[2][256];
    static int cached_col[2][256];
    static bool cached_pred[2][256];
    static uint64 cached_gen = 0;
    int a_slot = assertions ? 1 : 0;
    uint64 gen = lp_pg_binding_generation();
    if (cached_gen != gen) {
        memset(cached_idx, 0, sizeof(cached_idx));
        memset(cached_col, 0, sizeof(cached_col));
        memset(cached_pred, 0, sizeof(cached_pred));
        cached_parent[0] = cached_parent[1] = InvalidOid;
        cached_gen = gen;
    }
    if (cached_parent[a_slot] != parent_oid) {
        memset(cached_idx[a_slot], 0, sizeof(cached_idx[a_slot]));
        memset(cached_col[a_slot], 0, sizeof(cached_col[a_slot]));
        memset(cached_pred[a_slot], 0, sizeof(cached_pred[a_slot]));
        cached_parent[a_slot] = parent_oid;
    }
    Oid *slot_id = (part_idx >= 0 && part_idx < 256) ? &cached_idx[a_slot][part_idx] : NULL;
    int *slot_col = (part_idx >= 0 && part_idx < 256) ? &cached_col[a_slot][part_idx] : NULL;
    bool *slot_pred = (part_idx >= 0 && part_idx < 256) ? &cached_pred[a_slot][part_idx] : NULL;
    return lp_pg_gin_container_index(table, path, array_type, strategy, predicate, column, operation, predicate_matched, slot_id, slot_col, slot_pred);
}

bool lp_pg_gin_container_matches(TupleTableSlot *slot,AttrNumber path,lp_idmap *wanted,bool all,uint64 *epoch)
{
    bool missing;Datum value=slot_getattr(slot,path,&missing);
    if(missing)ereport(ERROR,(errcode(ERRCODE_DATA_EXCEPTION),errmsg("Native containment path is null")));
    ScopedGeo geometry=geo_of(value);size_t required=lp_idmap_count(wanted),found=0;
    if(all && geometry.p.n<required)return false;
    if(all && ++*epoch==0){
        for(size_t i=0;i<required;i++)*(uint64 *)lp_idmap_at(wanted,i)=0;
        *epoch=1;
    }
    for(size_t i=0;i<geometry.p.n;i++){
        lp_id child=lp_path_id(geometry.p,i);int64 at=lp_idmap_find(wanted,&child);
        if(at<0)continue;if(!all)return true;
        uint64 *seen=lp_idmap_at(wanted,(size_t)at);
        if(*seen!=*epoch){*seen=*epoch;if(++found==required)return true;}
    }
    return false;
}

static void container_remember(TupleTableSlot *slot,AttrNumber id,lp_idmap *parents)
{
    bool missing;Datum value=slot_getattr(slot,id,&missing);
    if(missing)ereport(ERROR,(errcode(ERRCODE_DATA_EXCEPTION),errmsg("Native containment parent identity is null")));
    CarrierLocation *location=lp_idmap_get(parents,(const lp_id *)DatumGetPointer(value),NULL);
    *location=(CarrierLocation){slot->tts_tableOid,slot->tts_tid};
}
static bool container_endpoint_matches(TupleTableSlot *slot,AttrNumber path,lp_idmap *wanted,int endpoint)
{
    bool missing;Datum value=slot_getattr(slot,path,&missing);
    if(missing)ereport(ERROR,(errcode(ERRCODE_DATA_EXCEPTION),errmsg("Native containment path is null")));
    ScopedGeo geometry=geo_of(value);if(!geometry.p.n)return false;
    lp_id first=lp_path_id(geometry.p,0),last=lp_path_id(geometry.p,geometry.p.n-1);
    return ((endpoint&1) && lp_idmap_find(wanted,&first)>=0)
        || ((endpoint&2) && lp_idmap_find(wanted,&last)>=0);
}
/* Required role/membership and structural bits are independent of the
 * OR window. Submit their conjunction once to the composite index. */
static TIDBitmap *qualifying_postings(Relation index,Snapshot snapshot,
                                      ScanKey keys,int count,Size bytes)
{
    TIDBitmap *rows=tbm_create(bytes,NULL);
    IndexScanDesc gate=index_beginscan_bitmap(index,snapshot,NULL,count);
    index_rescan(gate,keys,count,NULL,0);
    index_getbitmap(gate,rows);
    index_endscan(gate);
    return rows;
}

/* Estimate the minimum GIN posting pages required to intersect mask_values[0..nbits-1]
 * on this partition by inspecting only the entry leaf and posting-tree root/downlink.
 * Sets *definitely_empty only when no pending pages exist and a required bit is absent. */
static void estimate_mask_gin_cost(Relation index,int mask_col,const Datum *mask_values,
                                   int nbits,bool has_pending,
                                   uint64 *min_pages_out,bool *definitely_empty_out)
{
    uint64 min_pages=UINT64_MAX;
    bool definitely_empty=false;
    GinState gin;
    initGinState(&gin,index);
    for(int b=0;b<nbits;b++){
        GinBtreeData entry;
        ginPrepareEntryScan(&entry,(OffsetNumber)mask_col,mask_values[b],GIN_CAT_NORM_KEY,&gin);
        GinBtreeStack *leaf=ginFindLeafPage(&entry,true,false);
        BlockNumber root_blk=InvalidBlockNumber;
        bool found=entry.findItem(&entry,leaf);
        uint64 pages=1;
        if(found){
            Page page=BufferGetPage(leaf->buffer);
            IndexTuple tuple=(IndexTuple)PageGetItem(page,PageGetItemId(page,leaf->off));
            if(GinIsPostingTree(tuple))
                root_blk=GinGetPostingTree(tuple);
        }
        LockBuffer(leaf->buffer,GIN_UNLOCK);
        freeGinBtreeStack(leaf);

        if(!found){
            if(!has_pending){
                definitely_empty=true;
                min_pages=0;
                break;
            }
            pages=1;
        }else if(BlockNumberIsValid(root_blk)){
            BlockNumber child_blk=InvalidBlockNumber;
            Buffer rbuf=ReadBuffer(index,root_blk);
            LockBuffer(rbuf,GIN_SHARE);
            Page rpage=BufferGetPage(rbuf);
            if(GinPageIsData(rpage) && !GinPageIsDeleted(rpage) && !GinPageIsLeaf(rpage)){
                OffsetNumber maxoff=GinPageGetOpaque(rpage)->maxoff;
                pages=maxoff>1 ? (uint64)maxoff : 1;
                if(maxoff>=FirstOffsetNumber)
                    child_blk=PostingItemGetBlockNumber(GinDataPageGetPostingItem(rpage,FirstOffsetNumber));
            }
            UnlockReleaseBuffer(rbuf);
            if(BlockNumberIsValid(child_blk)){
                Buffer cbuf=ReadBuffer(index,child_blk);
                LockBuffer(cbuf,GIN_SHARE);
                Page cpage=BufferGetPage(cbuf);
                if(GinPageIsData(cpage) && !GinPageIsDeleted(cpage) && !GinPageIsLeaf(cpage)){
                    OffsetNumber cmax=GinPageGetOpaque(cpage)->maxoff;
                    if(cmax>1)pages*=(uint64)cmax;
                }
                UnlockReleaseBuffer(cbuf);
            }
        }
        if(pages<min_pages)min_pages=pages;
    }
    if(min_pages==UINT64_MAX)min_pages=1;
    *min_pages_out=min_pages;
    *definitely_empty_out=definitely_empty;
}

/* Shared GIN nomination for overlap, all-key containment and endpoint sets.
 * Endpoint seeks union existing first/last postings into one bounded bitmap;
 * they never acquire all the text parents of a common predicate or word.
 * Array windows are transport bounds; lossy rechecks use the complete set. */
/* One overlap probe per bounded frontier, not one SQL executor per key or
 * partition. Per-part mode preserves request occurrences. A cap classifies
 * each key's claim and observation sets independently: a saturated set emits
 * one hub marker and none of whichever rows the heap happened to return. */
static bool holder_row(TupleTableSlot *slot,void *context);
static bool key_active(lp_idmap *wanted,size_t at,uint64 h_kinds,uint64 nom_cap,int dir){
    if(h_kinds){const HolderKey *hk=lp_idmap_at(wanted,at);return ((h_kinds&1) && hk->held[1]<nom_cap) || ((h_kinds&2) && hk->held[0]<nom_cap);}
    return ((const ClaimKey *)lp_idmap_at(wanted,at))->nominated[dir]<nom_cap;
}
void lp_pg_gin_scan_container_rows(Relation parent,const char *column,lp_idmap *wanted,StrategyNumber strategy,
                                   lp_idmap *required,bool required_any,int endpoint,lp_idmap *opposite,lp_mask256 bits,bool assertions,uint64 nom_cap,int16 min_floor,int16 max_ceil,ContainerVisit visit,void *context)
{
    if(GinFuzzySearchLimit)
        ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),errmsg("Native containment requires exact GIN search (gin_fuzzy_search_limit=0)")));
    Oid element=get_atttype(RelationGetRelid(parent),get_attnum(RelationGetRelid(parent),column));
    Oid array_type=get_array_type(element);
    Oid assertion_function=InvalidOid;
    if(assertions){
        Oid arguments[]={get_atttype(RelationGetRelid(parent),get_attnum(RelationGetRelid(parent),"path")),INT2OID};
        assertion_function=LookupFuncName(list_make2(makeString(get_namespace_name(lp_pg_schema())),makeString("laplace_path_has_roles")),2,arguments,false);
    }
    PartitionDesc partdesc=parent->rd_rel->relkind==RELKIND_PARTITIONED_TABLE?RelationGetPartitionDesc(parent,true):NULL;
    int nparts=partdesc?partdesc->nparts:1;
    bool prune_tier=((assertions || min_floor>=0 || max_ceil>0) && partdesc!=NULL && RelationGetNamespace(parent)==lp_pg_schema() &&
                     strcmp(RelationGetRelationName(parent),"physicality")==0);
    const Oid *canon_parts=NULL;const int16 *min_t=NULL,*max_t=NULL;int n_canon=0;
    if(prune_tier){
        n_canon=lp_pg_canonical_partitions("physicality",&canon_parts,NULL,NULL,NULL);
        (void)lp_pg_canonical_tier_bounds("physicality",&min_t,&max_t);
        if(!min_t || !max_t || n_canon!=nparts)prune_tier=false;
    }
    Snapshot snapshot=GetActiveSnapshot();
    MemoryContext scratch=AllocSetContextCreate(CurrentMemoryContext,"Native GIN tuple",ALLOCSET_SMALL_SIZES);
    size_t budget=frontier_window_ids(),unique=lp_idmap_count(wanted);uint64 epoch=0;bool proceed=true;
    /* Opposite roles are independent postings. Build each union once,
     * then intersect by TID. The visitor verifies complete endpoints and
     * direction on the packed path even for lossy bitmap pages. */
    size_t nopposite=opposite?lp_idmap_count(opposite):0;
    bool first_leaf=true;
    elog(DEBUG1,"Native containment frontier: %zu IDs; strategy %u; endpoint %d",unique,strategy,endpoint);
    size_t nrequired=required?lp_idmap_count(required):0;
    /* Endpoint and ordinary membership are independent keys of the same
     * path. The posting intersection is necessary but not sufficient for a
     * predicate in the middle. claim_nominate checks its packed position. */
    ArrayType *required_keys=nrequired?id_array_of(element,lp_idmap_keys(required),(int)(required_any?nrequired:Min(budget,nrequired))):NULL;
    Datum mask_values[LP_MASK256_BITS];
    int nbits=lp_pg_mask256_keys(&bits,mask_values);
    ArrayType *mask_keys=nbits?construct_array(mask_values,nbits,INT2OID,2,true,TYPALIGN_SHORT):NULL;
    uint64 h_kinds=nom_cap>>60;nom_cap&=(UINT64_C(1)<<60)-1;
    /* Fan governs qualification after the bitmap. It cannot determine how many
     * posting lists GIN merges at once. A capped scan must keep the map order
     * for key_active(), including independent first/last saturation. */
    const size_t merge_width=64;
    /* Intersect the required posting set once per tier. Giving GIN a
     * large OR and a required key in one scan made it walk the full
     * array for every match. Both bitmaps recheck against the full sets. */
    bool anchors_first=required_any && strategy==3 && !nom_cap &&
                       ((nrequired>merge_width && nrequired>unique) || (endpoint==2 && unique>merge_width));
    bool intersect=anchors_first || (required_keys && strategy==3 && !nom_cap &&
                   unique>merge_width && (visit==holder_row || required_any));
    /* With both endpoint sets in hand use one conjunctive scan. Unioning
     * each side separately materializes unrelated holders of common tokens
     * before applying either the mask or the opposite endpoint. */
    bool paired=nopposite && (endpoint==1 || endpoint==2) && !nom_cap &&
                !required_keys && unique<=budget && nopposite<=budget;
    ArrayType *partners_key=paired ? id_array_of(element,lp_idmap_keys(opposite),(int)nopposite) : NULL;
    bool chunked_or=!paired && ((!required_keys || intersect) &&
                     (endpoint!=0 || strategy==3) && unique>merge_width);
    lp_id *sorted_wanted=NULL;
    if(chunked_or && !nom_cap){
        sorted_wanted=palloc_extended(sizeof(lp_id)*unique,MCXT_ALLOC_HUGE);
        memcpy(sorted_wanted,lp_idmap_keys(wanted),sizeof(lp_id)*unique);
        lp_sort(sorted_wanted,unique,sizeof(lp_id),lp_id_cmp);
    }
    ArrayType *single_keys=(!chunked_or && unique<=budget && !nom_cap)?id_array_of(element,lp_idmap_keys(wanted),(int)unique):NULL;
    lp_id *nom_buf=(nom_cap && (endpoint || h_kinds))?palloc(sizeof(lp_id)*(1+2*Min(budget,unique))):NULL;
    /* Let PostgreSQL's work_mem govern bitmap precision. A second,
     * lower ceiling makes broad postings lossy even when the exact TIDs
     * fit the session budget, forcing heap-wide path rechecks. */
    Size bm_mem=(Size)work_mem*1024;
    if(intersect || nopposite || (chunked_or && nbits))bm_mem/=2;
    TIDBitmap *bitmap=tbm_create(bm_mem,NULL);
    AttrNumber parent_path=get_attnum(RelationGetRelid(parent),"path");
    List *parent_predicate=NIL;
    for(int p_idx=0;p_idx<nparts;p_idx++){
        Oid relation_id=partdesc?partdesc->oids[p_idx]:RelationGetRelid(parent);
        if(prune_tier && canon_parts[p_idx]==relation_id &&
           ((assertions && max_t[p_idx]<=0) || (min_floor>=0 && max_t[p_idx]<=min_floor) || (max_ceil>0 && min_t[p_idx]>max_ceil)))continue;
        CHECK_FOR_INTERRUPTS();Relation table=table_open(relation_id,AccessShareLock);
        if(table->rd_rel->relkind==RELKIND_PARTITIONED_TABLE || (!assertions && RelationGetNumberOfBlocks(table)==0)){table_close(table,NoLock);continue;}
        if(!table->rd_tableam || !table->rd_tableam->scan_bitmap_next_tuple)
            ereport(ERROR,(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),errmsg("Native containment requires bitmap table access")));
        AttrNumber path=get_attnum(relation_id,"path");
        int index_column;Oid operation;
        Oid operand=endpoint?element:array_type;
        StrategyNumber nomination=endpoint?((endpoint&1)?8:9):strategy;
        List *predicate=NIL;
        if(assertions){
            if(!parent_predicate){
                Expr *roles=(Expr *)makeConst(INT2OID,-1,InvalidOid,sizeof(int16),Int16GetDatum((1u<<LP_SAID_CLAIM)|(1u<<LP_SAID_RECORD)),false,true);
                parent_predicate=list_make1(makeFuncExpr(assertion_function,BOOLOID,
                    list_make2(makeVar(1,parent_path,get_atttype(RelationGetRelid(parent),parent_path),-1,InvalidOid,0),roles),InvalidOid,InvalidOid,COERCE_EXPLICIT_CALL));
            }
            predicate=parent_predicate;
            if(path!=parent_path){
                Expr *roles=(Expr *)makeConst(INT2OID,-1,InvalidOid,sizeof(int16),Int16GetDatum((1u<<LP_SAID_CLAIM)|(1u<<LP_SAID_RECORD)),false,true);
                predicate=list_make1(makeFuncExpr(assertion_function,BOOLOID,
                    list_make2(makeVar(1,path,get_atttype(relation_id,path),-1,InvalidOid,0),roles),InvalidOid,InvalidOid,COERCE_EXPLICIT_CALL));
            }
        }
        bool predicate_matched=true;
        Relation index=lp_pg_gin_part_index(RelationGetRelid(parent),table,path,operand,nomination,predicate,assertions,(path==parent_path)?p_idx:-1,&index_column,&operation,&predicate_matched);
        size_t window=budget;
        if(chunked_or){
            /* PostgreSQL GIN keyGetItem() scans O(nentries) per TID; chunking sorted OR keys
             * to 64 keeps GIN work linear in hits while preserving a single heap bitmap scan. */
            window=Min(budget,merge_width);
            if(!endpoint && strategy==3){
                nomination=LP_PG_GIN_EXACT_OVERLAPS;
                /* Each bitmap rescan also searches the unsorted pending list.
                 * When those repeated visits alone cost at least one pass over
                 * the entry pages, use the existing exact membership range.
                 * Never turn endpoint keys into ordinary member keys. */
                if(!nom_cap && unique>=LP_PG_GIN_RANGE_IDS &&
                   unique<=(MaxAllocSize-ARR_OVERHEAD_NONULLS(1))/sizeof(lp_id)){
                    GinStatsData stats;ginGetStats(index,&stats);
                    BlockNumber entries=stats.nEntryPages>1?stats.nEntryPages:RelationGetNumberOfBlocks(index);
                    uint64 repeats=(unique-1)/window;
                    if(stats.nPendingPages && repeats*stats.nPendingPages>=entries){
                        nomination=strategy;
                        window=unique;
                    }
                    elog(DEBUG1,"Native GIN membership: %zu IDs; %u pending pages; %u entry pages; window %zu",
                         unique,stats.nPendingPages,entries,window);
                }
            }else if((endpoint==1 || endpoint==2) && !nom_cap && unique>=LP_PG_GIN_RANGE_IDS &&
                     unique<=(MaxAllocSize-ARR_OVERHEAD_NONULLS(1))/sizeof(lp_id)){
                /* PATH_FIRST (0x01) and PATH_LAST (0x02) each occupy a compact
                 * contiguous slice of the GIN entry tree (~1/8 to 1/15 of total
                 * entry pages). Stream that role slice once when key count makes
                 * sequential leaf scan cheaper than repeated root descents. */
                GinStatsData stats;ginGetStats(index,&stats);
                BlockNumber entries=stats.nEntryPages>1?stats.nEntryPages:RelationGetNumberOfBlocks(index);
                uint64 repeats=(unique-1)/window;
                if((uint64)unique*8>=(uint64)entries ||
                   (stats.nPendingPages && repeats*stats.nPendingPages>=entries)){
                    window=unique;
                }
                elog(DEBUG1,"Native GIN endpoint(%d): %zu IDs; %u pending pages; %u entry pages; window %zu",
                     endpoint,unique,stats.nPendingPages,entries,window);
            }
        }else if(!endpoint && strategy==3 && unique>=LP_PG_GIN_RANGE_IDS){
            GinStatsData stats;ginGetStats(index,&stats);
            BlockNumber entry_pages=stats.nEntryPages>1?stats.nEntryPages:RelationGetNumberOfBlocks(index);
            if(entry_pages>0 && unique<=entry_pages/4)nomination=LP_PG_GIN_EXACT_OVERLAPS;
            else window=Max(window,unique);
            if(first_leaf)elog(DEBUG1,"Native containment index: entries " UINT64_FORMAT "; entry_pages %u; strategy %u; window %zu",stats.nEntries,entry_pages,nomination,window);
        }
        /* Reject singleton hits in GIN when the whole operand set fits
         * one scan. Across windows a pair may straddle a boundary, so
         * retain the union and qualify against the complete packed path. */
        if(visit==holder_row && ((HolderRead *)context)->min_distinct>=2 &&
           unique<=window && strategy==3 && !endpoint)
            nomination=LP_PG_GIN_JOINT;
        first_leaf=false;
        ScanKeyData key[4];int nkeys=required_keys?2:1;
        ScanKeyEntryInitialize(key,0,index_column,nomination,operand,index->rd_indcollation[index_column-1],operation,(Datum)0);
        if(required_keys){
            StrategyNumber selection=required_any?3:7;
            Oid operation=get_opfamily_member(index->rd_opfamily[index_column-1],get_atttype(relation_id,path),array_type,selection);
            if(!OidIsValid(operation))ereport(ERROR,(errmsg("Native required membership needs its GIN operation")));
            /* A dispersed predicate set can span the entire entry tree.
             * Use the exact overlap strategy for the qualifier just as
             * for the anchor. Keep every ID in the union. */
            if(required_any)selection=LP_PG_GIN_EXACT_OVERLAPS;
            ScanKeyEntryInitialize(key+1,0,index_column,selection,array_type,index->rd_indcollation[index_column-1],get_opcode(operation),PointerGetDatum(required_keys));
        }
        StrategyNumber opp_strat=endpoint==1?LP_PG_GIN_LAST_ANY:endpoint==2?LP_PG_GIN_FIRST_ANY:LP_PG_GIN_BOTH_ANY;
        if (paired) {
            ScanKeyEntryInitialize(key+nkeys,0,index_column,opp_strat,array_type,
                                  index->rd_indcollation[index_column-1],operation,PointerGetDatum(partners_key));
            nkeys++;
        }
        int mask_key=-1;
        AttrNumber mask_att=InvalidAttrNumber;
        if(mask_keys){
            mask_att=get_attnum(relation_id,"mask");
            for(int i=0;i<index->rd_index->indnkeyatts;i++)if(index->rd_index->indkey.values[i]==mask_att){
                Oid op=get_opfamily_member(index->rd_opfamily[i],get_atttype(relation_id,mask_att),INT2ARRAYOID,2);
                if(OidIsValid(op)){
                    mask_key=nkeys++;
                    ScanKeyEntryInitialize(key+mask_key,0,i+1,2,INT2ARRAYOID,
                        index->rd_indcollation[i],get_opcode(op),PointerGetDatum(mask_keys));
                    break;
                }
            }
        }
        if(mask_keys && mask_key<0)
            ereport(ERROR,(errcode(ERRCODE_UNDEFINED_OBJECT),
                errmsg("Native masked containment requires a mask256 GIN key on %s",
                       RelationGetRelationName(index))));
        bool profiling=message_level_is_interesting(DEBUG1);
        instr_time start,acquired,finished;
        size_t bitmap_scans=0;
        uint64 visited=0;
        /* A multi-window union must not reacquire the same qualifying
         * postings per window. Intersect complete TID sets once per tier.
         * A single window passes all conjuncts in one multicolumn scan. */
        /* For endpoint-only unions a standalone mask can visit every
         * claim in the partition. Let GIN skip unrelated mask postings
         * inside each endpoint scan and union only qualifying TIDs. */
        bool masked_endpoints=endpoint && mask_keys && !required_keys;
        /* When only path membership + mask bits are requested and single-bit
         * posting merge will not fire (nbits > 1 or chunked multi-window OR),
         * separate the mask predicate so anchor union can run once and choose
         * between GIN mask intersection and inline plain-storage mask recheck
         * based on actual partition posting-tree cost vs nominated TIDs (#64). */
        bool mask_separate=!nom_buf && !endpoint && !required_keys && !paired &&
                           strategy==3 && mask_key==1 && nkeys==2 &&
                           (nbits>1 || (chunked_or && unique>window));
        bool separate=(nkeys>1 && !masked_endpoints && (intersect || (chunked_or && unique>window))) || mask_separate;
        int scan_keys=separate ? 1 : nkeys;
        IndexScanDesc scan=index_beginscan_bitmap(index,snapshot,NULL,scan_keys);
        StrategyNumber end_strat=endpoint==1?LP_PG_GIN_FIRST_ANY:endpoint==2?LP_PG_GIN_LAST_ANY:LP_PG_GIN_BOTH_ANY;
        const HolderRead *tracked=(visit==holder_row && h_kinds && nom_buf)?context:NULL;
        uint64 next_check=0;
        bool retry;
        do{
            retry=false;
            uint64 prior=tracked?tracked->retired:0;
            uint64 nominated=0;
            uint64 lossy=0,exact=0;
            visited=0;bitmap_scans=0;
            if(profiling)INSTR_TIME_SET_CURRENT(start);
            TIDBitmap *qualifier=NULL;
            bool anchor_side_first=anchors_first || !required_keys;
            /* A materialized qualifier walks the predicate's entire posting
             * tree even when almost no endpoints share its TIDs. Join both
             * unions against the same mask leaves while all fit in work_mem.
             * Required-ALL sets still use the access method's conjunction. */
            bool members=endpoint && required_keys && required_any;
            lp_idmap *partners=members ? required : paired ? opposite : NULL;
            uint8 partner_role=members ? PATH_MEMBER : endpoint==PATH_FIRST ? PATH_LAST : PATH_FIRST;
            bool packed_recheck=false;
            bool streamed = !nom_buf && !endpoint && nkeys==1 && strategy==3 && visit==holder_row &&
                ((HolderRead *)context)->min_distinct>=2 &&
                lp_pg_gin_joint_members(index,index_column,wanted,bitmap,&nominated);
            if(!streamed && nom_buf && h_kinds==1 && !endpoint && !required_keys &&
               strategy==3 && mask_key==1 && nbits==1){
                /* Intersect the active union with the claim mask in GIN.
                 * Never materialize the full partition mask on every retry. */
                lp_idmap *active=lp_idmap_new();
                for(size_t k=0;k<unique;k++)if(key_active(wanted,k,h_kinds,nom_cap,0))
                    lp_idmap_put(active,lp_idmap_key(wanted,k),NULL);
                streamed=!lp_idmap_count(active) ||
                    lp_pg_gin_masked_paths(index,index_column,key[mask_key].sk_attno,mask_values[0],
                                           0,active,NULL,0,bitmap,&nominated,&packed_recheck);
                lp_idmap_free(active);
            }
            if(!streamed)streamed = !nom_buf && (endpoint || (!separate && nomination==3 && unique<=window)) &&
                (!required_keys || members) && nkeys==(partners?3:2) && mask_key==nkeys-1 && nbits==1 &&
                lp_pg_gin_masked_paths(index,index_column,key[mask_key].sk_attno,mask_values[0],
                                       endpoint,wanted,partners,partner_role,bitmap,&nominated,&packed_recheck);
            if(!streamed && separate && !anchor_side_first){
                qualifier=qualifying_postings(index,snapshot,key+1,nkeys-1,bm_mem);
                bitmap_scans++;
            }
            const lp_id *scan_ids=sorted_wanted?sorted_wanted:lp_idmap_keys(wanted);
            size_t probe_count=streamed || (qualifier && tbm_is_empty(qualifier)) ? 0 : unique;
            if(streamed)bitmap_scans++;
            /* Route independent entry reads in batches before GIN resolves
             * exact postings. A partial-range scan already walks the leaves. */
            size_t ready=0;
            bool exact_set=sorted_wanted && !nom_buf && probe_count>window &&
                ((!endpoint && nomination==LP_PG_GIN_EXACT_OVERLAPS) ||
                 (endpoint && window<LP_PG_GIN_RANGE_IDS));
            bool merged=false;
            bool mask_recheck=false;
            if(exact_set && !endpoint && !required_keys && ((nkeys==1 && !separate) || mask_separate)){
                merged=lp_pg_gin_union_members(index,index_column,scan_ids,wanted,bitmap,&nominated);
                if(merged){
                    probe_count=0;
                    bitmap_scans++;
                }else{
                    /* A concurrent split or pending-list cleanup can make
                     * an entire read-ahead pass inconclusive. Never mix its
                     * tentative output into the access method's result. */
                    tbm_free(bitmap);
                    bitmap=tbm_create(bm_mem,NULL);
                    nominated=0;
                    elog(DEBUG1,"Laplace GIN replay %s via access method, serializable=%d",
                         RelationGetRelationName(index),IsolationIsSerializable());
                }
            }
            for(size_t begin=0;begin<probe_count;begin+=window){
                CHECK_FOR_INTERRUPTS();
                if(exact_set && begin>=ready){
                    size_t width=Min((size_t)NBuffers,frontier_window_ids());
                    width=Max(window,(width/window)*window);
                    size_t take=Min(width,probe_count-begin);
                    lp_pg_gin_read_entries(index,index_column,scan_ids+begin,take,endpoint);
                    ready=begin+take;
                }
                size_t amount=Min(window,unique-begin);
                ArrayType *keys=NULL;
                if(nom_buf){
                    const lp_id *all=lp_idmap_keys(wanted)+begin;
                    if(endpoint==3){
                        uint32 nf=0,nl=0;
                        for(size_t i=0;i<amount;i++)if(key_active(wanted,begin+i,h_kinds,nom_cap,0))nom_buf[1+nf++]=all[i];
                        for(size_t i=0;i<amount;i++)if(key_active(wanted,begin+i,h_kinds,nom_cap,1))nom_buf[1+nf+nl++]=all[i];
                        if(!(nf+nl))continue;
                        memset(nom_buf[0].b,0xFF,8);memcpy(nom_buf[0].b+8,&nf,4);memcpy(nom_buf[0].b+12,&nl,4);
                        keys=id_array_of(element,nom_buf,1+(int)(nf+nl));
                    }else{
                        int dir=endpoint==2?1:0,nk=0;
                        for(size_t i=0;i<amount;i++)if(key_active(wanted,begin+i,h_kinds,nom_cap,dir))nom_buf[nk++]=all[i];
                        if(!nk)continue;
                        keys=id_array_of(element,nom_buf,nk);
                    }
                }else keys=(single_keys && begin==0 && amount==unique)?single_keys:id_array_of(element,scan_ids+begin,(int)amount);
                ScanKeyEntryInitialize(key,0,index_column,endpoint?end_strat:nomination,endpoint?array_type:operand,
                    index->rd_indcollation[index_column-1],operation,PointerGetDatum(keys));
                index_rescan(scan,key,scan_keys,NULL,0);
                nominated+=index_getbitmap(scan,bitmap);
                bitmap_scans++;
                if(keys!=single_keys)pfree(keys);
            }
            /* For an anchor-first join an empty anchor set needs no
             * qualifier. For standalone mask predicates choose between GIN
             * mask intersection and inline plain-storage mask recheck by
             * comparing actual partition posting-tree pages against nominated TIDs. */
            if(!streamed && separate && anchor_side_first && !tbm_is_empty(bitmap)){
                if(mask_separate){
                    GinStatsData mstats;
                    ginGetStats(index,&mstats);
                    uint64 min_mask_pages=1;
                    bool definitely_empty=false;
                    estimate_mask_gin_cost(index,key[mask_key].sk_attno,mask_values,nbits,
                                           mstats.nPendingPages>0,&min_mask_pages,&definitely_empty);
                    if(definitely_empty){
                        tbm_free(bitmap);
                        bitmap=tbm_create(bm_mem,NULL);
                        nominated=0;
                    }else if(nominated<=64 || nominated<=min_mask_pages*2){
                        mask_recheck=true;
                    }else{
                        qualifier=qualifying_postings(index,snapshot,key+1,nkeys-1,bm_mem);
                        bitmap_scans++;
                    }
                }else{
                    qualifier=qualifying_postings(index,snapshot,key+1,nkeys-1,bm_mem);
                    bitmap_scans++;
                }
            }
            if(qualifier){
                tbm_intersect(bitmap,qualifier);
                tbm_free(qualifier);
            }
            /* Each role key costs at least one lookup. With fewer
             * candidate TIDs, the full opposite map is already available
             * for direct recheck without another tree traversal. */
            bool partners_scanned=paired && !packed_recheck;
            if(!paired && nopposite && nominated>nopposite && !tbm_is_empty(bitmap)){
                partners_scanned=true;
                TIDBitmap *partners=tbm_create(bm_mem,NULL);
                IndexScanDesc gate=index_beginscan_bitmap(index,snapshot,NULL,1);
                size_t stride=Min(merge_width,budget);
                for(size_t at=0;at<nopposite;at+=stride){
                    CHECK_FOR_INTERRUPTS();
                    ArrayType *ids=id_array_of(element,lp_idmap_keys(opposite)+at,
                                               (int)Min(stride,nopposite-at));
                    ScanKeyData other;
                    ScanKeyEntryInitialize(&other,0,index_column,opp_strat,array_type,
                        index->rd_indcollation[index_column-1],operation,PointerGetDatum(ids));
                    index_rescan(gate,&other,1,NULL,0);
                    index_getbitmap(gate,partners);
                    bitmap_scans++;
                    pfree(ids);
                }
                index_endscan(gate);
                tbm_intersect(bitmap,partners);
                tbm_free(partners);
            }
            if(profiling)INSTR_TIME_SET_CURRENT(acquired);
            if(!tbm_is_empty(bitmap)){
                TupleConversionMap *conversion=lp_pg_tuple_conversion(RelationGetDescr(table),RelationGetDescr(parent));
                TupleTableSlot *projected=conversion?MakeSingleTupleTableSlot(RelationGetDescr(parent),&TTSOpsVirtual):NULL;
                TableScanDesc heap=table_beginscan_bm(table,snapshot,0,NULL);
                heap->st.rs_tbmiterator=tbm_begin_iterate(bitmap,NULL,InvalidDsaPointer);
                TupleTableSlot *slot=table_slot_create(table,NULL);
                bool recheck;
                while(table_scan_bitmap_next_tuple(heap,slot,&recheck,&lossy,&exact)){
                    visited++;
                    CHECK_FOR_INTERRUPTS();
                    MemoryContext previous=MemoryContextSwitchTo(scratch);
                    bool selected=true;
                    if(mask_recheck || (mask_keys && recheck)){
                        bool missing;Datum stored_mask=slot_getattr(slot,mask_att,&missing);
                        if(missing)ereport(ERROR,(errmsg("Native containment mask is null")));
                        selected=lp_pg_gin_mask_matches(stored_mask,&bits);
                    }
                    if(selected && assertions && (recheck || !predicate_matched)){
                        bool missing;Datum stored=slot_getattr(slot,path,&missing);
                        if(missing)ereport(ERROR,(errmsg("Native assertion path is null")));
                        selected=lp_pg_path_has_roles(stored,(1u<<LP_SAID_CLAIM)|(1u<<LP_SAID_RECORD));
                    }
                    if(selected && (endpoint?(!recheck || container_endpoint_matches(slot,path,wanted,endpoint)):
                       ((!recheck && (strategy==3 || unique<=window)) || lp_pg_gin_container_matches(slot,path,wanted,strategy==7,&epoch)))){
                        slot->tts_tableOid=relation_id;
                        TupleTableSlot *row=conversion?execute_attr_map_slot(conversion->attrMap,slot,projected):slot;
                        if(projected){row->tts_tableOid=relation_id;row->tts_tid=slot->tts_tid;}
                        proceed=visit(row,context);if(projected)ExecClearTuple(projected);
                    }
                    MemoryContextSwitchTo(previous);MemoryContextReset(scratch);ExecClearTuple(slot);
                    if(!proceed)break;
                    /* A completed key can dominate a tier. Rebuild only if a
                     * fresh bitmap may save more visits than replaying its prefix.
                     * Estimates affect the schedule only. holder_row's seen set
                     * and the same snapshot preserve all other keys and ordinals. */
                    if(tracked && tracked->retired!=prior && visited>=next_check &&
                       visited<nominated/2){
                        retry=true;
                        next_check=visited*2;
                        break;
                    }
                }
                ExecDropSingleTupleTableSlot(slot);
                if(projected){ExecDropSingleTupleTableSlot(projected);free_conversion_map(conversion);}
                tbm_end_iterate(&heap->st.rs_tbmiterator);table_endscan(heap);
                tbm_free(bitmap);bitmap=tbm_create(bm_mem,NULL);
            }
            lp_pg_record_scan_counters((uint64)bitmap_scans, nominated, visited, exact, lossy);
            if(profiling){
                INSTR_TIME_SET_CURRENT(finished);
                INSTR_TIME_SUBTRACT(finished,acquired);
                INSTR_TIME_SUBTRACT(acquired,start);
                elog(DEBUG1,"Laplace GIN join %s endpoint=%d required=%zu mask_bits=%d mode=%s opposite=%zu/%zu nominations=" UINT64_FORMAT,
                     RelationGetRelationName(index),endpoint,nrequired,nbits,
                     mask_recheck?(merged?"union+mask_recheck":"mask_recheck"):merged?"union":streamed?"posting_merge":separate?"intersect":nkeys>1?"combined":"path",
                     partners_scanned?nopposite:(size_t)0,nopposite,nominated);
                elog(DEBUG1,"Laplace bitmap %s strategy=%u keys=%zu scans=%zu visited=" UINT64_FORMAT
                     " exact_pages=" UINT64_FORMAT " lossy_pages=" UINT64_FORMAT
                     " gin_ms=%.3f heap_ms=%.3f",RelationGetRelationName(table),nomination,unique,bitmap_scans,visited,exact,lossy,
                     INSTR_TIME_GET_MILLISEC(acquired),INSTR_TIME_GET_MILLISEC(finished));
            }
        }while(retry);
        index_endscan(scan);index_close(index,NoLock);table_close(table,NoLock);
        if(predicate && predicate!=parent_predicate)list_free_deep(predicate);
        if(!proceed)break;
    }
    tbm_free(bitmap);if(sorted_wanted)pfree(sorted_wanted);if(single_keys)pfree(single_keys);if(nom_buf)pfree(nom_buf);
    if(partners_key)pfree(partners_key);
    if(parent_predicate)list_free_deep(parent_predicate);
    if(required_keys)pfree(required_keys);if(mask_keys)pfree(mask_keys);MemoryContextDelete(scratch);
}

typedef struct {AttrNumber id;lp_idmap *parents;} ContainerParents;
static bool container_parent(TupleTableSlot *slot,void *context)
{
    ContainerParents *out=context;container_remember(slot,out->id,out->parents);return true;
}
static void scan_containers(Relation parent,const char *column,lp_idmap *wanted,lp_idmap *parents,StrategyNumber strategy,lp_mask256 bits,bool assertions,int16 min_floor)
{
    ContainerParents out={get_attnum(RelationGetRelid(parent),"entity"),parents};
    lp_pg_gin_scan_container_rows(parent,column,wanted,strategy,NULL,false,0,NULL,bits,assertions,0,min_floor,-1,container_parent,&out);
}
typedef struct {AttrNumber id,path,mask;lp_idmap *parents;lp_pg_path_visit visit;void *context;} DirectContainers;
static bool direct_container_visit(TupleTableSlot *slot,void *context)
{
    DirectContainers *out=context;bool id_null,path_null,mask_null=false;
    Datum id=slot_getattr(slot,out->id,&id_null);
    if(id_null)ereport(ERROR,(errcode(ERRCODE_DATA_EXCEPTION),errmsg("Native containment parent identity is null")));
    const lp_id *key=(const lp_id *)DatumGetPointer(id);
    bool fresh;lp_idmap_put(out->parents,key,&fresh);if(!fresh)return true;
    Datum path=slot_getattr(slot,out->path,&path_null),mask=(Datum)0;
    if(out->mask>0)mask=slot_getattr(slot,out->mask,&mask_null);
    if(path_null||mask_null)ereport(ERROR,(errcode(ERRCODE_DATA_EXCEPTION),errmsg("Native path frontier: null carrier")));
    out->visit(key,path,mask,out->context);
    return true;
}
void lp_pg_lookup_containers(const lp_id *ids,size_t count,bool masks,bool assertions,lp_pg_path_visit visit,void *context)
{
    if(!count)return;
    const char *column;Relation parent=lp_pg_presence_parent(lp_pg_relation("physicality"),&column,masks?3:2);
    lp_idmap *wanted=lp_idmap_new(),*parents=lp_idmap_new();
    PG_TRY();{
        for(size_t i=0;i<count;i++)lp_idmap_put(wanted,ids+i,NULL);
        DirectContainers out={get_attnum(RelationGetRelid(parent),"entity"),
            get_attnum(RelationGetRelid(parent),"path"),
            masks?get_attnum(RelationGetRelid(parent),"mask"):InvalidAttrNumber,
            parents,visit,context};
        /* Never prune by child entity tier here: nested witness trunks may carry
         * independent tier metadata and must not hide provenance. */
        lp_pg_gin_scan_container_rows(parent,column,wanted,3,NULL,false,0,NULL,(lp_mask256){0},assertions,0,-1,-1,direct_container_visit,&out);
        table_close(parent,NoLock);
    }PG_FINALLY();{lp_idmap_free(wanted);lp_idmap_free(parents);}PG_END_TRY();
}

static int frontier_tier(const lp_id *ids,int count)
{
    if(count<=0)return 0;
    int16 *tiers=palloc_extended((Size)count*sizeof(int16),MCXT_ALLOC_HUGE);
    lp_pg_lookup_entity_tiers(ids,(size_t)count,tiers);
    int maximum=0;
    for(int i=0;i<count;i++)if(tiers[i]>maximum)maximum=tiers[i];
    pfree(tiers);return maximum;
}
typedef struct {PresenceOutput output;AttrNumber path,tier,mask;int floor;lp_mask256 bits;MemoryContext tuple_context;} ContainerOutput;
bool lp_pg_gin_read_mask_bits(ArrayType *array,lp_mask256 *mask)
{
    Datum *bits;bool *missing;int count;lp_mask256_zero(mask);
    deconstruct_array(array,INT2OID,2,true,TYPALIGN_SHORT,&bits,&missing,&count);
    for(int i=0;i<count;i++){
        if(missing[i])ereport(ERROR,(errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),errmsg("laplace: mask bit arrays cannot contain nulls")));
        int bit=DatumGetInt16(bits[i]);
        if(bit<0 || bit>=LP_MASK256_BITS)
            ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                errmsg("laplace: physicality mask bit %d out of range [0, %d]",bit,LP_MASK256_BITS-1)));
        lp_mask256_set_bit(mask,(uint32)bit);
    }
    if(bits)pfree(bits);if(missing)pfree(missing);
    return count>0;
}
static void container_row(TupleTableSlot *slot,const PresenceKey *key,void *context)
{
    ContainerOutput *out=context;bool missing;Datum tier=slot_getattr(slot,out->tier,&missing);
    if(missing)ereport(ERROR,(errcode(ERRCODE_DATA_EXCEPTION),errmsg("Native physicality tier is null")));
    if(DatumGetInt16(tier)<=out->floor)return;
    MemoryContext previous=MemoryContextSwitchTo(out->tuple_context);
    Datum mask=slot_getattr(slot,out->mask,&missing);
    if(missing)ereport(ERROR,(errcode(ERRCODE_DATA_EXCEPTION),errmsg("Native physicality mask is null")));
    if(lp_pg_gin_mask_matches(mask,&out->bits)){
        Datum path=slot_getattr(slot,out->path,&missing);
        if(missing)ereport(ERROR,(errcode(ERRCODE_DATA_EXCEPTION),errmsg("Native physicality path is null")));
        Datum values[]={id_datum(&key->id),path,tier,mask};bool nulls[]={false,false,false,false};
        set_put(out->output.fcinfo,out->output.output,out->output.descriptor,values,nulls);
    }
    MemoryContextSwitchTo(previous);MemoryContextReset(out->tuple_context);
}
PG_FUNCTION_INFO_V1(laplace_containers);
Datum laplace_containers(PG_FUNCTION_ARGS)
{
    ContainerOutput out={0};out.output.fcinfo=fcinfo;
    out.output.output=set_begin(fcinfo,"laplace_containers",&out.output.descriptor);
    int count;lp_id *ids=ids_of(PG_GETARG_ARRAYTYPE_P(0),&count);
    if(!count){pfree(ids);PG_RETURN_NULL();}
    lp_pg_gin_read_mask_bits(PG_GETARG_ARRAYTYPE_P(1),&out.bits);
    out.floor=frontier_tier(ids,count);
    const char *selected[]={"entity","path","tier","mask"},*column;Oid target=lp_pg_relation("physicality");
    Relation parent=lp_pg_read_parent(target,&column,selected,lengthof(selected));
    out.path=get_attnum(target,"path");out.tier=get_attnum(target,"tier");out.mask=get_attnum(target,"mask");
    out.tuple_context=AllocSetContextCreate(CurrentMemoryContext,"Native container output",ALLOCSET_DEFAULT_SIZES);
    lp_idmap *wanted=lp_idmap_sized(sizeof(uint64)),*parents=lp_idmap_sized(sizeof(CarrierLocation));
    PG_TRY();{
        for(int i=0;i<count;i++){bool fresh;size_t at=lp_idmap_put(wanted,ids+i,&fresh);if(fresh)*(uint64 *)lp_idmap_at(wanted,at)=0;}
        scan_containers(parent,column,wanted,parents,7,out.bits,false,(int16)out.floor);
        size_t found=lp_idmap_count(parents);
        PresenceKey *keys=palloc_extended((found?found:1)*sizeof(*keys),MCXT_ALLOC_HUGE);
        for(size_t i=0;i<found;i++)keys[i]=(PresenceKey){.id=*lp_idmap_key(parents,i),.ordinal=(int64)i+1};
        lp_pg_acquired_rows(parent,keys,found,parents,container_row,&out,NULL);pfree(keys);
    }PG_FINALLY();{lp_idmap_free(wanted);lp_idmap_free(parents);}PG_END_TRY();
    MemoryContextDelete(out.tuple_context);table_close(parent,NoLock);pfree(ids);PG_RETURN_NULL();
}

static void holder_emit(HolderRead *read,size_t key,Datum *values,bool *nulls)
{
    if(read->emit_hit){
        PgHolderHit hit={
            .ordinal=0,
            .entity=nulls[1]?(lp_id){{0}}:*(const lp_id *)DatumGetPointer(values[1]),
            .path=nulls[2]?(Datum)0:values[2],
            .tier=nulls[3]?-1:DatumGetInt16(values[3]),
            .kind=DatumGetInt16(values[5]),
            .hub=DatumGetBool(values[6])
        };
        Datum mask=nulls[4]?(Datum)0:values[4];
        if (!nulls[4]) hit.form=lp_pg_phys_mask256(mask);
        if(!read->per_part){read->emit_hit(&hit,mask,read->emit_ctx);return;}
        const HolderKey *part=lp_idmap_at(read->wanted,key);
        for(int at=part->head;at>=0;at=read->links[at]){
            hit.ordinal=(int64)at+1;
            read->emit_hit(&hit,mask,read->emit_ctx);
        }
        return;
    }
    if(!read->per_part){values[0]=Int64GetDatum(0);set_put(read->output.fcinfo,read->output.output,read->output.descriptor,values,nulls);return;}
    const HolderKey *part=lp_idmap_at(read->wanted,key);
    for(int at=part->head;at>=0;at=read->links[at]){
        values[0]=Int64GetDatum((int64)at+1);
        set_put(read->output.fcinfo,read->output.output,read->output.descriptor,values,nulls);
    }
}


static bool holder_row(TupleTableSlot *slot,void *context)
{
    HolderRead *read=context;bool missing;
    Datum tier=slot_getattr(slot,read->tier,&missing);
    if(missing)ereport(ERROR,(errmsg("Native holder tier is null")));
    int16 tval=DatumGetInt16(tier);
    if(tval<=read->floor || (read->ceil>0 && tval>read->ceil))return true;
    Datum mask=slot_getattr(slot,read->mask,&missing);
    if(missing)ereport(ERROR,(errmsg("Native holder mask is null")));
    lp_mask native_mask=lp_pg_phys_mask_w0(mask);
    if(!lp_pg_gin_mask_matches(mask,&read->bits))return true;
    if(!lp_pg_gin_mask_allowed(mask,&read->forbid_bits))return true;
    int kind=(native_mask&UINT64_C(1))?1:0;
    if(!(read->kinds&(kind?1:2)))return true;
    Datum id=slot_getattr(slot,read->id,&missing);
    if(missing)ereport(ERROR,(errmsg("Native holder ID is null")));
    bool fresh;lp_idmap_put(read->seen,(const lp_id *)DatumGetPointer(id),&fresh);if(!fresh)return true;
    if(lp_idmap_count(read->required) && !lp_pg_gin_container_matches(slot,read->path,read->required,!read->required_any,&read->required_epoch))return true;
    Datum path=slot_getattr(slot,read->path,&missing);
    if(missing)ereport(ERROR,(errmsg("Native holder path is null")));
    /* Keep physicality's whole carrier for callbacks, including pending
     * rows replayed after per-origin admission. */
    Datum values[]={Int64GetDatum(0),id,path,tier,mask,Int16GetDatum((int16)kind),BoolGetDatum(false)};
    bool nulls[lengthof(values)]={false};
    if(!read->per_part && !read->count_only && read->min_distinct<=1){holder_emit(read,0,values,nulls);return true;}
    ScopedGeo geometry=geo_of(path);
    if(read->min_distinct>1 && geometry.p.n<(size_t)read->min_distinct)return true;
    int distinct=0;
    if(++read->epoch==0){
        for(size_t i=0;i<lp_idmap_count(read->wanted);i++)((HolderKey *)lp_idmap_at(read->wanted,i))->epoch=0;
        read->epoch=1;
    }
    for(size_t i=0;i<geometry.p.n;i++){
        if(read->endpoint){
            bool first=i==0,last=i+1==geometry.p.n;
            if(!((read->endpoint&1 && first) || (read->endpoint&2 && last)))continue;
        }
        lp_id child=lp_path_id(geometry.p,i);
        int64 at=lp_idmap_find(read->wanted,&child);if(at<0)continue;
        HolderKey *key=lp_idmap_at(read->wanted,(size_t)at);
        if(key->epoch==read->epoch)continue;key->epoch=read->epoch;
        /* Count different handles, never repeated vertices, runs, or input
         * duplicates. Admit the path once before copying or solving standings. */
        if(read->min_distinct>1){
            if(++distinct==read->min_distinct){holder_emit(read,0,values,nulls);return true;}
            continue;
        }
        if(read->count_only){key->held[kind]++;continue;}
        if(read->complete){
            if(key->held[0])continue;
            holder_emit(read,(size_t)at,values,nulls);
            /* One posting can serve repeated input ordinals. Retire it only
             * when every consumer has enough distinct, qualified parents. */
            int ordinal=key->head;
            while(ordinal>=0 && read->complete((int64)ordinal+1,read->complete_ctx))
                ordinal=read->links[ordinal];
            if(ordinal<0){
                key->held[0]=key->held[1]=1;
                read->retired++;
                read->saturated+=2;
            }
            continue;
        }
        if(read->cap<0 || (read->claims_unbounded && kind==1)){
            if(read->claims_unbounded && kind==1)key->held[1]++;
            holder_emit(read,(size_t)at,values,nulls);
            continue;
        }
        if(key->held[kind]>(uint64)read->cap)continue;
        uint64 cur=++key->held[kind];
        if(cur>(uint64)read->cap){
            read->saturated++;
            int cap_kinds=read->claims_unbounded ? (read->kinds & ~1) : read->kinds;
            if(!key_active(read->wanted,(size_t)at,cap_kinds,(uint64)read->cap+1,0))read->retired++;
            continue;
        }
        /* The graph displays a partial neighborhood, including hubs. Keep the
         * ordinary all-or-hub semantics for every evidence/scoring caller. */
        if(read->preview){holder_emit(read,(size_t)at,values,nulls);continue;}
        values[0]=Int64GetDatum(at+1);
        MemoryContext previous=MemoryContextSwitchTo(read->owner);
        tuplestore_putvalues(read->pending,read->output.descriptor,values,nulls);
        MemoryContextSwitchTo(previous);
    }
    if(read->count_only || read->claims_unbounded)return true;
    size_t groups=lp_idmap_count(read->wanted)*((read->kinds&1?1:0)+(read->kinds&2?1:0));
    return read->cap<0 || read->saturated<groups;
}
/* A scope too large to enumerate still applies before admission. Save a
 * window of heap tuples (leaving external paths toasted), filter their IDs
 * together, and advance only authorized per-key counters. */
typedef struct {
    HolderRead *read;
    PgWitnessBatch *proofs;
    TupleTableSlot *slot;
    lp_id *ids;
    bool *allowed;
    MinimalTuple *rows;
    size_t n,capacity,bytes;
} ScopeWindow;

static bool flush_scope_window(ScopeWindow *w,bool retain)
{
    if (!w->n) return true;
    HolderRead *read=w->read;
    lp_pg_filter_witness_batch(w->proofs,w->ids,w->n,w->allowed,retain);
    bool more=true;
    for (size_t i=0;i<w->n;i++) {
        if (more && w->allowed[i]) {
            ExecStoreMinimalTuple(w->rows[i],w->slot,false);
            more=holder_row(w->slot,read);
            ExecClearTuple(w->slot);
        }
        pfree(w->rows[i]);
    }
    w->n=w->bytes=0;
    return more;
}

static bool queue_scoped_holder(TupleTableSlot *slot,void *context)
{
    ScopeWindow *w=context;
    bool missing;
    Datum id=slot_getattr(slot,w->read->id,&missing);
    if (missing) elog(ERROR,"Native holder ID is null");
    memcpy(w->ids[w->n].b,DatumGetPointer(id),sizeof(lp_id));
    MemoryContext old=MemoryContextSwitchTo(w->read->owner);
    MinimalTuple row=ExecCopySlotMinimalTuple(slot);
    MemoryContextSwitchTo(old);
    w->rows[w->n++]=row;
    w->bytes+=row->t_len;
    if (w->n>=w->capacity || w->bytes>=(size_t)work_mem*1024) return flush_scope_window(w,true);
    return true;
}

static void holder_from_scope(TupleTableSlot *slot,const PresenceKey *key,void *context)
{
    HolderRead *read=context;
    (void)key;
    if(!read->per_part && !read->count_only && read->min_distinct<=1){
        if(read->endpoint){
            if(!container_endpoint_matches(slot,read->path,read->wanted,read->endpoint))return;
        }else{
            uint64 dummy=0;
            if(!lp_pg_gin_container_matches(slot,read->path,read->wanted,false,&dummy))return;
        }
    }
    holder_row(slot,read);
}
void lp_pg_gin_run_holders_query(HolderRead *read,const lp_id *ids,int count,const lp_id *required,int nrequired)
{
    if(!count)return;
    const char *selected[]={"entity","path","tier","mask"},*column;Oid target=lp_pg_relation("physicality");
    Relation parent=lp_pg_read_parent(target,&column,selected,lengthof(selected));
    read->id=get_attnum(target,"entity");read->path=get_attnum(target,"path");
    read->tier=get_attnum(target,"tier");read->mask=get_attnum(target,"mask");
    read->links=palloc_extended((Size)count*sizeof(*read->links),MCXT_ALLOC_HUGE);
    read->wanted=lp_idmap_sized(sizeof(HolderKey));read->required=lp_idmap_sized(sizeof(uint64));read->seen=lp_idmap_new();
    TupleDesc owned_desc=NULL;
    if(!read->count_only && !read->preview && read->cap>=0){
        if(!read->output.descriptor){
            owned_desc=CreateTemplateTupleDesc(7);
            TupleDescInitEntry(owned_desc,1,"ordinal",INT8OID,-1,0);
            TupleDescInitEntry(owned_desc,2,"entity",get_atttype(target,read->id),-1,0);
            TupleDescInitEntry(owned_desc,3,"path",get_atttype(target,read->path),-1,0);
            TupleDescInitEntry(owned_desc,4,"tier",INT2OID,-1,0);
            TupleDescInitEntry(owned_desc,5,"mask",get_atttype(target,read->mask),-1,0);
            TupleDescInitEntry(owned_desc,6,"kind",INT2OID,-1,0);
            TupleDescInitEntry(owned_desc,7,"hub",BOOLOID,-1,0);
            read->output.descriptor=owned_desc;
        }
        read->pending=tuplestore_begin_heap(true,false,work_mem);
    }
    PG_TRY();{
        for(int i=count-1;i>=0;i--){
            bool fresh;size_t at=lp_idmap_put(read->wanted,ids+i,&fresh);HolderKey *key=lp_idmap_at(read->wanted,at);
            if(fresh){memset(key,0,sizeof(*key));key->head=-1;}
            read->links[i]=key->head;key->head=i;
        }
        for(int i=0;i<nrequired;i++){bool fresh;size_t at=lp_idmap_put(read->required,required+i,&fresh);if(fresh)*(uint64 *)lp_idmap_at(read->required,at)=0;}
        /* One GIN union per partition. Count per distinct key and kind on
         * the decoded path, retaining the caller's duplicate ordinals. */
        uint64 h_cap=(!read->count_only && !read->claims_unbounded && read->cap>=0 && (uint64)read->cap<((UINT64_C(1)<<60)-1))
            ? (((uint64)read->kinds<<60)|((uint64)read->cap+1)) : 0;
        lp_mask256 bits=read->bits;
        if(read->kinds==1) lp_mask256_set_bit(&bits,LP_KIND_CLAIM);
        bool census=!nrequired && !read->endpoint && read->floor<0 && read->ceil<=0 && !read->scope;
        if(lp_mask256_intersects(&bits,&bits) || lp_mask256_intersects(&read->forbid_bits,&read->forbid_bits))census=false;
        PresenceKey *authorized=NULL;
        size_t nauthorized=0;
        if(read->scope && read->nscope>0 &&
           lp_pg_scope_subgraph(read->scope,read->nscope,4096,&authorized,&nauthorized)){
            if(nauthorized>0)
                lp_pg_indexed_keys_tiers(parent,column,authorized,nauthorized,
                    (int16)(read->floor>=0?read->floor+1:-1),(int16)(read->ceil>0?read->ceil:-1),holder_from_scope,read);
            pfree(authorized);
            read->scope_applied=true;
        }else if(read->scope && read->nscope>0 && (read->cap>=0 || read->required_any) && !read->count_only){
            ScopeWindow w={.read=read,.capacity=frontier_window_ids(),
                .proofs=lp_pg_witness_batch(read->owner,read->scope,read->nscope),
                .slot=MakeSingleTupleTableSlot(RelationGetDescr(parent),&TTSOpsMinimalTuple)};
            w.ids=palloc_array(lp_id,w.capacity);
            w.rows=palloc_array(MinimalTuple,w.capacity);
            w.allowed=palloc_array(bool,w.capacity);
            lp_pg_gin_scan_container_rows(parent,column,read->wanted,3,read->required,read->required_any,
                read->endpoint,NULL,bits,false,h_cap,(int16)read->floor,(int16)read->ceil,queue_scoped_holder,&w);
            flush_scope_window(&w,false);
            lp_pg_witness_batch_end(w.proofs);
            ExecDropSingleTupleTableSlot(w.slot);
            pfree(w.allowed); pfree(w.rows); pfree(w.ids);
            read->scope_applied=true;
        }else if((read->claims_unbounded || (read->separate_claims && census)) &&
                 read->kinds==3 && !read->count_only && read->cap>=0 &&
                 (uint64)read->cap<((UINT64_C(1)<<60)-1)){
            /* The claim pass is complete for any key without an overflow
             * marker. A saturated prefix cannot prove an observation count. */
            bool unbounded=read->claims_unbounded;
            uint64 claim_cap=unbounded ? 0 : (UINT64_C(1)<<60)|((uint64)read->cap+1);
            lp_mask256 claim_bits=bits;
            lp_mask256_set_bit(&claim_bits,LP_KIND_CLAIM);
            read->kinds=1;
            lp_pg_gin_scan_container_rows(parent,column,read->wanted,3,read->required,read->required_any,
                read->endpoint,NULL,claim_bits,false,claim_cap,(int16)read->floor,(int16)read->ceil,holder_row,read);
            read->kinds=2;
            read->claims_unbounded=false;
            /* These counters stop the current scan. Per-kind counts and
             * pending rows survive until both passes have finished. */
            read->saturated=read->retired=0;
            if(census)
                lp_pg_pre_retire_obs_hubs(target,read->wanted,read->cap,!unbounded,false,&read->saturated,&read->retired);
            if(read->retired<lp_idmap_count(read->wanted)){
                uint64 obs_cap=(UINT64_C(2)<<60)|((uint64)read->cap+1);
                lp_pg_gin_scan_container_rows(parent,column,read->wanted,3,read->required,read->required_any,
                    read->endpoint,NULL,bits,false,obs_cap,(int16)read->floor,(int16)read->ceil,holder_row,read);
            }
            read->kinds=3;
            read->claims_unbounded=unbounded;
        }else{
            if(census && read->kinds==2 && h_cap && !read->preview && !read->complete)
                lp_pg_pre_retire_obs_hubs(target,read->wanted,read->cap,false,true,&read->saturated,&read->retired);
            if(read->retired<lp_idmap_count(read->wanted))
                lp_pg_gin_scan_container_rows(parent,column,read->wanted,3,read->required,read->required_any,
                    read->endpoint,NULL,bits,false,h_cap,(int16)read->floor,(int16)read->ceil,holder_row,read);
        }
        if(read->count_only && !read->emit_hit){
            for(int i=0;i<count;i++){
                int64 at=lp_idmap_find(read->wanted,ids+i);
                const HolderKey *key=lp_idmap_at(read->wanted,(size_t)at);
                if(read->claim_counts){
                    read->claim_counts[i]=(int64)key->held[1];
                    continue;
                }
                Datum idd=id_datum(ids+i);
                Datum v[4]={Int64GetDatum((int64)i+1),idd,Int64GetDatum((int64)key->held[1]),Int64GetDatum((int64)key->held[0])};
                bool n[4]={false,false,false,false};
                set_put(read->output.fcinfo,read->output.output,read->output.descriptor,v,n);
                pfree(DatumGetPointer(idd));
            }
        }
        if(read->pending){
            TupleTableSlot *slot=MakeSingleTupleTableSlot(read->output.descriptor,&TTSOpsMinimalTuple);
            tuplestore_rescan(read->pending);
            while(tuplestore_gettupleslot(read->pending,true,false,slot)){
                CHECK_FOR_INTERRUPTS();slot_getallattrs(slot);
                size_t at=(size_t)DatumGetInt64(slot->tts_values[0])-1;int kind=DatumGetInt16(slot->tts_values[5]);
                if(((HolderKey *)lp_idmap_at(read->wanted,at))->held[kind]<=(uint64)read->cap)
                    holder_emit(read,at,slot->tts_values,slot->tts_isnull);
                ExecClearTuple(slot);
            }
            ExecDropSingleTupleTableSlot(slot);tuplestore_end(read->pending);read->pending=NULL;
            for(size_t at=0;at<lp_idmap_count(read->wanted);at++)for(int kind=0;kind<2;kind++){
                if(read->claims_unbounded && kind==1)continue;
                if(((HolderKey *)lp_idmap_at(read->wanted,at))->held[kind]<=(uint64)read->cap)continue;
                Datum values[]={0,0,0,0,0,Int16GetDatum((int16)kind),BoolGetDatum(true)};
                bool nulls[]={false,true,true,true,true,false,false};holder_emit(read,at,values,nulls);
            }
        }
    }PG_FINALLY();{
        if(read->pending){tuplestore_end(read->pending);read->pending=NULL;}
        if(owned_desc)FreeTupleDesc(owned_desc);
        lp_idmap_free(read->wanted);lp_idmap_free(read->required);lp_idmap_free(read->seen);
    }PG_END_TRY();
    pfree(read->links);table_close(parent,NoLock);
}
static void direct_holder_visit(const PgHolderHit *hit,Datum mask,void *ctx)
{
    typedef struct { lp_pg_holder_visit visit; void *context; } DirectHolderCtx;
    DirectHolderCtx *d=ctx; (void)mask;
    d->visit(hit,d->context);
}
void lp_pg_joint_observations(const lp_id *ids,int count,int16 floor,lp_pg_holder_visit visit,void *context)
{
    if(count<2)return;
    struct { lp_pg_holder_visit visit; void *context; } cb={visit,context};
    HolderRead read={.owner=CurrentMemoryContext,.per_part=false,.floor=floor,.ceil=-1,
        .cap=-1,.kinds=2,.min_distinct=2,.emit_hit=direct_holder_visit,.emit_ctx=&cb};
    lp_pg_gin_run_holders_query(&read,ids,count,NULL,0);
}
void lp_pg_holders_until(const lp_id *ids,int count,lp_pg_holder_visit visit,
                         lp_pg_holder_complete complete,void *context)
{
    if(count<=0)return;
    struct { lp_pg_holder_visit visit; void *context; } cb={visit,context};
    HolderRead read={.owner=CurrentMemoryContext,.per_part=true,.floor=-1,.ceil=-1,
        .cap=0,.kinds=3,.preview=true,.emit_hit=direct_holder_visit,.emit_ctx=&cb,
        .complete=complete,.complete_ctx=context};
    lp_pg_gin_run_holders_query(&read,ids,count,NULL,0);
}
void lp_pg_preview_fallback(const lp_id *ids,int count,int64 cap,lp_pg_holder_visit visit,void *context)
{
    if(count<=0||cap<=0)return;
    struct { lp_pg_holder_visit visit; void *context; } cb={visit,context};
    HolderRead read={.owner=CurrentMemoryContext,.per_part=true,.floor=-1,.ceil=-1,
        .cap=cap,.kinds=3,.preview=true,.emit_hit=direct_holder_visit,.emit_ctx=&cb};
    lp_pg_gin_run_holders_query(&read,ids,count,NULL,0);
}
void lp_pg_holders_masked_direct(const lp_id *ids,int count,const lp_id *required,int nrequired,
                                 bool per_part,int16 floor,int16 ceil,int64 cap,int16 kinds,
                                 const lp_mask256 *req_mask,const lp_mask256 *forbid_mask,
                                 int16 endpoint,lp_pg_holder_visit visit,void *context)
{
    if(count<=0||!visit)return;
    if(endpoint<0||endpoint>3)
        ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),errmsg("lp_pg_holders_direct: invalid endpoint %d",endpoint)));
    lp_mask256 req; lp_mask256_zero(&req);
    lp_mask256 forbid; lp_mask256_zero(&forbid);
    if(req_mask) req=*req_mask;
    if(forbid_mask) forbid=*forbid_mask;
    if(kinds==1) lp_mask256_set_bit(&req,LP_KIND_CLAIM);
    if(cap<-1||(!per_part&&cap>=0)||kinds<1||kinds>3)
        ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),errmsg("lp_pg_holders_direct: invalid cap or kinds")));
    struct { lp_pg_holder_visit visit; void *context; } cb={visit,context};
    HolderRead read={.owner=CurrentMemoryContext,.per_part=per_part,.floor=floor,.ceil=ceil,.cap=cap,
        .kinds=kinds,.bits=req,.forbid_bits=forbid,.endpoint=endpoint,.emit_hit=direct_holder_visit,.emit_ctx=&cb};
    lp_pg_gin_run_holders_query(&read,ids,count,required,nrequired);
}
void lp_pg_holders_bounded_direct(const lp_id *ids,int count,const lp_id *required,int nrequired,
                                  bool per_part,int16 floor,int16 ceil,int64 cap,int16 kinds,
                                  lp_mask bits,int16 endpoint,lp_pg_holder_visit visit,void *context)
{
    lp_mask256 req=lp_pg_gin_low_mask(bits);
    lp_pg_holders_masked_direct(ids,count,required,nrequired,per_part,floor,ceil,cap,kinds,&req,NULL,endpoint,visit,context);
}
void lp_pg_holders_direct(const lp_id *ids,int count,const lp_id *required,int nrequired,
                          bool per_part,int16 floor,int64 cap,int16 kinds,
                          lp_mask bits,int16 endpoint,lp_pg_holder_visit visit,void *context)
{
    lp_pg_holders_bounded_direct(ids,count,required,nrequired,per_part,floor,-1,cap,kinds,bits,endpoint,visit,context);
}
