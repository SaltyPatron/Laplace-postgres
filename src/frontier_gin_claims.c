/* GIN claim frontier selection, mask-filtered claim scans, fast GIN entry-tree
 * DF/IDF salience, and O(1)-per-key GIN holder existence checks
 * (laplace_claims, laplace_claims_each, lp_pg_scan_claims_by_mask,
 *  laplace_salience_df, lp_pg_mark_holders_exist). */
#include "frontier_gin_internal.h"

/* Claim selection is another projection of the same GIN/primary-key
 * frontier. Qualification precedes the caller's fan: masks, middle refusals,
 * tier and a real standing must all survive. ID order makes bounded results
 * independent of heap order; per-input duplicates retain their ordinals. */
typedef struct {CarrierLocation carrier;Datum path;int16 tier;bool known,selected;double rating,deviation,volatility;int64 matches;} ClaimStanding;
typedef struct {
    PresenceOutput output;lp_idmap *wanted,*parents,*required,*opposite;lp_id *refuse,*include;int nrefuse,ninclude,*links;
    bool each,done,has_scope;const lp_id *witnesses;int nwitnesses;Oid idarr;
    uint64 limit,sent,saturated,epoch;
    size_t window,pending,bytes_pending;
    bool selecting,defer_path;
    int floor,single_floor,endpoint;int64 arity;lp_mask bits;
    AttrNumber id,path,tier,mask,standing[4];MemoryContext tuple_context;
    lp_pg_claim_visit visit;void *visit_context;
} ClaimRead;
static void rank_claim_window(ClaimRead *read,bool selecting);

static void claim_fill_path(const lp_id *id,Datum path,Datum mask,void *context)
{
    (void)mask;
    ClaimRead *read=context;
    ClaimStanding *st=lp_idmap_lookup(read->parents,id);
    if(!st || st->path || !path)return;
    MemoryContext prev=MemoryContextSwitchTo(read->tuple_context);
    bytea *detoasted=(bytea *)PG_DETOAST_DATUM(path);
    Size sz=VARSIZE_ANY(detoasted);
    bytea *copied=MemoryContextAlloc(read->tuple_context,sz);
    memcpy(copied,detoasted,sz);
    st->path=PointerGetDatum(copied);
    MemoryContextSwitchTo(prev);
}

static bool claim_nominate(TupleTableSlot *slot,void *context)
{
    ClaimRead *read=context;bool missing;Datum value=slot_getattr(slot,read->mask,&missing);
    if(missing)ereport(ERROR,(errmsg("Native claim mask is null")));
    if((lp_pg_phys_mask_w0(value)&read->bits)!=read->bits)return true;
    value=slot_getattr(slot,read->tier,&missing);
    if(missing)ereport(ERROR,(errmsg("Native claim tier is null")));
    int tier=DatumGetInt16(value);
    if(read->defer_path){
        if(tier<=read->single_floor)return true;
        value=slot_getattr(slot,read->id,&missing);
        if(missing)ereport(ERROR,(errmsg("Native claim identity is null")));
        bool fresh;size_t at=lp_idmap_put(read->parents,(const lp_id *)DatumGetPointer(value),&fresh);
        ClaimStanding *standing=lp_idmap_at(read->parents,at);
        if(fresh){
            memset(standing,0,sizeof(*standing));
            standing->tier=(int16)tier;
        }
        standing->carrier=(CarrierLocation){slot->tts_tableOid,slot->tts_tid};
        if(fresh && read->limit<UINT64_MAX){
            read->pending++;
            if(read->pending>=read->window)
                rank_claim_window(read,true);
        }
        return true;
    }
    if(!read->each && tier<=read->floor)return true;
    Datum path_datum=slot_getattr(slot,read->path,&missing);
    if(missing)ereport(ERROR,(errmsg("Native claim path is null")));
    /* An externally TOASTed path is >= ~2 KB (> 60 ZM vertices), so it can
     * never satisfy a small exact arity (<= 16). Skip before TOAST fetch. */
    if(read->arity>0 && read->arity<=16 && VARATT_IS_EXTERNAL(DatumGetPointer(path_datum)))return true;
    bytea *detoasted=(bytea *)PG_DETOAST_DATUM(path_datum);
    Geo path=geo_of(PointerGetDatum(detoasted));
    if(read->arity && lp_path_len(path.p)!=(uint64)read->arity)return true;
    if(read->opposite){
        if(!path.p.n)return true;
        lp_id first=lp_path_id(path.p,0),last=lp_path_id(path.p,path.p.n-1);
        if(!(((read->endpoint&1) && lp_idmap_find(read->wanted,&first)>=0 && lp_idmap_find(read->opposite,&last)>=0)
          || ((read->endpoint&2) && lp_idmap_find(read->wanted,&last)>=0 && lp_idmap_find(read->opposite,&first)>=0)))return true;
    }
    if(lp_path_middle_any(path.p,read->refuse,(size_t)read->nrefuse))return true;
    if(read->include && !lp_path_middle_any(path.p,read->include,(size_t)read->ninclude))return true;
    if(read->each){
        bool eligible=false;
        for(size_t i=0;i<path.p.n;i++){
            if(read->endpoint && !((i==0 && (read->endpoint&1)) || (i==path.p.n-1 && (read->endpoint&2))))continue;
            lp_id id=lp_path_id(path.p,i);
            const ClaimKey *part=lp_idmap_lookup(read->wanted,&id);
            if(part && tier>part->floor){eligible=true;break;}
        }
        if(!eligible)return true;
    }
    value=slot_getattr(slot,read->id,&missing);
    if(missing)ereport(ERROR,(errmsg("Native claim identity is null")));
    bool fresh;size_t at=lp_idmap_put(read->parents,(const lp_id *)DatumGetPointer(value),&fresh);
    ClaimStanding *standing=lp_idmap_at(read->parents,at);
    if(fresh){
        memset(standing,0,sizeof(*standing));Size sz=VARSIZE_ANY(detoasted);
        bytea *copied=MemoryContextAlloc(read->tuple_context,sz);memcpy(copied,detoasted,sz);
        standing->path=PointerGetDatum(copied);standing->tier=(int16)tier;
    }
    standing->carrier=(CarrierLocation){slot->tts_tableOid,slot->tts_tid};
    if(fresh && read->limit<UINT64_MAX){
        read->pending++;
        read->bytes_pending+=VARSIZE_ANY(detoasted);
        if(read->pending>=read->window || read->bytes_pending>=(size_t)work_mem*1024)
            rank_claim_window(read,true);
    }
    return true;
}
static void claim_standing(TupleTableSlot *slot,const PresenceKey *key,void *context)
{
    ClaimRead *read=context;ClaimStanding *standing=lp_idmap_at(read->parents,(size_t)key->ordinal-1);
    Datum values[4];
    for(int i=0;i<4;i++){bool missing;values[i]=slot_getattr(slot,read->standing[i],&missing);if(missing)ereport(ERROR,(errmsg("Native claim standing is null")));}
    *standing=(ClaimStanding){.carrier=standing->carrier,.path=standing->path,.tier=standing->tier,.known=true,.rating=DatumGetFloat8(values[0]),
        .deviation=DatumGetFloat8(values[1]),.volatility=DatumGetFloat8(values[2]),.matches=DatumGetInt64(values[3])};
}
static void claim_emit_cached(ClaimRead *read,const PresenceKey *key)
{
    ClaimStanding *standing=lp_idmap_at(read->parents,(size_t)key->ordinal-1);
    Datum path=standing->path;
    Datum values[]={0,PointerGetDatum(&key->id),path,Float8GetDatum(standing->rating),Float8GetDatum(standing->deviation),Float8GetDatum(standing->volatility),Int64GetDatum(standing->matches)};
    bool nulls[lengthof(values)]={false};
    if(!read->each || read->defer_path){
        if(read->selecting)standing->selected=true;
        else if(!read->each){
            if(read->visit){
                PgClaimHit hit={.i=0,.entity=key->id,.path=path,.rating=standing->rating,
                    .deviation=standing->deviation,.volatility=standing->volatility,.matches=standing->matches};
                read->visit(&hit,read->visit_context);
            }else{
                set_put(read->output.fcinfo,read->output.output,read->output.descriptor,values+1,nulls+1);
            }
        }
        read->done=++read->sent>=read->limit;
    }else{
        Geo geometry=geo_of(path);
        size_t target_dirs=lp_idmap_count(read->wanted)*(read->endpoint==3?2:1);
        if(++read->epoch==0){for(size_t i=0;i<lp_idmap_count(read->wanted);i++){ClaimKey *k=lp_idmap_at(read->wanted,i);k->epoch[0]=k->epoch[1]=0;}read->epoch=1;}
        for(size_t i=0;i<geometry.p.n;i++){
            if(read->endpoint && !((i==0 && (read->endpoint&1)) || (i==geometry.p.n-1 && (read->endpoint&2))))continue;
            lp_id id=lp_path_id(geometry.p,i);int64 at=lp_idmap_find(read->wanted,&id);if(at<0)continue;
            ClaimKey *part=lp_idmap_at(read->wanted,(size_t)at);int dir=(read->endpoint==3 && i>0)?1:0;
            if(part->epoch[dir]==read->epoch || part->sent[dir]>=read->limit || standing->tier<=part->floor)continue;
            part->epoch[dir]=read->epoch;
            if(read->selecting)standing->selected=true;
            else if(part->epoch[1-dir]!=read->epoch){
                for(int input=part->head;input>=0;input=read->links[input]){
                    if(read->visit){
                        PgClaimHit hit={.i=(int64)input+1,.entity=key->id,.path=path,.rating=standing->rating,
                            .deviation=standing->deviation,.volatility=standing->volatility,.matches=standing->matches};
                        read->visit(&hit,read->visit_context);
                    }else{
                        values[0]=Int64GetDatum((int64)input+1);set_put(read->output.fcinfo,read->output.output,read->output.descriptor,values,nulls);
                    }
                }
            }
            if(++part->sent[dir]==read->limit)read->saturated++;
        }
        read->done=read->saturated==target_dirs;
    }
}
typedef struct {
    PresenceKey key;
    bool known;
    double conf;
} RankedClaimKey;

