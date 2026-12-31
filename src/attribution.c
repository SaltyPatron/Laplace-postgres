/* Fisher-information basis-point royalty attribution, scoped standings, and
 * shared relation writer / stage validation primitives (laplace_attribution,
 * laplace_source_attribution, laplace_source_standings). */
#include "attribution_internal.h"
#include "utils/datum.h"

typedef struct {lp_id claim;lp_standing standing;} PgSolvedStanding;
typedef lp_vec(PgSolvedStanding) PgSolvedStandings;

static void compute_attribution_rows(const lp_id *claims,int n,Oid idarr,const lp_idmap *scope,PgAttrRows *out,PgSolvedStandings *solved);

PG_FUNCTION_INFO_V1(laplace_attribution);
Datum laplace_attribution(PG_FUNCTION_ARGS)
{
    TupleDesc td; Tuplestorestate *ts = set_begin(fcinfo, "laplace_attribution", &td);
    int n; lp_id *claims = ids_of(PG_GETARG_ARRAYTYPE_P(0), &n);
    if (!n) PG_RETURN_NULL();
    Oid idarr = get_fn_expr_argtype(fcinfo->flinfo, 0);
    PgAttrRows rows = {0};
    compute_attribution_rows(claims,n,idarr,NULL,&rows,NULL);
    for (size_t i = 0; i < rows.n; i++) {
        const PgAttrRow *r = &rows.v[i];
        Datum v[7] = {
            id_datum(&r->claim), id_datum(&r->trunk),
            Float8GetDatum(r->games), Float8GetDatum(r->tokens), Float8GetDatum(r->score),
            Float8GetDatum(r->trust), Int32GetDatum(r->share_bp)
        };
        bool nl[7] = {0};
        set_put(fcinfo, ts, td, v, nl);
    }
    lp_vec_free(&rows);
    PG_RETURN_NULL();
}

/* A formed batch owns one Native evidence context. SQL supplies indexed sets;
 * it does not recursively resolve witness ancestry or rebuild four arrays for
 * every claim. The same context also serves stage-resident changed claim sets. */
void lp_pg_attr_series_batch_free(void *arg)
{
    PgSeriesBatch *batch = arg;
    lp_idmap_free(batch->claims); lp_idmap_free(batch->witnesses);
    lp_idmap_free(batch->queried);lp_vec_free(&batch->frontier);
    lp_strmap_free(batch->pending); lp_strmap_free(batch->pairs); lp_strmap_free(batch->trusts);
    lp_vec_free(&batch->observations); lp_vec_free(&batch->entries);
    lp_vec_free(&batch->ancestry); lp_vec_free(&batch->historical);
}

Oid lp_pg_attr_series_stage(Oid id, const char *column, Oid native_id, bool local_selection)
{
    Relation stage = table_open(id, AccessShareLock);
    bool stage_input = RelationGetNamespace(stage) == get_namespace_oid("stage", false)
        && stage->rd_rel->relpersistence == RELPERSISTENCE_UNLOGGED;
    bool local_input = local_selection && isTempNamespace(RelationGetNamespace(stage))
        && stage->rd_rel->relpersistence == RELPERSISTENCE_TEMP;
    AttrNumber att = get_attnum(id, column);
    if ((!stage_input && !local_input)
        || stage->rd_rel->relkind != RELKIND_RELATION
        || att == InvalidAttrNumber
        || get_atttype(id, att) != native_id)
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
            errmsg("laplace_series_snapshot requires an UNLOGGED stage table with Native %s IDs", column)));
    List *inputs = find_all_inheritors(id, ShareLock, NULL);
    list_free(inputs);
    table_close(stage, NoLock);
    return id;
}

void lp_pg_attr_require_stage_kind_lock(Oid id, bool allow_temp, bool allow_partitioned, LOCKMODE lockmode, const char *err_msg)
{
    Oid stage_ns = get_namespace_oid("stage", true);
    if (lockmode >= ShareUpdateExclusiveLock) {
        /* Reject non-stage/non-temp targets before taking an exclusive lock. */
        Oid pre_ns = get_rel_namespace(id);
        char pre_kind = get_rel_relkind(id);
        char pre_pers = get_rel_persistence(id);
        bool pre_ok = (pre_kind == RELKIND_RELATION && pre_ns == stage_ns && pre_pers == RELPERSISTENCE_UNLOGGED) ||
                      (allow_temp && pre_kind == RELKIND_RELATION && isTempNamespace(pre_ns) && pre_pers == RELPERSISTENCE_TEMP) ||
                      (allow_partitioned && pre_kind == RELKIND_PARTITIONED_TABLE && pre_ns == stage_ns);
        if (!pre_ok)
            ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE), errmsg("%s", err_msg)));
    }
    Relation rel = table_open(id, lockmode);
    Oid ns = RelationGetNamespace(rel);
    bool rel_stage_ok = (rel->rd_rel->relkind == RELKIND_RELATION && ns == stage_ns &&
                         rel->rd_rel->relpersistence == RELPERSISTENCE_UNLOGGED);
    bool rel_temp_ok = (allow_temp && rel->rd_rel->relkind == RELKIND_RELATION && isTempNamespace(ns) &&
                        rel->rd_rel->relpersistence == RELPERSISTENCE_TEMP);
    bool part_stage_ok = (allow_partitioned && rel->rd_rel->relkind == RELKIND_PARTITIONED_TABLE && ns == stage_ns);
    bool ok = rel_stage_ok || rel_temp_ok || part_stage_ok;
    if (ok && lockmode == AccessExclusiveLock && OidIsValid(rel->rd_rel->reltoastrelid))
        LockRelationOid(rel->rd_rel->reltoastrelid, AccessExclusiveLock);
    table_close(rel, NoLock);
    if (!ok)
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE), errmsg("%s", err_msg)));
}

