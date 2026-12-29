/* Joint reader for client-resolved names and the compatibility text entry
 * point. Only the bounded, fully eligible prefix survives a transfer. */
#include "read_ops_names.h"
#include "gist4d_select.h"

void lp_pg_browse_merge(BrowsePage *page, BrowsePage *pending,
                              const BrowseFilter *filter, size_t need,
                              lp_idmap *standings, int64 *total, bool resolve_tiers)
{
    size_t n = pending->n;
    if (!n) return;
    lp_id *ids = palloc_array(lp_id, n);
    int16 *tiers = palloc_array(int16, n);
    for (size_t i = 0; i < n; i++) ids[i] = pending->v[i].id;
    if (resolve_tiers) lp_pg_lookup_entity_tiers(ids, n, tiers);
    else for (size_t i=0;i<n;i++) tiers[i]=pending->v[i].tier;
    size_t keep = 0;
    size_t *keep_idx = palloc_array(size_t, n);
    for (size_t i = 0; i < n; i++) {
        int16 t = Max(tiers[i], 0);
        if (!browse_tier_ok(filter, t)) continue;
        ids[keep] = pending->v[i].id;
        keep_idx[keep++] = i;
    }
    if (keep) {
        lp_idmap_clear(standings);
        lp_pg_lookup_standings(ids, keep, standings);
        for (size_t k = 0; k < keep; k++) {
            size_t i = keep_idx[k];
            BrowseCand bc = pending->v[i];
            bc.tier = Max(tiers[i], 0);
            (*total)++;
            const PgStandingEntry *se = lp_idmap_lookup(standings, &bc.id);
            if (se && se->present) {
                bc.has_standing = true;
                bc.rating = se->rating;
                bc.deviation = se->deviation;
                bc.volatility = se->volatility;
                bc.confidence = lp_pg_ro_standing_confidence(se->rating, se->deviation);
                bc.matches = se->matches;
            }
            lp_push(page, bc);
        }
    }
    pfree(keep_idx); pfree(tiers); pfree(ids);
    pending->n = 0;
    if (page->n > 1) lp_sort(page->v, page->n, sizeof(BrowseCand), cmp_browse_cand);
    page->n = Min(page->n, need);
}

typedef struct {
    lp_idmap *seeds, *meta, *standings;
    const BrowseFilter *filter;
    const int64 *range;
    size_t width, need;
    BrowsePage pending, *page;
    int64 *total;
    MemoryContext owner;
} NameScan;

static void flush_names(NameScan *q, bool holders)
{
    size_t n=q->pending.n;
    if (!n) return;
    CHECK_FOR_INTERRUPTS();
    MemoryContext saved=MemoryContextSwitchTo(q->owner);
    const BrowseFilter *f=q->filter;
    /* A holder already supplied its tier and full mask. Never search all
     * physicality partitions again for each hit in that stream. */
    bool check_range=q->range && lp_idmap_count(q->seeds)>0;
    if (!holders || f->has_mask || check_range) {
        lp_id *ids=palloc_array(lp_id,n);
        int16 *tiers=palloc_array(int16,n);
        for (size_t i=0;i<n;i++) ids[i]=q->pending.v[i].id;
        lp_idmap_clear(q->meta);
        lp_pg_lookup_entity_form(ids,n,q->meta,!holders,check_range);
        size_t k=0;
        for (size_t i=0;i<n;i++) {
            BrowseCand row=q->pending.v[i];
            const PgEntityMeta *m=lp_idmap_lookup(q->meta,&row.id);
            if (!m || !m->present) {
                if (holders || check_range || f->has_mask || lp_tier0_codepoint(lp_pg_tier0(),&row.id)<0) continue;
                row.tier=0;
            } else {
                if (!holders) row.tier=Max(m->tier,0);
                row.mask=m->mask;
                if (check_range && (m->hilbert<q->range[0] || m->hilbert>q->range[1])) continue;
            }
            if (!browse_tier_ok(f,row.tier) || !browse_mask_ok(f,row.mask)) continue;
            ids[k]=row.id;
            tiers[k]=row.tier;
            q->pending.v[k++]=row;
        }
        q->pending.n=k;
        if (!holders && f->filter_path && k) {
            lp_mask256 *masks=palloc_array(lp_mask256,k);
            bool *found=palloc_array(bool,k);
            lp_pg_read_path_masks(ids,tiers,k,masks,found);
            q->pending.n=0;
            for (size_t i=0;i<k;i++) {
                if (!found[i]) continue;
                bool ok=true;
                for (size_t j=0;j<lengthof(f->required.w);j++)
                    if ((masks[i].w[j]&f->required.w[j])!=f->required.w[j]) ok=false;
                if (ok) q->pending.v[q->pending.n++]=q->pending.v[i];
            }
            pfree(masks);pfree(found);
        }
        pfree(tiers);pfree(ids);
    }
    lp_pg_browse_merge(q->page,&q->pending,f,q->need,q->standings,q->total,false);
    MemoryContextSwitchTo(saved);
}