static int cmp_ranked_claim_key(const void *a, const void *b)
{
    const RankedClaimKey *x = a, *y = b;
    if (x->known != y->known) return x->known ? -1 : 1;
    if (x->conf != y->conf) return x->conf > y->conf ? -1 : 1;
    return memcmp(x->key.id.b, y->key.id.b, sizeof(lp_id));
}

/* Top K over a union is top K over the union of each batch's top K.
 * Retain the union for every distinct input and direction. Reuse the same
 * qualification and ordering on the final pass, when duplicate input
 * ordinals are expanded. No SQL rows or callbacks escape intermediate passes. */
static void rank_claim_window(ClaimRead *read,bool selecting)
{
    read->selecting=selecting;
    size_t n=lp_idmap_count(read->parents);
    if(!n)return;
    const char *column;
    Oid target;
    PresenceKey *keys=palloc_extended((n?n:1)*sizeof(*keys),MCXT_ALLOC_HUGE);
    PresenceKey *unknown_keys=palloc_extended((n?n:1)*sizeof(*unknown_keys),MCXT_ALLOC_HUGE);
    size_t n_unknown=0;
    for(size_t i=0;i<n;i++){
        keys[i]=(PresenceKey){.id=*lp_idmap_key(read->parents,i),.ordinal=(int64)i+1};
        const ClaimStanding *st=lp_idmap_at(read->parents,i);
        if(!st->known)unknown_keys[n_unknown++]=keys[i];
    }
    if(n_unknown>0){
        if(read->has_scope){
            if(read->nwitnesses>0){
                lp_id *uids=palloc_extended(n_unknown*sizeof(*uids),MCXT_ALLOC_HUGE);
                for(size_t i=0;i<n_unknown;i++)uids[i]=unknown_keys[i].id;
                lp_idmap *solved=lp_idmap_sized(sizeof(lp_standing));
                PG_TRY();{
                    lp_pg_solve_scoped_standings(uids,(int)n_unknown,read->idarr,read->witnesses,read->nwitnesses,solved);
                    for(size_t i=0;i<n_unknown;i++){
                        const lp_standing *st=lp_idmap_lookup(solved,&unknown_keys[i].id);
                        if(!st)continue;
                        ClaimStanding *standing=lp_idmap_at(read->parents,(size_t)unknown_keys[i].ordinal-1);
                        standing->known=true;standing->rating=st->rating;standing->deviation=st->deviation;
                        standing->volatility=st->volatility;standing->matches=(int64)st->matches;
                    }
                }PG_FINALLY();{lp_idmap_free(solved);pfree(uids);}PG_END_TRY();
            }
        }else{
            const char *standing_columns[]={"claim","rating","deviation","volatility","matches"};target=lp_pg_relation("consensus");
            Relation standings=lp_pg_read_parent(target,&column,standing_columns,lengthof(standing_columns));
            for(int i=0;i<4;i++)read->standing[i]=get_attnum(target,standing_columns[i+1]);
            lp_pg_indexed_keys(standings,column,unknown_keys,n_unknown,claim_standing,read);table_close(standings,NoLock);
        }
    }
    pfree(unknown_keys);
    /* Conflicts.md R2 / Web.md 15.5: emit bounded top-standing claims deterministically by (confidence DESC, claim_id ASC). */
    if(n>1){
        RankedClaimKey *ranked=palloc_extended(n*sizeof(*ranked),MCXT_ALLOC_HUGE);
        for(size_t i=0;i<n;i++){
            const ClaimStanding *st=lp_idmap_at(read->parents,(size_t)keys[i].ordinal-1);
            lp_rating rt={st->rating,st->deviation,st->volatility};
            ranked[i]=(RankedClaimKey){.key=keys[i],.known=st->known,.conf=st->known?lp_confidence(&rt,2.0):-1.0};
        }
        lp_sort(ranked,n,sizeof(*ranked),cmp_ranked_claim_key);
        for(size_t i=0;i<n;i++)keys[i]=ranked[i].key;
        pfree(ranked);
    }
    for(size_t i=0;i<n && !read->done;i++){
        if(((ClaimStanding *)lp_idmap_at(read->parents,(size_t)keys[i].ordinal-1))->known)
            claim_emit_cached(read,keys+i);
    }
    pfree(keys);
    if(!selecting)return;

    MemoryContext previous=MemoryContextSwitchTo(read->tuple_context);
    lp_idmap *kept=lp_idmap_sized(sizeof(ClaimStanding));
    for(size_t i=0;i<n;i++){
        ClaimStanding *row=lp_idmap_at(read->parents,i);
        if(row->selected){
            row->selected=false;
            *(ClaimStanding *)lp_idmap_get(kept,lp_idmap_key(read->parents,i),NULL)=*row;
        }else if(row->path) pfree(DatumGetPointer(row->path));
    }
    MemoryContextSwitchTo(previous);
    lp_idmap_free(read->parents);
    read->parents=kept;
    read->sent=read->saturated=read->pending=read->bytes_pending=0;
    read->done=false;
    for(size_t i=0;i<lp_idmap_count(read->wanted);i++){
        ClaimKey *part=lp_idmap_at(read->wanted,i);
        part->sent[0]=part->sent[1]=0;
    }
}

