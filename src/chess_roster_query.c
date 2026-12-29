/* A page of played names and registered aliases. Filter before offset,
 * retain the complete games ordering, and return identity only. */
#include "chess_roster_internal.h"
#include "read_ops_names.h"

static size_t roster_select(bool cached, const RosterPlayerVec *all, const BrowseFilter *filter,
                            const int64 *range, size_t off, size_t stop, RosterPlayerVec *page)
{
    size_t n=roster_size(cached,all);
    if (!filter->has_mask && !filter->has_tiers && !filter->filter_path && !range) {
        for (size_t i=off;i<Min(stop,n);i++) lp_push(page,*roster_at(cached,all,i));
        return n;
    }
    /* Each input wave is already in final games and identity order. Ask
     * the common name reader for eligibility of the whole wave. Its
     * standing order cannot displace a better qualified game count. */
    size_t total=0, width=Min(frontier_window_ids(),(size_t)LP_PG_GIN_RANGE_IDS);
    lp_idmap *seeds=lp_idmap_sized(sizeof(BrowseCand));
    lp_idmap *eligible=lp_idmap_new();
    BrowsePage hits={0};
    PG_TRY(); {
        for (size_t start=0;start<n;start+=width) {
            CHECK_FOR_INTERRUPTS();
            size_t end=Min(n,start+width);
            lp_idmap_clear(seeds);
            lp_idmap_clear(eligible);
            hits.n=0;
            for (size_t i=start;i<end;i++) {
                lp_id id=roster_at(cached,all,i)->name;
                BrowseCand *c=lp_idmap_get(seeds,&id,NULL);
                *c=(BrowseCand){.id=id,.match_kind=BROWSE_KIND_EXACT};
            }
            int64 count=0;
            lp_pg_browse_names(seeds,filter,false,range,end-start,&hits,&count);
            if ((int64)hits.n!=count) elog(ERROR,"Incomplete player name eligibility");
            for (size_t i=0;i<hits.n;i++) lp_idmap_put(eligible,&hits.v[i].id,NULL);
            for (size_t i=start;i<end;i++) {
                const RosterPlayer *p=roster_at(cached,all,i);
                if (lp_idmap_find(eligible,&p->name)<0) continue;
                if (total>=off && total<stop) lp_push(page,*p);
                total++;
            }
        }
    } PG_FINALLY(); {
        lp_vec_free(&hits);
        lp_idmap_free(eligible);
        lp_idmap_free(seeds);
    } PG_END_TRY();
    return total;
}

PG_FUNCTION_INFO_V1(laplace_chess_player_handles);
Datum laplace_chess_player_handles(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *ts=set_begin(fcinfo,"laplace_chess_players",&td);
    if (PG_ARGISNULL(3) || PG_ARGISNULL(4) || PG_ARGISNULL(5))
        ereport(ERROR,(errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),errmsg("Missing player page arguments")));
    int32 lim=PG_GETARG_INT32(3), off=PG_GETARG_INT32(4), cap=PG_GETARG_INT32(5);
    if (lim<1 || off<0 || cap<1 || PG_ARGISNULL(8)!=PG_ARGISNULL(9))
        ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),errmsg("Invalid player bounds")));
    int64 range[2]={0};
    if (!PG_ARGISNULL(8)) {
        range[0]=PG_GETARG_INT64(8);range[1]=PG_GETARG_INT64(9);
        if (range[0]>range[1]) ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),errmsg("Reversed Hilbert range")));
    }
    if (GinFuzzySearchLimit)
        ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),errmsg("Player lookup requires exact GIN postings")));
    BrowseFilter filter;
    if (!lp_pg_browse_filter(fcinfo,&filter) || off>=cap) PG_RETURN_NULL();
    if (!PG_ARGISNULL(7)) {filter.required=lp_pg_phys_mask256(PG_GETARG_DATUM(7));filter.filter_path=true;}
    int n=0;
    lp_id *keys=PG_ARGISNULL(2)?NULL:ids_of(PG_GETARG_ARRAYTYPE_P(2),&n);
    const lp_id *node=PG_ARGISNULL(6)?NULL:(const lp_id *)PG_GETARG_POINTER(6);
    if (keys && !n && !node) PG_RETURN_NULL();
    RosterConsts rc;
    roster_consts_init(&rc);
    if (node && !rc.has_fide_lex) elog(ERROR,"FIDE identities are unavailable");
    RosterPlayerVec roster={0}, page={0};
    lp_idmap *by_name=lp_idmap_sized(sizeof(int));
    PG_TRY(); {
        bool cached=false;
        if (keys || node) roster_match_keys(fcinfo->flinfo->fn_oid,&rc,keys,n,node,by_name,&roster,NULL,0,NULL);
        else cached=roster_unfiltered(fcinfo->flinfo->fn_oid,&rc,by_name,&roster);
        if (roster.n>1) lp_sort(roster.v,roster.n,sizeof(RosterPlayer),cmp_roster_player);
        size_t stop=Min((size_t)cap,(size_t)lim+off);
        size_t total=roster_select(cached,&roster,&filter,PG_ARGISNULL(8)?NULL:range,off,stop,&page);
        if (page.n) {
            lp_id *shown=palloc_array(lp_id,page.n);
            PageFideLink *links=palloc0_array(PageFideLink,page.n);
            for (size_t i=0;i<page.n;i++) shown[i]=page.v[i].name;
            roster_page_links(&rc,shown,page.n,NULL,CurrentMemoryContext,links);
            for (size_t i=0;i<page.n;i++) {
                PageFideLink *link=links+i;
                Datum v[]={PointerGetDatum(shown+i),Int64GetDatum(page.v[i].games),
                    BoolGetDatum(page.v[i].has_fide || link->has_fide),
                    PointerGetDatum(&link->fnode),PointerGetDatum(&link->digits_id),
                    PointerGetDatum(&link->title_id),Int64GetDatum((int64)total),BoolGetDatum(total>(size_t)cap)};
                bool nulls[lengthof(v)]={false};
                nulls[3]=nulls[4]=!link->has_fide;
                nulls[5]=!link->has_fide || !link->title;
                set_put(fcinfo,ts,td,v,nulls);
            }
        }
    } PG_FINALLY(); {
        lp_idmap_free(by_name);
        lp_vec_free(&roster);
        lp_vec_free(&page);
    } PG_END_TRY();
    PG_RETURN_NULL();
}
