/* Two equivalent access paths for scoped claims. For a common endpoint
 * it can be cheaper to start at the authorized witnesses. The candidate
 * superset must cover both sources used by lp_pg_read_claim_evidence:
 * published testimony (even outside the witness graph), plus the asserted
 * descendants of a registered witness. Only the normal claim reader can
 * qualify an endpoint or solve its standing. */
#include "frontier_gin_internal.h"
#include "utils/fmgroids.h"
#include "access/visibilitymap.h"

typedef struct {
    lp_idmap *nodes, *claims, *by_witness;
    const lp_tier0_record *atoms;
    size_t remaining, pages;
    bool abandon;
    bool testimony_only, index_only;
    lp_pg_testimony_batch visit;
} ScopeProbe;

/* Accept a full leading witness index or the canonical games > 0
 * partial index. attestation_row_shape requires positive games on every
 * non-registration. A different predicate cannot certify coverage. */
static bool covers_testimony(Relation idx,AttrNumber games){
    List *pred=RelationGetIndexPredicate(idx);
    if (!pred) return true;
    if (list_length(pred)!=1 || !IsA(linitial(pred),OpExpr)) return false;
    OpExpr *op=linitial_node(OpExpr,pred);
    if (list_length(op->args)!=2 || !IsA(linitial(op->args),Var) || !IsA(lsecond(op->args),Const)) return false;
    Var *v=linitial_node(Var,op->args);
    Const *c=lsecond_node(Const,op->args);
    if (v->varattno!=games || c->constisnull) return false;
    Oid fn=get_opcode(op->opno);
    return (fn==F_INT84GT && DatumGetInt32(c->constvalue)==0) ||
           (fn==F_INT8GT && DatumGetInt64(c->constvalue)==0);
}

Relation lp_pg_testimony_index(Relation tab,AttrNumber witness,AttrNumber games){
    List *list=RelationGetIndexList(tab);
    ListCell *cell;
    Relation found=NULL;
    foreach(cell,list){
        Relation idx=index_open(lfirst_oid(cell),AccessShareLock);
        Form_pg_index i=idx->rd_index;
        if (idx->rd_rel->relam==BTREE_AM_OID && i->indisvalid && i->indisready &&
            i->indislive && i->indnkeyatts && i->indkey.values[0]==witness &&
            covers_testimony(idx,games)){
            found=idx;
            break;
        }
        index_close(idx,AccessShareLock);
    }
    list_free(list);
    return found;
}

static void remember(ScopeProbe *p,lp_idmap *out,const lp_id *id){
    bool fresh;
    lp_idmap_put(out,id,&fresh);
    if (!fresh) return;
    if (!p->remaining) p->abandon=true;
    else p->remaining--;
}