void lp_pg_attr_require_stage_kind_ex(Oid id, bool allow_temp, bool allow_partitioned, const char *err_msg)
{
    lp_pg_attr_require_stage_kind_lock(id, allow_temp, allow_partitioned, AccessShareLock, err_msg);
}

void lp_pg_attr_require_stage_kind(Oid id, bool allow_temp, const char *err_msg)
{
    lp_pg_attr_require_stage_kind_ex(id, allow_temp, false, err_msg);
}

void lp_pg_attr_require_rel_priv(Oid relid, AclMode mode)
{
    if (pg_class_aclcheck(relid, GetUserId(), mode) != ACLCHECK_OK)
        aclcheck_error(ACLCHECK_NO_PRIV, get_relkind_objtype(get_rel_relkind(relid)), get_rel_name(relid));
}

void lp_pg_attr_series_invalid(void)
{
    ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
        errmsg("laplace_series_snapshot: invalid cumulative series, witness metadata or claim path")));
}

lp_id lp_pg_attr_series_root(PgSeriesBatch *batch, lp_id root)
{
    batch->ancestry.n = 0;
    for (;;) {
        int64_t at = lp_idmap_find(batch->witnesses, &root);
        if (at < 0) break;
        PgSeriesWitness *witness = lp_idmap_at(batch->witnesses, (size_t)at);
        if (witness->state == 2) { root = witness->root; break; }
        if (witness->state == 1)
            ereport(ERROR, (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED), errmsg("laplace_series: cyclic witness lineage")));
        witness->state = 1; lp_push(&batch->ancestry, (size_t)at);
        if (!witness->has_lineage || lp_id_eq(&root, &witness->lineage)) break;
        root = witness->lineage;
        CHECK_FOR_INTERRUPTS();
    }
    for (size_t i = 0; i < batch->ancestry.n; i++) {
        PgSeriesWitness *witness = lp_idmap_at(batch->witnesses, batch->ancestry.v[i]);
        witness->root = root; witness->state = 2;
    }
    return root;
}

/* Allocate only after the selected claim/source set has been reduced, delegating
 * exact 10000bp conservation and deterministic ID tie-breaking to Laplace-Native. */
static void pg_attribution_shares(PgAttrRow *rows,size_t n)
{
    if(!n)return;
    double *weights=palloc(n*sizeof *weights);
    lp_id *ids=palloc(n*sizeof *ids);
    int32_t *bp=palloc(n*sizeof *bp);
    for(size_t i=0;i<n;i++){weights[i]=rows[i].fisher;ids[i]=rows[i].trunk;}
    if(!lp_fisher_shares_bp(weights,ids,n,bp)){
        pfree(bp);pfree(ids);pfree(weights);
        lp_pg_attr_series_invalid();
    }
    for(size_t i=0;i<n;i++)rows[i].share_bp=bp[i];
    pfree(bp);pfree(ids);pfree(weights);
}

/* Hydrate only the selected witnesses' missing ancestors. Symbolic roots need
 * no registry row; a visited set also makes missing parents one indexed probe. */
void lp_pg_attr_ancestors(PgSeriesBatch *batch)
{
    batch->queried=lp_idmap_new();size_t scanned=0;bool first=true;
    for(;;){
        batch->frontier.n=0;size_t count=lp_idmap_count(batch->witnesses);
        if(first){
            for(size_t i=0;i<batch->historical.n;i++){
                const PgAttrRow *r=batch->historical.v+i;bool fresh;
                if(r->has_dependence&&lp_idmap_find(batch->witnesses,&r->dependence)<0){
                    lp_idmap_put(batch->queried,&r->dependence,&fresh);if(fresh)lp_push(&batch->frontier,r->dependence);
                }
            }
            first=false;
        }
        for(;scanned<count;scanned++){
            const PgSeriesWitness *w=lp_idmap_at(batch->witnesses,scanned);
            bool fresh;
            if(w->has_lineage&&lp_idmap_find(batch->witnesses,&w->lineage)<0){
                lp_idmap_put(batch->queried,&w->lineage,&fresh);if(fresh)lp_push(&batch->frontier,w->lineage);
            }
        }
        if(!batch->frontier.n)break;
        lp_pg_lookup_witnesses(batch->frontier.v,batch->frontier.n,true,lp_pg_witness_metadata,batch->witnesses);
        CHECK_FOR_INTERRUPTS();
    }
}

