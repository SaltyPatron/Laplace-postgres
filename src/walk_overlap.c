/* Membership of a handle in up to three sets of witness DAGs. This is a
 * read of physicality, never an inference from consensus or a comparison
 * of realized labels. A handle shared by many paths counts once. */
#include "pg_core.h"
#include "geo.h"
#include "access/table.h"
#include "access/tableam.h"
#include "utils/snapmgr.h"

typedef struct {
    lp_idmap *seen;
    unsigned char group;
    int64 roots;
} Overlap;

/* One byte per visited key in Native's ordinary query-local ID set:
 * bits 0..2 received from a root, 3..5 already followed, 6 has a path. */
static void overlap_root(const lp_id *id,const lp_id *lineage,double trust,void *ctx)
{
    Overlap *s=ctx;
    unsigned char *flags=lp_idmap_get(s->seen,id,NULL);
    (void)lineage;(void)trust;
    if (!(*flags & s->group)) s->roots++;
    *flags |= s->group;
}
static void register_group(Overlap *s,ArrayType *arr,unsigned char group)
{
    if (ARR_NDIM(arr)>1 || ARR_HASNULL(arr))
        ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                       errmsg("expected a one-dimensional list of registered witness IDs without nulls")));
    int n=0;
    lp_id *ids=ids_of(arr,&n);
    s->group=group;
    s->roots=0;
    if (n) lp_pg_lookup_witnesses(ids,(size_t)n,false,overlap_root,s);
    if (s->roots!=n)
        ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                       errmsg("witness set %u contains an unregistered or repeated ID",group)));
    pfree(ids);
}
static void follow(Overlap *s,const lp_id *parent,Datum path)
{
    unsigned char *flags=lp_idmap_lookup(s->seen,parent);
    if (!flags) return;
    unsigned char membership=*flags & 7;
    /* No pointer into the ID map survives an insertion. */
    *flags |= (membership<<3) | 64;
    ScopedGeo g=geo_of(path);
    for (size_t k=0;k<g.p.n;k++) {
        lp_id child=lp_path_id(g.p,k);
        unsigned char *value=lp_idmap_get(s->seen,&child,NULL);
        *value |= membership;
    }
}
static void indexed_path(const lp_id *id,Datum path,Datum mask,void *ctx)
{
    (void)mask;
    follow(ctx,id,path);
}

/* Read the wide lower layers in descending carrier order. No assumption
 * about order within a partition or the number of placements of one ID
 * is needed: the indexed pass closes all outstanding memberships. */
static void wide_layers(Overlap *s)
{
    const char *columns[]={"entity","path","tier"}, *key;
    Relation parent=lp_pg_read_parent(lp_pg_relation("physicality"),&key,columns,lengthof(columns));
    const Oid *parts=NULL;
    int n=lp_pg_canonical_partitions("physicality",&parts,NULL,NULL,NULL);
    if (!n) ereport(ERROR,(errmsg("canonical physicality partitions unavailable")));
    Snapshot snap=GetActiveSnapshot();
    MemoryContext tuple=AllocSetContextCreate(CurrentMemoryContext,"Laplace overlap path",ALLOCSET_SMALL_SIZES);
    for (int p=n-1;p>=0;p--) {
        Relation part=table_open(parts[p],AccessShareLock);
        AttrNumber a=get_attnum(parts[p],"entity"),b=get_attnum(parts[p],"path");
        TableScanDesc scan=table_beginscan(part,snap,0,NULL);
        TupleTableSlot *slot=table_slot_create(part,NULL);
        while (table_scan_getnextslot(scan,ForwardScanDirection,slot)) {
            CHECK_FOR_INTERRUPTS();
            bool missing;
            Datum d=slot_getattr(slot,a,&missing);
            if (missing) elog(ERROR,"missing physicality identity");
            const lp_id *id=(const lp_id *)DatumGetPointer(d);
            if (lp_idmap_find(s->seen,id)>=0) {
                Datum path=slot_getattr(slot,b,&missing);
                if (missing) elog(ERROR,"missing physicality path");
                MemoryContext prev=MemoryContextSwitchTo(tuple);
                follow(s,id,path);
                MemoryContextSwitchTo(prev);
                MemoryContextReset(tuple);
            }
            ExecClearTuple(slot);
        }
        ExecDropSingleTupleTableSlot(slot);
        table_endscan(scan);
        table_close(part,NoLock);
    }
    MemoryContextDelete(tuple);
    table_close(parent,NoLock);
}

/* Small witness sets use only the indexed walk. On a broad frontier,
 * drain t8plus (many levels of files, records and collections) before
 * streaming the lower layers. Then close any outstanding memberships. */