static void run_claims_query(ClaimRead *read,const lp_id *ids,int count,const lp_id *opposite,int nopposite)
{
    read->wanted=lp_idmap_sized(sizeof(ClaimKey));read->parents=lp_idmap_sized(sizeof(ClaimStanding));read->required=lp_idmap_new();
    read->opposite=nopposite>0?lp_idmap_new():NULL;
    read->links=palloc_extended((Size)count*sizeof(int),MCXT_ALLOC_HUGE);
    PG_TRY();{
        for(int i=0;i<nopposite;i++)lp_idmap_put(read->opposite,opposite+i,NULL);
        for(int i=0;i<read->ninclude;i++)lp_idmap_put(read->required,read->include+i,NULL);
        for(int i=count-1;i>=0;i--){bool fresh;size_t at=lp_idmap_put(read->wanted,ids+i,&fresh);ClaimKey *part=lp_idmap_at(read->wanted,at);
            if(fresh){memset(part,0,sizeof(*part));part->head=-1;}read->links[i]=part->head;part->head=i;}
        const char *column;Oid target;
        size_t n=lp_idmap_count(read->wanted);
        if(n>0){
            int16 *wtiers=palloc_extended(n*sizeof(int16),MCXT_ALLOC_HUGE);
            lp_pg_lookup_entity_tiers(lp_idmap_keys(read->wanted),n,wtiers);
            for(size_t i=0;i<n;i++){
                if(wtiers[i]>=0)((ClaimKey *)lp_idmap_at(read->wanted,i))->floor=wtiers[i];
            }
            pfree(wtiers);
        }
        int16 gin_min_floor=n>0?PG_INT16_MAX:-1;
        for(size_t i=0;i<n;i++){
            int kf=((ClaimKey *)lp_idmap_at(read->wanted,i))->floor;
            read->floor=Max(read->floor,kf);
            gin_min_floor=Min(gin_min_floor,(int16)kf);
        }
        if(!read->each)gin_min_floor=(int16)read->floor;
        read->tuple_context=AllocSetContextCreate(CurrentMemoryContext,"Native selected claim",ALLOCSET_DEFAULT_SIZES);
        const char *path_columns[]={"entity","path","tier","mask"};target=lp_pg_relation("physicality");
        Relation paths=lp_pg_read_parent(target,&column,path_columns,lengthof(path_columns));
        read->id=get_attnum(target,"entity");read->path=get_attnum(target,"path");read->tier=get_attnum(target,"tier");read->mask=get_attnum(target,"mask");
        /* The bitmap scan visits heap locations, not ranked claims. Limit
         * temporary storage, never the prefix of heap locations examined. */
        read->window=Max((size_t)1,Min(frontier_window_ids(),
            (size_t)work_mem*1024/(sizeof(ClaimStanding)+sizeof(RankedClaimKey)+sizeof(PresenceKey))));
        bool can_defer=(read->arity==0 && !read->opposite && read->nrefuse==0 &&
                        !read->include && read->endpoint==0 && read->limit<UINT64_MAX);
        if(can_defer && read->each && lp_idmap_count(read->wanted)<=32){
            /* Zero-detoast per-key top-fan path: GIN exact/recheck guarantees key membership
             * without detoasting thousands of TOASTed paths; fetch paths ONLY for <= limit winners. */
            lp_idmap *all_wanted=read->wanted;
            size_t nwant=lp_idmap_count(all_wanted);
            for(size_t u=0;u<nwant;u++){
                CHECK_FOR_INTERRUPTS();
                const lp_id *uk=lp_idmap_key(all_wanted,u);
                const ClaimKey *up=(const ClaimKey *)lp_idmap_at(all_wanted,u);
                lp_idmap *single=lp_idmap_sized(sizeof(ClaimKey));
                bool fresh=false;
                size_t sat=lp_idmap_put(single,uk,&fresh);
                ClaimKey *sk=(ClaimKey *)lp_idmap_at(single,sat);
                *sk=*up;
                sk->sent[0]=sk->sent[1]=0;sk->epoch[0]=sk->epoch[1]=0;
                read->wanted=single;
                read->defer_path=true;
                read->single_floor=up->floor;
                read->sent=read->saturated=read->pending=read->bytes_pending=0;
                read->done=false;
                PG_TRY();{
                    lp_pg_gin_scan_container_rows(paths,column,single,3,read->required,true,
                        0,NULL,read->bits,false,0,(int16)up->floor,-1,claim_nominate,read);
                    rank_claim_window(read,true);
                    size_t nwin=lp_idmap_count(read->parents);
                    if(nwin>0){
                        lp_pg_lookup_paths(lp_idmap_keys(read->parents),nwin,false,claim_fill_path,read);
                        read->defer_path=false;
                        rank_claim_window(read,false);
                    }
                }PG_FINALLY();{
                    read->wanted=all_wanted;
                    read->defer_path=false;
                    lp_idmap_free(single);
                    lp_idmap_free(read->parents);
                    read->parents=lp_idmap_sized(sizeof(ClaimStanding));
                    MemoryContextReset(read->tuple_context);
                }PG_END_TRY();
            }
            table_close(paths,NoLock);
        }else if(can_defer && !read->each){
            read->defer_path=true;
            read->single_floor=read->floor;
            lp_pg_gin_scan_container_rows(paths,column,read->wanted,7,read->required,true,
                0,NULL,read->bits,false,0,gin_min_floor,-1,claim_nominate,read);
            table_close(paths,NoLock);
            rank_claim_window(read,true);
            size_t nwin=lp_idmap_count(read->parents);
            if(nwin>0)
                lp_pg_lookup_paths(lp_idmap_keys(read->parents),nwin,false,claim_fill_path,read);
            read->defer_path=false;
            rank_claim_window(read,false);
        }else{
            lp_pg_gin_scan_container_rows(paths,column,read->wanted,read->each?3:7,read->required,true,
                read->endpoint,read->opposite,read->bits,false,0,gin_min_floor,-1,claim_nominate,read);
            table_close(paths,NoLock);
            rank_claim_window(read,false);
        }
        MemoryContextDelete(read->tuple_context);read->tuple_context=NULL;
    }PG_FINALLY();{if(read->tuple_context)MemoryContextDelete(read->tuple_context);lp_idmap_free(read->wanted);lp_idmap_free(read->parents);lp_idmap_free(read->required);lp_idmap_free(read->opposite);}PG_END_TRY();
    pfree(read->links);
}
void lp_pg_claims_each_scoped_direct(const lp_id *ids,int count,int64 fan,lp_mask bits,
                                     const lp_id *refuse,int nrefuse,int16 endpoint,
                                     const lp_id *include,int ninclude,int64 arity,
                                     const lp_id *opposite,int nopposite,
                                     bool has_scope,const lp_id *witnesses,int nwitnesses,Oid idarr,
                                     lp_pg_claim_visit visit,void *context)
{
    if(count<=0||!visit||fan==0)return;
    if(has_scope&&nwitnesses<=0)return;
    if(endpoint<0||endpoint>3)
        ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),errmsg("Native claim endpoint must be 0 (any), 1 (first), 2 (last) or 3 (either)")));
    if(arity<0)
        ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),errmsg("Native claim arity must be zero or positive")));
    if(opposite && nopposite==0)return;
    if(include && ninclude==0)return;
    if(opposite && endpoint!=1 && endpoint!=2)
        ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),errmsg("Native opposite endpoint requires first or last endpoint selection")));
    ClaimRead read={
        .each=true,.limit=fan<0?UINT64_MAX:(uint64)fan,.endpoint=endpoint,.arity=arity,.bits=bits,
        .has_scope=has_scope,.witnesses=witnesses,.nwitnesses=nwitnesses,.idarr=idarr,
        .refuse=(lp_id *)refuse,.nrefuse=nrefuse,.include=(lp_id *)include,.ninclude=ninclude,
        .visit=visit,.visit_context=context
    };
    run_claims_query(&read,ids,count,opposite,nopposite);
}
void lp_pg_claims_each_direct(const lp_id *ids,int count,int64 fan,lp_mask bits,
                              const lp_id *refuse,int nrefuse,int16 endpoint,
                              const lp_id *include,int ninclude,int64 arity,
                              const lp_id *opposite,int nopposite,
                              lp_pg_claim_visit visit,void *context)
{
    lp_pg_claims_each_scoped_direct(ids,count,fan,bits,refuse,nrefuse,endpoint,include,ninclude,arity,opposite,nopposite,false,NULL,0,InvalidOid,visit,context);
}
static Datum read_claims(FunctionCallInfo fcinfo,bool each)
{
    ClaimRead read={.output.fcinfo=fcinfo,.each=each,.limit=UINT64_MAX};
    read.output.output=set_begin(fcinfo,each?"laplace_claims_each":"laplace_claims",&read.output.descriptor);
    if(PG_ARGISNULL(0)||PG_ARGISNULL(2)||PG_ARGISNULL(3))return (Datum)0;
    lp_id *scope_ids=NULL;
    if(PG_NARGS()>8&&!PG_ARGISNULL(8)){
        int nwit=0;scope_ids=ids_of(PG_GETARG_ARRAYTYPE_P(8),&nwit);
        if(!nwit){pfree(scope_ids);return (Datum)0;}
        read.has_scope=true;read.witnesses=scope_ids;read.nwitnesses=nwit;
        read.idarr=get_fn_expr_argtype(fcinfo->flinfo,0);
    }
    if(PG_NARGS()>4){
        if(PG_ARGISNULL(4)){if(scope_ids)pfree(scope_ids);return (Datum)0;}
        read.endpoint=PG_GETARG_INT16(4);
        if(read.endpoint<0 || read.endpoint>3)
            ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),errmsg("Native claim endpoint must be 0 (any), 1 (first), 2 (last) or 3 (either)")));
    }
    if(PG_NARGS()>6 && !PG_ARGISNULL(6)){
        read.arity=PG_GETARG_INT64(6);
        if(read.arity<0)ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),errmsg("Native claim arity must be zero or positive")));
    }
    if(!PG_ARGISNULL(1)){
        int64 limit=PG_GETARG_INT64(1);
        if(limit<0)ereport(ERROR,(errcode(ERRCODE_INVALID_ROW_COUNT_IN_LIMIT_CLAUSE),errmsg("Native claim fan must not be negative")));
        read.limit=(uint64)limit;if(!limit){if(scope_ids)pfree(scope_ids);return (Datum)0;}
    }
    if(!lp_pg_gin_read_mask_bits(PG_GETARG_ARRAYTYPE_P(2),&read.bits)){if(scope_ids)pfree(scope_ids);return (Datum)0;}
    int count;lp_id *ids=ids_of(PG_GETARG_ARRAYTYPE_P(0),&count);
    read.refuse=ids_of(PG_GETARG_ARRAYTYPE_P(3),&read.nrefuse);
    if(!count){pfree(ids);pfree(read.refuse);if(scope_ids)pfree(scope_ids);return (Datum)0;}
    if(PG_NARGS()>5 && !PG_ARGISNULL(5)){
        read.include=ids_of(PG_GETARG_ARRAYTYPE_P(5),&read.ninclude);
        if(!read.ninclude){pfree(ids);if(read.refuse)pfree(read.refuse);pfree(read.include);if(scope_ids)pfree(scope_ids);return (Datum)0;}
    }
    lp_id *opposite=NULL;int nopposite=0;
    if(PG_NARGS()>7 && !PG_ARGISNULL(7)){
        if(read.endpoint!=1 && read.endpoint!=2)
            ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),errmsg("Native opposite endpoint requires first or last endpoint selection")));
        opposite=ids_of(PG_GETARG_ARRAYTYPE_P(7),&nopposite);
        if(!nopposite){pfree(ids);if(read.refuse)pfree(read.refuse);if(read.include)pfree(read.include);pfree(opposite);if(scope_ids)pfree(scope_ids);return (Datum)0;}
    }
    run_claims_query(&read,ids,count,opposite,nopposite);
    pfree(ids);if(read.refuse)pfree(read.refuse);if(read.include)pfree(read.include);if(opposite)pfree(opposite);if(scope_ids)pfree(scope_ids);return (Datum)0;
}
PG_FUNCTION_INFO_V1(laplace_claims);
Datum laplace_claims(PG_FUNCTION_ARGS){return read_claims(fcinfo,false);}
PG_FUNCTION_INFO_V1(laplace_claims_each);
Datum laplace_claims_each(PG_FUNCTION_ARGS){return read_claims(fcinfo,true);}