static int pg_information_order(const void *a,const void *b)
{
    return lp_id_cmp(a,&((const lp_series_information *)b)->dependence_root);
}

static int pg_attr_row_by_claim(const void *a, const void *b)
{
    return memcmp(((const PgAttrRow *)a)->claim.b, ((const PgAttrRow *)b)->claim.b, sizeof(lp_id));
}

static void compute_attribution_rows(const lp_id *claims,int n,Oid idarr,const lp_idmap *scope,PgAttrRows *out,PgSolvedStandings *solved)
{
    if (n <= 0 || !claims) return;
    MemoryContext caller=CurrentMemoryContext;
    MemoryContext context=AllocSetContextCreate(caller,"Native source attribution",ALLOCSET_DEFAULT_SIZES);
    MemoryContextSwitchTo(context);
    PgSeriesBatch *batch=palloc0(sizeof *batch);MemoryContextCallback *cleanup=palloc(sizeof *cleanup);
    *cleanup=(MemoryContextCallback){.func=lp_pg_attr_series_batch_free,.arg=batch};
    MemoryContextRegisterResetCallback(context,cleanup);
    batch->witnesses=lp_idmap_sized(sizeof(PgSeriesWitness));

    lp_idmap *req_map = lp_idmap_new();
    lp_idmap *eval_claims = lp_idmap_new();
    for (int i = 0; i < n; i++) {
        lp_idmap_put(req_map, &claims[i], NULL);
        lp_idmap_put(eval_claims, &claims[i], NULL);
    }
    lp_idmap *claim_slots = lp_idmap_sized(sizeof(PgClaimSlotInfo));
    lp_pg_attr_prepare_rivalry_slots(eval_claims, NULL, false, PG_RIVALRY_EXPAND, claim_slots);

    lp_pg_read_claim_evidence(lp_idmap_keys(eval_claims), (int)lp_idmap_count(eval_claims),
                              idarr, 0, scope, &batch->historical, batch->witnesses);
    PgAttrRows *rows=&batch->historical;size_t kept=0;
    for(size_t i=0;i<rows->n;i++)if(rows->v[i].witness&&(!scope||lp_idmap_find(scope,&rows->v[i].trunk)>=0))
        rows->v[kept++]=rows->v[i];
    rows->n=kept;
    if (rows->n > 1)
        lp_sort(rows->v, rows->n, sizeof(PgAttrRow), pg_attr_row_by_claim);
    lp_pg_attr_ancestors(batch);

    size_t neval = lp_idmap_count(eval_claims);
    lp_id *ordered = palloc_extended(neval * sizeof(lp_id), MCXT_ALLOC_HUGE);
    memcpy(ordered, lp_idmap_keys(eval_claims), neval * sizeof(lp_id));
    lp_sort(ordered, neval, sizeof(lp_id), lp_id_cmp);

    size_t *entry_offs = palloc_extended((neval + 1) * sizeof(size_t), MCXT_ALLOC_HUGE);
    size_t *row_begin = palloc_extended(neval * sizeof(size_t), MCXT_ALLOC_HUGE);
    size_t *row_end = palloc_extended(neval * sizeof(size_t), MCXT_ALLOC_HUGE);
    batch->entries.n = 0;
    size_t at = 0;
    for (size_t ci = 0; ci < neval; ci++) {
        CHECK_FOR_INTERRUPTS();
        entry_offs[ci] = batch->entries.n;
        while (at < rows->n && memcmp(rows->v[at].claim.b, ordered[ci].b, 16) < 0) at++;
        row_begin[ci] = at;
        while (at < rows->n && lp_id_eq(&rows->v[at].claim, &ordered[ci])) {
            const PgAttrRow *r = rows->v + at++;
            const PgSeriesWitness *w = lp_idmap_lookup(batch->witnesses, &r->trunk);
            double trust = r->has_dependence ? r->trust : w->trust;
            lp_id root = lp_pg_attr_series_root(batch, r->has_dependence ? r->dependence : w->has_lineage ? w->lineage : r->trunk);
            lp_series_entry entry;
            if (!lp_series_attested(root, r->games, r->score, trust, &entry)) lp_pg_attr_series_invalid();
            lp_push(&batch->entries, entry);
        }
        row_end[ci] = at;
    }
    entry_offs[neval] = batch->entries.n;

    lp_standing *standings = palloc_extended(neval * sizeof(lp_standing), MCXT_ALLOC_HUGE | MCXT_ALLOC_ZERO);
    bool *present = palloc_extended(neval * sizeof(bool), MCXT_ALLOC_HUGE | MCXT_ALLOC_ZERO);
    lp_series_information *all_info = NULL;
    size_t *info_offs = NULL;
    lp_pg_attr_solve_rivalry_groups(ordered, neval, entry_offs, batch->entries.v, batch->entries.n,
                                    claim_slots, standings, present,
                                    solved ? NULL : &all_info, solved ? NULL : &info_offs, context);

    if (solved) {
        for (size_t ci = 0; ci < neval; ci++) {
            if (!present[ci] || lp_idmap_find(req_map, &ordered[ci]) < 0) continue;
            lp_push(solved, ((PgSolvedStanding){ ordered[ci], standings[ci] }));
        }
        lp_idmap_free(claim_slots);
        lp_idmap_free(eval_claims);
        lp_idmap_free(req_map);
        MemoryContextSwitchTo(caller);
        MemoryContextDelete(context);
        return;
    }

    size_t out_kept = 0;
    for (size_t ci = 0; ci < neval; ci++) {
        if (!present[ci] || lp_idmap_find(req_map, &ordered[ci]) < 0) continue;
        size_t ifirst = info_offs[ci], ilen = info_offs[ci + 1] - ifirst;
        size_t efirst = entry_offs[ci];
        for (size_t k = row_begin[ci]; k < row_end[ci]; k++) {
            const lp_series_entry *entry = batch->entries.v + efirst + (k - row_begin[ci]);
            const lp_series_information *root = ilen > 0
                ? bsearch(&entry->dependence_root, all_info + ifirst, ilen, sizeof *all_info, pg_information_order)
                : NULL;
            PgAttrRow r = rows->v[k];
            r.fisher = (root && root->games > 0)
                ? root->information * ((double)entry->games / (double)root->games) : 0.0;
            rows->v[out_kept++] = r;
        }
    }
    rows->n = out_kept;

    lp_idmap_free(claim_slots);
    lp_idmap_free(eval_claims);
    lp_idmap_free(req_map);

    lp_pg_rollup_sources(rows);
    for(size_t i=0;i<rows->n;){
        size_t j=i+1;while(j<rows->n&&lp_id_eq(&rows->v[i].claim,&rows->v[j].claim))j++;
        pg_attribution_shares(rows->v+i,j-i);i=j;
    }
    *out=*rows;memset(rows,0,sizeof *rows);
    MemoryContextSwitchTo(caller);MemoryContextDelete(context);
}

