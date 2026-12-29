/* The predicate index yields ordered claim runs per partition and predicate.
 * Keep that order. The negative filter can only skip impossible bands; full
 * identities from the visible scan or the same index decide every positive. */
#include "read_ops_internal.h"
#include "storage/buffile.h"

typedef struct {
    lp_id last;
    lp_id *ids;
    uint32 *tags;
    int64 disk;
    size_t count;
} BandPage;

typedef struct {
    size_t start, end;
    uint32 mask;
    PgPredicateRun route;
} BandRun;

/* Test one cache line per requested band before touching any run directory.
 * Independent bytes of the ID select a bit in each word. The band selects
 * the line together with the first word. The exact comparison below always
 * resolves collisions, even if work_mem makes every filter bit positive. */
typedef struct { uint64 lane[sizeof(lp_id)/sizeof(uint16)]; } BandFilter;
StaticAssertDecl(lengthof(((BandFilter *)0)->lane)+sizeof(uint32)<=sizeof(lp_id),
                 "posting filter needs one independent byte per lane");

struct PgBandPostings {
    BandRun *runs;
    BandPage *pages;
    size_t nruns, npages, run_cap, page_cap, free_bytes;
    size_t compacted, rechecks, collisions;
    int64 spilled;
    BufFile *file;
    lp_id *scratch;
    BandFilter *filter;
    uint32 mask;
    lp_idmap *consumed;
    int64 cutoff[sizeof(uint32)*CHAR_BIT];
};

enum { IDS_PER_PAGE = BLCKSZ / sizeof(lp_id) };

PgBandPostings *lp_pg_band_postings(void)
{
    PgBandPostings *s=palloc0_object(PgBandPostings);
    size_t budget=(size_t)work_mem*1024;
    size_t lines=1;
    while (lines<=Min(budget/2,(size_t)MaxAllocSize)/sizeof(BandFilter)/2) lines*=2;
    s->mask=(uint32)(lines-1);
    s->filter=palloc0_array(BandFilter,lines);
    s->free_bytes=budget-lines*sizeof(BandFilter)-BLCKSZ;
    s->scratch=palloc0(BLCKSZ);
    s->consumed=lp_idmap_sized(sizeof(uint32));
    return s;
}

static inline uint32 band_tag(const lp_id *id)
{
    uint32 tag;
    memcpy(&tag,id->b+sizeof(lp_id)-sizeof(tag),sizeof(tag));
    return tag;
}

/* Keep full keys for small sets. Under memory pressure retain a full
 * upper bound and a rejection tag per entry, in original run order.
 * If even those pages cannot fit, retain exact blocks in temporary storage. */
static void flush_page(PgBandPostings *s,BandPage *p)
{
    while (s->free_bytes<BLCKSZ && s->compacted+1<s->npages && !s->file) {
        BandPage *older=s->pages+s->compacted++;
        Assert(older!=p && older->ids && older->ids!=s->scratch);
        older->tags=palloc_array(uint32,older->count);
        for (size_t i=0;i<older->count;i++) older->tags[i]=band_tag(older->ids+i);
        pfree(older->ids);
        older->ids=NULL;
        s->free_bytes+=BLCKSZ-older->count*sizeof(uint32);
    }
    if (s->free_bytes >= BLCKSZ) {
        p->ids=palloc(BLCKSZ);
        memcpy(p->ids,s->scratch,p->count*sizeof(lp_id));
        s->free_bytes-=BLCKSZ;
        return;
    }
    if (!s->file) s->file=BufFileCreateTemp(false);
    p->disk=s->spilled++;
    BufFileWrite(s->file,p->ids,BLCKSZ);
    p->ids=NULL;
}

static inline BandFilter *band_line(PgBandPostings *s,const lp_id *id,uint32 bit)
{
    uint32 head;
    memcpy(&head,id->b,sizeof head);
    return &s->filter[(head^bit)&s->mask];
}

static inline uint64 lane_bit(const lp_id *id,size_t lane)
{
    return UINT64_C(1) << (id->b[sizeof(uint32)+lane] % (sizeof(uint64)*8));
}

