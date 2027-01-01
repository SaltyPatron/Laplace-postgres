/* GIN claim frontier selection, mask-filtered claim scans, fast GIN entry-tree
 * DF/IDF salience, and O(1)-per-key GIN holder existence checks
 * (laplace_claims, laplace_claims_each, lp_pg_scan_claims_by_mask,
 *  laplace_salience_df, lp_pg_mark_holders_exist). */
#include "frontier_gin_internal.h"

/* Claim selection is another projection of the same GIN/primary-key
 * frontier. Qualification precedes the caller's fan: masks, middle refusals,
 * tier and a real standing must all survive. ID order makes bounded results
 * independent of heap order; per-input duplicates retain their ordinals. */
typedef struct {CarrierLocation carrier;Datum path;lp_mask256 mask;int16 tier;bool known,selected,inbound_only;double rating,deviation,volatility;int64 matches;} ClaimStanding;
typedef struct {
    PresenceOutput output;lp_idmap *wanted,*parents,*required,*opposite,*refused;lp_id *refuse,*include;int nrefuse,ninclude,*links;
    const int *original;
    bool each,done,has_scope;const lp_id *witnesses;int nwitnesses;Oid idarr;
    uint64 limit,sent,saturated,epoch;
    size_t window,pending,bytes_pending;
    bool selecting,defer_path,rank_edges,strand,distinct_peers;
    lp_strmap *peer_pairs;
    PgRoutes *emit_routes;
    const lp_id *exclude_target;
    const lp_frontier *frontier;
    bool stream;
    double k, per_hop;
    int floor,endpoint;int64 arity;lp_mask256 bits,forbid_bits;
    bool has_forbid_mask,has_min_tier,has_max_tier;int16 min_tier,max_tier;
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
    st->path=geo_copy_to(read->tuple_context,path);
}

/* Query membership is built once for the whole frontier. A run which
 * touches either endpoint may also occupy a logical middle position. */
static bool claim_middle_allowed(const ClaimRead *read,lp_path path)
{
    bool accepted=!read->include;
    if(accepted && !read->refused)return true;
    for(size_t i=0;i<path.n;i++){
        unsigned endpoints=(i==0)+(i+1==path.n);
        if(endpoints && lp_path_run(path,i)<=endpoints)continue;
        lp_id id=lp_path_id(path,i);
        if(read->refused && lp_idmap_find(read->refused,&id)>=0)return false;
        if(!accepted && lp_path_said(path,i)==0 && lp_idmap_find(read->required,&id)>=0){
            if(!read->refused)return true;
            accepted=true;
        }
    }
    return accepted;
}

/* Both nomination and output use packed vertex positions. An endpoint
 * lookup has at most two positions even on a long carrier. A one-vertex
 * run has a single position, including for a bidirectional request. */