typedef struct { PgAttrRows rows;PgSolvedStandings solved;lp_idmap *scope,*sources;lp_vec(uint64_t) touched,games; } PgSourceAttribution;
static void pg_source_attribution_free(void *arg)
{
    PgSourceAttribution *batch=arg;lp_vec_free(&batch->rows);lp_idmap_free(batch->scope);
    lp_idmap_free(batch->sources);lp_vec_free(&batch->touched);lp_vec_free(&batch->games);
    lp_vec_free(&batch->solved);
}
PG_FUNCTION_INFO_V1(laplace_source_attribution);
Datum laplace_source_attribution(PG_FUNCTION_ARGS)
{
    TupleDesc td;Tuplestorestate *result=set_begin(fcinfo,"laplace_source_attribution",&td);
    MemoryContext caller=CurrentMemoryContext;
    MemoryContext context=AllocSetContextCreate(caller,"Native attribution output",ALLOCSET_DEFAULT_SIZES);
    MemoryContextSwitchTo(context);PgSourceAttribution *batch=palloc0(sizeof *batch);
    MemoryContextCallback *cleanup=palloc(sizeof *cleanup);
    *cleanup=(MemoryContextCallback){.func=pg_source_attribution_free,.arg=batch};MemoryContextRegisterResetCallback(context,cleanup);
    int n;lp_id *claims=ids_of(PG_GETARG_ARRAYTYPE_P(0),&n);
    int ns;lp_id *selected=ids_of(PG_GETARG_ARRAYTYPE_P(1),&ns);
    if(ns){batch->scope=lp_idmap_new();for(int i=0;i<ns;i++)lp_idmap_put(batch->scope,selected+i,NULL);}
    PgAttrRows *rows=&batch->rows;
    compute_attribution_rows(claims,n,get_fn_expr_argtype(fcinfo->flinfo,0),batch->scope,rows,NULL);
    batch->sources=lp_idmap_sized(sizeof(PgAttrRow));
    for(size_t i=0;i<rows->n;i++){
        const PgAttrRow *r=rows->v+i;bool fresh;size_t at=lp_idmap_put(batch->sources,&r->trunk,&fresh);
        if(!isfinite(r->games)||r->games>9007199254740992.0||floor(r->games)!=r->games)lp_pg_attr_series_invalid();
        PgAttrRow *sum=lp_idmap_at(batch->sources,at);
        if(fresh){*sum=(PgAttrRow){.trunk=r->trunk};lp_push(&batch->touched,UINT64_C(0));lp_push(&batch->games,UINT64_C(0));}
        uint64_t games=(uint64_t)r->games;
        if(games>(uint64_t)PG_INT64_MAX-batch->games.v[at])lp_pg_attr_series_invalid();
        batch->games.v[at]+=games;sum->fisher+=r->fisher;batch->touched.v[at]++;
    }
    rows->n=0;
    for(size_t i=0;i<lp_idmap_count(batch->sources);i++)lp_push(rows,*(PgAttrRow *)lp_idmap_at(batch->sources,i));
    pg_attribution_shares(rows->v,rows->n);
    for(size_t i=0;i<rows->n;i++){
        PgAttrRow *r=rows->v+i;Datum values[5]={id_datum(&r->trunk),Int64GetDatum((int64)batch->touched.v[i]),
            Int64GetDatum((int64)batch->games.v[i]),Float8GetDatum(r->fisher),Int32GetDatum(r->share_bp)};
        bool missing[5]={0};set_put(fcinfo,result,td,values,missing);
    }
    MemoryContextSwitchTo(caller);MemoryContextDelete(context);PG_RETURN_NULL();
}

