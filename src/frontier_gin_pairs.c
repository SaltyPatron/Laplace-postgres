/* Intersect the compressed leaves already measured for an adjacent pair.
 * Segment first TIDs are absolute. Skip a segment only when the following
 * segment starts at or before the other cursor's current TID. */
#include "frontier_gin_internal.h"
#include "utils/memutils.h"

struct PgPairLeaf {
    PgPairLeaf *next;
    Size bytes;
    bool all_visible;
    uint64 data[FLEXIBLE_ARRAY_MEMBER];
};

void lp_pg_pair_capture(PgPairSeries *s,GinPostingList *segments,Size bytes,bool all_visible)
{
    if (!s->memory) return;
    Size size=offsetof(PgPairLeaf,data)+bytes;
    if (MemoryContextMemAllocated(s->memory,true)+size>(Size)work_mem*1024/4) {
        s->memory=NULL;
        return;
    }
    PgPairLeaf *leaf=MemoryContextAlloc(s->memory,size);
    leaf->next=NULL;
    leaf->all_visible=all_visible;
    leaf->bytes=bytes;
    memcpy(leaf->data,segments,bytes);
    if (s->last) s->last->next=leaf;
    else s->first=leaf;
    s->last=leaf;
}

/* PostgreSQL 18 ginpostinglist.c encodes each delta in little-endian
 * varbytes over (block << 11) | offset. Do not compare that integer
 * against the 16-bit-offset representation used by decoded cursors. */
enum { PAIR_OFFSET_BITS=11, PAIR_OFFSET_MASK=(1<<PAIR_OFFSET_BITS)-1 };
typedef struct {
    PgPairLeaf *leaf;
    GinPostingList *next;
    const unsigned char *p,*end;
    uint64 tid, fence;
} PairCursor;

static inline uint64 first_tid(GinPostingList *seg)
{
    return ((uint64)GinItemPointerGetBlockNumber(&seg->first)<<PAIR_OFFSET_BITS) |
           GinItemPointerGetOffsetNumber(&seg->first);
}

static inline bool next_segment(PairCursor *c)
{
    if (!c->next) {
        if (!c->leaf) return false;
        CHECK_FOR_INTERRUPTS();
        c->next=(GinPostingList *)c->leaf->data;
    }
    GinPostingList *seg=c->next;
    c->tid=first_tid(seg);
    c->p=seg->bytes;
    c->end=c->p+seg->nbytes;
    GinPostingList *next=GinNextPostingListSegment(seg);
    char *end=(char *)c->leaf->data+c->leaf->bytes;
    if ((char *)next>end) elog(ERROR,"invalid compressed GIN segment");
    c->next=(char *)next<end ? next : NULL;
    c->fence=c->next ? first_tid(next) :
        c->leaf->next ? first_tid((GinPostingList *)c->leaf->next->data) : UINT64_MAX;
    return true;
}

static inline bool seek_tid(PairCursor *c,uint64 goal)
{
    while (c->tid<goal) {
        if (c->fence<=goal || c->p==c->end) {
            if (!c->next) c->leaf=c->leaf->next;
            if (!next_segment(c)) return false;
            continue;
        }
        unsigned byte=*c->p++;
        uint64 delta=byte & 127u;
        for (unsigned shift=7;byte & 128u;shift+=7) {
            if (unlikely(c->p==c->end || shift>42))
                elog(ERROR,"invalid compressed GIN delta");
            byte=*c->p++;
            delta|=(uint64)(byte & 127u)<<shift;
        }
        c->tid+=delta;
    }
    return true;
}

int64 lp_pg_pair_intersection(const PgPairSeries *a,const PgPairSeries *b,
                              PgPairVisible visible,void *ctx)
{
    PairCursor x={.leaf=a->first},y={.leaf=b->first};
    int64 count=0;
    if (!next_segment(&x) || !next_segment(&y)) return 0;
    for (;;) {
        if (x.tid<y.tid) {
            if (!seek_tid(&x,y.tid)) break;
        } else if (y.tid<x.tid) {
            if (!seek_tid(&y,x.tid)) break;
        } else {
            ItemPointerData tid;
            ItemPointerSet(&tid,(BlockNumber)(x.tid>>PAIR_OFFSET_BITS),
                           (OffsetNumber)(x.tid & PAIR_OFFSET_MASK));
            if (x.leaf->all_visible || y.leaf->all_visible || visible(ctx,&tid)) count++;
            if (!seek_tid(&x,x.tid+1)) break;
        }
    }
    return count;
}
