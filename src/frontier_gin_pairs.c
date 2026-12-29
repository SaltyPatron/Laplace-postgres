/* Intersect the compressed leaves already measured for an adjacent pair.
 * Segment first TIDs are absolute. Skip a segment only when the following
 * segment starts at or before the other cursor's current TID. */
#include "frontier_gin_internal.h"
#include "utils/memutils.h"
#include <smmintrin.h>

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

/* Four complete little-endian deltas in the next eight bytes fit in four
 * 28-bit lanes when each uses at most four bytes. Their inclusive prefix
 * sums fit in 30 bits. Other lengths, tails and segment fences stay on
 * the scalar cursor. The table describes byte layout only. */
typedef struct { unsigned char shuffle[16], used; } PairLayout;

static const PairLayout *pair_layouts(void)
{
    static PairLayout table[256];
    static bool ready;
    if (!ready) {
        for (unsigned mask=0;mask<lengthof(table);mask++) {
            PairLayout *layout=table+mask;
            memset(layout->shuffle,0x80,sizeof layout->shuffle);
            unsigned lane=0,width=0;
            for (unsigned i=0;i<8;i++) {
                if (width==4) break;
                layout->shuffle[4*lane+width++]=(unsigned char)i;
                if (mask & (1u<<i)) continue;
                if (++lane==4) { layout->used=(unsigned char)(i+1); break; }
                width=0;
            }
        }
        ready=true;
    }
    return table;
}

static inline bool pair_match(const PairCursor *x,const PairCursor *y,PgPairVisible visible,void *ctx)
{
    if (x->leaf->all_visible || y->leaf->all_visible) return true;
    ItemPointerData tid;
    ItemPointerSet(&tid,(BlockNumber)(x->tid>>PAIR_OFFSET_BITS),
                   (OffsetNumber)(x->tid & PAIR_OFFSET_MASK));
    return visible(ctx,&tid);
}

/* a has the smaller visible population. Keep its sparse seeks. On the
 * denser side skip or compare four postings without branching per byte.
 * A group is confined to one segment, hence one visibility certificate. */
int64 lp_pg_pair_intersection(const PgPairSeries *a,const PgPairSeries *b,
                              PgPairVisible visible,void *ctx)
{
    PairCursor x={.leaf=a->first},y={.leaf=b->first};
    int64 count=0;
    if (!next_segment(&x) || !next_segment(&y)) return 0;
    const PairLayout *layouts=(lp_cpu_active() & LP_CPU_SSE41) ? pair_layouts() : NULL;
    for (;;) {
        if (x.tid<y.tid) {
            if (!seek_tid(&x,y.tid)) break;
        } else if (y.tid<x.tid) {
            if (layouts && y.fence>x.tid && y.end-y.p>=8) {
                __m128i bytes=_mm_loadl_epi64((const __m128i *)y.p);
                const PairLayout *layout=layouts+_mm_movemask_epi8(bytes);
                if (layout->used) {
                    __m128i data=_mm_and_si128(bytes,_mm_set1_epi8(127));
                    __m128i lanes=_mm_shuffle_epi8(data,_mm_loadu_si128((const __m128i *)layout->shuffle));
                    /* The unsigned factors are 1,128. Bytes with their
                     * continuation bit removed are nonnegative int8s. */
                    __m128i pairs=_mm_maddubs_epi16(_mm_set1_epi16((short)0x8001),lanes);
                    __m128i sums=_mm_madd_epi16(pairs,_mm_set1_epi32(0x40000001));
                    sums=_mm_add_epi32(sums,_mm_slli_si128(sums,4));
                    sums=_mm_add_epi32(sums,_mm_slli_si128(sums,8));
                    uint64 base=y.tid;
                    y.p+=layout->used;
                    y.tid+=(uint32)_mm_extract_epi32(sums,3);
                    if (x.tid>y.tid) continue;
                    if (!seek_tid(&x,base+(uint32)_mm_cvtsi128_si32(sums))) break;
                    while (x.tid<=y.tid) {
                        __m128i target=_mm_set1_epi32((int)(x.tid-base));
                        if (_mm_movemask_epi8(_mm_cmpeq_epi32(target,sums)) &&
                            pair_match(&x,&y,visible,ctx)) count++;
                        if (!seek_tid(&x,x.tid+1)) return count;
                    }
                    continue;
                }
            }
            if (!seek_tid(&y,x.tid)) break;
        } else {
            if (pair_match(&x,&y,visible,ctx)) count++;
            if (!seek_tid(&x,x.tid+1)) break;
        }
    }
    return count;
}