PG_FUNCTION_INFO_V1(laplace_source_standings);
Datum laplace_source_standings(PG_FUNCTION_ARGS)
{
    TupleDesc td;Tuplestorestate *result=set_begin(fcinfo,"laplace_source_standings",&td);
    MemoryContext caller=CurrentMemoryContext;
    MemoryContext context=AllocSetContextCreate(caller,"Native scoped standings",ALLOCSET_DEFAULT_SIZES);
    MemoryContextSwitchTo(context);PgSourceAttribution *batch=palloc0(sizeof *batch);
    MemoryContextCallback *cleanup=palloc(sizeof *cleanup);
    *cleanup=(MemoryContextCallback){.func=pg_source_attribution_free,.arg=batch};MemoryContextRegisterResetCallback(context,cleanup);
    int n,ns;lp_id *claims=ids_of(PG_GETARG_ARRAYTYPE_P(0),&n),*selected=ids_of(PG_GETARG_ARRAYTYPE_P(1),&ns);
    if(ns){batch->scope=lp_idmap_new();for(int i=0;i<ns;i++)lp_idmap_put(batch->scope,selected+i,NULL);}
    compute_attribution_rows(claims,n,get_fn_expr_argtype(fcinfo->flinfo,0),batch->scope,NULL,&batch->solved);
    for(size_t i=0;i<batch->solved.n;i++){
        const PgSolvedStanding *r=batch->solved.v+i;
        Datum values[5]={id_datum(&r->claim),Float8GetDatum(r->standing.rating),Float8GetDatum(r->standing.deviation),
            Float8GetDatum(r->standing.volatility),Int64GetDatum((int64)r->standing.matches)};
        bool missing[5]={0};set_put(fcinfo,result,td,values,missing);
    }
    MemoryContextSwitchTo(caller);MemoryContextDelete(context);PG_RETURN_NULL();
}

void lp_pg_solve_scoped_standings(const lp_id *claims,int n,Oid idarr,
                                  const lp_id *witnesses,int nwitnesses,lp_idmap *out)
{
    if(!out||n<=0||!claims||!witnesses||nwitnesses<=0)return;
    MemoryContext caller=CurrentMemoryContext;
    MemoryContext context=AllocSetContextCreate(caller,"Native scoped standings helper",ALLOCSET_DEFAULT_SIZES);
    MemoryContextSwitchTo(context);
    lp_idmap *scope=lp_idmap_new();
    for(int i=0;i<nwitnesses;i++)lp_idmap_put(scope,witnesses+i,NULL);
    PgSolvedStandings solved={0};
    compute_attribution_rows(claims,n,idarr,scope,NULL,&solved);
    lp_idmap_free(scope);
    MemoryContextSwitchTo(caller);
    for(size_t i=0;i<solved.n;i++){
        lp_standing *st=lp_idmap_get(out,&solved.v[i].claim,NULL);
        *st=solved.v[i].standing;
    }
    MemoryContextDelete(context);
}

AttrNumber lp_pg_attr_require_attnum(Oid relid, const char *col, Oid expected_type, bool *type_ok)
{
    AttrNumber att = get_attnum(relid, col);
    if (att == InvalidAttrNumber)
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
            errmsg("laplace: relation \"%s\" has no column \"%s\"", get_rel_name(relid), col)));
    if (OidIsValid(expected_type) && get_atttype(relid, att) != expected_type) {
        if (type_ok) *type_ok = false;
        else ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
            errmsg("laplace: relation \"%s\" column \"%s\" has unexpected type", get_rel_name(relid), col)));
    } else if (type_ok) {
        *type_ok = true;
    }
    return att;
}

