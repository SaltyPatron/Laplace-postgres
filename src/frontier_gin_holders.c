#include "frontier_gin_internal.h"

PG_FUNCTION_INFO_V1(laplace_holders);
Datum laplace_holders(PG_FUNCTION_ARGS)
{
    HolderRead read={.output.fcinfo=fcinfo,.owner=CurrentMemoryContext};
    read.output.output=set_begin(fcinfo,"laplace_holders",&read.output.descriptor);
    if(PG_ARGISNULL(0) || PG_ARGISNULL(1) || PG_ARGISNULL(2) || PG_ARGISNULL(3) || PG_ARGISNULL(4) || PG_ARGISNULL(5))
        PG_RETURN_NULL();
    read.per_part=PG_GETARG_BOOL(2);
    read.floor=PG_GETARG_INT16(3);
    read.cap=PG_GETARG_INT64(4);
    read.kinds=PG_GETARG_INT16(5);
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
    lp_pg_gin_run_holders_query(&read,ids,count,required,nrequired);
    pfree(ids);pfree(required);PG_RETURN_NULL();
}
/* The same distinct, visible claim holders as laplace_holder_counts(..., kinds=>1).
 * No standings lookup, sorting, or per-key fan limit for a page of counts. */
void lp_pg_claim_holder_counts(const lp_id *ids,int count,int64 *claims)
{
    HolderRead read={.owner=CurrentMemoryContext,.per_part=true,.count_only=true,
        .floor=-1,.cap=-1,.kinds=1,.bits=lp_pg_gin_low_mask(lp_pg_kind_mask(LP_KIND_CLAIM)),.claim_counts=claims};
    lp_pg_gin_run_holders_query(&read,ids,count,NULL,0);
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
    if(count>0)lp_pg_gin_run_holders_query(&read,ids,count,NULL,0);
    pfree(ids);
    return (Datum)0;
}

typedef struct {
    PgHolderHit hit;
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
        r.path_copy=(bytea *)PG_DETOAST_DATUM_COPY(hit->path);
        r.hit.path=PointerGetDatum(r.path_copy);
        (void)mask;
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
static Datum run_holders_with_standings(FunctionCallInfo fcinfo, TupleDesc td, Tuplestorestate *out,
                                        HolderRead *read, const lp_id *ids, int count,
                                        const lp_id *required, int nrequired,
                                        bool has_scope, const lp_id *witnesses, int nwitnesses)
{
    HolderStandingCollect col={.by_entity=lp_idmap_sized(sizeof(int64)),
        .ctx=AllocSetContextCreate(CurrentMemoryContext,"HolderStandingCollect",ALLOCSET_DEFAULT_SIZES)};
    read->emit_hit=collect_holder_row;
    read->emit_ctx=&col;
    read->scope=has_scope?witnesses:NULL;
    read->nscope=has_scope?nwitnesses:0;
    if(count>0){
        lp_pg_gin_run_holders_query(read,ids,count,required,nrequired);
        if(has_scope&&!read->scope_applied&&col.rows.n>0){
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
            if(read->kinds!=2){
                col.links=palloc((Size)col.rows.n*sizeof(int));
                for(size_t i=0;i<col.rows.n;i++){
                    if(col.rows.v[i].hit.hub || (read->claims_unbounded && col.rows.v[i].hit.kind!=1)){col.links[i]=-1;continue;}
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
            }
            for(size_t i=0;i<col.rows.n;i++){
                const HolderStandingRow *r=&col.rows.v[i];
                Datum v[11]={
                    Int64GetDatum(r->hit.ordinal),
                    r->hit.hub?(Datum)0:id_datum(&r->hit.entity),
                    r->hit.path,
                    Int16GetDatum(r->hit.tier),
                    PointerGetDatum(&r->hit.form),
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
    return (Datum)0;
}

PG_FUNCTION_INFO_V1(laplace_holders_with_standings);
Datum laplace_holders_with_standings(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *out=set_begin(fcinfo,"laplace_holders_with_standings",&td);
    if(PG_ARGISNULL(0)||PG_ARGISNULL(1)||PG_ARGISNULL(2)||PG_ARGISNULL(3)||PG_ARGISNULL(4)||PG_ARGISNULL(5))
        return (Datum)0;
    bool has_scope=PG_NARGS()>8&&!PG_ARGISNULL(8);
    lp_id *witnesses=NULL;int nwitnesses=0;
    if(has_scope){
        witnesses=ids_of(PG_GETARG_ARRAYTYPE_P(8),&nwitnesses);
        if(!nwitnesses){pfree(witnesses);return (Datum)0;}
    }
    HolderRead read={.owner=CurrentMemoryContext,.per_part=PG_GETARG_BOOL(2),.floor=PG_GETARG_INT16(3),
        .cap=PG_GETARG_INT64(4),.kinds=PG_GETARG_INT16(5)};
    if(PG_NARGS()>6 && !PG_ARGISNULL(6))lp_pg_gin_read_mask_bits(PG_GETARG_ARRAYTYPE_P(6),&read.bits);
    if(PG_NARGS()>7&&!PG_ARGISNULL(7)){
        read.endpoint=PG_GETARG_INT16(7);
        if(read.endpoint<0||read.endpoint>3)
            ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),errmsg("laplace_holders_with_standings: invalid endpoint")));
    }
    if(read.kinds==1)read.bits.w[0]|=lp_pg_kind_mask(LP_KIND_CLAIM);
    if(read.cap<-1||(!read.per_part&&read.cap>=0)||read.kinds<1||read.kinds>3)
        ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),errmsg("laplace_holders_with_standings: invalid cap or kinds")));
    if(PG_NARGS()==11){
        /* Apply both predicates before retirement and scope evaluation.
         * This projection is always bounded per part, for both kinds. */
        if(!read.per_part || read.cap<1 || read.floor< -1)
            ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                errmsg("laplace_holders_with_standings: tier-filtered reads require positive per-part cap")));
        if(!PG_ARGISNULL(9)){
            read.ceil=PG_GETARG_INT16(9);
            if(read.ceil<1 || read.ceil<=read.floor)
                ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                    errmsg("laplace_holders_with_standings: invalid tier range")));
        }
        if(!PG_ARGISNULL(10))lp_pg_gin_read_mask_bits(PG_GETARG_ARRAYTYPE_P(10),&read.forbid_bits);
        read.separate_claims=true;
    }else if(PG_NARGS()==10){
        if(PG_ARGISNULL(9) || (read.min_distinct=PG_GETARG_INT32(9))<1 || read.per_part || read.endpoint)
            ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),errmsg("minimum distinct parts requires a positive count and whole-path output")));
    }
    int count,nrequired;lp_id *ids=ids_of(PG_GETARG_ARRAYTYPE_P(0),&count),*required=ids_of(PG_GETARG_ARRAYTYPE_P(1),&nrequired);
    Datum res=run_holders_with_standings(fcinfo,td,out,&read,ids,count,required,nrequired,has_scope,witnesses,nwitnesses);
    if(witnesses)pfree(witnesses);
    pfree(ids);pfree(required);
    return res;
}