static bool direct_claims(ScopeProbe *p,const lp_id *scope,int n){
    const Oid *parts=NULL;
    int nparts=lp_pg_canonical_partitions("attestation",&parts,NULL,NULL,NULL);
    if (!nparts || n<=0 || (size_t)n>MaxAllocSize/sizeof(Datum)) return false;
    Oid target=lp_pg_relation("attestation");
    const char *cols[]={"claim","witness","games"},*key;
    Relation parent=lp_pg_read_parent(target,&key,cols,lengthof(cols));
    Oid type=get_atttype(target,get_attnum(target,"witness"));
    Datum *values=palloc(sizeof(Datum)*(size_t)n);
    for (int i=0;i<n;i++) values[i]=PointerGetDatum(scope+i);
    ArrayType *wanted=construct_array(values,n,type,sizeof(lp_id),false,TYPALIGN_CHAR);
    pfree(values);
    for (int i=0;i<nparts && !p->abandon;i++){
        Oid part=parts[i];
        Relation tab=table_open(part,AccessShareLock);
        AttrNumber ac=get_attnum(part,"claim"),aw=get_attnum(part,"witness");
        AttrNumber ag=get_attnum(part,"games");
        Relation idx=lp_pg_testimony_index(tab,aw,ag);
        if (!idx){
            table_close(tab,NoLock);
            p->abandon=true;
            break;
        }
        Oid eq=get_opfamily_member(idx->rd_opfamily[0],type,type,BTEqualStrategyNumber);
        ScanKeyData sk;
        ScanKeyEntryInitialize(&sk,SK_SEARCHARRAY,1,BTEqualStrategyNumber,type,
                               idx->rd_indcollation[0],get_opcode(eq),PointerGetDatum(wanted));
        IndexScanDesc scan=index_beginscan(tab,idx,GetActiveSnapshot(),NULL,1,0);
        bool filter_registration=p->testimony_only && RelationGetIndexPredicate(idx)==NIL;
        bool count_from_index=p->by_witness && !filter_registration && index_can_return(idx,1);
        /* nbtree allocates its index tuple buffers on the first rescan. */
        scan->xs_want_itup=count_from_index;
        index_rescan(scan,&sk,1,NULL,0);
        if (p->index_only) {
            /* Index entries include dead versions. Count only for planning,
             * never as evidence. Do not touch heap pages for the estimate. */
            /* A leading-witness index can put thousands of claims on a
             * few adjacent heap pages. Charge every block transition,
             * including revisits, and restart the count for each table. */
            BlockNumber previous=InvalidBlockNumber;
            ItemPointer tid;
            while ((tid=index_getnext_tid(scan,ForwardScanDirection))!=NULL) {
                CHECK_FOR_INTERRUPTS();
                BlockNumber block=ItemPointerGetBlockNumber(tid);
                if (block!=previous) {
                    if (!p->pages) { p->abandon=true; break; }
                    p->pages--;
                    previous=block;
                }
                if (!p->remaining) { p->abandon=true; break; }
                p->remaining--;
            }
            index_endscan(scan);
            index_close(idx,NoLock);
            table_close(tab,NoLock);
            continue;
        }
        TupleTableSlot *slot=table_slot_create(tab,NULL);
        /* The registered set is already distinct. A single array scan per
         * partition measures every matching row, including separate lineages.
         * Use a visibility map hit only for a predicate known to imply games>0. */
        if (count_from_index) {
            Buffer vm=InvalidBuffer;
            ItemPointer tid;
            while ((tid=index_getnext_tid(scan,ForwardScanDirection))!=NULL) {
                CHECK_FOR_INTERRUPTS();
                if (!VM_ALL_VISIBLE(tab,ItemPointerGetBlockNumber(tid),&vm)) {
                    if (!index_fetch_heap(scan,slot)) continue;
                    ExecClearTuple(slot);
                }
                bool missing;
                if (!scan->xs_itup || !scan->xs_itupdesc || scan->xs_recheck)
                    elog(ERROR,"testimony scan requires exact witness index tuples");
                Datum value=index_getattr(scan->xs_itup,1,scan->xs_itupdesc,&missing);
                int64 *count=missing ? NULL : lp_idmap_lookup(p->by_witness,(const lp_id *)DatumGetPointer(value));
                if (!count) elog(ERROR,"invalid witness in testimony index");
                (*count)++;
            }
            if (BufferIsValid(vm)) ReleaseBuffer(vm);
            ExecDropSingleTupleTableSlot(slot);
            index_endscan(scan);
            index_close(idx,NoLock);
            table_close(tab,NoLock);
            continue;
        }
        lp_vec(ItemPointerData) tids={0};
        while (!p->abandon && index_getnext_slot(scan,ForwardScanDirection,slot)){
            CHECK_FOR_INTERRUPTS();
            bool missing;
            if (filter_registration) {
                Datum games=slot_getattr(slot,ag,&missing);
                if (missing) ereport(ERROR,(errmsg("null games in witness index")));
                if (!DatumGetInt64(games)) {
                    ExecClearTuple(slot);
                    continue;
                }
            }
            if (p->by_witness) {
                Datum value=slot_getattr(slot,aw,&missing);
                int64 *count=missing ? NULL : lp_idmap_lookup(p->by_witness,(const lp_id *)DatumGetPointer(value));
                if (!count) elog(ERROR,"invalid witness in testimony heap");
                (*count)++;
                ExecClearTuple(slot);
                continue;
            }
            Datum id=slot_getattr(slot,ac,&missing);
            if (missing) ereport(ERROR,(errmsg("null claim in witness index")));
            remember(p,p->claims,(const lp_id *)DatumGetPointer(id));
            if (p->visit) lp_push(&tids,slot->tts_tid);
            ExecClearTuple(slot);
        }
        ExecDropSingleTupleTableSlot(slot);
        index_endscan(scan);
        index_close(idx,NoLock);
        table_close(tab,NoLock);
        /* Finish the index scan before the caller mutates the partition.
         * Retain every lineage's row even when the claim set deduplicates. */
        if (p->visit && tids.n) p->visit(part,tids.v,tids.n);
        lp_vec_free(&tids);
    }
    pfree(wanted);
    table_close(parent,NoLock);
    return !p->abandon;
}