int64 lp_pg_attr_read_int64_slot(TupleTableSlot *slot, AttrNumber att, Oid typ, bool *isnull)
{
    Datum v = slot_getattr(slot, att, isnull);
    if (*isnull) return 0;
    if (typ == INT8OID) return DatumGetInt64(v);
    if (typ == INT4OID) return (int64)DatumGetInt32(v);
    if (typ == INT2OID) return (int64)DatumGetInt16(v);
    ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE), errmsg("laplace: expected integer column")));
}

double lp_pg_attr_read_float8_slot(TupleTableSlot *slot, AttrNumber att, Oid typ, bool *isnull)
{
    Datum v = slot_getattr(slot, att, isnull);
    if (*isnull) return 0.0;
    if (typ == FLOAT8OID) return DatumGetFloat8(v);
    if (typ == FLOAT4OID) return (double)DatumGetFloat4(v);
    ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE), errmsg("laplace: expected floating-point column")));
}

void lp_pg_attr_cwl_key_pack(uint8_t key[49], const lp_id *c, const lp_id *w, bool has_lin, const lp_id *lin)
{
    memset(key, 0, 49);
    memcpy(key, c->b, 16);
    memcpy(key + 16, w->b, 16);
    if (has_lin) memcpy(key + 32, lin->b, 16);
    key[48] = has_lin ? 1 : 0;
}

Oid lp_pg_attr_find_cwl_index(Relation rel, AttrNumber ac, AttrNumber aw, AttrNumber al, bool require_unique)
{
    List *indexes = RelationGetIndexList(rel);
    Oid found = InvalidOid;
    ListCell *lc;
    foreach (lc, indexes) {
        Oid idxOid = lfirst_oid(lc);
        Relation idx = index_open(idxOid, AccessShareLock);
        bool match = idx->rd_rel->relam == BTREE_AM_OID
            && idx->rd_index->indisvalid
            && idx->rd_index->indnkeyatts == 3
            && idx->rd_index->indkey.values[0] == ac
            && idx->rd_index->indkey.values[1] == aw
            && idx->rd_index->indkey.values[2] == al
            && (!require_unique || (idx->rd_index->indisunique && idx->rd_index->indnullsnotdistinct))
            && RelationGetIndexPredicate(idx) == NIL;
        index_close(idx, AccessShareLock);
        if (match) { found = idxOid; break; }
    }
    list_free(indexes);
    return found;
}

Oid lp_pg_attr_find_claim_btree_index(Relation rel, AttrNumber ac)
{
    List *indexes = RelationGetIndexList(rel);
    Oid found = InvalidOid;
    ListCell *lc;
    foreach (lc, indexes) {
        Oid idxOid = lfirst_oid(lc);
        Relation idx = index_open(idxOid, AccessShareLock);
        bool match = idx->rd_rel->relam == BTREE_AM_OID
            && idx->rd_index->indisvalid
            && idx->rd_index->indnkeyatts >= 1
            && idx->rd_index->indkey.values[0] == ac
            && RelationGetIndexPredicate(idx) == NIL;
        index_close(idx, AccessShareLock);
        if (match) { found = idxOid; break; }
    }
    list_free(indexes);
    return found;
}

void lp_pg_attr_init_cwl_scankeys(ScanKeyData sk[3], Relation idx, Oid native_id,
                                  const lp_id *claim, const lp_id *witness, bool has_lin, const lp_id *lin)
{
    RegProcedure p0 = get_opcode(get_opfamily_member(idx->rd_opfamily[0], native_id, native_id, BTEqualStrategyNumber));
    RegProcedure p1 = get_opcode(get_opfamily_member(idx->rd_opfamily[1], native_id, native_id, BTEqualStrategyNumber));
    ScanKeyEntryInitialize(&sk[0], 0, 1, BTEqualStrategyNumber, native_id, idx->rd_indcollation[0], p0, PointerGetDatum(claim));
    ScanKeyEntryInitialize(&sk[1], 0, 2, BTEqualStrategyNumber, native_id, idx->rd_indcollation[1], p1, PointerGetDatum(witness));
    if (has_lin) {
        RegProcedure p2 = get_opcode(get_opfamily_member(idx->rd_opfamily[2], native_id, native_id, BTEqualStrategyNumber));
        ScanKeyEntryInitialize(&sk[2], 0, 3, BTEqualStrategyNumber, native_id, idx->rd_indcollation[2], p2, PointerGetDatum(lin));
    } else {
        ScanKeyEntryInitialize(&sk[2], SK_ISNULL | SK_SEARCHNULL, 3, BTEqualStrategyNumber, InvalidOid, InvalidOid, InvalidOid, (Datum)0);
    }
}

