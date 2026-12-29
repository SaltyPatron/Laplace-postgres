/* Zero-SPI Native C chess roster & game-altitude continuation operators:
 *   - laplace_chess_players: unified unfiltered + filtered player roster & FIDE
 *     identity resolution directly in PostgreSQL shared buffers, deduplicating
 *     record -> meta -> seat_pair -> seat in 4 level-wide waves.
 *   - laplace_chess_continuations: game-altitude [P0..Pn] GIN trajectory
 *     intersection for position -> legal child position standings.
 */
#include "pg_core.h"
#include "geo.h"
#include "frontier_gin_internal.h"
#include "catalog/pg_type.h"
#include "lib/stringinfo.h"
#include "utils/builtins.h"
#include <string.h>

/* One indexed parent AND (any requested child) probe. Posting order cannot
 * select the evidence for an aggregate. A trajectory may revisit a position,
 * but its standing contributes once per distinct adjacent child. */
typedef struct {
    lp_id game;
    size_t child;
} Continuation;
typedef struct {
    lp_id parent;
    lp_idmap *children;
    AttrNumber a_id, a_path, a_tier, a_mask;
    lp_mask claim_bits;
    MemoryContext owner;
    lp_vec(Continuation) hits;
} ChessContScanCtx;

static int continuation_order(const void *a,const void *b)
{
    const Continuation *x=a,*y=b;
    int c=memcmp(x->game.b,y->game.b,sizeof(lp_id));
    return c ? c : (x->child>y->child)-(x->child<y->child);
}

static bool chess_cont_gin_visit(TupleTableSlot *slot, void *ctx)
{
    ChessContScanCtx *c=ctx;
    bool missing;
    Datum dm=slot_getattr(slot,c->a_mask,&missing);
    if (missing || !(lp_pg_phys_mask_w0(dm)&c->claim_bits)) return true;
    Datum dt=slot_getattr(slot,c->a_tier,&missing);
    if (missing || DatumGetInt16(dt)<4 || DatumGetInt16(dt)>6) return true;
    Datum di=slot_getattr(slot,c->a_id,&missing);
    if (missing) return true;
    Datum dp=slot_getattr(slot,c->a_path,&missing);
    if (missing) return true;
    ScopedGeo g=geo_of(dp);
    for (size_t k=0;k<g.p.n;k++) {
        lp_id id=lp_path_id(g.p,k);
        if (!lp_id_eq(&id,&c->parent)) continue;
        /* The next logical position is the parent within a repeated run,
         * then the first position in the next packed vertex. */
        for (size_t j=k+(lp_path_run(g.p,k)==1);j<g.p.n && j<=k+1;j++) {
            lp_id child=lp_path_id(g.p,j);
            int64 idx=lp_idmap_find(c->children,&child);
            if (idx<0) continue;
            MemoryContext old=MemoryContextSwitchTo(c->owner);
            Continuation *hit=lp_vec_add(&c->hits);
            memcpy(hit->game.b,DatumGetPointer(di),sizeof(lp_id));
            hit->child=(size_t)idx;
            MemoryContextSwitchTo(old);
        }
    }
    geo_free(&g);
    return true;
}

typedef struct {
    int64 games, rated;
    double weighted_rating;
    double weighted_dev;
    double weight_sum;
} ChessContAcc;