void lp_pg_band_append(PgBandPostings *s,const PgPredicateRun *route,const lp_id *id,uint32 mask)
{
    for (uint32 r=mask;r;r&=r-1) {
        BandFilter *line=band_line(s,id,r & -r);
        for (size_t j=0;j<lengthof(line->lane);j++) line->lane[j]|=lane_bit(id,j);
    }
    BandRun *r=s->nruns ? &s->runs[s->nruns-1] : NULL;
    BandPage *p=s->npages ? &s->pages[s->npages-1] : NULL;
    bool start=!r || r->route.index!=route->index || r->route.ordinal!=route->ordinal ||
        r->mask!=mask || memcmp(p->last.b,id->b,sizeof(lp_id))>0;
    if (start) {
        if (s->nruns==s->run_cap) {
            s->run_cap=s->run_cap ? 2*s->run_cap : BLCKSZ/sizeof(BandRun);
            s->runs=s->runs ? repalloc_array(s->runs,BandRun,s->run_cap) : palloc_array(BandRun,s->run_cap);
        }
        r=&s->runs[s->nruns++];
        *r=(BandRun){s->npages,s->npages,mask,*route};
    }
    if (start || p->count==IDS_PER_PAGE) {
        if (p) flush_page(s,p);
        if (s->npages==s->page_cap) {
            s->page_cap=s->page_cap ? 2*s->page_cap : BLCKSZ/sizeof(BandPage);
            s->pages=s->pages ? repalloc_array(s->pages,BandPage,s->page_cap) : palloc_array(BandPage,s->page_cap);
        }
        p=&s->pages[s->npages++];
        *p=(BandPage){.ids=s->scratch};
        r->end=s->npages;
    }
    p->ids[p->count++]=p->last=*id;
}

void lp_pg_band_cutoff(PgBandPostings *s,int band,int64 matches)
{
    Assert(band>=0 && band<(int)lengthof(s->cutoff) && matches>=s->cutoff[band]);
    s->cutoff[band]=matches;
}

uint32 lp_pg_band_member(PgBandPostings *s,const lp_id *id,uint32 wanted,int64 matches)
{
    for (uint32 r=wanted;r;r&=r-1) {
        uint32 bit=r & -r;
        /* Only match-count order installs a positive, strict lower
         * bound. Reject losing keys before spill or heap access. */
        if (matches<=s->cutoff[pg_rightmost_one_pos32(bit)]) {
            wanted &= ~bit;
            continue;
        }
        const BandFilter *line=band_line(s,id,bit);
        for (size_t j=0;j<lengthof(line->lane);j++) {
            if (!(line->lane[j]&lane_bit(id,j))) {
                wanted &= ~bit;
                break;
            }
        }
    }
    if (!wanted) return 0;
    const uint32 *seen=lp_idmap_lookup(s->consumed,id);
    if (seen) wanted &= ~*seen;
    uint32 result=0;
    for (size_t k=0; k<s->nruns && wanted; k++) {
        BandRun *r=s->runs+k;
        if (!(r->mask & wanted)) continue;
        size_t lo=r->start,hi=r->end;
        while (lo<hi) {
            size_t m=lo+(hi-lo)/2;
            if (memcmp(s->pages[m].last.b,id->b,sizeof(lp_id))<0) lo=m+1;
            else hi=m;
        }
        if (lo==r->end) continue;
        BandPage *p=s->pages+lo;
        if (p->tags) {
            uint32 tag=band_tag(id);
            size_t pos=0;
            while (pos<p->count && p->tags[pos]!=tag) pos++;
            if (pos==p->count) continue;
            s->rechecks++;
            if (lp_pg_predicate_contains(&r->route,id)) {
                result |= wanted & r->mask;
                wanted &= ~r->mask;
            } else s->collisions++;
            continue;
        }
        const lp_id *ids=p->ids;
        if (!ids) {
            if (BufFileSeekBlock(s->file,p->disk))
                ereport(ERROR,(errmsg("cannot seek predicate posting block")));
            BufFileReadExact(s->file,s->scratch,BLCKSZ);
            ids=s->scratch;
        }
        if (bsearch(id,ids,p->count,sizeof(lp_id),lp_id_cmp)) {
            result |= wanted & r->mask;
            wanted &= ~r->mask;
        }
    }
    return result;
}

void lp_pg_band_consume(PgBandPostings *s,const lp_id *id,uint32 mask)
{
    *(uint32 *)lp_idmap_get(s->consumed,id,NULL)|=mask;
}

void lp_pg_band_finish(PgBandPostings *s)
{
    if (!s) return;
    if (s->npages) flush_page(s,&s->pages[s->npages-1]);
    elog(DEBUG1,"Laplace predicate postings: %zu runs, %zu pages, %zu compacted, " INT64_FORMAT " spilled",
         s->nruns,s->npages,s->compacted,s->spilled);
}

void lp_pg_band_close(PgBandPostings *s)
{
    if (!s) return;
    if (s->file) BufFileClose(s->file);
    elog(DEBUG1,"Laplace compact predicate rechecks: %zu exact probes, %zu rejected",
         s->rechecks,s->collisions);
    lp_idmap_free(s->consumed);
    for (size_t i=0;i<s->npages;i++) {
        if (s->pages[i].ids) pfree(s->pages[i].ids);
        if (s->pages[i].tags) pfree(s->pages[i].tags);
    }
    if (s->pages) pfree(s->pages);
    if (s->runs) pfree(s->runs);
    pfree(s->scratch);
    pfree(s->filter);
    pfree(s);
}