/* Single-pass forward holders: claims (bit 0, unbounded, with standings) +
 * observations (bit 1, capped at obs_fan, without standings). */
PG_FUNCTION_INFO_V1(laplace_forward_holders);
Datum laplace_forward_holders(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *out=set_begin(fcinfo,"laplace_forward_holders",&td);
    if(PG_ARGISNULL(0)||PG_ARGISNULL(1))
        return (Datum)0;
    bool has_scope=PG_NARGS()>2&&!PG_ARGISNULL(2);
    lp_id *witnesses=NULL;int nwitnesses=0;
    if(has_scope){
        witnesses=ids_of(PG_GETARG_ARRAYTYPE_P(2),&nwitnesses);
        if(!nwitnesses){pfree(witnesses);return (Datum)0;}
    }
    int64 obs_fan=PG_GETARG_INT64(1);
    if(obs_fan<-1)
        ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),errmsg("laplace_forward_holders: invalid observation fan")));
    HolderRead read={.owner=CurrentMemoryContext,.per_part=true,.floor=-1,.cap=obs_fan,
        .kinds=3,.claims_unbounded=true};
    if (PG_NARGS()==8) {
        if (PG_ARGISNULL(7) || (read.kinds=PG_GETARG_INT16(7))<1 || read.kinds>3)
            ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),errmsg("laplace_forward_holders: invalid holder kinds")));
        int16 lo=PG_ARGISNULL(3)?0:PG_GETARG_INT16(3);
        int16 hi=PG_ARGISNULL(4)?PG_INT16_MAX:PG_GETARG_INT16(4);
        if(lo<0 || hi<lo)
            ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),errmsg("laplace_forward_holders: invalid tier range")));
        if(!hi) {if(witnesses)pfree(witnesses);return (Datum)0;}
        read.floor=lo-1;
        if(!PG_ARGISNULL(4))read.ceil=hi;
        if(!PG_ARGISNULL(5))lp_pg_gin_read_mask_bits(PG_GETARG_ARRAYTYPE_P(5),&read.bits);
        if(!PG_ARGISNULL(6))lp_pg_gin_read_mask_bits(PG_GETARG_ARRAYTYPE_P(6),&read.forbid_bits);
        if(read.kinds==1)read.bits.w[0]|=lp_pg_kind_mask(LP_KIND_CLAIM);
    }
    int count;lp_id *ids=ids_of(PG_GETARG_ARRAYTYPE_P(0),&count);
    Datum res=run_holders_with_standings(fcinfo,td,out,&read,ids,count,NULL,0,has_scope,witnesses,nwitnesses);
    if(witnesses)pfree(witnesses);
    pfree(ids);
    return res;
}