typedef enum { SPARSE, HIGH, REMAINDER } Pass;
static bool close_paths(Overlap *s,Pass pass)
{
    size_t window=frontier_window_ids();
    lp_id *ids=palloc_extended(window*sizeof(lp_id),MCXT_ALLOC_HUGE);
    MemoryContext scratch=AllocSetContextCreate(CurrentMemoryContext,"Laplace overlap frontier",ALLOCSET_DEFAULT_SIZES);
    bool changed,complete=true;
    do {
        changed=false;
        size_t count=0,end=lp_idmap_count(s->seen);
        if (pass==SPARSE && end>window) {complete=false;break;}
        for(size_t i=0;i<end;i++) {
            if (!(i % window)) CHECK_FOR_INTERRUPTS();
            unsigned char *flags=lp_idmap_at(s->seen,i);
            if ((*flags&7)!=((*flags>>3)&7)) {
                ids[count++]=*lp_idmap_key(s->seen,i);
                *flags |= (*flags&7)<<3;
            }
            if (count && (count==window || i+1==end)) {
                CHECK_FOR_INTERRUPTS();
                MemoryContext prev=MemoryContextSwitchTo(scratch);
                lp_pg_lookup_paths_tiers(ids,count,false,pass==HIGH?8:-1,-1,indexed_path,s);
                MemoryContextSwitchTo(prev);
                MemoryContextReset(scratch);
                changed=true;
                count=0;
            }
        }
    } while(changed);
    if (pass==HIGH) {
        for (size_t i=0;i<lp_idmap_count(s->seen);i++) {
            unsigned char *flags=lp_idmap_at(s->seen,i);
            if (!(*flags&64)) *flags &= 7;
        }
    }
    MemoryContextDelete(scratch);
    pfree(ids);
    return complete;
}

static lp_idmap *membership_map(FunctionCallInfo fcinfo)
{
    Overlap s={.seen=lp_idmap_sized(1)};
    for(int i=0;i<3;i++) register_group(&s,PG_GETARG_ARRAYTYPE_P(i),(unsigned char)(1<<i));
    if (lp_idmap_count(s.seen) && !close_paths(&s,SPARSE)) {
        close_paths(&s,HIGH);
        wide_layers(&s);
        close_paths(&s,REMAINDER);
    }
    return s.seen;
}

/* Return every handle shared by two or more groups. Physicality can
 * carry more than one tier for a handle. Leave all placements visible
 * to the caller instead of assigning an arbitrary tier to the handle. */
PG_FUNCTION_INFO_V1(laplace_witness_intersections);
Datum laplace_witness_intersections(PG_FUNCTION_ARGS)
{
    TupleDesc desc;
    Tuplestorestate *out=set_begin(fcinfo,"laplace_witness_intersections",&desc);
    lp_idmap *seen=membership_map(fcinfo);
    for (size_t i=0;i<lp_idmap_count(seen);i++) {
        if (!(i & 65535)) CHECK_FOR_INTERRUPTS();
        unsigned char f=*(unsigned char *)lp_idmap_at(seen,i);
        unsigned char groups=f&7;
        if (!(groups & (groups-1))) continue;
        Datum v[]={PointerGetDatum(lp_idmap_key(seen,i)),BoolGetDatum(f&1),
                   BoolGetDatum(f&2),BoolGetDatum(f&4),BoolGetDatum(f&64)};
        bool nl[5]={false};
        set_put(fcinfo,out,desc,v,nl);
    }
    lp_idmap_free(seen);
    PG_RETURN_NULL();
}

PG_FUNCTION_INFO_V1(laplace_witness_overlap);
Datum laplace_witness_overlap(PG_FUNCTION_ARGS)
{
    TupleDesc desc;
    Tuplestorestate *out=set_begin(fcinfo,"laplace_witness_overlap",&desc);
    lp_idmap *seen=membership_map(fcinfo);
    int64 totals[8][2]={{0}};
    for(size_t i=0;i<lp_idmap_count(seen);i++) {
        unsigned char f=*(unsigned char *)lp_idmap_at(seen,i);
        totals[f&7][!!(f&64)]++;
    }
    lp_idmap_free(seen);
    for(int i=1;i<8;i++) if (totals[i][0] || totals[i][1]) {
        Datum v[]={BoolGetDatum(i&1),BoolGetDatum(i&2),BoolGetDatum(i&4),
                   Int64GetDatum(totals[i][1]),Int64GetDatum(totals[i][0])};
        bool nl[5]={false};
        set_put(fcinfo,out,desc,v,nl);
    }
    PG_RETURN_NULL();
}