void lp_pg_scan_claims_by_mask(lp_mask bits, lp_pg_path_visit visit, void *context)
{
    if (!bits || !visit) return;
    if (GinFuzzySearchLimit)
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
            errmsg("Native containment requires exact GIN search (gin_fuzzy_search_limit=0)")));

    Datum mask_values[64];
    int nbits = 0;
    for (int bit = 0; bit < 64; bit++) {
        if (bits & (UINT64_C(1) << bit)) mask_values[nbits++] = Int16GetDatum((int16)bit);
    }
    ArrayType *mask_keys = construct_array(mask_values, nbits, INT2OID, 2, true, TYPALIGN_SHORT);

    const Oid *parts = NULL;
    int nparts = lp_pg_canonical_partitions("physicality", &parts, NULL, NULL, NULL);
    Snapshot snapshot = GetActiveSnapshot();
    MemoryContext scratch = AllocSetContextCreate(CurrentMemoryContext, "Native mask scan tuple", ALLOCSET_SMALL_SIZES);
    Size bm_mem = Min((Size)work_mem * 1024, (Size)32 * 1024 * 1024);

    PG_TRY();
    {
        for (int p_idx = 0; p_idx < nparts; p_idx++) {
            CHECK_FOR_INTERRUPTS();
            Relation table = table_open(parts[p_idx], AccessShareLock);
            if (table->rd_rel->relkind == RELKIND_PARTITIONED_TABLE) {
                table_close(table, NoLock);
                continue;
            }
            AttrNumber a_ent = get_attnum(parts[p_idx], "entity");
            AttrNumber a_path = get_attnum(parts[p_idx], "path");
            AttrNumber a_mask = get_attnum(parts[p_idx], "mask");

            Relation idx = NULL;
            int mask_col = 0;
            Oid mask_op = InvalidOid;
            List *indexes = RelationGetIndexList(table);
            ListCell *lc;
            Oid mask_type = get_atttype(parts[p_idx], a_mask);
            foreach(lc, indexes) {
                Oid index_id = lfirst_oid(lc);
                Relation cand = index_open(index_id, AccessShareLock);
                if (cand->rd_rel->relam == GIN_AM_OID && cand->rd_index &&
                    cand->rd_index->indisvalid && cand->rd_index->indisready && cand->rd_index->indislive &&
                    (!cand->rd_index->indcheckxmin ||
                     TransactionIdPrecedes(HeapTupleHeaderGetXmin(cand->rd_indextuple->t_data), TransactionXmin)) &&
                    heap_attisnull(cand->rd_indextuple, Anum_pg_index_indpred, NULL)) {
                    for (int i = 0; i < cand->rd_index->indnkeyatts; i++) {
                        if (cand->rd_index->indkey.values[i] == a_mask) {
                            Oid op = get_opfamily_member(cand->rd_opfamily[i], mask_type, INT2ARRAYOID, 2);
                            if (OidIsValid(op)) {
                                mask_col = i + 1;
                                mask_op = get_opcode(op);
                                idx = cand;
                                break;
                            }
                        }
                    }
                }
                if (idx) break;
                index_close(cand, NoLock);
            }
            list_free(indexes);

            if (idx) {
                ScanKeyData key;
                ScanKeyEntryInitialize(&key, 0, mask_col, 2, INT2ARRAYOID,
                    idx->rd_indcollation[mask_col - 1], mask_op, PointerGetDatum(mask_keys));
                TIDBitmap *bitmap = tbm_create(bm_mem, NULL);
                IndexScanDesc scan = index_beginscan_bitmap(idx, snapshot, NULL, 1);
                index_rescan(scan, &key, 1, NULL, 0);
                index_getbitmap(scan, bitmap);
                if (!tbm_is_empty(bitmap)) {
                    TableScanDesc heap = table_beginscan_bm(table, snapshot, 0, NULL);
                    heap->st.rs_tbmiterator = tbm_begin_iterate(bitmap, NULL, InvalidDsaPointer);
                    TupleTableSlot *slot = table_slot_create(table, NULL);
                    bool recheck;
                    uint64 lossy = 0, exact = 0;
                    while (table_scan_bitmap_next_tuple(heap, slot, &recheck, &lossy, &exact)) {
                        CHECK_FOR_INTERRUPTS();
                        MemoryContext previous = MemoryContextSwitchTo(scratch);
                        bool m_null = true;
                        Datum d_mask = slot_getattr(slot, a_mask, &m_null);
                        if (!m_null && (lp_pg_phys_mask_w0(d_mask) & bits) == bits) {
                            bool e_null = true, p_null = true;
                            Datum d_ent = slot_getattr(slot, a_ent, &e_null);
                            Datum d_path = slot_getattr(slot, a_path, &p_null);
                            if (!e_null && !p_null)
                                visit((const lp_id *)DatumGetPointer(d_ent), d_path, d_mask, context);
                        }
                        MemoryContextSwitchTo(previous);
                        MemoryContextReset(scratch);
                        ExecClearTuple(slot);
                    }
                    ExecDropSingleTupleTableSlot(slot);
                    tbm_end_iterate(&heap->st.rs_tbmiterator);
                    table_endscan(heap);
                }
                tbm_free(bitmap);
                index_endscan(scan);
                index_close(idx, NoLock);
            } else {
                TableScanDesc scan = table_beginscan(table, snapshot, 0, NULL);
                TupleTableSlot *slot = table_slot_create(table, NULL);
                while (table_scan_getnextslot(scan, ForwardScanDirection, slot)) {
                    CHECK_FOR_INTERRUPTS();
                    MemoryContext previous = MemoryContextSwitchTo(scratch);
                    bool m_null = true;
                    Datum d_mask = slot_getattr(slot, a_mask, &m_null);
                    if (!m_null && (lp_pg_phys_mask_w0(d_mask) & bits) == bits) {
                        bool e_null = true, p_null = true;
                        Datum d_ent = slot_getattr(slot, a_ent, &e_null);
                        Datum d_path = slot_getattr(slot, a_path, &p_null);
                        if (!e_null && !p_null)
                            visit((const lp_id *)DatumGetPointer(d_ent), d_path, d_mask, context);
                    }
                    MemoryContextSwitchTo(previous);
                    MemoryContextReset(scratch);
                    ExecClearTuple(slot);
                }
                ExecDropSingleTupleTableSlot(slot);
                table_endscan(scan);
            }
            table_close(table, NoLock);
        }
    }
    PG_FINALLY();
    {
        MemoryContextDelete(scratch);
        pfree(mask_keys);
    }
    PG_END_TRY();
}