void lp_pg_attr_writer_flush_inserts(PgRelWriter *w)
{
    if (w->batch_n <= 0) return;
    table_multi_insert(w->rel, w->batch_slots, w->batch_n, w->cid, 0, w->bistate);
    w->changed=true;
    if (w->rri->ri_NumIndices > 0) {
        for (int i = 0; i < w->batch_n; i++) {
            List *recheck = ExecInsertIndexTuples(w->rri, w->batch_slots[i], w->estate, false, false, NULL, NIL, false);
            list_free(recheck);
        }
    }
    for (int i = 0; i < w->batch_n; i++) ExecClearTuple(w->batch_slots[i]);
    w->batch_n = 0;
    w->did_bulk = true;
}

TupleTableSlot *lp_pg_attr_writer_acquire_insert_slot(PgRelWriter *w)
{
    if (!w->batch_slots) {
        w->batch_slots = palloc(sizeof(TupleTableSlot *) * PG_WRITER_BATCH);
        for (int i = 0; i < PG_WRITER_BATCH; i++)
            w->batch_slots[i] = table_slot_create(w->rel, NULL);
        w->bistate = GetBulkInsertState();
    }
    if (w->batch_n >= PG_WRITER_BATCH) lp_pg_attr_writer_flush_inserts(w);
    return w->batch_slots[w->batch_n];
}

void lp_pg_attr_writer_commit_insert_slot(PgRelWriter *w)
{
    TupleTableSlot *slot = w->batch_slots[w->batch_n];
    if (w->rel->rd_att->constr) ExecConstraints(w->rri, slot, w->estate);
    if (w->def_states) ExecMaterializeSlot(slot);
    w->batch_n++;
    if (w->batch_n >= PG_WRITER_BATCH) lp_pg_attr_writer_flush_inserts(w);
}

void lp_pg_attr_writer_open(PgRelWriter *w, Oid relid, bool prepare_defaults)
{
    memset(w, 0, sizeof *w);
    w->rel = table_open(relid, RowExclusiveLock);
    w->td = RelationGetDescr(w->rel);
    w->estate = CreateExecutorState();
    w->rri = makeNode(ResultRelInfo);
    InitResultRelInfo(w->rri, w->rel, 0, NULL, 0);
    ExecOpenIndices(w->rri, false);
    w->old_slot = table_slot_create(w->rel, NULL);
    w->new_slot = table_slot_create(w->rel, NULL);
    w->cid = GetCurrentCommandId(true);
    w->snap = GetActiveSnapshot();
    if (prepare_defaults && w->td->natts > 0) {
        w->def_states = palloc0(sizeof(ExprState *) * (size_t)w->td->natts);
        for (int c = 0; c < w->td->natts; c++) {
            Form_pg_attribute a = TupleDescAttr(w->td, c);
            if (!a->attisdropped && a->atthasdef) {
                Node *def = build_column_default(w->rel, c + 1);
                if (def) {
                    Expr *plan = expression_planner((Expr *)def);
                    w->def_states[c] = ExecPrepareExpr(plan, w->estate);
                }
            }
        }
    }
}

void lp_pg_attr_writer_close(PgRelWriter *w)
{
    lp_pg_attr_writer_flush_inserts(w);
    /* Table AM writes bypass executor triggers. Only the partitioned
     * substrate writes need invalidation, never staging or the counter. */
    bool changed=w->changed && w->rel && w->rel->rd_rel->relispartition &&
        RelationGetNamespace(w->rel)==lp_pg_schema();
    if (w->did_bulk && w->rel) { table_finish_bulk_insert(w->rel, 0); w->did_bulk = false; }
    if (w->batch_slots) {
        for (int i = 0; i < PG_WRITER_BATCH; i++) ExecDropSingleTupleTableSlot(w->batch_slots[i]);
        pfree(w->batch_slots);
        w->batch_slots = NULL;
    }
    if (w->bistate) { FreeBulkInsertState(w->bistate); w->bistate = NULL; }
    if (w->def_states) { pfree(w->def_states); w->def_states = NULL; }
    if (w->new_slot) { ExecDropSingleTupleTableSlot(w->new_slot); w->new_slot = NULL; }
    if (w->old_slot) { ExecDropSingleTupleTableSlot(w->old_slot); w->old_slot = NULL; }
    if (w->rri) { ExecCloseIndices(w->rri); w->rri = NULL; }
    if (w->estate) { FreeExecutorState(w->estate); w->estate = NULL; }
    if (w->rel) { table_close(w->rel, NoLock); w->rel = NULL; }
    if (changed) lp_pg_read_changed();
}

void lp_pg_attr_writer_fill_unset_slot(PgRelWriter *w, TupleTableSlot *slot, const bool *assigned)
{
    ExprContext *econtext = GetPerTupleExprContext(w->estate);
    ResetExprContext(econtext);
    for (int c = 0; c < w->td->natts; c++) {
        if (assigned[c]) continue;
        Form_pg_attribute a = TupleDescAttr(w->td, c);
        if (!a->attisdropped && w->def_states && w->def_states[c]) {
            bool isnull = false;
            slot->tts_values[c] = ExecEvalExprSwitchContext(w->def_states[c], econtext, &isnull);
            slot->tts_isnull[c] = isnull;
        } else {
            slot->tts_values[c] = (Datum)0;
            slot->tts_isnull[c] = true;
        }
    }
}