void lp_pg_count_testimony(lp_idmap *by_witness){
    size_t count=lp_idmap_count(by_witness);
    if (!count) return;
    ScopeProbe probe={.by_witness=by_witness,.testimony_only=true};
    if (count>(MaxAllocSize-ARR_OVERHEAD_NONULLS(1))/sizeof(lp_id) ||
        !direct_claims(&probe,lp_idmap_keys(by_witness),(int)count))
        ereport(ERROR,(errmsg("witness measurement requires a complete indexed testimony scan")));
}

/* SIZE_MAX asks the caller to keep its original join. The exact scan
 * uses the same witness keys and snapshot, including its MVCC recheck. */
size_t lp_pg_testimony_bound(const lp_id *scope,size_t count,size_t budget,size_t pages){
    ScopeProbe p={.remaining=budget,.pages=pages,.index_only=true};
    if (!count || count>(MaxAllocSize-ARR_OVERHEAD_NONULLS(1))/sizeof(lp_id) ||
        !direct_claims(&p,scope,(int)count)) return SIZE_MAX;
    return budget-p.remaining;
}

/* Registration is deleted separately by the (claim,witness) primary key.
 * Unlike nomination, retirement requires every testimony row, including
 * claims whose content is shared with the surviving source. */
void lp_pg_testimony_claims(const lp_id *witnesses,size_t count,lp_idmap *claims,
                            lp_pg_testimony_batch visit){
    ScopeProbe p={.claims=claims,.remaining=SIZE_MAX,.testimony_only=true,.visit=visit};
    if (!count) return;
    if (count>(MaxAllocSize-ARR_OVERHEAD_NONULLS(1))/sizeof(lp_id) ||
        !direct_claims(&p,witnesses,(int)count))
        ereport(ERROR,(errmsg("witness lookup requires a complete indexed testimony scan")));
}

static void scope_path(const lp_id *parent,Datum path,Datum mask,void *context){
    ScopeProbe *p=context;
    (void)parent; (void)mask;
    if (p->abandon || !path) return;
    ScopedGeo g=geo_of(path);
    for (size_t i=0;i<g.p.n && !p->abandon;i++){
        int role=lp_path_said(g.p,i);
        if (role==LP_SAID_METADATA || role==LP_SAID_DEPENDENCE) continue;
        lp_id id=lp_path_id(g.p,i);
        if (role==LP_SAID_CLAIM || role==LP_SAID_RECORD) remember(p,p->claims,&id);
        if (!lp_tier0_contains(p->atoms,&id)) remember(p,p->nodes,&id);
    }
    geo_free(&g);
}

/* The posting estimate is an access-path comparison, never a result
 * limit. If either the IDs or their sorted lookup workspace outgrow the
 * cheaper plan, discard ALL tentative keys and execute the original GIN
 * scan. No candidate reaches the caller before this decision. */