static void indexed_name(const lp_id *id, void *arg)
{
    NameScan *q=arg;
    BrowseCand c={.id=*id,.matched=*id,.match_kind=BROWSE_KIND_ENTITY};
    lp_push(&q->pending,c);
    if (q->pending.n==q->width) flush_names(q,false);
}

static void containing_name(const PgHolderHit *hit, void *arg)
{
    NameScan *q=arg;
    if (hit->hub || !hit->path) elog(ERROR,"Incomplete name holder stream");
    if (!browse_tier_ok(q->filter,hit->tier) || lp_idmap_find(q->seeds,&hit->entity)>=0) return;
    ScopedGeo g=geo_of(hit->path);
    /* The first matching vertex identifies the witness to containment.
     * A prefix must begin at ordinal one with an exact or variant key. */
    for (size_t j=0;j<g.p.n;j++) {
        lp_id part=lp_path_id(g.p,j);
        const BrowseCand *seed=lp_idmap_lookup(q->seeds,&part);
        if (!seed) continue;
        bool prefix=!j && seed->match_kind<=BROWSE_KIND_CASE_VARIANT;
        BrowseCand c={.id=hit->entity,.tier=hit->tier,.matched=part,
            .match_kind=prefix?BROWSE_KIND_PREFIX:BROWSE_KIND_MEMBER};
        lp_push(&q->pending,c);
        if (q->pending.n==q->width) flush_names(q,true);
        return;
    }
    elog(ERROR,"Indexed name holder missing its nominated vertex");
}

void lp_pg_browse_names(lp_idmap *seeds, const BrowseFilter *filter, bool discover,
                        const int64 *range, size_t need, BrowsePage *page, int64 *total)
{
    size_t n=lp_idmap_count(seeds);
    if (n>INT_MAX) elog(ERROR,"Too many name keys");
    NameScan q={.seeds=seeds,.filter=filter,.range=range,.need=need,.page=page,.total=total,
        .width=Min(frontier_window_ids(),Max((size_t)BLCKSZ/sizeof(lp_id),need)),
        .meta=lp_idmap_sized(sizeof(PgEntityMeta)),.standings=lp_idmap_sized(sizeof(PgStandingEntry)),
        .owner=CurrentMemoryContext};
    PG_TRY(); {
        lp_vec_reserve(&q.pending,q.width);
        bool atoms_only=filter->has_tiers && !filter->max_tier_filter;
        if (!n && range) lp_pg_hilbert_range(range[0],range[1],atoms_only,indexed_name,&q);
        bool salience=false;
        for (size_t i=0;i<n;i++)
            if (((BrowseCand *)lp_idmap_at(seeds,i))->match_kind==BROWSE_KIND_CONSTITUENT) salience=true;
        PgSalience *sal=NULL;
        if (salience) {
            sal=palloc0_array(PgSalience,n);
            lp_pg_salience_df(lp_idmap_keys(seeds),(int)n,sal);
        }
        for (size_t i=0;i<n;i++) {
            BrowseCand row=*(BrowseCand *)lp_idmap_at(seeds,i);
            row.matched=row.id;
            if (row.match_kind==BROWSE_KIND_CONSTITUENT) row.sal_score=sal[i].salience;
            lp_push(&q.pending,row);
            if (q.pending.n==q.width) flush_names(&q,false);
        }
        if (sal) pfree(sal);
        flush_names(&q,false);
        if (discover && n && !atoms_only) {
            int16 floor=-1,ceil=-1;
            if (filter->has_tiers) {
                for (int t=0;t<256;t++) if (filter->want_tier[t]) { floor=(int16)(t-1);break; }
                ceil=filter->max_tier_filter;
            }
            lp_pg_holders_masked_direct(lp_idmap_keys(seeds),(int)n,NULL,0,false,floor,ceil,-1,3,
                filter->filter_path?&filter->required:NULL,NULL,0,containing_name,&q);
            flush_names(&q,true);
        }
    } PG_FINALLY(); {
        lp_vec_free(&q.pending);
        lp_idmap_free(q.meta);
        lp_idmap_free(q.standings);
    } PG_END_TRY();
}

static void seed_names(lp_idmap *seeds, ArrayType *arr, int kind)
{
    int n;
    lp_id *ids=ids_of(arr,&n);
    for (int i=0;i<n;i++) {
        bool fresh;
        BrowseCand *row=lp_idmap_get(seeds,ids+i,&fresh);
        if (fresh) *row=(BrowseCand){.id=ids[i],.match_kind=kind};
    }
    pfree(ids);
}