int64 lp_pg_gin_part_rows(Relation table, Oid relid, Oid pk_oid, int64 pending, Snapshot snap)
{
    float4 reltuples = -1.0f;
    HeapTuple ctup = SearchSysCache1(RELOID, ObjectIdGetDatum(relid));
    if (HeapTupleIsValid(ctup)) {
        reltuples = ((Form_pg_class)GETSTRUCT(ctup))->reltuples;
        ReleaseSysCache(ctup);
    }
    BlockNumber nblocks = RelationGetNumberOfBlocks(table);
    if ((reltuples <= 0.0f || (reltuples <= 200.0f && nblocks <= 16)) && nblocks <= 256 && OidIsValid(pk_oid)) {
        Relation pk_idx = index_open(pk_oid, AccessShareLock);
        IndexScanDesc pk_scan = index_beginscan(table, pk_idx, snap, NULL, 0, 0);
        int64 count = 0;
        ItemPointer tid;
        index_rescan(pk_scan, NULL, 0, NULL, 0);
        while ((tid = index_getnext_tid(pk_scan, ForwardScanDirection)) != NULL && ItemPointerIsValid(tid)) {
            CHECK_FOR_INTERRUPTS();
            count++;
        }
        index_endscan(pk_scan);
        index_close(pk_idx, NoLock);
        return count;
    }
    if (reltuples > 0.0f) return (int64)llround((double)reltuples) + pending;
    return Max(pending, (int64)nblocks * 32);
}

/* Fast GIN entry-tree DF/IDF salience for unordered candidate sets (hub suppression & seed ranking).
 * Reads only GIN entry-tree posting counts (plus tiny pending lists if present), with zero heap
 * tuple fetches, zero TIDBitmaps, and zero attestation lookups. */