static inline size_t claim_first_position(int endpoint,size_t n)
{
    return endpoint==2 && n ? n-1 : 0;
}
static inline size_t claim_next_position(int endpoint,size_t i,size_t n)
{
    if(!endpoint)return i+1;
    return endpoint==3 && !i && n>1 ? n-1 : n;
}
static bool claim_nominate(TupleTableSlot *slot,void *context)
{
    ClaimRead *read=context;bool missing;Datum value=slot_getattr(slot,read->mask,&missing);
    if(missing)ereport(ERROR,(errmsg("Native claim mask is null")));
    if(!lp_pg_gin_mask_matches(value,&read->bits))return true;
    if(read->has_forbid_mask && !lp_pg_gin_mask_allowed(value,&read->forbid_bits))return true;
    lp_mask carrier_mask=lp_pg_phys_mask_w0(value);
    value=slot_getattr(slot,read->tier,&missing);
    if(missing)ereport(ERROR,(errmsg("Native claim tier is null")));
    int tier=DatumGetInt16(value);
    if((read->has_min_tier && tier<read->min_tier) || (read->has_max_tier && tier>read->max_tier))return true;
    if(read->defer_path){
        if(tier<=read->floor)return true;
        value=slot_getattr(slot,read->id,&missing);
        if(missing)ereport(ERROR,(errmsg("Native claim identity is null")));
        bool fresh;size_t at=lp_idmap_put(read->parents,(const lp_id *)DatumGetPointer(value),&fresh);
        ClaimStanding *standing=lp_idmap_at(read->parents,at);
        if(fresh){
            memset(standing,0,sizeof(*standing));
            standing->tier=(int16)tier;standing->mask=lp_pg_phys_mask256(slot_getattr(slot,read->mask,&missing));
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
    ScopedGeo path=geo_of(path_datum);
    const bytea *detoasted=path.detoasted ? path.detoasted : (const bytea *)DatumGetPointer(path_datum);
    if(read->arity && lp_path_len(path.p)!=(uint64)read->arity)return true;
    if(read->strand){
        /* Only the other end can answer. A predicate-only occurrence, a
         * reflexive claim or a return to the prompt cannot consume fan. */
        if(path.p.n<2)return true;
        lp_id first=lp_path_id(path.p,0),last=lp_path_id(path.p,path.p.n-1);
        if(lp_id_eq(&first,&last))return true;
    }
    if(read->opposite){
        if(!path.p.n)return true;
        lp_id first=lp_path_id(path.p,0),last=lp_path_id(path.p,path.p.n-1);
        if(!(((read->endpoint&1) && lp_idmap_find(read->wanted,&first)>=0 && lp_idmap_find(read->opposite,&last)>=0)
          || ((read->endpoint&2) && lp_idmap_find(read->wanted,&last)>=0 && lp_idmap_find(read->opposite,&first)>=0)))return true;
    }
    if(!claim_middle_allowed(read,path.p))return true;
    /* Restrict proposals before standing and fan selection. An assignment
     * is directional. Its value may itself be an explicit input. */
    bool inbound_only=false;
    if(read->emit_routes){
        lp_claim_parts c;
        if(!lp_claim_decode(path.p,&c))return true;
        if(read->frontier && c.has_relation)lp_pg_routes_queue_predicate(read->emit_routes,&c.rel);
        /* A walk can terminate on a local assignment. Emission and
         * continued traversal are separate decisions for such a walk. */
        if(!read->frontier && lp_pg_local_step(read->emit_routes,&c,carrier_mask,path.p,true) &&
           (!c.has_relation || !lp_pg_route_lateral(read->emit_routes,&c.rel))){
            if(!(read->endpoint&2) || lp_idmap_find(read->wanted,&c.obj)<0 ||
               lp_pg_local_step(read->emit_routes,&c,carrier_mask,path.p,false))return true;
            inbound_only=true;
        }
    }
    if(read->each){
        bool eligible=false;
        for(size_t i=claim_first_position(read->endpoint,path.p.n);i<path.p.n;
            i=claim_next_position(read->endpoint,i,path.p.n)){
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
        standing->path=PointerGetDatum(copied);standing->tier=(int16)tier;standing->mask=lp_pg_phys_mask256(slot_getattr(slot,read->mask,&missing));
        standing->inbound_only=inbound_only;
    }
    standing->carrier=(CarrierLocation){slot->tts_tableOid,slot->tts_tid};
    if(fresh && (read->stream || read->limit<UINT64_MAX)){
        read->pending++;
        read->bytes_pending+=VARSIZE_ANY(detoasted);
        geo_free(&path);
        if(read->pending>=read->window || read->bytes_pending>=(size_t)work_mem*1024){
            if(read->stream){
                rank_claim_window(read,false);
                lp_idmap_clear(read->parents);
                MemoryContextReset(read->tuple_context);
                read->pending=read->bytes_pending=0;
            }else rank_claim_window(read,true);
        }
    }
    return true;
}
static void claim_from_scope(TupleTableSlot *slot,const PresenceKey *key,void *context){
    (void)key;
    claim_nominate(slot,context);
}

static void claim_standing(TupleTableSlot *slot,const PresenceKey *key,void *context)
{
    ClaimRead *read=context;ClaimStanding *standing=lp_idmap_at(read->parents,(size_t)key->ordinal-1);
    Datum values[4];
    for(int i=0;i<4;i++){bool missing;values[i]=slot_getattr(slot,read->standing[i],&missing);if(missing)ereport(ERROR,(errmsg("Native claim standing is null")));}
    *standing=(ClaimStanding){.carrier=standing->carrier,.path=standing->path,.mask=standing->mask,.tier=standing->tier,.inbound_only=standing->inbound_only,.known=true,.rating=DatumGetFloat8(values[0]),
        .deviation=DatumGetFloat8(values[1]),.volatility=DatumGetFloat8(values[2]),.matches=DatumGetInt64(values[3])};
}
static void claim_emit_cached(ClaimRead *read,const PresenceKey *key)
{
    ClaimStanding *standing=lp_idmap_at(read->parents,(size_t)key->ordinal-1);
    Datum path=standing->path;
    Datum values[]={0,PointerGetDatum(&key->id),path,Float8GetDatum(standing->rating),Float8GetDatum(standing->deviation),Float8GetDatum(standing->volatility),Int64GetDatum(standing->matches),
        Int16GetDatum(standing->tier),PointerGetDatum(&standing->mask)};
    bool nulls[lengthof(values)]={false};
    if(!read->each || read->defer_path){
        if(read->selecting)standing->selected=true;
        else if(!read->each){
            if(read->visit){
                PgClaimHit hit={.i=0,.entity=key->id,.path=path,.mask=standing->mask.w[0],.form=standing->mask,.rating=standing->rating,
                    .deviation=standing->deviation,.volatility=standing->volatility,.matches=standing->matches};
                read->visit(&hit,read->visit_context);
            }else{
                set_put(read->output.fcinfo,read->output.output,read->output.descriptor,values+1,nulls+1);
            }
        }
        read->done=++read->sent>=read->limit;
    }else{
        ScopedGeo geometry=geo_of(path);
        size_t target_dirs=lp_idmap_count(read->wanted)*(read->endpoint==3 && !read->rank_edges?2:1);
        if(++read->epoch==0){for(size_t i=0;i<lp_idmap_count(read->wanted);i++){ClaimKey *k=lp_idmap_at(read->wanted,i);k->epoch[0]=k->epoch[1]=0;}read->epoch=1;}
        for(size_t i=claim_first_position(read->endpoint,geometry.p.n);i<geometry.p.n;
            i=claim_next_position(read->endpoint,i,geometry.p.n)){
            if(standing->inbound_only && !i)continue;
            lp_id id=lp_path_id(geometry.p,i);int64 at=lp_idmap_find(read->wanted,&id);if(at<0)continue;
            if(read->frontier){
                lp_id other=lp_path_id(geometry.p,i==0?geometry.p.n-1:0);
                const lp_reached *prev=lp_frontier_find(read->frontier,&other);
                if(prev){
                    const lp_reached *origin=lp_frontier_find(read->frontier,&id);
                    if(!origin)ereport(ERROR,(errmsg("Missing origin in ranked frontier")));
                    lp_rating rating={standing->rating,standing->deviation,standing->volatility};
                    double cost=origin->cost+lp_cost(&rating,read->k,read->per_hop);
                    if(prev->cost<cost || (prev->cost==cost && prev->hops<=origin->hops+1))continue;
                }
            }
            if (read->opposite) {
                lp_id other=lp_path_id(geometry.p,i==0?geometry.p.n-1:0);
                if(lp_idmap_find(read->opposite,&other)<0)continue;
            }
            if(read->exclude_target){
                lp_id target=lp_path_id(geometry.p,i==0?geometry.p.n-1:0);
                if(lp_id_eq(&target,read->exclude_target))continue;
            }
            ClaimKey *part=lp_idmap_at(read->wanted,(size_t)at);int dir=(read->endpoint==3 && !read->rank_edges && i>0)?1:0;
            if(part->epoch[dir]==read->epoch || part->sent[dir]>=read->limit || standing->tier<=part->floor)continue;
            if (read->peer_pairs) {
                /* Rows are qualified and in descending rank. Only the best
                 * strand for an ordered endpoint pair consumes a peer slot. */
                lp_id pair[2]={id,lp_path_id(geometry.p,i==0?geometry.p.n-1:0)};
                bool fresh;
                lp_strmap_put(read->peer_pairs,pair,sizeof(pair),&fresh);
                if (!fresh) continue;
            }
            part->epoch[dir]=read->epoch;
            if(read->selecting)standing->selected=true;
            else if(part->epoch[1-dir]!=read->epoch){
                for(int input=part->head;input>=0;input=read->links[input]){
                    if(read->visit){
                        PgClaimHit hit={.i=(int64)input+1,.entity=key->id,.path=path,.mask=standing->mask.w[0],.form=standing->mask,.rating=standing->rating,
                            .deviation=standing->deviation,.volatility=standing->volatility,.matches=standing->matches};
                        read->visit(&hit,read->visit_context);
                    }else{
                        values[0]=Int64GetDatum((int64)(read->original ? read->original[input] : input)+1);
                        set_put(read->output.fcinfo,read->output.output,read->output.descriptor,values,nulls);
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
    double conf;
} RankedClaimKey;

static int cmp_ranked_claim_key(const void *a, const void *b)
{
    const RankedClaimKey *x = a, *y = b;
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
    PresenceKey *unknown_keys=palloc_extended((n?n:1)*sizeof(*unknown_keys),MCXT_ALLOC_HUGE);
    size_t n_unknown=0;
    if(read->emit_routes)lp_pg_routes_resolve(read->emit_routes);
    for(size_t i=0;i<n;i++){
        const ClaimStanding *st=lp_idmap_at(read->parents,i);
        if(read->emit_routes && !st->known){
            ScopedGeo g=geo_of(st->path);
            lp_claim_parts c;
            bool skip=lp_claim_decode(g.p,&c) && c.has_relation && lp_pg_internal_head(read->emit_routes,&c.rel);
            geo_free(&g);
            if(skip)continue;
        }
        if(!st->known)unknown_keys[n_unknown++]=(PresenceKey){.id=*lp_idmap_key(read->parents,i),.ordinal=(int64)i+1};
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
            lp_pg_standing_keys(standings,column,unknown_keys,n_unknown,claim_standing,read);table_close(standings,NoLock);
        }
    }
    pfree(unknown_keys);
    /* The standing lookup may reorder its input. Rebuild directly from the
     * parent map after releasing that scratch space. Only known standings
     * can emit a row or consume a fan slot. Keep the same score/ID order. */
    RankedClaimKey *ranked=palloc_extended(n*sizeof(*ranked),MCXT_ALLOC_HUGE);
    size_t eligible=0;
    const lp_highway *rank_hw = (!read->defer_path && read->emit_routes && (!read->rank_edges || read->strand))
        ? lp_pg_highway() : NULL;
    for(size_t i=0;i<n;i++){
        const ClaimStanding *st=lp_idmap_at(read->parents,i);
        if(!st->known)continue;
        double score=0;
        if(n>1){
            lp_rating rt={st->rating,st->deviation,st->volatility};
            /* A deferred page must bound the actual crossing cost, even when
             * confidence rounds to 0 or 1 or k differs from the display k. */
            score=read->rank_edges && !read->strand
                ? -lp_cost(&rt,read->k,read->per_hop)
                : lp_confidence(&rt,read->strand ? read->k : LP_QUERY_CONFIDENCE_K);
            if (!read->defer_path && read->emit_routes && (!read->rank_edges || read->strand) && st->path) {
                ScopedGeo g = geo_of(st->path);
                lp_claim_parts cparts;
                if (lp_claim_decode(g.p, &cparts))
                    score *= lp_pg_claim_priority_weight(read->emit_routes, rank_hw, &cparts);
                geo_free(&g);
            }
            if (!isfinite(score)) ereport(ERROR,(errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE),errmsg("non-finite claim rank")));
        }
        ranked[eligible++]=(RankedClaimKey){.key={.id=*lp_idmap_key(read->parents,i),.ordinal=(int64)i+1},.conf=score};
    }
    if(!read->stream && eligible>1)lp_sort(ranked,eligible,sizeof(*ranked),cmp_ranked_claim_key);
    /* Rebuild for every retained union. A later batch can improve the
     * winning claim for a peer, including at a window boundary. */
    if (read->distinct_peers) read->peer_pairs=lp_strmap_sized(1);
    for(size_t i=0;i<eligible && !read->done;i++)claim_emit_cached(read,&ranked[i].key);
    if (read->peer_pairs) {
        lp_strmap_free(read->peer_pairs);
        read->peer_pairs=NULL;
    }
    pfree(ranked);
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

/* For a ternary claim the sole logical middle is exactly the indexed
 * predicate. Try it before probing a wider set of endpoints. If a dense
 * predicate costs more than the endpoint probes, discard the entire trial
 * and run GIN. The same packed path visitor qualifies either result. */
typedef struct { PresenceKey *keys; size_t size, capacity; } PredicateCandidates;

static bool predicate_candidate(const PgPredicateRun *run, const lp_id *id, void *context)
{
    PredicateCandidates *p = context;
    (void)run;
    if (p->size == p->capacity) return false;
    p->keys[p->size] = (PresenceKey){.id=*id, .ordinal=(int64)p->size+1};
    p->size++;
    return true;
}

static bool predicate_candidates(ClaimRead *read, size_t n, PredicateCandidates *p)
{
    if (!read->each || read->arity!=3 || !read->endpoint || !read->ninclude ||
        !(read->bits.w[0] & lp_pg_kind_mask(LP_KIND_CLAIM))) return false;
    size_t endpoints = n + (read->opposite ? lp_idmap_count(read->opposite) : 0);
    if (lp_idmap_count(read->required) >= endpoints) return false;
    p->capacity = Min(endpoints, Min((size_t)work_mem*1024,MaxAllocSize)/sizeof(PresenceKey));
    p->keys = palloc_array(PresenceKey, p->capacity);
    bool complete = lp_pg_scan_predicates(read->required, -1, predicate_candidate, p);
    elog(DEBUG1, "Native predicate projection: %zu endpoints, %zu claims, complete=%d",
         endpoints,p->size,(int)complete);
    if (!complete) pfree(p->keys);
    return complete;
}

static void run_claims_query(ClaimRead *read,const lp_id *ids,int count,const lp_id *opposite,int nopposite)
{
    read->wanted=lp_idmap_sized(sizeof(ClaimKey));read->parents=lp_idmap_sized(sizeof(ClaimStanding));read->required=lp_idmap_new();
    read->opposite=nopposite>0?lp_idmap_new():NULL;
    read->refused=read->nrefuse>0?lp_idmap_new():NULL;
    read->links=palloc_extended((Size)count*sizeof(int),MCXT_ALLOC_HUGE);
    PG_TRY();{
        for(int i=0;i<nopposite;i++)lp_idmap_put(read->opposite,opposite+i,NULL);
        for(int i=0;i<read->ninclude;i++)lp_idmap_put(read->required,read->include+i,NULL);
        for(int i=0;i<read->nrefuse;i++)lp_idmap_put(read->refused,read->refuse+i,NULL);
        for(int i=count-1;i>=0;i--){bool fresh;size_t at=lp_idmap_put(read->wanted,ids+i,&fresh);ClaimKey *part=lp_idmap_at(read->wanted,at);
            if(fresh){memset(part,0,sizeof(*part));part->head=-1;}read->links[i]=part->head;part->head=i;}
        const char *column;Oid target;
        size_t n=lp_idmap_count(read->wanted);
        PredicateCandidates projection={0};
        bool predicate_first=predicate_candidates(read,n,&projection);
        if(n>0 && (!predicate_first || projection.size)){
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
        /* Every matching claim must contain at least one present required predicate,
         * so its tier strictly exceeds the minimum tier among present required keys. */
        size_t nreq = lp_idmap_count(read->required);
        if (nreq > 0 && !predicate_first) {
            int16 *rtiers = palloc_array(int16, nreq);
            lp_pg_lookup_entity_tiers(lp_idmap_keys(read->required), nreq, rtiers);
            int16 min_req = PG_INT16_MAX;
            for (size_t i = 0; i < nreq; i++) {
                if (rtiers[i] >= 0 && rtiers[i] < min_req) min_req = rtiers[i];
            }
            pfree(rtiers);
            if (min_req != PG_INT16_MAX && min_req > gin_min_floor)
                gin_min_floor = min_req;
        }
        if(read->has_min_tier && read->min_tier > 0){
            int16 mt_floor=(int16)(read->min_tier - 1);
            if(mt_floor > gin_min_floor) gin_min_floor=mt_floor;
        }
        int16 gin_max_ceil=read->has_max_tier ? read->max_tier : -1;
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
        /* Only a single input or an all-key match has known membership
         * before decoding. An any-key frontier shares one bitmap traversal
         * and one standing lookup per distinct claim across its anchors. */
        PresenceKey *authorized=NULL;
        size_t nauthorized=0;
        /* Endpoint scans with a known opposite or middle already have a
         * second selective condition. Otherwise the scoped set may be the
         * smaller side. The same visitor rechecks all packed predicates. */
        if (predicate_first) {
            if (projection.size)
                lp_pg_indexed_keys_tiers(paths,column,projection.keys,projection.size,gin_min_floor,gin_max_ceil,claim_from_scope,read);
            pfree(projection.keys);
            table_close(paths,NoLock);
            rank_claim_window(read,false);
        }else if (read->has_scope && read->each && read->endpoint && !read->opposite && !read->include &&
            lp_pg_scope_candidates(paths,lp_idmap_keys(read->wanted),(int)n,read->witnesses,
                                   read->nwitnesses,&authorized,&nauthorized)) {
            lp_pg_indexed_keys_tiers(paths,column,authorized,nauthorized,gin_min_floor,gin_max_ceil,claim_from_scope,read);
            pfree(authorized);
            table_close(paths,NoLock);
            rank_claim_window(read,false);
        }else if(can_defer && (!read->each || n==1)){
            read->defer_path=true;
            lp_pg_gin_scan_container_rows(paths,column,read->wanted,7,read->required,true,
                0,NULL,read->bits,false,0,gin_min_floor,gin_max_ceil,claim_nominate,read);
            table_close(paths,NoLock);
            rank_claim_window(read,true);
            size_t nwin=lp_idmap_count(read->parents);
            if(nwin>0)
                lp_pg_lookup_paths(lp_idmap_keys(read->parents),nwin,false,claim_fill_path,read);
            read->defer_path=false;
            rank_claim_window(read,false);
        }else{
            /* Endpoints also occur on non-claim paths. Intersect the mask
             * before heap access and recheck the visible carrier below. */
            lp_pg_gin_scan_container_rows(paths,column,read->wanted,read->each?3:7,read->required,true,
                read->endpoint,read->opposite,read->bits,false,0,gin_min_floor,gin_max_ceil,claim_nominate,read);
            table_close(paths,NoLock);
            rank_claim_window(read,false);
        }
        MemoryContextDelete(read->tuple_context);read->tuple_context=NULL;
    }PG_FINALLY();{if(read->tuple_context)MemoryContextDelete(read->tuple_context);lp_idmap_free(read->wanted);lp_idmap_free(read->parents);lp_idmap_free(read->required);lp_idmap_free(read->opposite);lp_idmap_free(read->refused);}PG_END_TRY();
    pfree(read->links);
}
/* Both endpoints share one ordered edge stream for each origin. */
void lp_pg_ranked_edges(const lp_id *ids, int count, int64 prefix, const PgEdgeQuery *q,
                        lp_pg_claim_visit visit, void *ctx)
{
    if (!count || (q->scoped && !q->nwitnesses) || (q->middle && !q->nmiddle)) return;
    lp_mask256 bits = lp_pg_gin_low_mask(lp_pg_kind_mask(LP_KIND_CLAIM));
    if (q->has_req_mask) {
        for (int w = 0; w < LP_MASK256_WORDS; w++) bits.w[w] |= q->req_mask.w[w];
    }
    ClaimRead read={
        .each=true,.limit=(uint64)prefix,.endpoint=q->directed?1:3,.arity=q->strand?0:3,
        .strand=q->strand,.exclude_target=q->exclude_target,.emit_routes=q->emit_routes,
        .frontier=q->frontier,
        .bits=bits,.forbid_bits=q->forbid_mask,.has_forbid_mask=q->has_forbid_mask,
        .has_min_tier=q->has_min_tier,.min_tier=q->min_tier,
        .has_max_tier=q->has_max_tier,.max_tier=q->max_tier,
        .rank_edges=true,.distinct_peers=q->distinct_peers,.k=q->k,.per_hop=q->per_hop,
        .has_scope=q->scoped,.witnesses=q->witnesses,.nwitnesses=q->nwitnesses,.idarr=q->idarr,
        .refuse=(lp_id *)q->refuse,.nrefuse=q->nrefuse,.include=(lp_id *)q->middle,.ninclude=q->nmiddle,
        .visit=visit,.visit_context=ctx
    };
    run_claims_query(&read,ids,count,NULL,0);
}

void lp_pg_claim_windows(const lp_id *ids,int count,int16 endpoint,
                         const lp_id *middle,int nmiddle,int64 arity,
                         lp_pg_claim_visit visit,void *ctx)
{
    if(count<=0 || (middle && !nmiddle))return;
    if(endpoint<0 || endpoint>3 || arity<0 || nmiddle<0 || (!middle && nmiddle))
        ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),errmsg("Invalid claim window selector")));
    ClaimRead read={.each=true,.stream=true,.limit=UINT64_MAX,
        .endpoint=endpoint,.arity=arity,.include=(lp_id *)middle,.ninclude=nmiddle,
        .bits=lp_pg_gin_low_mask(lp_pg_kind_mask(LP_KIND_CLAIM)),
        .visit=visit,.visit_context=ctx};
    run_claims_query(&read,ids,count,NULL,0);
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
        .each=true,.limit=fan<0?UINT64_MAX:(uint64)fan,.endpoint=endpoint,.arity=arity,.bits=lp_pg_gin_low_mask(bits),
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
void lp_pg_claims_each_bounded_direct(const lp_id *ids,int count,int64 fan,lp_mask bits,
                                      const lp_id *refuse,int nrefuse,int16 endpoint,
                                      const lp_id *include,int ninclude,int64 arity,
                                      const lp_id *opposite,int nopposite,
                                      int16 min_tier,int16 max_tier,
                                      lp_pg_claim_visit visit,void *context)
{
    if(count<=0 || !visit)return;
    if(endpoint<0 || endpoint>3)
        ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),errmsg("Native claim endpoint must be 0 (any), 1 (first), 2 (last) or 3 (either)")));
    if(arity<0)
        ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),errmsg("Native claim arity must be zero or positive")));
    if(opposite && nopposite==0)return;
    if(include && ninclude==0)return;
    if(opposite && endpoint!=1 && endpoint!=2)
        ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),errmsg("Native opposite endpoint requires first or last endpoint selection")));
    ClaimRead read={
        .each=true,.limit=fan<0?UINT64_MAX:(uint64)fan,.endpoint=endpoint,.arity=arity,.bits=lp_pg_gin_low_mask(bits),
        .has_min_tier=(min_tier>0),.min_tier=min_tier,.has_max_tier=(max_tier>0),.max_tier=max_tier,
        .refuse=(lp_id *)refuse,.nrefuse=nrefuse,.include=(lp_id *)include,.ninclude=ninclude,
        .visit=visit,.visit_context=context
    };
    run_claims_query(&read,ids,count,opposite,nopposite);
}
/* First prove that an origin can reach the goal in this snapshot.
 * Then rank its ordinary competitors. Keep ordinals through compaction,
 * including duplicate origins. Neither phase serializes intermediate rows. */