PG_FUNCTION_INFO_V1(laplace_chess_continuations);
Datum laplace_chess_continuations(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_chess_continuations", &td);

    if (PG_ARGISNULL(0) || PG_ARGISNULL(1))
        PG_RETURN_NULL();

    bytea *pb = PG_GETARG_BYTEA_PP(0);
    if (VARSIZE_ANY_EXHDR(pb) != sizeof(lp_id))
        ereport(ERROR, (errcode(ERRCODE_INVALID_BINARY_REPRESENTATION),
                        errmsg("laplace_chess_continuations: parent_pos must be 16 bytes")));
    lp_id parent;
    memcpy(parent.b, VARDATA_ANY(pb), sizeof(lp_id));

    int n = 0;
    lp_id *children = lp_pg_parse_bytea_ids(PG_GETARG_ARRAYTYPE_P(1), &n, "laplace_chess_continuations", true, false);
    if (n <= 0) {
        pfree(children);
        PG_RETURN_NULL();
    }

    bool limited=PG_NARGS()>2 && !PG_ARGISNULL(2);
    int32 cap=limited ? PG_GETARG_INT32(2) : 0;
    if (limited && cap<1) {
        pfree(children);
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_chess_continuations: cap must be >= 1")));
    }

    const char *cols[4] = { "entity", "path", "tier", "mask" };
    const char *id_col = NULL;
    Relation phys = lp_pg_read_parent(lp_pg_relation("physicality"), &id_col, cols, 4);
    ChessContScanCtx sctx;
    memset(&sctx, 0, sizeof sctx);
    sctx.parent = parent;
    sctx.owner = CurrentMemoryContext;
    sctx.children=lp_idmap_sized(sizeof(uint64));
    for (int i=0;i<n;i++) *(uint64 *)lp_idmap_get(sctx.children,children+i,NULL)=0;
    sctx.a_id = get_attnum(RelationGetRelid(phys), "entity");
    sctx.a_path = get_attnum(RelationGetRelid(phys), "path");
    sctx.a_tier = get_attnum(RelationGetRelid(phys), "tier");
    sctx.a_mask = get_attnum(RelationGetRelid(phys), "mask");
    sctx.claim_bits = lp_pg_kind_mask(LP_KIND_CLAIM);
    lp_idmap *req_map = lp_idmap_sized(sizeof(uint64));
    bool fresh = false;
    *(uint64 *)lp_idmap_at(req_map, lp_idmap_put(req_map, &parent, &fresh)) = 0;

    PG_TRY(); {
        lp_pg_gin_scan_container_rows(phys,id_col,sctx.children,3,req_map,false,0,NULL,
            lp_pg_gin_low_mask(sctx.claim_bits),false,0,3,6,chess_cont_gin_visit,&sctx);
    } PG_FINALLY(); {
        lp_idmap_free(req_map);
        table_close(phys, AccessShareLock);
    } PG_END_TRY();

    /* Canonical order is independent of heap, partition, GIN and batch
     * order. Count only rated trajectories. An explicit work ceiling fails
     * the read rather than publishing a partial weighted standing. */
    size_t unique=lp_idmap_count(sctx.children);
    ChessContAcc *acc=palloc0_array(ChessContAcc,unique);
    if (sctx.hits.n>1)
        lp_sort(sctx.hits.v,sctx.hits.n,sizeof(Continuation),continuation_order);
    size_t window=frontier_window_ids();
    for (size_t start=0;start<sctx.hits.n;) {
        CHECK_FOR_INTERRUPTS();
        lp_idmap *ids=lp_idmap_new();
        size_t end=start;
        while (end<sctx.hits.n) {
            Continuation *hit=&sctx.hits.v[end];
            if (lp_idmap_count(ids)>=window && !lp_id_eq(&hit->game,&sctx.hits.v[end-1].game)) break;
            lp_idmap_put(ids,&hit->game,NULL);
            end++;
        }
        lp_idmap *standings=lp_idmap_sized(sizeof(PgStandingEntry));
        lp_pg_lookup_standings(lp_idmap_keys(ids),lp_idmap_count(ids),standings);
        for (size_t k=start;k<end;k++) {
            const Continuation *hit=&sctx.hits.v[k];
            if (k && !continuation_order(hit-1,hit)) continue;
            const PgStandingEntry *st=lp_idmap_lookup(standings,&hit->game);
            if (!st || !st->present || st->matches<=0) continue;
            ChessContAcc *a=&acc[hit->child];
            if (cap && ++a->rated>cap)
                ereport(ERROR,(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
                    errmsg("laplace_chess_continuations: rated trajectories exceed requested cap")));
            if (st->matches>PG_INT64_MAX-a->games)
                ereport(ERROR,(errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE),
                    errmsg("laplace_chess_continuations: match count exceeds bigint")));
            double w=(double)st->matches;
            a->games+=st->matches;
            a->weighted_rating+=st->rating*w;
            a->weighted_dev+=st->deviation*w;
            a->weight_sum+=w;
        }
        lp_idmap_free(standings);
        lp_idmap_free(ids);
        start=end;
    }
    lp_vec_free(&sctx.hits);

    for (int i=0;i<n;i++) {
        const ChessContAcc *a=&acc[lp_idmap_find(sctx.children,&children[i])];
        if (a->games<=0 || a->weight_sum<=0.0) continue;
        double rating=a->weighted_rating/a->weight_sum;
        double dev=a->weighted_dev/a->weight_sum;
        lp_rating gr = { rating, dev, 0.06 };
        double conf = lp_confidence(&gr, 2.0);
        bytea *cid = bytes_datum(children[i].b, sizeof(lp_id));
        Datum v[6] = {
            Int32GetDatum(i + 1),
            PointerGetDatum(cid),
            Int64GetDatum(a->games),
            Float8GetDatum(rating),
            Float8GetDatum(dev),
            Float8GetDatum(conf)
        };
        bool nl[6] = { false, false, false, false, false, false };
        set_put(fcinfo, ts, td, v, nl);
        pfree(cid);
    }

    pfree(acc);
    lp_idmap_free(sctx.children);
    pfree(children);
    PG_RETURN_NULL();
}