void lp_pg_salience_df(const lp_id *ids, int count, PgSalience *out)
{
    if (count <= 0 || !out) return;
    memset(out, 0, sizeof(PgSalience) * (size_t)count);

    const lp_tier0_record *t0 = lp_pg_tier0();
    int16 *tiers = palloc(sizeof(int16) * (size_t)count);
    lp_pg_lookup_entity_tiers(ids, (size_t)count, tiers);

    int *id_to_u = palloc(sizeof(int) * (size_t)count);
    lp_idmap *umap = lp_idmap_sized(sizeof(int));
    int nu = 0;
    int16 min_tier = INT16_MAX;
    for (int i = 0; i < count; i++) {
        if (tiers[i] < 0 && lp_tier0_codepoint(t0, &ids[i]) >= 0) tiers[i] = 0;
        out[i].tier = tiers[i];
        if (tiers[i] >= 0 && tiers[i] < min_tier) min_tier = tiers[i];
        bool fresh = false;
        size_t at = lp_idmap_put(umap, &ids[i], &fresh);
        int *slot = lp_idmap_at(umap, at);
        if (fresh) *slot = nu++;
        id_to_u[i] = *slot;
    }
    if (min_tier == INT16_MAX) min_tier = -1;

    const lp_id *u_ids = lp_idmap_keys(umap);
    int16 *u_tiers = palloc(sizeof(int16) * (size_t)nu);
    for (int i = 0; i < count; i++) u_tiers[id_to_u[i]] = tiers[i];

    int64 *df = palloc0(sizeof(int64) * (size_t)nu);
    int64 total = 0;

    Oid phys_oid = lp_pg_relation("physicality");
    Relation phys_parent = table_open(phys_oid, AccessShareLock);
    Oid element = get_atttype(phys_oid, get_attnum(phys_oid, "entity"));
    Oid array_type = get_array_type(element);

    const Oid *canon_parts = NULL, *canon_pks = NULL;
    const int16 *min_t = NULL, *max_t = NULL;
    int n_canon = lp_pg_canonical_partitions("physicality", &canon_parts, &canon_pks, NULL, NULL);
    (void)lp_pg_canonical_tier_bounds("physicality", &min_t, &max_t);
    int nparts = n_canon > 0 ? n_canon : 1;

    static Oid cached_df_parent = InvalidOid, cached_df_idx[256];
    static int cached_df_col[256];
    static uint64 cached_df_gen = 0;
    if (cached_df_gen != lp_pg_binding_generation()) {
        memset(cached_df_idx, 0, sizeof(cached_df_idx));
        memset(cached_df_col, 0, sizeof(cached_df_col));
        cached_df_parent = InvalidOid;
        cached_df_gen = lp_pg_binding_generation();
    }
    if (cached_df_parent != phys_oid) {
        memset(cached_df_idx, 0, sizeof(cached_df_idx));
        memset(cached_df_col, 0, sizeof(cached_df_col));
        cached_df_parent = phys_oid;
    }

    Snapshot snap = GetActiveSnapshot();
    for (int p = 0; p < nparts; p++) {
        CHECK_FOR_INTERRUPTS();
        Oid part_oid = n_canon > 0 ? canon_parts[p] : phys_oid;
        Oid pk_oid = (n_canon > 0 && canon_pks) ? canon_pks[p] : InvalidOid;
        if (n_canon > 0 && min_t && max_t && min_tier >= 0 && max_t[p] <= min_tier)
            continue;

        Relation table = table_open(part_oid, AccessShareLock);
        if (table->rd_rel->relkind == RELKIND_PARTITIONED_TABLE || RelationGetNumberOfBlocks(table) == 0) {
            table_close(table, NoLock);
            continue;
        }
        AttrNumber path_att = get_attnum(part_oid, "path");
        int index_col = 0;
        Oid operation = InvalidOid;
        Oid *slot_id = (p < 256) ? &cached_df_idx[p] : NULL;
        int *slot_col = (p < 256) ? &cached_df_col[p] : NULL;
        Relation index = lp_pg_gin_container_index(table, path_att, array_type, 7, NIL, &index_col, &operation, slot_id, slot_col);

        bool has_pending = false;
        int64 pending_tups = 0;
        if (RelationGetNumberOfBlocks(index) > GIN_METAPAGE_BLKNO) {
            Buffer mbuf = ReadBuffer(index, GIN_METAPAGE_BLKNO);
            LockBuffer(mbuf, GIN_SHARE);
            GinMetaPageData *meta = GinPageGetMeta(BufferGetPage(mbuf));
            has_pending = (meta->head != InvalidBlockNumber);
            if (meta->nPendingHeapTuples > 0) pending_tups = meta->nPendingHeapTuples;
            UnlockReleaseBuffer(mbuf);
        }

        total += lp_pg_gin_part_rows(table, part_oid, pk_oid, pending_tups, snap);

        GinState ginstate;
        initGinState(&ginstate, index);

        for (int u = 0; u < nu; u++) {
            if (n_canon > 0 && max_t && u_tiers[u] >= 0 && max_t[p] <= u_tiers[u]) continue;
            Datum kdatum = lp_pg_gin_path_member_key(&u_ids[u]);
            GinBtreeData btreeEntry;
            ginPrepareEntryScan(&btreeEntry, (OffsetNumber)index_col, kdatum, GIN_CAT_NORM_KEY, &ginstate);
            GinBtreeStack *stackEntry = ginFindLeafPage(&btreeEntry, true, false);
            Page page = BufferGetPage(stackEntry->buffer);
            bool needUnlock = true;
            if (btreeEntry.findItem(&btreeEntry, stackEntry)) {
                IndexTuple itup = (IndexTuple)PageGetItem(page, PageGetItemId(page, stackEntry->off));
                if (GinIsPostingTree(itup)) {
                    BlockNumber rootBlk = GinGetPostingTree(itup);
                    LockBuffer(stackEntry->buffer, GIN_UNLOCK);
                    needUnlock = false;
                    GinBtreeData btreeData;
                    GinBtreeStack *stack = ginScanBeginPostingTree(&btreeData, index, rootBlk);
                    uint32 pred_pages = stack->predictNumber > 0 ? stack->predictNumber : 1;
                    Page lpage = BufferGetPage(stack->buffer);
                    ItemPointerData minItem;
                    ItemPointerSetMin(&minItem);
                    int nfirst = 0;
                    ItemPointer firstItems = NULL;
                    if (!GinPageIsDeleted(lpage))
                        firstItems = GinDataLeafPageGetItems(lpage, &nfirst, minItem);
                    df[u] += (int64)pred_pages * (int64)(nfirst > 0 ? nfirst : 512);
                    if (firstItems) pfree(firstItems);
                    LockBuffer(stack->buffer, GIN_UNLOCK);
                    freeGinBtreeStack(stack);
                } else if (GinGetNPosting(itup) > 0) {
                    df[u] += GinGetNPosting(itup);
                }
            }
            if (needUnlock) LockBuffer(stackEntry->buffer, GIN_UNLOCK);
            freeGinBtreeStack(stackEntry);
            pfree(DatumGetPointer(kdatum));
        }

        if (has_pending) {
            Buffer mbuf = ReadBuffer(index, GIN_METAPAGE_BLKNO);
            LockBuffer(mbuf, GIN_SHARE);
            BlockNumber pblk = GinPageGetMeta(BufferGetPage(mbuf))->head;
            if (pblk == InvalidBlockNumber) {
                UnlockReleaseBuffer(mbuf);
            } else {
                Buffer pbuf = ReadBuffer(index, pblk);
                LockBuffer(pbuf, GIN_SHARE);
                UnlockReleaseBuffer(mbuf);
                uint32 ppages = 0;
                for (;;) {
                    CHECK_FOR_INTERRUPTS();
                    Page ppage = BufferGetPage(pbuf);
                    if (!GinPageIsDeleted(ppage)) {
                        OffsetNumber maxoff = PageGetMaxOffsetNumber(ppage);
                        for (OffsetNumber off = FirstOffsetNumber; off <= maxoff; off++) {
                            IndexTuple itup = (IndexTuple)PageGetItem(ppage, PageGetItemId(ppage, off));
                            if (gintuple_get_attrnum(&ginstate, itup) != (OffsetNumber)index_col) continue;
                            GinNullCategory cat = GIN_CAT_NORM_KEY;
                            Datum kd = gintuple_get_key(&ginstate, itup, &cat);
                            if (cat != GIN_CAT_NORM_KEY || VARSIZE_ANY_EXHDR(kd) != 17) continue;
                            const uint8 *kb = (const uint8 *)VARDATA_ANY(kd);
                            if (kb[0] != 0) continue;
                            int64 u_at = lp_idmap_find(umap, (const lp_id *)(kb + 1));
                            if (u_at < 0) continue;
                            int u = *(int *)lp_idmap_at(umap, (size_t)u_at);
                            if (n_canon > 0 && max_t && u_tiers[u] >= 0 && max_t[p] <= u_tiers[u]) continue;
                            df[u]++;
                        }
                    }
                    BlockNumber next_blk = GinPageGetOpaque(ppage)->rightlink;
                    if (next_blk == InvalidBlockNumber || ++ppages >= 64) {
                        UnlockReleaseBuffer(pbuf);
                        break;
                    }
                    Buffer nbuf = ReadBuffer(index, next_blk);
                    LockBuffer(nbuf, GIN_SHARE);
                    UnlockReleaseBuffer(pbuf);
                    pbuf = nbuf;
                }
            }
        }

        index_close(index, NoLock);
        table_close(table, NoLock);
    }
    table_close(phys_parent, NoLock);

    for (int u = 0; u < nu; u++) {
        if (total < df[u]) total = df[u];
    }

    double *raw = palloc0(sizeof(double) * (size_t)count);
    double raw_sum = 0.0;
    for (int i = 0; i < count; i++) {
        int u = id_to_u[i];
        out[i].df = df[u];
        out[i].total = total;
        out[i].info_bits = -log2((double)(df[u] + 1) / (double)(total + 1));
        out[i].span_lift = 0.0;
        out[i].loss_contrast = 0.0;
        double inv_df = 1.0 / sqrt((double)(df[u] + 1));
        if (u_tiers[u] < 0 && df[u] == 0) inv_df *= 0.25;
        raw[i] = inv_df;
        raw_sum += inv_df;
    }
    if (raw_sum > 0.0) {
        for (int i = 0; i < count; i++) out[i].salience = raw[i] / raw_sum;
    }

    pfree(raw);
    pfree(df);
    pfree(u_tiers);
    lp_idmap_free(umap);
    pfree(id_to_u);
    pfree(tiers);
}

