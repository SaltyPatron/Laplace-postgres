/* Shared GIN containment scanner and container/holder frontier queries
 * (lp_pg_lookup_containers, laplace_containers, laplace_holders,
 *  laplace_holder_counts, laplace_holders_with_standings). */
#include "frontier_gin_internal.h"
#include "portability/instr_time.h"

/* GIN is the retained containment access contract, just as the primary index
 * is the retained identity access contract. Unknown SPI array sizes can
 * otherwise make the planner scan every physicality at each sparse DAG hop. */
Relation lp_pg_gin_container_index(Relation table,AttrNumber path,Oid array_type,StrategyNumber strategy,List *predicate,int *column,Oid *operation,Oid *cached_id,int *cached_col){
    if(cached_id && OidIsValid(*cached_id)){
        Relation index=try_relation_open(*cached_id,AccessShareLock);
        if(index && index->rd_rel->relam==GIN_AM_OID && index->rd_index && index->rd_index->indrelid==RelationGetRelid(table) &&
           index->rd_index->indisvalid && index->rd_index->indisready && index->rd_index->indislive &&
           (!index->rd_index->indcheckxmin || TransactionIdPrecedes(HeapTupleHeaderGetXmin(index->rd_indextuple->t_data),TransactionXmin)) &&
           *cached_col>=1 && *cached_col<=index->rd_index->indnkeyatts && index->rd_index->indkey.values[*cached_col-1]==path){
            Oid op=get_opfamily_member(index->rd_opfamily[*cached_col-1],get_atttype(RelationGetRelid(table),path),array_type,strategy);
            if(OidIsValid(op)){*column=*cached_col;*operation=get_opcode(op);return index;}
        }
        if(index)index_close(index,NoLock);*cached_id=InvalidOid;
    }
    List *indexes=RelationGetIndexList(table);Relation found=NULL;ListCell *lc;
    foreach(lc,indexes){
        Oid index_id=lfirst_oid(lc);Relation index=index_open(index_id,AccessShareLock);
        if(index->rd_rel->relam==GIN_AM_OID && index->rd_index->indisvalid && index->rd_index->indisready && index->rd_index->indislive &&
           (!index->rd_index->indcheckxmin || TransactionIdPrecedes(HeapTupleHeaderGetXmin(index->rd_indextuple->t_data),TransactionXmin)) &&
           heap_attisnull(index->rd_indextuple,Anum_pg_index_indpred,NULL)==(predicate==NIL) &&
           (predicate==NIL || equal(RelationGetIndexPredicate(index),predicate))){
            for(int i=0;i<index->rd_index->indnkeyatts;i++)if(index->rd_index->indkey.values[i]==path){
                Oid op=get_opfamily_member(index->rd_opfamily[i],get_atttype(RelationGetRelid(table),path),array_type,strategy);
                if(OidIsValid(op)){*column=i+1;*operation=get_opcode(op);found=index;break;}
            }
        }
        if(found)break;index_close(index,NoLock);
    }
    list_free(indexes);
    if(!found)ereport(ERROR,(errcode(ERRCODE_UNDEFINED_OBJECT),
        errmsg("Native containment requires a complete %sGIN path index on %s",predicate?"assertion ":"",RelationGetRelationName(table))));
    if (cached_id) { *cached_id = RelationGetRelid(found); *cached_col = *column; }
    return found;
}

Relation lp_pg_gin_part_index(Oid parent_oid, Relation table, AttrNumber path, Oid array_type,
                              StrategyNumber strategy, List *predicate, bool assertions,
                              int part_idx, int *column, Oid *operation)
{
    static Oid cached_parent[2] = { InvalidOid, InvalidOid };
    static Oid cached_idx[2][256];
    static int cached_col[2][256];
    static uint64 cached_gen = 0;
    int a_slot = assertions ? 1 : 0;
    uint64 gen = lp_pg_binding_generation();
    if (cached_gen != gen) {
        memset(cached_idx, 0, sizeof(cached_idx));
        memset(cached_col, 0, sizeof(cached_col));
        cached_parent[0] = cached_parent[1] = InvalidOid;
        cached_gen = gen;
    }
    if (cached_parent[a_slot] != parent_oid) {
        memset(cached_idx[a_slot], 0, sizeof(cached_idx[a_slot]));
        memset(cached_col[a_slot], 0, sizeof(cached_col[a_slot]));
        cached_parent[a_slot] = parent_oid;
    }
    Oid *slot_id = (part_idx >= 0 && part_idx < 256) ? &cached_idx[a_slot][part_idx] : NULL;
    int *slot_col = (part_idx >= 0 && part_idx < 256) ? &cached_col[a_slot][part_idx] : NULL;
    return lp_pg_gin_container_index(table, path, array_type, strategy, predicate, column, operation, slot_id, slot_col);
}