static void mark_goal_origin(const PgClaimHit *hit,void *ctx)
{
    bool *eligible=ctx;
    eligible[hit->i-1]=true;
}

static void goal_claims(ClaimRead *read,lp_id *ids,int count,const lp_id *goals,int ngoals)
{
    if (!goals || !ngoals || !count) return;
    bool *eligible=palloc0_array(bool,count);
    int *origins=palloc_array(int,count);
    ClaimRead qualify=*read;
    qualify.endpoint=3;
    qualify.limit=1;
    qualify.visit=mark_goal_origin;
    qualify.visit_context=eligible;
    run_claims_query(&qualify,ids,count,goals,ngoals);
    int keep=0;
    for (int i=0;i<count;i++) {
        if (!eligible[i]) continue;
        ids[keep]=ids[i];
        origins[keep++]=i;
    }
    if (keep) {
        read->original=origins;
        run_claims_query(read,ids,keep,NULL,0);
    }
    pfree(origins);pfree(eligible);
}

static Datum read_claims(FunctionCallInfo fcinfo,bool each,bool goal)
{
    ClaimRead read={.output.fcinfo=fcinfo,.each=each,.limit=UINT64_MAX};
    read.output.output=set_begin(fcinfo,goal?"laplace_claims_each_to_goal":each?"laplace_claims_each":"laplace_claims",&read.output.descriptor);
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
    lp_pg_gin_read_mask_bits(PG_GETARG_ARRAYTYPE_P(2),&read.bits);
    if (PG_NARGS()==12) {
        read.has_min_tier=!PG_ARGISNULL(9);
        read.has_max_tier=!PG_ARGISNULL(10);
        read.min_tier=read.has_min_tier?PG_GETARG_INT16(9):0;
        read.max_tier=read.has_max_tier?PG_GETARG_INT16(10):PG_INT16_MAX;
        if(read.min_tier<0 || read.max_tier<read.min_tier)
            ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),errmsg("laplace_claims_each: invalid tier range")));
        read.has_forbid_mask=!PG_ARGISNULL(11);
        if(read.has_forbid_mask)lp_pg_gin_read_mask_bits(PG_GETARG_ARRAYTYPE_P(11),&read.forbid_bits);
    }
    int count;lp_id *ids=ids_of(PG_GETARG_ARRAYTYPE_P(0),&count);
    read.refuse=ids_of(PG_GETARG_ARRAYTYPE_P(3),&read.nrefuse);
    if(!count){pfree(ids);pfree(read.refuse);if(scope_ids)pfree(scope_ids);return (Datum)0;}
    if(PG_NARGS()>5 && !PG_ARGISNULL(5)){
        read.include=ids_of(PG_GETARG_ARRAYTYPE_P(5),&read.ninclude);
        if(!read.ninclude){pfree(ids);if(read.refuse)pfree(read.refuse);pfree(read.include);if(scope_ids)pfree(scope_ids);return (Datum)0;}
    }
    lp_id *opposite=NULL;int nopposite=0;
    if(PG_NARGS()>7 && !PG_ARGISNULL(7)){
        if(read.endpoint!=1 && read.endpoint!=2 && !(PG_NARGS()==12 && read.endpoint==3))
            ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),errmsg("Native opposite endpoint requires first or last endpoint selection")));
        opposite=ids_of(PG_GETARG_ARRAYTYPE_P(7),&nopposite);
        if(!nopposite){pfree(ids);if(read.refuse)pfree(read.refuse);if(read.include)pfree(read.include);pfree(opposite);if(scope_ids)pfree(scope_ids);return (Datum)0;}
    }
    if (goal) goal_claims(&read,ids,count,opposite,nopposite);
    else run_claims_query(&read,ids,count,opposite,nopposite);
    pfree(ids);if(read.refuse)pfree(read.refuse);if(read.include)pfree(read.include);if(opposite)pfree(opposite);if(scope_ids)pfree(scope_ids);return (Datum)0;
}
PG_FUNCTION_INFO_V1(laplace_claims);
Datum laplace_claims(PG_FUNCTION_ARGS){return read_claims(fcinfo,false,false);}
PG_FUNCTION_INFO_V1(laplace_claims_each);
Datum laplace_claims_each(PG_FUNCTION_ARGS){return read_claims(fcinfo,true,false);}
PG_FUNCTION_INFO_V1(laplace_claims_each_to_goal);
Datum laplace_claims_each_to_goal(PG_FUNCTION_ARGS){return read_claims(fcinfo,true,true);}