PG_FUNCTION_INFO_V1(laplace_salience_df);
Datum laplace_salience_df(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_salience_df", &td);
    if (PG_ARGISNULL(0)) PG_RETURN_NULL();
    int nocc = 0;
    lp_id *occ = ids_of(PG_GETARG_ARRAYTYPE_P(0), &nocc);
    if (nocc <= 0) { pfree(occ); PG_RETURN_NULL(); }

    PgSalience *sal = palloc(sizeof(PgSalience) * (size_t)nocc);
    lp_pg_salience_df(occ, nocc, sal);

    for (int i = 0; i < nocc; i++) {
        Datum v[9] = {
            Int32GetDatum(i + 1),
            id_datum(&occ[i]),
            Int16GetDatum(sal[i].tier),
            Int64GetDatum(sal[i].df),
            Int64GetDatum(sal[i].total),
            Float8GetDatum(sal[i].info_bits),
            Float8GetDatum(sal[i].span_lift),
            Float8GetDatum(sal[i].loss_contrast),
            Float8GetDatum(sal[i].salience)
        };
        bool nl[9] = { false, false, false, false, false, false, false, false, false };
        set_put(fcinfo, ts, td, v, nl);
        pfree(DatumGetPointer(v[1]));
    }
    pfree(sal);
    pfree(occ);
    PG_RETURN_NULL();
}

/* Fast O(1)-per-key GIN entry/posting-tree existence check for orphan sweeps.
 * Avoids unioning high-DF words ("the", "of", "and") into 4096-key lossy bitmaps:
 * probes the GIN entry tree directly and stops at the first snapshot-visible
 * non-self container TID. Keys that may live in a non-empty pending list or
 * beyond the first 32 posting-tree TIDs set needs_fallback[i] for exact fallback. */
typedef struct { lp_id id; size_t orig; } HolderProbeKey;
static int cmp_holder_probe_key(const void *a, const void *b)
{
    const HolderProbeKey *x = a, *y = b;
    int c = memcmp(x->id.b, y->id.b, sizeof(lp_id));
    return c ? c : (x->orig > y->orig) - (x->orig < y->orig);
}

typedef struct {
    int64 cap, *found;
    lp_pg_holder_visit visit;
    void *ctx;
} Preview;