bool lp_pg_gin_container_matches(TupleTableSlot *slot,AttrNumber path,lp_idmap *wanted,bool all,uint64 *epoch)
{
    bool missing;Datum value=slot_getattr(slot,path,&missing);
    if(missing)ereport(ERROR,(errcode(ERRCODE_DATA_EXCEPTION),errmsg("Native containment path is null")));
    Geo geometry=geo_of(value);size_t required=lp_idmap_count(wanted),found=0;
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
    Geo geometry=geo_of(value);if(!geometry.p.n)return false;
    lp_id first=lp_path_id(geometry.p,0),last=lp_path_id(geometry.p,geometry.p.n-1);
    return ((endpoint&1) && lp_idmap_find(wanted,&first)>=0)
        || ((endpoint&2) && lp_idmap_find(wanted,&last)>=0);
}
/* Shared GIN nomination for overlap, all-key containment and endpoint sets.
 * Endpoint seeks union existing first/last postings into one bounded bitmap;
 * they never acquire all the text parents of a common predicate or word.
 * Array windows are transport bounds; lossy rechecks use the complete set. */
/* One overlap probe per bounded frontier, not one SQL executor per key or
 * partition. Per-part mode preserves request occurrences. A cap classifies
 * each key's claim and observation sets independently: a saturated set emits
 * one hub marker and none of whichever rows the heap happened to return. */