void lp_pg_scan_claims_by_mask(lp_mask256 required, lp_pg_path_visit visit, void *context)
{
    if (!visit) return;
    if (GinFuzzySearchLimit)
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
            errmsg("Native containment requires exact GIN search (gin_fuzzy_search_limit=0)")));

    Datum mask_values[LP_MASK256_BITS];
    int nbits = lp_pg_mask256_keys(&required, mask_values);
    if (!nbits) return;
    ArrayType *mask_keys = construct_array(mask_values, nbits, INT2OID, 2, true, TYPALIGN_SHORT);

    const Oid *parts = NULL;
    int nparts = lp_pg_canonical_partitions("physicality", &parts, NULL, NULL, NULL);
    Snapshot snapshot = GetActiveSnapshot();
    MemoryContext scratch = AllocSetContextCreate(CurrentMemoryContext, "Native mask scan tuple", ALLOCSET_SMALL_SIZES);
    Size bm_mem = (Size)work_mem * 1024;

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
                        if (!m_null && lp_pg_gin_mask_matches(d_mask,&required)) {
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
                    if (!m_null && lp_pg_gin_mask_matches(d_mask,&required)) {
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

/* Unordered candidates share the sequence reader's exact posting
 * counts. They need neither span pairs nor attestation lookups. */
static void posting_stats(const lp_id *ids, int count, PgSalience *out, bool normalize, bool peers)
{
    if (count <= 0 || !out) return;
    memset(out, 0, sizeof(PgSalience) * (size_t)count);

    /* Peers are distinct by construction and have at least one visible
     * path in this snapshot. They do not consume the tier projection or
     * need the absent-and-unknown adjustment. */
    const lp_tier0_record *t0 = normalize && !peers ? lp_pg_tier0() : NULL;
    int16 *tiers = normalize && !peers ? palloc(sizeof(int16) * (size_t)count) : NULL;
    if (tiers) lp_pg_lookup_entity_tiers(ids, (size_t)count, tiers);

    int *id_to_u = peers ? NULL : palloc(sizeof(int) * (size_t)count);
    lp_idmap *umap = peers ? NULL : lp_idmap_sized(sizeof(int));
    int nu = peers ? count : 0;
    for (int i = 0; !peers && i < count; i++) {
        CHECK_FOR_INTERRUPTS();
        if (tiers) {
            if (tiers[i] < 0 && lp_tier0_codepoint(t0, &ids[i]) >= 0) tiers[i] = 0;
            out[i].tier = tiers[i];
        }
        bool fresh = false;
        size_t at = lp_idmap_put(umap, &ids[i], &fresh);
        int *slot = lp_idmap_at(umap, at);
        if (fresh) *slot = nu++;
        id_to_u[i] = *slot;
    }

    const lp_id *u_ids = peers ? ids : lp_idmap_keys(umap);
    int64 *df = palloc0(sizeof(int64) * (size_t)nu);
    int64 total = 0;

    Oid phys_oid = lp_pg_relation("physicality");
    const char *selected[] = {"entity", "path"}, *column;
    Relation phys_parent = lp_pg_read_parent(phys_oid, &column, selected, 2);
    total=lp_pg_member_counts(phys_oid,u_ids,nu,df,NULL,0,NULL,NULL,0);
    table_close(phys_parent, NoLock);

    for (int u = 0; u < nu; u++) {
        CHECK_FOR_INTERRUPTS();
        if (total < df[u]) total = df[u];
    }

    double *raw = normalize ? palloc0(sizeof(double) * (size_t)count) : NULL;
    double raw_sum = 0.0;
    for (int i = 0; i < count; i++) {
        CHECK_FOR_INTERRUPTS();
        int u = peers ? i : id_to_u[i];
        out[i].df = df[u];
        out[i].total = total;
        out[i].info_bits = -log2((double)(df[u] + 1) / (double)(total + 1));
        if (!normalize) continue;
        out[i].span_lift = 0.0;
        out[i].loss_contrast = 0.0;
        out[i].loss_present = false;
        double inv_df = 1.0 / sqrt((double)(df[u] + 1));
        if (tiers && tiers[i] < 0 && df[u] == 0) inv_df *= 0.25;
        raw[i] = inv_df;
        raw_sum += inv_df;
    }
    if (raw_sum > 0.0) {
        for (int i = 0; i < count; i++) {
            CHECK_FOR_INTERRUPTS();
            out[i].salience = raw[i] / raw_sum;
        }
    }

    if (raw) pfree(raw);
    pfree(df);
    if (umap) lp_idmap_free(umap);
    if (id_to_u) pfree(id_to_u);
    if (tiers) pfree(tiers);
}

void lp_pg_posting_counts(const lp_id *ids, int count, PgSalience *out)
{
    posting_stats(ids,count,out,false,false);
}

void lp_pg_salience_df(const lp_id *ids, int count, PgSalience *out)
{
    posting_stats(ids, count, out, true, false);
}

void lp_pg_peer_salience(const lp_idmap *peers, PgSalience *out)
{
    posting_stats(lp_idmap_keys(peers), (int)lp_idmap_count(peers), out, true, true);
}

/* Membership information and intrinsic masks do not need coordinate,
 * Hilbert, or physical tier reads. Scoped clients request no global masks. */
PG_FUNCTION_INFO_V1(laplace_posting_stats);
Datum laplace_posting_stats(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_posting_stats", &td);
    int n = 0;
    lp_id *ids = ids_of(PG_GETARG_ARRAYTYPE_P(0), &n);
    bool masks = PG_GETARG_BOOL(1), counts = PG_GETARG_BOOL(2);
    if (!masks && !counts)
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("request masks, posting counts, or both")));
    PgSalience *stats = counts && n ? palloc(sizeof(*stats) * (size_t)n) : NULL;
    lp_idmap *meta = masks ? lp_idmap_sized(sizeof(PgEntityMeta)) : NULL;
    if (meta) lp_pg_lookup_entity_masks(ids, (size_t)n, meta);
    if (stats) lp_pg_posting_counts(ids,n,stats);
    for (int i = 0; i < n; i++) {
        const PgEntityMeta *m = meta ? lp_idmap_lookup(meta, ids + i) : NULL;
        bool nulls[5] = {false, !m || !m->present, !counts, !counts, !counts};
        Datum row[5] = {Int32GetDatum(i + 1), 0, 0, 0, 0};
        if (!nulls[1]) row[1] = Int64GetDatum(m->mask);
        if (stats) {
            row[2] = Int64GetDatum(stats[i].df);
            row[3] = Int64GetDatum(stats[i].total);
            row[4] = Float8GetDatum(stats[i].info_bits);
        }
        set_put(fcinfo, ts, td, row, nulls);
    }
    if (meta) lp_idmap_free(meta);
    if (stats) pfree(stats);
    pfree(ids);
    PG_RETURN_NULL();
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
        Relation index = lp_pg_gin_container_index(table, a_path, array_type, 7, NIL, &index_col, &operation, NULL, NULL, NULL, NULL);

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
                                ScopedGeo geo=geo_of(path);
                                if (!lp_path_holds(geo.p,&ids[i],1,true)) { ExecClearTuple(slot); continue; }
                                Datum mask = slot_getattr(slot,get_attnum(part_oid,"mask"),&missing);
                                if (missing) elog(ERROR,"Missing holder mask");
                                int16 tier = DatumGetInt16(slot_getattr(slot,get_attnum(part_oid,"tier"),&missing));
                                PgHolderHit hit={.ordinal=(int64)i+1,.entity=*(const lp_id *)DatumGetPointer(de),
                                    .path=path,.tier=tier,.kind=(int16)(lp_pg_phys_mask_w0(mask)&1),.form=lp_pg_phys_mask256(mask)};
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