void lp_pg_attr_writer_fill_unset(PgRelWriter *w, const bool *assigned)
{
    lp_pg_attr_writer_fill_unset_slot(w, w->new_slot, assigned);
}

void lp_pg_attr_writer_insert_new_slot(PgRelWriter *w)
{
    if (w->rel->rd_att->constr) ExecConstraints(w->rri, w->new_slot, w->estate);
    table_tuple_insert(w->rel, w->new_slot, w->cid, 0, NULL);
    w->changed=true;
    if (w->rri->ri_NumIndices > 0) {
        List *recheck = ExecInsertIndexTuples(w->rri, w->new_slot, w->estate, false, false, NULL, NIL, false);
        list_free(recheck);
    }
}

/* Compare the exact replacement while the index scan still holds the row.
 * The regular writer defines every field, including nullability and the
 * floating-point representation. This does not suppress consensus solving. */
bool lp_pg_attr_row_matches(PgRelWriter *w,
                            void (*fill)(TupleTableSlot *, TupleTableSlot *, void *), void *ctx)
{
    TupleTableSlot *before = w->old_slot, *after = w->new_slot;
    TupleDesc desc = before->tts_tupleDescriptor;
    slot_getallattrs(before);
    fill(NULL, after, ctx);
    bool same = true;
    for (int i = 0; i < desc->natts; ++i) {
        Form_pg_attribute a = TupleDescAttr(desc, i);
        if (a->attisdropped) continue;
        if (before->tts_isnull[i] != after->tts_isnull[i] ||
            (!before->tts_isnull[i] &&
             !datumIsEqual(before->tts_values[i], after->tts_values[i], a->attbyval, a->attlen))) {
            same = false;
            break;
        }
    }
    ExecClearTuple(after);
    return same;
}

bool lp_pg_attr_writer_update_tid(PgRelWriter *w, ItemPointer tid,
                                  void (*fill_from_old)(TupleTableSlot *old_s, TupleTableSlot *new_s, void *ctx),
                                  void *ctx, bool need_old_row)
{
    if (need_old_row) {
        ExecClearTuple(w->old_slot);
        if (!table_tuple_fetch_row_version(w->rel, tid, w->snap, w->old_slot))
            return false;
    }
retry:
    if (need_old_row) slot_getallattrs(w->old_slot);
    fill_from_old(need_old_row ? w->old_slot : NULL, w->new_slot, ctx);
    if (w->rel->rd_att->constr) ExecConstraints(w->rri, w->new_slot, w->estate);
    TM_FailureData tmfd;
    LockTupleMode lockmode;
    TU_UpdateIndexes update_indexes = TU_None;
    TM_Result res = table_tuple_update(w->rel, tid, w->new_slot, w->cid, w->snap, InvalidSnapshot,
                                       true, &tmfd, &lockmode, &update_indexes);
    if (res == TM_Updated) {
        if (IsolationUsesXactSnapshot())
            ereport(ERROR, (errcode(ERRCODE_T_R_SERIALIZATION_FAILURE),
                            errmsg("could not serialize access due to concurrent update")));
        ExecClearTuple(w->old_slot);
        if (table_tuple_lock(w->rel, tid, w->snap, w->old_slot, w->cid, lockmode, LockWaitBlock,
                             TUPLE_LOCK_FLAG_FIND_LAST_VERSION, &tmfd) == TM_Ok)
            goto retry;
        return false;
    }
    if (res == TM_Ok) {
        w->changed=true;
        if (update_indexes != TU_None && w->rri->ri_NumIndices > 0) {
            List *recheck = ExecInsertIndexTuples(w->rri, w->new_slot, w->estate, true, false, NULL, NIL,
                                                  update_indexes == TU_Summarizing);
            list_free(recheck);
        }
        return true;
    }
    return false;
}

bool lp_pg_attr_writer_delete_tid(PgRelWriter *w, ItemPointer tid)
{
    TM_FailureData tmfd;
    TM_Result res;
retry:
    res = table_tuple_delete(w->rel, tid, w->cid, w->snap, InvalidSnapshot, true, &tmfd, false);
    if (res == TM_Updated) {
        if (IsolationUsesXactSnapshot())
            ereport(ERROR, (errcode(ERRCODE_T_R_SERIALIZATION_FAILURE),
                            errmsg("could not serialize access due to concurrent delete")));
        ExecClearTuple(w->old_slot);
        if (table_tuple_lock(w->rel, tid, w->snap, w->old_slot, w->cid, LockTupleExclusive, LockWaitBlock,
                             TUPLE_LOCK_FLAG_FIND_LAST_VERSION, &tmfd) == TM_Ok)
            goto retry;
        return false;
    }
    if (res == TM_Ok) w->changed=true;
    return res == TM_Ok;
}