static void probe_holders(const lp_id *ids,const int16 *tiers,size_t count,
                          bool *has_holder,bool *needs_fallback,Preview *preview)
{
    if (!count) return;
    Oid phys_oid = lp_pg_relation("physicality");
    Oid native_id = get_atttype(phys_oid, get_attnum(phys_oid, "entity"));
    Oid array_type = get_array_type(native_id);
    const Oid *parts = NULL;
    const int16 *min_t = NULL, *max_t = NULL;
    int nparts = lp_pg_canonical_partitions("physicality", &parts, NULL, NULL, NULL);
    (void)lp_pg_canonical_tier_bounds("physicality", &min_t, &max_t);
    Snapshot snap = GetActiveSnapshot();

    /* Sort probe keys by ascending ID so GIN entry-tree leaf pages are walked sequentially. */
    HolderProbeKey *order = palloc_extended(sizeof(*order) * count, MCXT_ALLOC_HUGE);
    for (size_t i = 0; i < count; i++) order[i] = (HolderProbeKey){ .id = ids[i], .orig = i };
    lp_sort(order, count, sizeof(*order), cmp_holder_probe_key);

    for (int p = 0; p < nparts; p++) {
        CHECK_FOR_INTERRUPTS();
        Oid part_oid = parts[p];
        Relation table = table_open(part_oid, AccessShareLock);
        if (table->rd_rel->relkind == RELKIND_PARTITIONED_TABLE || RelationGetNumberOfBlocks(table) == 0) {
            table_close(table, NoLock);
            continue;
        }
        AttrNumber a_ent = get_attnum(part_oid, "entity");
        AttrNumber a_path = get_attnum(part_oid, "path");
        int index_col = 0;
        Oid operation = InvalidOid;
        Relation index = lp_pg_gin_container_index(table, a_path, array_type, 7, NIL, &index_col, &operation, NULL, NULL);

        bool has_pending = false;
        if (RelationGetNumberOfBlocks(index) > GIN_METAPAGE_BLKNO) {
            Buffer mbuf = ReadBuffer(index, GIN_METAPAGE_BLKNO);
            LockBuffer(mbuf, GIN_SHARE);
            GinMetaPageData *meta = GinPageGetMeta(BufferGetPage(mbuf));
            has_pending = (meta->head != InvalidBlockNumber);
            UnlockReleaseBuffer(mbuf);
        }

        GinState ginstate;
        initGinState(&ginstate, index);
        TupleTableSlot *slot = table_slot_create(table, NULL);

        for (size_t s = 0; s < count; s++) {
            size_t i = order[s].orig;
            if (has_holder[i]) continue;
            if (tiers && max_t && tiers[i] >= 0 && max_t[p] < tiers[i]) continue;
            CHECK_FOR_INTERRUPTS();

            Datum kdatum = lp_pg_gin_path_member_key(&ids[i]);
            GinBtreeData btreeEntry;
            ginPrepareEntryScan(&btreeEntry, (OffsetNumber)index_col, kdatum, GIN_CAT_NORM_KEY, &ginstate);
            GinBtreeStack *stackEntry = ginFindLeafPage(&btreeEntry, true, false);
            Page page = BufferGetPage(stackEntry->buffer);

            ItemPointer items = NULL;
            int nitems = 0;
            bool is_tree = false;

            if (btreeEntry.findItem(&btreeEntry, stackEntry)) {
                IndexTuple itup = (IndexTuple)PageGetItem(page, PageGetItemId(page, stackEntry->off));
                if (GinIsPostingTree(itup)) {
                    is_tree = true;
                    BlockNumber rootBlk = GinGetPostingTree(itup);
                    LockBuffer(stackEntry->buffer, GIN_UNLOCK);
                    freeGinBtreeStack(stackEntry);
                    stackEntry = NULL;

                    GinBtreeData btreeData;
                    GinBtreeStack *stack = ginScanBeginPostingTree(&btreeData, index, rootBlk);
                    Page lpage = BufferGetPage(stack->buffer);
                    ItemPointerData minItem;
                    ItemPointerSetMin(&minItem);
                    if (!GinPageIsDeleted(lpage))
                        items = GinDataLeafPageGetItems(lpage, &nitems, minItem);
                    LockBuffer(stack->buffer, GIN_UNLOCK);
                    freeGinBtreeStack(stack);
                } else if (GinGetNPosting(itup) > 0) {
                    items = ginReadTuple(&ginstate, (OffsetNumber)index_col, itup, &nitems);
                }
            }
            if (stackEntry) {
                LockBuffer(stackEntry->buffer, GIN_UNLOCK);
                freeGinBtreeStack(stackEntry);
            }
            pfree(DatumGetPointer(kdatum));

            if (items && nitems > 0) {
                int check = is_tree && !preview ? Min(nitems, 32) : nitems;
                for (int k = 0; k < check; k++) {
                    ItemPointerData tid = items[k];
                    if (table_tuple_fetch_row_version(table, &tid, snap, slot)) {
                        bool ne = true;
                        Datum de = slot_getattr(slot, a_ent, &ne);
                        if (!ne && !lp_id_eq((const lp_id *)DatumGetPointer(de), &ids[i])) {
                            if (preview) {
                                bool missing;
                                Datum path = slot_getattr(slot,a_path,&missing);
                                if (missing) elog(ERROR,"Missing holder path");
                                Geo geo=geo_of(path);
                                if (!lp_path_holds(geo.p,&ids[i],1,true)) { ExecClearTuple(slot); continue; }
                                Datum mask = slot_getattr(slot,get_attnum(part_oid,"mask"),&missing);
                                if (missing) elog(ERROR,"Missing holder mask");
                                int16 tier = DatumGetInt16(slot_getattr(slot,get_attnum(part_oid,"tier"),&missing));
                                PgHolderHit hit={.ordinal=(int64)i+1,.entity=*(const lp_id *)DatumGetPointer(de),
                                    .path=path,.tier=tier,.kind=(int16)(lp_pg_phys_mask_w0(mask)&1)};
                                preview->visit(&hit,preview->ctx);
                                if (++preview->found[i]<preview->cap) { ExecClearTuple(slot); continue; }
                            }
                            has_holder[i] = true;
                            ExecClearTuple(slot);
                            break;
                        }
                        ExecClearTuple(slot);
                    }
                }
                if (!has_holder[i] && is_tree) needs_fallback[i] = true;
            }
            if (items) pfree(items);
            if (preview && is_tree && !has_holder[i]) needs_fallback[i] = true;
            if (!has_holder[i] && has_pending) needs_fallback[i] = true;
        }

        ExecDropSingleTupleTableSlot(slot);
        index_close(index, NoLock);
        table_close(table, NoLock);
    }
    pfree(order);
}

void lp_pg_mark_holders_exist(const lp_id *ids, const int16 *tiers, size_t count,
                              bool *has_holder, bool *needs_fallback)
{
    probe_holders(ids,tiers,count,has_holder,needs_fallback,NULL);
}

typedef struct { int *origin; lp_pg_holder_visit visit; void *ctx; } Remainder;
static void preview_remainder(const PgHolderHit *hit,void *ctx)
{
    Remainder *r=ctx;
    PgHolderHit mapped=*hit;
    mapped.ordinal=1+r->origin[hit->ordinal-1];
    r->visit(&mapped,r->ctx);
}

/* A high-frequency key can have millions of postings. A graph preview may
 * finish on its first leaf. Sparse keys with pending entries and incomplete
 * posting trees still need one grouped GIN scan to cover the remainder. */
void lp_pg_preview_holders(const lp_id *ids,int count,int64 cap,lp_pg_holder_visit visit,void *ctx)
{
    if (count<=0 || cap<=0) return;
    const char *selected[]={"entity","path","tier","mask"},*column;
    Relation parent=lp_pg_read_parent(lp_pg_relation("physicality"),&column,selected,lengthof(selected));
    bool *done=palloc0_array(bool,count),*fallback=palloc0_array(bool,count);
    Preview preview={.cap=cap,.found=palloc0_array(int64,count),.visit=visit,.ctx=ctx};
    probe_holders(ids,NULL,(size_t)count,done,fallback,&preview);
    Remainder r={.origin=palloc_array(int,count),.visit=visit,.ctx=ctx};
    lp_id *remaining=palloc_array(lp_id,count);
    int n=0;
    for(int i=0;i<count;i++) if(!done[i] && fallback[i]) {
        r.origin[n]=i;
        remaining[n++]=ids[i];
    }
    if(n) lp_pg_preview_fallback(remaining,n,cap,preview_remainder,&r);
    pfree(remaining);pfree(r.origin);pfree(preview.found);pfree(done);pfree(fallback);
    table_close(parent,NoLock);
}
