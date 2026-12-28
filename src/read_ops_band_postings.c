/* The predicate index yields ordered claim runs per partition and predicate.
 * Keep that order. The negative filter can only skip impossible bands; full
 * identities from the visible scan decide every positive, including spills. */
#include "read_ops_internal.h"
#include "storage/buffile.h"

typedef struct {
    lp_id last;
    lp_id *ids;
    int64 disk;
    size_t count;
} BandPage;

typedef struct {
    size_t start, end;
    uint32 mask;
} BandRun;

struct PgBandPostings {
    BandRun *runs;
    BandPage *pages;
    size_t nruns, npages, run_cap, page_cap, memory_pages;
    int64 spilled;
    BufFile *file;
    lp_id *scratch;
    uint8 *filter;
    uint32 mask;
    lp_idmap *consumed;
};

enum { IDS_PER_PAGE = BLCKSZ / sizeof(lp_id) };

PgBandPostings *lp_pg_band_postings(void)
{
    PgBandPostings *s=palloc0_object(PgBandPostings);
    size_t budget=(size_t)work_mem*1024;
    size_t bytes=1;
    while (bytes<=Min(budget/2,(size_t)MaxAllocSize)/2) bytes*=2;
    s->mask=(uint32)(bytes-1);
    s->filter=palloc0(bytes);
    s->memory_pages=(budget-bytes)/BLCKSZ;
    s->scratch=palloc0(BLCKSZ);
    s->consumed=lp_idmap_sized(sizeof(uint32));
    return s;
}

static void flush_page(PgBandPostings *s,BandPage *p)
{
    if (p->ids!=s->scratch) return;
    if (!s->file) s->file=BufFileCreateTemp(false);
    p->disk=s->spilled++;
    BufFileWrite(s->file,p->ids,BLCKSZ);
    p->ids=NULL;
}

void lp_pg_band_append(PgBandPostings *s,const lp_id *id,uint32 mask)
{
    /* The four disjoint words of a content ID address the same bit plane.
     * Collisions cost a lookup. They cannot satisfy the join. */
    uint32 word[4];
    memcpy(word,id->b,sizeof word);
    for (int i=0;i<4;i++) s->filter[word[i]&s->mask]|=(uint8)mask;

    BandRun *r=s->nruns ? &s->runs[s->nruns-1] : NULL;
    BandPage *p=s->npages ? &s->pages[s->npages-1] : NULL;
    bool start=!r || r->mask!=mask || memcmp(p->last.b,id->b,sizeof(lp_id))>0;
    if (start) {
        if (s->nruns==s->run_cap) {
            s->run_cap=s->run_cap ? 2*s->run_cap : BLCKSZ/sizeof(BandRun);
            s->runs=s->runs ? repalloc_array(s->runs,BandRun,s->run_cap) : palloc_array(BandRun,s->run_cap);
        }
        r=&s->runs[s->nruns++];
        *r=(BandRun){s->npages,s->npages,mask};
    }
    if (start || p->count==IDS_PER_PAGE) {
        if (p) flush_page(s,p);
        if (s->npages==s->page_cap) {
            s->page_cap=s->page_cap ? 2*s->page_cap : BLCKSZ/sizeof(BandPage);
            s->pages=s->pages ? repalloc_array(s->pages,BandPage,s->page_cap) : palloc_array(BandPage,s->page_cap);
        }
        p=&s->pages[s->npages++];
        *p=(BandPage){.ids=s->npages<=s->memory_pages ? palloc(BLCKSZ) : s->scratch};
        r->end=s->npages;
    }
    p->ids[p->count++]=p->last=*id;
}

uint32 lp_pg_band_member(PgBandPostings *s,const lp_id *id,uint32 wanted)
{
    uint32 word[4];
    memcpy(word,id->b,sizeof word);
    for (int i=0;i<4 && wanted;i++) wanted &= s->filter[word[i]&s->mask];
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
    elog(DEBUG1,"Laplace predicate postings: %zu runs, %zu pages, " INT64_FORMAT " spilled",
         s->nruns,s->npages,s->spilled);
}

void lp_pg_band_close(PgBandPostings *s)
{
    if (!s) return;
    if (s->file) BufFileClose(s->file);
    lp_idmap_free(s->consumed);
    for (size_t i=0;i<s->npages;i++) if (s->pages[i].ids) pfree(s->pages[i].ids);
    if (s->pages) pfree(s->pages);
    if (s->runs) pfree(s->runs);
    pfree(s->scratch);
    pfree(s->filter);
    pfree(s);
}