bool lp_pg_scope_candidates(Relation paths,const lp_id *operands,int count,
                            const lp_id *scope,int nscope,PresenceKey **result,size_t *size){
    size_t capacity=Min((size_t)work_mem*1024/(sizeof(PresenceKey)+sizeof(lp_id)),
                        MaxAllocSize/sizeof(PresenceKey));
    if (!count || !nscope || (size_t)count>MaxAllocSize/sizeof(int64)) return false;
    int64 *df=palloc0(sizeof(int64)*(size_t)count);
    lp_pg_member_counts(RelationGetRelid(paths),operands,count,df,NULL,0,NULL,NULL,0);
    size_t postings=0;
    for (int i=0;i<count && postings<capacity;i++)
        if (df[i]>0) postings+=Min(capacity-postings,(size_t)df[i]);
    pfree(df);
    if (postings<=(size_t)nscope) return false;
    ScopeProbe p={.remaining=postings,.atoms=lp_pg_tier0(),
                  .nodes=lp_idmap_new(),.claims=lp_idmap_new()};
    bool ready=false;
    PG_TRY(); {
        for (int i=0;i<nscope;i++) remember(&p,p.nodes,scope+i);
        if (direct_claims(&p,scope,nscope)){
            /* Copy the current level because discovering a child can
             * relocate the node map. Each identity is inspected once. */
            for (size_t first=0;!p.abandon && first<lp_idmap_count(p.nodes);){
                size_t end=lp_idmap_count(p.nodes);
                lp_id *ids=palloc((end-first)*sizeof(lp_id));
                memcpy(ids,lp_idmap_keys(p.nodes)+first,(end-first)*sizeof(lp_id));
                lp_pg_lookup_paths(ids,end-first,false,scope_path,&p);
                pfree(ids);
                first=end;
            }
            if (!p.abandon){
                *size=lp_idmap_count(p.claims);
                *result=palloc(Max(*size,(size_t)1)*sizeof(PresenceKey));
                for (size_t i=0;i<*size;i++)
                    (*result)[i]=(PresenceKey){.id=*lp_idmap_key(p.claims,i),.ordinal=(int64)i+1};
                ready=true;
            }
        }
        elog(DEBUG1,"Scoped nomination: plan %s, posting estimate %zu, nodes %zu, claims %zu",
             ready?"witness":"GIN",postings,lp_idmap_count(p.nodes),lp_idmap_count(p.claims));
    } PG_FINALLY(); {
        lp_idmap_free(p.nodes);lp_idmap_free(p.claims);
    } PG_END_TRY();
    return ready;
}

static void scope_filter_path(const lp_id *parent,Datum path,Datum mask,void *context){
    ScopeProbe *p=context;
    (void)parent; (void)mask;
    if (p->abandon || !path) return;
    ScopedGeo g=geo_of(path);
    for (size_t i=0;i<g.p.n && !p->abandon;i++){
        int role=lp_path_said(g.p,i);
        if (role==LP_SAID_METADATA || role==LP_SAID_DEPENDENCE) continue;
        lp_id id=lp_path_id(g.p,i);
        remember(p,p->claims,&id);
        if (!lp_tier0_contains(p->atoms,&id)) remember(p,p->nodes,&id);
    }
    geo_free(&g);
}

/* Collect the exact downward witness subgraph (witnesses UNION direct_claims
 * UNION non-METADATA/non-DEPENDENCE descendants) as PresenceKeys when the
 * closure fits within budget. Returns false cleanly without partial results
 * if the subgraph exceeds budget so the caller falls back to GIN. */