static void emit_names(FunctionCallInfo fcinfo, Tuplestorestate *ts, TupleDesc td,
                       BrowseCand *rows, size_t n, int64 total, int32 cap)
{
    lp_id *ids=palloc_array(lp_id,n);
    int16 *tiers=palloc_array(int16,n);
    lp_mask256 *masks=palloc_array(lp_mask256,n);
    bool *found=palloc_array(bool,n);
    for (size_t i=0;i<n;i++) { ids[i]=rows[i].id;tiers[i]=rows[i].tier; }
    lp_pg_read_path_masks(ids,tiers,n,masks,found);
    lp_idmap *meta=lp_idmap_sized(sizeof(PgEntityMeta));
    PG_TRY(); {
        lp_pg_lookup_entity_masks(ids,n,meta);
        for (size_t i=0;i<n;i++) {
            BrowseCand *c=rows+i;
            const PgEntityMeta *m=lp_idmap_lookup(meta,ids+i);
            Datum v[]={PointerGetDatum(&c->id),PointerGetDatum(&c->matched),Int16GetDatum(c->tier),
                Int64GetDatum(m?m->mask:0),PointerGetDatum(masks+i),Int16GetDatum((int16)c->match_kind),
                Float8GetDatum(c->rating),Float8GetDatum(c->deviation),Float8GetDatum(c->volatility),
                Float8GetDatum(c->confidence),Int64GetDatum(c->matches),Int64GetDatum(total),BoolGetDatum(cap>0 && total>cap)};
            bool nulls[lengthof(v)]={false};
            nulls[3]=!m || !m->present;
            nulls[4]=!found[i];
            nulls[6]=nulls[7]=nulls[8]=nulls[9]=!c->has_standing;
            set_put(fcinfo,ts,td,v,nulls);
        }
    } PG_FINALLY(); { lp_idmap_free(meta); } PG_END_TRY();
}

PG_FUNCTION_INFO_V1(laplace_name_handles);
Datum laplace_name_handles(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *ts=set_begin(fcinfo,"laplace_name_handles",&td);
    if (PG_ARGISNULL(3) || PG_ARGISNULL(4) || PG_ARGISNULL(5) || PG_ARGISNULL(8))
        ereport(ERROR,(errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),errmsg("Missing name query controls")));
    int32 lim=PG_GETARG_INT32(3), off=PG_GETARG_INT32(4), cap=PG_GETARG_INT32(5);
    bool discover=PG_GETARG_BOOL(8);
    int64 range[2]={0};
    if (lim<0 || off<0 || cap<0 || (!cap && !discover) || PG_ARGISNULL(10)!=PG_ARGISNULL(11))
        ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),errmsg("Invalid name query bounds")));
    if (!PG_ARGISNULL(10)) {
        range[0]=PG_GETARG_INT64(10);range[1]=PG_GETARG_INT64(11);
        if (range[0]>range[1]) ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),errmsg("Reversed Hilbert range")));
    }
    BrowseFilter filter;
    if (!lp_pg_browse_filter(fcinfo,&filter)) PG_RETURN_NULL();
    if (!PG_ARGISNULL(9)) { filter.required=lp_pg_phys_mask256(PG_GETARG_DATUM(9));filter.filter_path=true; }
    lp_idmap *seeds=lp_idmap_sized(sizeof(BrowseCand));
    BrowsePage page={0};
    int64 total=0;
    PG_TRY(); {
        if (!PG_ARGISNULL(2)) {
            const lp_id *root=(const lp_id *)PG_GETARG_POINTER(2);
            BrowseCand *c=lp_idmap_get(seeds,root,NULL);
            *c=(BrowseCand){.id=*root,.match_kind=BROWSE_KIND_EXACT};
        }
        if (!PG_ARGISNULL(6)) seed_names(seeds,PG_GETARG_ARRAYTYPE_P(6),BROWSE_KIND_CASE_VARIANT);
        if (!PG_ARGISNULL(7)) seed_names(seeds,PG_GETARG_ARRAYTYPE_P(7),BROWSE_KIND_CONSTITUENT);
        /* Discovery can page the whole qualified union (capacity zero).
         * Count-only and exhausted pages need no retained prefix. */
        size_t need=lim && (!cap || off<cap) ? (size_t)lim+off : 0;
        if (cap && need>(size_t)cap) need=(size_t)cap;
        lp_pg_browse_names(seeds,&filter,discover,PG_ARGISNULL(10)?NULL:range,need,&page,&total);
        if ((size_t)off<page.n) emit_names(fcinfo,ts,td,page.v+off,page.n-off,total,cap);
        else if (total) {
            /* No selected identity. Publish the aggregate in the same
             * snapshot without fabricating a hit or issuing a second scan. */
            Datum v[13]={0};
            bool nulls[13];
            memset(nulls,true,sizeof nulls);
            v[11]=Int64GetDatum(total); nulls[11]=false;
            v[12]=BoolGetDatum(cap>0 && total>cap); nulls[12]=false;
            set_put(fcinfo,ts,td,v,nulls);
        }
    } PG_FINALLY(); {
        lp_vec_free(&page);
        lp_idmap_free(seeds);
    } PG_END_TRY();
    PG_RETURN_NULL();
}