typedef struct {
    PresenceOutput output;lp_idmap *wanted,*required,*seen;int *links;
    AttrNumber id,path,tier,mask;int floor,ceil,kinds,endpoint;bool per_part,count_only;int64 cap;lp_mask256 bits;
    uint64 epoch,required_epoch,saturated,retired;Tuplestorestate *pending;MemoryContext owner;
    void (*emit_hit)(const PgHolderHit *hit,Datum mask,void *ctx);
    void *emit_ctx;
    lp_pg_holder_complete complete;
    void *complete_ctx;
    int64 *claim_counts;
    bool preview;
    int min_distinct;
} HolderRead;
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
    bool prune_tier=((min_floor>=0 || max_ceil>0) && partdesc!=NULL && RelationGetNamespace(parent)==lp_pg_schema() &&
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
    /* Every extra key needs an entry-tree probe in each partition. A broader
     * opposite set is cheaper to test against the acquired primary candidates;
     * claim_nominate still qualifies its complete set before standing and fan. */
    bool indexed_opposite=opposite && lp_idmap_count(opposite)>0 && lp_idmap_count(opposite)<=budget;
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
    bool anchors_first=required_any && strategy==3 && !indexed_opposite && !nom_cap && nrequired>unique;
    bool intersect=anchors_first || (required_keys && strategy==3 && !indexed_opposite && !nom_cap &&
                   unique>merge_width && (visit==holder_row || required_any));
    bool chunked_or=(!indexed_opposite && (!required_keys || intersect) &&
                     (endpoint!=0 || strategy==3) && unique>merge_width);
    lp_id *sorted_wanted=NULL;
    if(chunked_or && !nom_cap){
        sorted_wanted=palloc_extended(sizeof(lp_id)*unique,MCXT_ALLOC_HUGE);
        memcpy(sorted_wanted,lp_idmap_keys(wanted),sizeof(lp_id)*unique);
        lp_sort(sorted_wanted,unique,sizeof(lp_id),lp_id_cmp);
    }
    ArrayType *single_keys=(!chunked_or && unique<=budget && !indexed_opposite && !nom_cap)?id_array_of(element,lp_idmap_keys(wanted),(int)unique):NULL;
    lp_id *nom_buf=(nom_cap && (endpoint || h_kinds))?palloc(sizeof(lp_id)*(1+2*Min(budget,unique))):NULL;
    /* Let PostgreSQL's work_mem govern bitmap precision. A second,
     * lower ceiling makes broad postings lossy even when the exact TIDs
     * fit the session budget, forcing heap-wide path rechecks. */
    Size bm_mem=(Size)work_mem*1024;
    if(intersect)bm_mem/=2;
    TIDBitmap *bitmap=tbm_create(bm_mem,NULL);
    AttrNumber parent_path=get_attnum(RelationGetRelid(parent),"path");
    List *parent_predicate=NIL;
    for(int p_idx=0;p_idx<nparts;p_idx++){
        Oid relation_id=partdesc?partdesc->oids[p_idx]:RelationGetRelid(parent);
        if(prune_tier && canon_parts[p_idx]==relation_id &&
           ((min_floor>=0 && max_t[p_idx]<=min_floor) || (max_ceil>0 && min_t[p_idx]>max_ceil)))continue;
        CHECK_FOR_INTERRUPTS();Relation table=table_open(relation_id,AccessShareLock);
        if(table->rd_rel->relkind==RELKIND_PARTITIONED_TABLE || RelationGetNumberOfBlocks(table)==0){table_close(table,NoLock);continue;}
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
        Relation index=lp_pg_gin_part_index(RelationGetRelid(parent),table,path,operand,nomination,predicate,assertions,(path==parent_path)?p_idx:-1,&index_column,&operation);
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
        int opposite_key=indexed_opposite?nkeys++:-1;
        bool skip_tuple_mask_key=(chunked_or && !nom_cap && nbits==1 && bits.w[0]==lp_pg_kind_mask(LP_KIND_TUPLE));
        if(mask_keys && !skip_tuple_mask_key){
            AttrNumber mask=get_attnum(relation_id,"mask");
            for(int i=0;i<index->rd_index->indnkeyatts;i++)if(index->rd_index->indkey.values[i]==mask){
                Oid op=get_opfamily_member(index->rd_opfamily[i],get_atttype(relation_id,mask),INT2ARRAYOID,2);
                if(OidIsValid(op)){ScanKeyEntryInitialize(key+nkeys++,0,i+1,2,INT2ARRAYOID,index->rd_indcollation[i],get_opcode(op),PointerGetDatum(mask_keys));break;}
            }
        }
        bool profiling=message_level_is_interesting(DEBUG1);
        instr_time start,acquired,finished;
        size_t bitmap_scans=0;
        uint64 visited=0;
        /* On a wider predicate set, obtain the masked anchors first. Keep
         * the predicate scan key separate from the path and mask keys. */
        if(anchors_first && nkeys>2){
            ScanKeyData swap=key[1];key[1]=key[nkeys-1];key[nkeys-1]=swap;
        }
        int scan_keys=anchors_first?nkeys-1:intersect?1:nkeys;
        IndexScanDesc scan=index_beginscan_bitmap(index,snapshot,NULL,scan_keys);
        StrategyNumber end_strat=endpoint==1?LP_PG_GIN_FIRST_ANY:endpoint==2?LP_PG_GIN_LAST_ANY:LP_PG_GIN_BOTH_ANY;
        StrategyNumber opp_strat=endpoint==1?LP_PG_GIN_LAST_ANY:endpoint==2?LP_PG_GIN_FIRST_ANY:LP_PG_GIN_BOTH_ANY;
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
            if(intersect && !anchors_first){
                qualifier=tbm_create(bm_mem,NULL);
                IndexScanDesc gate=index_beginscan_bitmap(index,snapshot,NULL,nkeys-1);
                index_rescan(gate,key+1,nkeys-1,NULL,0);
                index_getbitmap(gate,qualifier);
                index_endscan(gate);
                bitmap_scans++;
            }
            const lp_id *scan_ids=sorted_wanted?sorted_wanted:lp_idmap_keys(wanted);
            size_t probe_count=qualifier && tbm_is_empty(qualifier)?0:unique;
            for(size_t begin=0;begin<probe_count;begin+=window){
                CHECK_FOR_INTERRUPTS();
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
                size_t opposite_count=indexed_opposite?lp_idmap_count(opposite):1;
                for(size_t other=0;other<opposite_count;other+=window){
                    ArrayType *other_keys=NULL;
                    if(indexed_opposite){
                        other_keys=id_array_of(element,lp_idmap_keys(opposite)+other,(int)Min(window,opposite_count-other));
                        ScanKeyEntryInitialize(key+opposite_key,0,index_column,opp_strat,array_type,
                            index->rd_indcollation[index_column-1],operation,PointerGetDatum(other_keys));
                    }
                    ScanKeyEntryInitialize(key,0,index_column,endpoint?end_strat:nomination,endpoint?array_type:operand,
                        index->rd_indcollation[index_column-1],operation,PointerGetDatum(keys));
                    index_rescan(scan,key,scan_keys,NULL,0);nominated+=index_getbitmap(scan,bitmap);bitmap_scans++;
                    if(other_keys)pfree(other_keys);
                }
                if(keys!=single_keys)pfree(keys);
            }
            /* Each predicate posting needs at least one tree lookup.
             * When there are fewer anchor hits, test their packed middle
             * directly against the full predicate set in claim_nominate.
             * Empty partitions incur no predicate probes at all. */
            if(anchors_first && nominated>nrequired && !tbm_is_empty(bitmap)){
                qualifier=tbm_create(bm_mem,NULL);
                IndexScanDesc gate=index_beginscan_bitmap(index,snapshot,NULL,1);
                index_rescan(gate,key+scan_keys,1,NULL,0);
                index_getbitmap(gate,qualifier);
                index_endscan(gate);
                bitmap_scans++;
            }
            if(qualifier){
                tbm_intersect(bitmap,qualifier);
                tbm_free(qualifier);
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
                    if(assertions && recheck){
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
            if(profiling){
                INSTR_TIME_SET_CURRENT(finished);
                INSTR_TIME_SUBTRACT(finished,acquired);
                INSTR_TIME_SUBTRACT(acquired,start);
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
void lp_pg_gin_read_mask_bits(ArrayType *array,lp_mask256 *mask)
{
    Datum *bits;bool *missing;int count;*mask=(lp_mask256){0};
    deconstruct_array(array,INT2OID,2,true,TYPALIGN_SHORT,&bits,&missing,&count);
    for(int i=0;i<count;i++){
        if(missing[i])ereport(ERROR,(errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),errmsg("laplace: mask bit arrays cannot contain nulls")));
        int bit=DatumGetInt16(bits[i]);
        if(bit<0 || bit>=LP_MASK256_BITS)
            ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                errmsg("laplace: physicality mask bit %d out of range [0, %d]",bit,LP_MASK256_BITS-1)));
        mask->w[bit/LP_MASK_BITS]|=UINT64_C(1)<<(bit%LP_MASK_BITS);
    }
    if(bits)pfree(bits);if(missing)pfree(missing);
}
static void container_row(TupleTableSlot *slot,const PresenceKey *key,void *context)
{
    ContainerOutput *out=context;bool missing;Datum tier=slot_getattr(slot,out->tier,&missing);
    if(missing)ereport(ERROR,(errcode(ERRCODE_DATA_EXCEPTION),errmsg("Native physicality tier is null")));
    if(DatumGetInt16(tier)<=out->floor)return;
    MemoryContext previous=MemoryContextSwitchTo(out->tuple_context);
    Datum mask=slot_getattr(slot,out->mask,&missing);
    if(missing)ereport(ERROR,(errcode(ERRCODE_DATA_EXCEPTION),errmsg("Native physicality mask is null")));
    lp_mask mask_w0=lp_pg_phys_mask_w0(mask);
    if(lp_pg_gin_mask_matches(mask,&out->bits)){
        Datum path=slot_getattr(slot,out->path,&missing);
        if(missing)ereport(ERROR,(errcode(ERRCODE_DATA_EXCEPTION),errmsg("Native physicality path is null")));
        Datum values[]={id_datum(&key->id),path,tier,lp_pg_entity_mask_sql(mask_w0)};bool nulls[]={false,false,false,false};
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
    int kind=(native_mask&UINT64_C(1))?1:0;
    if(!(read->kinds&(kind?1:2)))return true;
    Datum id=slot_getattr(slot,read->id,&missing);
    if(missing)ereport(ERROR,(errmsg("Native holder ID is null")));
    bool fresh;lp_idmap_put(read->seen,(const lp_id *)DatumGetPointer(id),&fresh);if(!fresh)return true;
    if(lp_idmap_count(read->required) && !lp_pg_gin_container_matches(slot,read->path,read->required,true,&read->required_epoch))return true;
    Datum path=slot_getattr(slot,read->path,&missing);
    if(missing)ereport(ERROR,(errmsg("Native holder path is null")));
    Datum values[]={Int64GetDatum(0),id,path,tier,lp_pg_entity_mask_sql(native_mask),Int16GetDatum((int16)kind),BoolGetDatum(false)};
    bool nulls[lengthof(values)]={false};
    if(!read->per_part && !read->count_only && read->min_distinct<=1){holder_emit(read,0,values,nulls);return true;}
    Geo geometry=geo_of(path);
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
        if(read->cap<0){holder_emit(read,(size_t)at,values,nulls);continue;}
        if(key->held[kind]>(uint64)read->cap)continue;
        uint64 cur=++key->held[kind];
        if(cur>(uint64)read->cap){
            read->saturated++;
            if(!key_active(read->wanted,(size_t)at,read->kinds,(uint64)read->cap+1,0))read->retired++;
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
    if(read->count_only)return true;
    size_t groups=lp_idmap_count(read->wanted)*((read->kinds&1?1:0)+(read->kinds&2?1:0));
    return read->cap<0 || read->saturated<groups;
}
static void run_holders_query(HolderRead *read,const lp_id *ids,int count,const lp_id *required,int nrequired)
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
            TupleDescInitEntry(owned_desc,5,"mask",INT8OID,-1,0);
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
        uint64 h_cap=(!read->count_only && read->cap>=0 && (uint64)read->cap<((UINT64_C(1)<<60)-1))
            ? (((uint64)read->kinds<<60)|((uint64)read->cap+1)) : 0;
        lp_mask256 bits=read->bits;
        if(read->kinds==1) bits.w[0]|=lp_pg_kind_mask(LP_KIND_CLAIM);
        lp_pg_gin_scan_container_rows(parent,column,read->wanted,3,read->required,false,
            read->endpoint,NULL,bits,false,h_cap,(int16)read->floor,(int16)read->ceil,holder_row,read);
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
void lp_pg_holders_until(const lp_id *ids,int count,lp_pg_holder_visit visit,
                         lp_pg_holder_complete complete,void *context)
{
    if(count<=0)return;
    struct { lp_pg_holder_visit visit; void *context; } cb={visit,context};
    HolderRead read={.owner=CurrentMemoryContext,.per_part=true,.floor=-1,.ceil=-1,
        .cap=0,.kinds=3,.preview=true,.emit_hit=direct_holder_visit,.emit_ctx=&cb,
        .complete=complete,.complete_ctx=context};
    run_holders_query(&read,ids,count,NULL,0);
}
void lp_pg_preview_fallback(const lp_id *ids,int count,int64 cap,lp_pg_holder_visit visit,void *context)
{
    if(count<=0||cap<=0)return;
    struct { lp_pg_holder_visit visit; void *context; } cb={visit,context};
    HolderRead read={.owner=CurrentMemoryContext,.per_part=true,.floor=-1,.ceil=-1,
        .cap=cap,.kinds=3,.preview=true,.emit_hit=direct_holder_visit,.emit_ctx=&cb};
    run_holders_query(&read,ids,count,NULL,0);
}
void lp_pg_holders_bounded_direct(const lp_id *ids,int count,const lp_id *required,int nrequired,
                                  bool per_part,int16 floor,int16 ceil,int64 cap,int16 kinds,
                                  lp_mask bits,int16 endpoint,lp_pg_holder_visit visit,void *context)
{
    if(count<=0||!visit)return;
    if(endpoint<0||endpoint>3)
        ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),errmsg("lp_pg_holders_direct: invalid endpoint %d",endpoint)));
    if(kinds==1)bits|=UINT64_C(1);
    if(cap<-1||(!per_part&&cap>=0)||kinds<1||kinds>3)
        ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),errmsg("lp_pg_holders_direct: invalid cap or kinds")));
    struct { lp_pg_holder_visit visit; void *context; } cb={visit,context};
    HolderRead read={.owner=CurrentMemoryContext,.per_part=per_part,.floor=floor,.ceil=ceil,.cap=cap,
        .kinds=kinds,.bits=lp_pg_gin_low_mask(bits),.endpoint=endpoint,.emit_hit=direct_holder_visit,.emit_ctx=&cb};
    run_holders_query(&read,ids,count,required,nrequired);
}
void lp_pg_holders_direct(const lp_id *ids,int count,const lp_id *required,int nrequired,
                          bool per_part,int16 floor,int64 cap,int16 kinds,
                          lp_mask bits,int16 endpoint,lp_pg_holder_visit visit,void *context)
{
    lp_pg_holders_bounded_direct(ids,count,required,nrequired,per_part,floor,-1,cap,kinds,bits,endpoint,visit,context);
}
PG_FUNCTION_INFO_V1(laplace_holders);
Datum laplace_holders(PG_FUNCTION_ARGS)
{
    if(PG_ARGISNULL(0) || PG_ARGISNULL(1) || PG_ARGISNULL(2) || PG_ARGISNULL(3) || PG_ARGISNULL(4) || PG_ARGISNULL(5))
        PG_RETURN_NULL();
    HolderRead read={.output.fcinfo=fcinfo,.owner=CurrentMemoryContext,
        .per_part=PG_GETARG_BOOL(2),.floor=PG_GETARG_INT16(3),.cap=PG_GETARG_INT64(4),.kinds=PG_GETARG_INT16(5)};
    read.output.output=set_begin(fcinfo,"laplace_holders",&read.output.descriptor);
    if(PG_NARGS()>6 && !PG_ARGISNULL(6))lp_pg_gin_read_mask_bits(PG_GETARG_ARRAYTYPE_P(6),&read.bits);
    if(PG_NARGS()>7 && !PG_ARGISNULL(7)){
        read.endpoint=PG_GETARG_INT16(7);
        if(read.endpoint<0 || read.endpoint>3)
            ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),errmsg("laplace_holders: endpoint must be 0 (any), 1 (first), 2 (last), or 3 (either)")));
    }
    if(read.kinds==1)read.bits.w[0]|=lp_pg_kind_mask(LP_KIND_CLAIM);
    if(read.cap < -1 || (!read.per_part && read.cap>=0) || read.kinds<1 || read.kinds>3)
        ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),errmsg("laplace_holders: cap requires per-part mode; kinds must select claims (1), observations (2), or both (3)")));
    int count,nrequired;lp_id *ids=ids_of(PG_GETARG_ARRAYTYPE_P(0),&count),*required=ids_of(PG_GETARG_ARRAYTYPE_P(1),&nrequired);
    if(!count){pfree(ids);pfree(required);PG_RETURN_NULL();}
    run_holders_query(&read,ids,count,required,nrequired);
    pfree(ids);pfree(required);PG_RETURN_NULL();
}
/* The same distinct, visible claim holders as laplace_holder_counts(..., kinds=>1).
 * No standings lookup, sorting, or per-key fan limit for a page of counts. */