bool lp_pg_scope_subgraph(const lp_id *scope,int nscope,size_t budget,
                          PresenceKey **result,size_t *size){
    if (!scope || nscope<=0 || !result || !size || !budget) return false;
    size_t cap=Min((size_t)work_mem*1024/(sizeof(PresenceKey)+sizeof(lp_id)),
                   MaxAllocSize/sizeof(PresenceKey));
    if (budget>cap) budget=cap;
    ScopeProbe p={.remaining=budget,.atoms=lp_pg_tier0(),
                  .nodes=lp_idmap_new(),.claims=lp_idmap_new(),.testimony_only=true};
    bool ready=false;
    PG_TRY(); {
        for (int i=0;i<nscope && !p.abandon;i++){
            remember(&p,p.claims,scope+i);
            remember(&p,p.nodes,scope+i);
        }
        if (!p.abandon && direct_claims(&p,scope,nscope)){
            for (size_t i=0;i<lp_idmap_count(p.claims) && !p.abandon;i++){
                const lp_id *cid=lp_idmap_key(p.claims,i);
                if (!lp_tier0_contains(p.atoms,cid)) remember(&p,p.nodes,cid);
            }
            for (size_t first=0;!p.abandon && first<lp_idmap_count(p.nodes);){
                size_t end=lp_idmap_count(p.nodes);
                lp_id *ids=palloc((end-first)*sizeof(lp_id));
                memcpy(ids,lp_idmap_keys(p.nodes)+first,(end-first)*sizeof(lp_id));
                lp_pg_lookup_paths(ids,end-first,false,scope_filter_path,&p);
                pfree(ids);
                first=end;
            }
            if (!p.abandon){
                *size=lp_idmap_count(p.claims);
                *result=palloc(Max(*size,(size_t)1)*sizeof(PresenceKey));
                for (size_t i=0;i<*size;i++)
                    (*result)[i]=(PresenceKey){.id=*lp_idmap_key(p.claims,i),.ordinal=(int64)i+1};
                ready=true;
            }
        }
    } PG_FINALLY(); {
        lp_idmap_free(p.nodes);lp_idmap_free(p.claims);
    } PG_END_TRY();
    return ready;
}

/* Exact dual of upward witness reachability: start from witnesses UNION
 * direct_claims(witnesses) and expand downward over non-METADATA/non-DEPENDENCE
 * child edges while the closure stays within count. If the witness subgraph
 * exceeds count, abandon cleanly and let the caller run the upward walk. */
bool lp_pg_scope_filter_downward(const lp_id *entities,size_t count,
                                 const lp_id *scope,int nscope,bool *allowed){
    if (!entities || !allowed || !count || !scope || nscope<=0) return false;
    size_t budget=Max(count,(size_t)64);
    size_t cap=Min((size_t)work_mem*1024/(2*sizeof(lp_id)),MaxAllocSize/sizeof(lp_id));
    if (budget>cap) budget=cap;
    ScopeProbe p={.remaining=budget,.atoms=lp_pg_tier0(),
                  .nodes=lp_idmap_new(),.claims=lp_idmap_new(),.testimony_only=true};
    bool ready=false;
    PG_TRY(); {
        for (int i=0;i<nscope && !p.abandon;i++){
            remember(&p,p.claims,scope+i);
            remember(&p,p.nodes,scope+i);
        }
        if (!p.abandon && direct_claims(&p,scope,nscope)){
            for (size_t i=0;i<lp_idmap_count(p.claims) && !p.abandon;i++){
                const lp_id *cid=lp_idmap_key(p.claims,i);
                if (!lp_tier0_contains(p.atoms,cid)) remember(&p,p.nodes,cid);
            }
            for (size_t first=0;!p.abandon && first<lp_idmap_count(p.nodes);){
                size_t end=lp_idmap_count(p.nodes);
                lp_id *ids=palloc((end-first)*sizeof(lp_id));
                memcpy(ids,lp_idmap_keys(p.nodes)+first,(end-first)*sizeof(lp_id));
                lp_pg_lookup_paths(ids,end-first,false,scope_filter_path,&p);
                pfree(ids);
                first=end;
            }
            if (!p.abandon){
                for (size_t i=0;i<count;i++)
                    allowed[i]=lp_idmap_find(p.claims,entities+i)>=0;
                ready=true;
            }
        }
    } PG_FINALLY(); {
        lp_idmap_free(p.nodes);lp_idmap_free(p.claims);
    } PG_END_TRY();
    return ready;
}
