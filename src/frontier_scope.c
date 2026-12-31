/* Two equivalent access paths for scoped claims. For a common endpoint
 * it can be cheaper to start at the authorized witnesses. The candidate
 * superset must cover both sources used by lp_pg_read_claim_evidence:
 * published testimony (even outside the witness graph), plus the asserted
 * descendants of a registered witness. Only the normal claim reader can
 * qualify an endpoint or solve its standing. */
#include "frontier_gin_internal.h"
#include "frontier_index_internal.h"
#include "utils/fmgroids.h"
#include "frontier_visibility.h"
#include "access/xact.h"
#include "storage/predicate.h"

typedef struct {
    lp_idmap *nodes, *claims, *by_witness;
    const lp_tier0_record *atoms;
    size_t remaining, pages;
    bool abandon;
    bool index_only;
    int64 *total;
    lp_pg_testimony_batch visit;
} ScopeProbe;

/* Every visible entry is testimony, including separate lineage rows. */
static bool covers_testimony(Relation idx,AttrNumber games){
    List *pred=RelationGetIndexPredicate(idx);
    if (!pred) return false;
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
    AttrNumber claim=get_attnum(RelationGetRelid(tab),"claim");
    List *list=RelationGetIndexList(tab);
    ListCell *cell;
    Relation found=NULL;
    foreach(cell,list){
        Relation idx=index_open(lfirst_oid(cell),AccessShareLock);
        Form_pg_index i=idx->rd_index;
        if (idx->rd_rel->relam==BTREE_AM_OID && i->indisvalid && i->indisready &&
            i->indislive && i->indnkeyatts==2 && i->indkey.values[0]==witness &&
            i->indkey.values[1]==claim && !idx->rd_indoption[1] &&
            index_can_return(idx,1) && index_can_return(idx,2) &&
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
    if (!nparts || n<0 || (!n && !p->total) || (size_t)n>MaxAllocSize/sizeof(Datum)) return false;
    Oid target=lp_pg_relation("attestation");
    const char *cols[]={"claim","witness","games"},*key;
    Relation parent=lp_pg_read_parent(target,&key,cols,lengthof(cols));
    Oid type=get_atttype(target,get_attnum(target,"witness"));
    ArrayType *wanted=NULL;
    if (n) {
        Datum *values=palloc_array(Datum,n);
        for (int i=0;i<n;i++) values[i]=PointerGetDatum(scope+i);
        wanted=construct_array(values,n,type,sizeof(lp_id),false,TYPALIGN_CHAR);
        pfree(values);
    }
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
        ScanKeyData sk;
        if (wanted) {
            for (size_t base = 0; base < (size_t)n; base += lp_pg_fi_array_ids())
                lp_pg_fi_read_ahead(idx, NULL, scope + base, Min(lp_pg_fi_array_ids(), (size_t)n - base));
            Oid eq=get_opfamily_member(idx->rd_opfamily[0],type,type,BTEqualStrategyNumber);
            ScanKeyEntryInitialize(&sk,SK_SEARCHARRAY,1,BTEqualStrategyNumber,type,
                                   idx->rd_indcollation[0],get_opcode(eq),PointerGetDatum(wanted));
        }
        IndexScanDesc scan=index_beginscan(tab,idx,GetActiveSnapshot(),NULL,wanted ? 1 : 0,0);
        /* A mutating visitor requires the visible HOT tuple's actual TID.
         * Unfiltered testimony counts only need visibility, not index tuple payloads. */
        bool count_all = p->total && !n;
        scan->xs_want_itup=!p->index_only && !p->visit && !count_all;
        index_rescan(scan,wanted ? &sk : NULL,wanted ? 1 : 0,NULL,0);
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
        lp_vec(ItemPointerData) tids={0};
        if (!p->visit) {
            PgVisibilityPins vm=lp_pg_vm_pins(tab,true);
            bool serializable=IsolationIsSerializable();
            ItemPointer tid;
            lp_id previous={0};
            bool have_previous=false;
            while (!p->abandon && (tid=index_getnext_tid(scan,ForwardScanDirection))!=NULL) {
                CHECK_FOR_INTERRUPTS();
                BlockNumber block=ItemPointerGetBlockNumber(tid);
                if (!lp_pg_vm_visible(tab,block,&vm)) {
                    if (!index_fetch_heap(scan,slot)) continue;
                    ExecClearTuple(slot);
                } else if (serializable) {
                    PredicateLockPage(tab,block,scan->xs_snapshot);
                }
                if (scan->xs_recheck)
                    elog(ERROR,"testimony scan requires exact index tuples");
                if (count_all) {
                    (*p->total)++;
                    continue;
                }
                if (!scan->xs_itup || !scan->xs_itupdesc)
                    elog(ERROR,"testimony scan requires exact index tuples");
                bool missing;
                Datum value=index_getattr(scan->xs_itup,p->by_witness ? 1 : 2,scan->xs_itupdesc,&missing);
                if (missing) elog(ERROR,"null key in testimony index");
                const lp_id *id=(const lp_id *)DatumGetPointer(value);
                if (p->by_witness) {
                    int64 *count=lp_idmap_lookup(p->by_witness,id);
                    if (!count) elog(ERROR,"invalid witness in testimony index");
                    (*count)++;
                } else if (p->total) {
                    /* One witness, sorted by claim. Equal claims cannot
                     * straddle range partitions. Count lineages only once. */
                    if (!have_previous || !lp_id_eq(id,&previous)) (*p->total)++;
                    previous=*id;
                    have_previous=true;
                } else remember(p,p->claims,id);
            }
            lp_pg_vm_end(&vm);
        } else while (!p->abandon && index_getnext_slot(scan,ForwardScanDirection,slot)) {
            CHECK_FOR_INTERRUPTS();
            bool missing;
            Datum id=slot_getattr(slot,ac,&missing);
            if (missing) ereport(ERROR,(errmsg("null claim in witness index")));
            remember(p,p->claims,(const lp_id *)DatumGetPointer(id));
            lp_push(&tids,slot->tts_tid);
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
    if (wanted) pfree(wanted);
    table_close(parent,NoLock);
    return !p->abandon;
}

int64 lp_pg_testimony_total(const lp_id *witness){
    int64 count=0;
    ScopeProbe p={.total=&count};
    if (!direct_claims(&p,witness,witness ? 1 : 0))
        ereport(ERROR,(errmsg("testimony count requires the (witness, claim) index on every partition")));
    return count;
}

void lp_pg_count_testimony(lp_idmap *by_witness){
    size_t count=lp_idmap_count(by_witness);
    if (!count) return;
    ScopeProbe probe={.by_witness=by_witness};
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
    ScopeProbe p={.claims=claims,.remaining=SIZE_MAX,.visit=visit};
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
    if (postings<=(size_t)nscope ||
        lp_pg_testimony_bound(scope,(size_t)nscope,postings,postings)==SIZE_MAX) return false;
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
    }
    geo_free(&g);
}

/* Both downward consumers require the same exact set: the requested
 * witnesses, their visible direct testimony and all descendants other
 * than metadata and dependence links. Keep one map in discovery order.
 * A key that appears in both lists counts once, even across path levels.
 * An index-only overestimate may choose an upward proof. It can never
 * authorize or reject a holder, even when dead index entries remain. */
static bool scope_closure(const lp_id *scope,int nscope,size_t budget,lp_idmap *members){
    if (lp_pg_testimony_bound(scope,(size_t)nscope,budget,budget)==SIZE_MAX) return false;
    ScopeProbe p={.remaining=budget,.atoms=lp_pg_tier0(),.claims=members};
    for (int i=0;i<nscope && !p.abandon;i++) remember(&p,members,scope+i);
    size_t roots=lp_idmap_count(members);
    if (p.abandon || !direct_claims(&p,scope,nscope)) return false;
    for (size_t first=0;!p.abandon && first<lp_idmap_count(members);){
        size_t end=lp_idmap_count(members),n=0;
        lp_id *ids=palloc_array(lp_id,end-first);
        for (size_t i=first;i<end;i++){
            CHECK_FOR_INTERRUPTS();
            const lp_id *id=lp_idmap_key(members,i);
            if (i<roots || !lp_tier0_contains(p.atoms,id)) ids[n++]=*id;
        }
        lp_pg_lookup_paths_until(ids,n,false,scope_filter_path,&p,&p.abandon,NULL);
        pfree(ids);
        first=end;
    }
    return !p.abandon;
}

bool lp_pg_scope_subgraph(const lp_id *scope,int nscope,size_t budget,
                          PresenceKey **result,size_t *size){
    if (!scope || nscope<=0 || !result || !size || !budget) return false;
    size_t cap=Min((size_t)work_mem*1024/(sizeof(PresenceKey)+sizeof(lp_id)),
                   MaxAllocSize/sizeof(PresenceKey));
    lp_idmap *members=lp_idmap_new();
    bool ready=false;
    PG_TRY(); {
        if (scope_closure(scope,nscope,Min(cap,budget),members)){
            *size=lp_idmap_count(members);
            *result=palloc_array(PresenceKey,Max(*size,(size_t)1));
            for (size_t i=0;i<*size;i++)
                (*result)[i]=(PresenceKey){.id=*lp_idmap_key(members,i),.ordinal=(int64)i+1};
            ready=true;
        }
    } PG_FINALLY(); {
        lp_idmap_free(members);
    } PG_END_TRY();
    return ready;
}

bool lp_pg_scope_downward_set(const lp_id *scope,int nscope,size_t count,lp_idmap *members){
    size_t budget=Max(count,(size_t)64);
    size_t cap=Min((size_t)work_mem*1024/(2*sizeof(lp_id)),MaxAllocSize/sizeof(lp_id));
    return scope_closure(scope,nscope,Min(cap,budget),members);
}