void lp_pg_claim_holder_counts(const lp_id *ids,int count,int64 *claims)
{
    HolderRead read={.owner=CurrentMemoryContext,.per_part=true,.count_only=true,
        .floor=-1,.cap=-1,.kinds=1,.bits=lp_pg_gin_low_mask(lp_pg_kind_mask(LP_KIND_CLAIM)),.claim_counts=claims};
    run_holders_query(&read,ids,count,NULL,0);
}

PG_FUNCTION_INFO_V1(laplace_holder_counts);
Datum laplace_holder_counts(PG_FUNCTION_ARGS)
{
    TupleDesc td;Tuplestorestate *out=set_begin(fcinfo,"laplace_holder_counts",&td);
    if(PG_ARGISNULL(0))return (Datum)0;
    HolderRead read={.output={fcinfo,out,td},.owner=CurrentMemoryContext,.per_part=true,.count_only=true,
        .floor=PG_ARGISNULL(1)?-1:PG_GETARG_INT16(1),.cap=-1,.kinds=PG_ARGISNULL(2)?3:PG_GETARG_INT16(2)};
    if(read.kinds<1||read.kinds>3)
        ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),errmsg("laplace_holder_counts: kinds must select 1, 2, or 3")));
    if(PG_NARGS()>3 && !PG_ARGISNULL(3))lp_pg_gin_read_mask_bits(PG_GETARG_ARRAYTYPE_P(3),&read.bits);
    if(PG_NARGS()>4 && !PG_ARGISNULL(4)){
        read.endpoint=PG_GETARG_INT16(4);
        if(read.endpoint<0||read.endpoint>3)
            ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),errmsg("laplace_holder_counts: invalid endpoint")));
    }
    if(read.kinds==1)read.bits.w[0]|=lp_pg_kind_mask(LP_KIND_CLAIM);
    int count;lp_id *ids=ids_of(PG_GETARG_ARRAYTYPE_P(0),&count);
    if(count>0)run_holders_query(&read,ids,count,NULL,0);
    pfree(ids);
    return (Datum)0;
}