/* Intersect both ID unions once per partition. Coordinate membership
 * nominates a row. The ordered carrier decides which pair of requested
 * occurrences to emit, including coordinates inside a run. */
typedef struct {
    FunctionCallInfo fcinfo;
    TupleDesc td;
    Tuplestorestate *output;
    lp_idmap *languages;
    int *next;
    const lp_id *concepts;
    size_t arity,concept_at,language_at;
} LexicalProjection;

static void lexical_projection(const PgHolderHit *hit,Datum mask,void *context)
{
    LexicalProjection *p=context;
    (void)mask;
    if (hit->hub) elog(ERROR,"unexpected hub in unbounded lexical scan");
    ScopedGeo g=geo_of(hit->path);
    size_t pos=0;
    const int *languages=NULL;
    bool concept_matches=false;
    for (size_t i=0;i<g.p.n;i++) {
        CHECK_FOR_INTERRUPTS();
        size_t end=pos+lp_path_run(g.p,i);
        if (pos<=p->concept_at && p->concept_at<end) {
            lp_id id=lp_path_id(g.p,i);
            concept_matches=lp_id_eq(&id,p->concepts+hit->ordinal-1);
        }
        if (pos<=p->language_at && p->language_at<end) {
            lp_id id=lp_path_id(g.p,i);
            languages=lp_idmap_lookup(p->languages,&id);
        }
        pos=end;
        if (pos>p->arity) break;
    }
    geo_free(&g);
    if (!concept_matches || !languages || pos!=p->arity) return;
    bool nulls[5]={false};
    for (int i=*languages;i>=0;i=p->next[i]) {
        Datum row[]={Int64GetDatum((int64)i+1),Int64GetDatum(hit->ordinal),
                     PointerGetDatum(&hit->entity),hit->path,Int16GetDatum(hit->kind)};
        set_put(p->fcinfo,p->output,p->td,row,nulls);
    }
}

PG_FUNCTION_INFO_V1(laplace_lexical_holders);
Datum laplace_lexical_holders(PG_FUNCTION_ARGS)
{
    LexicalProjection p={.fcinfo=fcinfo};
    p.output=set_begin(fcinfo,"laplace_lexical_holders",&p.td);
    if (PG_ARGISNULL(0) || PG_ARGISNULL(1)) return (Datum)0;
    if (PG_ARGISNULL(3) || PG_ARGISNULL(4) || PG_ARGISNULL(5) ||
        PG_GETARG_INT64(3)<1 || PG_GETARG_INT64(4)<1 || PG_GETARG_INT64(5)<1 ||
        PG_GETARG_INT64(4)>PG_GETARG_INT64(3) || PG_GETARG_INT64(5)>PG_GETARG_INT64(3))
        ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                       errmsg("laplace_lexical_holders: invalid arity or position")));
    p.arity=(size_t)PG_GETARG_INT64(3);
    p.concept_at=(size_t)PG_GETARG_INT64(4)-1;
    p.language_at=(size_t)PG_GETARG_INT64(5)-1;
    int nc,nl,nw=0;
    lp_id *concepts=ids_of(PG_GETARG_ARRAYTYPE_P(0),&nc);
    lp_id *langs=ids_of(PG_GETARG_ARRAYTYPE_P(1),&nl);
    lp_id *scope=PG_ARGISNULL(2)?NULL:ids_of(PG_GETARG_ARRAYTYPE_P(2),&nw);
    if (nc && nl && (PG_ARGISNULL(2) || nw)) {
        HolderRead read={.owner=CurrentMemoryContext,.per_part=true,.floor=-1,.cap=-1,
            .kinds=3,.required_any=true,.scope=scope,.nscope=nw,
            .endpoint=p.concept_at+1==p.arity ? 2 : 0,
            .emit_hit=lexical_projection,.emit_ctx=&p};
        p.concepts=concepts;
        p.next=palloc_array(int,nl);
        p.languages=lp_idmap_sized(sizeof(int));
        PG_TRY(); {
            for (int i=nl-1;i>=0;i--) {
                bool fresh;
                int *head=lp_idmap_get(p.languages,langs+i,&fresh);
                p.next[i]=fresh?-1:*head;
                *head=i;
            }
            lp_pg_gin_run_holders_query(&read,concepts,nc,langs,nl);
            if (nw && !read.scope_applied) elog(ERROR,"missing lexical witness authorization");
        } PG_FINALLY(); {
            lp_idmap_free(p.languages);
        } PG_END_TRY();
        pfree(p.next);
    }
    if (scope) pfree(scope);
    pfree(langs);pfree(concepts);
    return (Datum)0;
}