typedef struct {
    PgHolderHit hit;
    Datum mask;
    bytea *path_copy;
    bool known;
    double rating,deviation,volatility;
    int64 matches;
} HolderStandingRow;
typedef struct {
    lp_vec(HolderStandingRow) rows;
    lp_idmap *by_entity;
    int *links;
    int nlinks;
    MemoryContext ctx;
} HolderStandingCollect;
static void collect_holder_row(const PgHolderHit *hit,Datum mask,void *ctx)
{
    HolderStandingCollect *c=ctx;
    MemoryContext old=MemoryContextSwitchTo(c->ctx);
    HolderStandingRow r={.hit=*hit};
    if(!hit->hub){
        bytea *p=(bytea *)PG_DETOAST_DATUM(hit->path);
        Size ps=VARSIZE_ANY(p);
        r.path_copy=palloc(ps);memcpy(r.path_copy,p,ps);
        r.hit.path=PointerGetDatum(r.path_copy);
        r.mask=mask;
    }
    lp_push(&c->rows,r);
    MemoryContextSwitchTo(old);
}
static void collect_holder_standing(TupleTableSlot *slot,const PresenceKey *key,void *ctx)
{
    typedef struct { HolderStandingCollect *c; AttrNumber st[4]; } StCtx;
    StCtx *sc=ctx;
    int idx=(int)*(int64 *)lp_idmap_at(sc->c->by_entity,(size_t)(key->ordinal-1));
    bool n0=false,n1=false,n2=false,n3=false;
    double rt=DatumGetFloat8(slot_getattr(slot,sc->st[0],&n0));
    double dv=DatumGetFloat8(slot_getattr(slot,sc->st[1],&n1));
    double vl=DatumGetFloat8(slot_getattr(slot,sc->st[2],&n2));
    int64 mt=DatumGetInt64(slot_getattr(slot,sc->st[3],&n3));
    if(n0||n1||n2||n3)return;
    for(int r=idx;r>=0;r=sc->c->links[r]){
        HolderStandingRow *row=&sc->c->rows.v[r];
        row->known=true;row->rating=rt;row->deviation=dv;row->volatility=vl;row->matches=mt;
    }
}
PG_FUNCTION_INFO_V1(laplace_holders_with_standings);
Datum laplace_holders_with_standings(PG_FUNCTION_ARGS)
{
    TupleDesc td;Tuplestorestate *out=set_begin(fcinfo,"laplace_holders_with_standings",&td);
    if(PG_ARGISNULL(0)||PG_ARGISNULL(1)||PG_ARGISNULL(2)||PG_ARGISNULL(3)||PG_ARGISNULL(4)||PG_ARGISNULL(5))
        return (Datum)0;
    bool has_scope=PG_NARGS()>8&&!PG_ARGISNULL(8);
    lp_id *witnesses=NULL;int nwitnesses=0;
    if(has_scope){
        witnesses=ids_of(PG_GETARG_ARRAYTYPE_P(8),&nwitnesses);
        if(!nwitnesses){pfree(witnesses);return (Datum)0;}
    }
    HolderStandingCollect col={.by_entity=lp_idmap_sized(sizeof(int64)),
        .ctx=AllocSetContextCreate(CurrentMemoryContext,"HolderStandingCollect",ALLOCSET_DEFAULT_SIZES)};
    HolderRead read={.owner=CurrentMemoryContext,.per_part=PG_GETARG_BOOL(2),.floor=PG_GETARG_INT16(3),
        .cap=PG_GETARG_INT64(4),.kinds=PG_GETARG_INT16(5),.emit_hit=collect_holder_row,.emit_ctx=&col};
    if(PG_NARGS()>6 && !PG_ARGISNULL(6))lp_pg_gin_read_mask_bits(PG_GETARG_ARRAYTYPE_P(6),&read.bits);
    if(PG_NARGS()>7&&!PG_ARGISNULL(7)){
        read.endpoint=PG_GETARG_INT16(7);
        if(read.endpoint<0||read.endpoint>3)
            ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),errmsg("laplace_holders_with_standings: invalid endpoint")));
    }
    if(read.kinds==1)read.bits.w[0]|=lp_pg_kind_mask(LP_KIND_CLAIM);
    if(read.cap<-1||(!read.per_part&&read.cap>=0)||read.kinds<1||read.kinds>3)
        ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),errmsg("laplace_holders_with_standings: invalid cap or kinds")));
    if(PG_NARGS()>9){
        if(PG_ARGISNULL(9) || (read.min_distinct=PG_GETARG_INT32(9))<1 || read.per_part || read.endpoint)
            ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),errmsg("minimum distinct parts requires a positive count and whole-path output")));
    }
    int count,nrequired;lp_id *ids=ids_of(PG_GETARG_ARRAYTYPE_P(0),&count),*required=ids_of(PG_GETARG_ARRAYTYPE_P(1),&nrequired);
    if(count>0){
        run_holders_query(&read,ids,count,required,nrequired);
        if(has_scope&&col.rows.n>0){
            lp_id *cands=palloc(col.rows.n*sizeof *cands);
            size_t *cand_row=palloc(col.rows.n*sizeof *cand_row);
            size_t ncand=0;
            for(size_t i=0;i<col.rows.n;i++){
                if(!col.rows.v[i].hit.hub){
                    cands[ncand]=col.rows.v[i].hit.entity;
                    cand_row[ncand]=i;
                    ncand++;
                }
            }
            if(ncand>0){
                bool *keep_row=palloc0(col.rows.n*sizeof *keep_row);
                for(size_t i=0;i<col.rows.n;i++)if(col.rows.v[i].hit.hub)keep_row[i]=true;
                bool *allowed=palloc(ncand*sizeof *allowed);
                lp_pg_filter_witness_entities(cands,ncand,witnesses,nwitnesses,allowed);
                for(size_t k=0;k<ncand;k++)if(allowed[k])keep_row[cand_row[k]]=true;
                size_t kept=0;
                for(size_t i=0;i<col.rows.n;i++)if(keep_row[i])col.rows.v[kept++]=col.rows.v[i];
                col.rows.n=kept;
                pfree(allowed);pfree(keep_row);
            }
            pfree(cand_row);pfree(cands);
        }
        if(col.rows.n>0){
            col.links=palloc((Size)col.rows.n*sizeof(int));
            for(size_t i=0;i<col.rows.n;i++){
                if(col.rows.v[i].hit.hub){col.links[i]=-1;continue;}
                bool fresh;size_t at=lp_idmap_put(col.by_entity,&col.rows.v[i].hit.entity,&fresh);
                int64 *head=lp_idmap_at(col.by_entity,at);
                col.links[i]=fresh?-1:(int)*head;
                *head=(int64)i;
            }
            size_t nu=lp_idmap_count(col.by_entity);
            if(nu>0){
                if(has_scope){
                    lp_idmap *solved=lp_idmap_sized(sizeof(lp_standing));
                    Oid idarr=get_fn_expr_argtype(fcinfo->flinfo,0);
                    PG_TRY();{
                        lp_pg_solve_scoped_standings(lp_idmap_keys(col.by_entity),(int)nu,idarr,witnesses,nwitnesses,solved);
                        for(size_t i=0;i<nu;i++){
                            const lp_standing *st=lp_idmap_lookup(solved,lp_idmap_key(col.by_entity,i));
                            if(!st)continue;
                            int idx=(int)*(int64 *)lp_idmap_at(col.by_entity,i);
                            for(int r=idx;r>=0;r=col.links[r]){
                                HolderStandingRow *row=&col.rows.v[r];
                                row->known=true;row->rating=st->rating;row->deviation=st->deviation;
                                row->volatility=st->volatility;row->matches=(int64)st->matches;
                            }
                        }
                    }PG_FINALLY();{
                        lp_idmap_free(solved);
                    }PG_END_TRY();
                }else{
                    const char *scols[]={"claim","rating","deviation","volatility","matches"},*scol;
                    Oid starget=lp_pg_relation("consensus");
                    Relation sparent=lp_pg_read_parent(starget,&scol,scols,lengthof(scols));
                    PresenceKey *keys=palloc_extended(nu*sizeof(*keys),MCXT_ALLOC_HUGE);
                    for(size_t i=0;i<nu;i++)keys[i]=(PresenceKey){.id=*lp_idmap_key(col.by_entity,i),.ordinal=(int64)i+1};
                    struct { HolderStandingCollect *c; AttrNumber st[4]; } sctx={.c=&col};
                    for(int j=0;j<4;j++)sctx.st[j]=get_attnum(starget,scols[j+1]);
                    lp_pg_standing_keys(sparent,scol,keys,nu,collect_holder_standing,&sctx);
                    pfree(keys);table_close(sparent,NoLock);
                }
            }
            pfree(col.links);
            for(size_t i=0;i<col.rows.n;i++){
                const HolderStandingRow *r=&col.rows.v[i];
                Datum v[11]={
                    Int64GetDatum(r->hit.ordinal),
                    r->hit.hub?(Datum)0:id_datum(&r->hit.entity),
                    r->hit.path,
                    Int16GetDatum(r->hit.tier),
                    r->mask,
                    Int16GetDatum(r->hit.kind),
                    BoolGetDatum(r->hit.hub),
                    Float8GetDatum(r->rating),
                    Float8GetDatum(r->deviation),
                    Float8GetDatum(r->volatility),
                    Int64GetDatum(r->matches)
                };
                bool nl[11]={
                    false,r->hit.hub,r->hit.hub,r->hit.hub,r->hit.hub,false,false,
                    !r->known,!r->known,!r->known,!r->known
                };
                set_put(fcinfo,out,td,v,nl);
                if(!r->hit.hub)pfree(DatumGetPointer(v[1]));
            }
        }
    }
    lp_vec_free(&col.rows);
    lp_idmap_free(col.by_entity);
    MemoryContextDelete(col.ctx);
    if(witnesses)pfree(witnesses);
    pfree(ids);pfree(required);
    return (Datum)0;
}
