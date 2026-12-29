#include "gist4d_internal.h"
#include "frontier_gin_internal.h"
#include "gist4d_select.h"

static Oid find_btree_on(Relation part, AttrNumber col0, int min_keys, AttrNumber col1)
{
    List *idxs = RelationGetIndexList(part);
    ListCell *lc;
    Oid found = InvalidOid;
    foreach(lc, idxs) {
        Oid ioid = lfirst_oid(lc);
        Relation idx = index_open(ioid, AccessShareLock);
        if (idx->rd_rel->relam == BTREE_AM_OID && idx->rd_index &&
            idx->rd_index->indisvalid && idx->rd_index->indisready && idx->rd_index->indislive &&
            RelationGetIndexPredicate(idx) == NIL &&
            idx->rd_index->indnkeyatts >= min_keys &&
            idx->rd_index->indkey.values[0] == col0 &&
            (min_keys < 2 || idx->rd_index->indkey.values[1] == col1)) {
            found = ioid;
            index_close(idx, NoLock);
            break;
        }
        index_close(idx, NoLock);
    }
    list_free(idxs);
    return found;
}

static int cmp_hilb_asc(const void *pa, const void *pb)
{
    const HilbertNeighbor *a = pa, *b = pb;
    if (a->hilbert != b->hilbert) return a->hilbert < b->hilbert ? -1 : 1;
    return memcmp(a->id.b, b->id.b, sizeof(lp_id));
}

static int cmp_hilb_desc(const void *pa, const void *pb)
{
    const HilbertNeighbor *a = pa, *b = pb;
    if (a->hilbert != b->hilbert) return a->hilbert > b->hilbert ? -1 : 1;
    return -memcmp(a->id.b, b->id.b, sizeof(lp_id));
}

static void insert_hilb_topk(HilbertNeighbor *buf, int *cnt, int cap, const HilbertNeighbor *item, bool desc)
{
    if (cap <= 0) return;
    if (*cnt < cap) {
        int i = (*cnt)++;
        while (i > 0 && (desc ? cmp_hilb_desc(item, &buf[i - 1]) : cmp_hilb_asc(item, &buf[i - 1])) < 0) {
            buf[i] = buf[i - 1];
            i--;
        }
        buf[i] = *item;
    } else if ((desc ? cmp_hilb_desc(item, &buf[cap - 1]) : cmp_hilb_asc(item, &buf[cap - 1])) < 0) {
        int i = cap - 1;
        while (i > 0 && (desc ? cmp_hilb_desc(item, &buf[i - 1]) : cmp_hilb_asc(item, &buf[i - 1])) < 0) {
            buf[i] = buf[i - 1];
            i--;
        }
        buf[i] = *item;
    }
}

/* Index membership must cover the entire codespace even if the inserting
 * backend has selected a subset of ROM shards. Keep only the missing IDs
 * in that case. A reader still applies its own active profile below. */
PG_FUNCTION_INFO_V1(laplace_is_atom_id);
Datum laplace_is_atom_id(PG_FUNCTION_ARGS)
{
    static const lp_tier0_record *atoms;
    static lp_idmap *unmapped;
    if (!atoms) {
        const lp_tier0_record *rom = lp_pg_tier0();
        uint32 branches = lp_tier0_active_branches(rom);
        if (branches != LP_TIER0_BRANCH_ALL) {
            lp_idmap *other = lp_idmap_new();
            PG_TRY(); {
                for (uint32 cp = 0; cp < LP_TIER0_COUNT; cp++) {
                    CHECK_FOR_INTERRUPTS();
                    if (branches & (1u << lp_tier0_shard_of(cp))) continue;
                    lp_id id;
                    lp_id_codepoint(cp, &id);
                    lp_idmap_put(other, &id, NULL);
                }
            } PG_CATCH(); {
                lp_idmap_free(other);
                PG_RE_THROW();
            } PG_END_TRY();
            unmapped = other;
        }
        atoms = rom;
    }
    const lp_id *id = (const lp_id *)PG_GETARG_POINTER(0);
    PG_RETURN_BOOL(lp_tier0_contains(atoms, id) || (unmapped && lp_idmap_find(unmapped, id) >= 0));
}

static Relation hilbert_index(Relation part, Oid parent_index, AttrNumber key, AttrNumber id)
{
    Oid oid = index_get_partition(part, parent_index);
    if (!OidIsValid(oid))
        ereport(ERROR, (errmsg("laplace_hilbert_neighbors: missing partition index on %s", RelationGetRelationName(part))));
    Relation idx = index_open(oid, AccessShareLock);
    if (idx->rd_rel->relam != BTREE_AM_OID || !idx->rd_index->indisvalid ||
        idx->rd_index->indnkeyatts != 2 || idx->rd_index->indkey.values[0] != key ||
        idx->rd_index->indkey.values[1] != id)
        ereport(ERROR, (errmsg("laplace_hilbert_neighbors: invalid Hilbert index on %s", RelationGetRelationName(part))));
    return idx;
}

void lp_pg_hilbert_open(HilbPartHandle *h, Relation part, Relation idx, PgTierBatch *batch)
{
    Oid oid = RelationGetRelid(part);
    *h = (HilbPartHandle){.part = part, .idx = idx, .vmbuffer = InvalidBuffer,
                          .a_id = get_attnum(oid, "id"), .a_hilb = get_attnum(oid, "hilbert"),
                          .a_mask = get_attnum(oid, "mask"), .slot = table_slot_create(part, NULL)};
    h->index_only = !lp_pg_needs_entity_mask(batch) && index_can_return(idx, 1) && index_can_return(idx, 2);
}

void lp_pg_hilbert_close(HilbPartHandle *h)
{
    if (BufferIsValid(h->vmbuffer)) ReleaseBuffer(h->vmbuffer);
    if (h->scan) index_endscan(h->scan);
    if (h->slot) ExecDropSingleTupleTableSlot(h->slot);
    if (h->idx) index_close(h->idx, NoLock);
    if (h->part) table_close(h->part, NoLock);
}

/* Each physical index entry consumes seed/cover work even if invisible or
 * ineligible. The exact GiST completion path is independent of this budget. */
bool lp_pg_hilbert_next(HilbPartHandle *h, ScanDirection direction, PgTierBatch *batch,
                         size_t *budget, HilbertNeighbor *out)
{
    for (;;) {
        CHECK_FOR_INTERRUPTS();
        Datum di, dh;
        bool ni, nh;
        if (h->index_only) {
            ItemPointer tid = index_getnext_tid(h->scan, direction);
            if (!tid || (budget && --*budget == 0)) return false;
            BlockNumber block = ItemPointerGetBlockNumber(tid);
            if (VM_ALL_VISIBLE(h->part, block, &h->vmbuffer)) {
                PredicateLockPage(h->part, block, h->scan->xs_snapshot);
            } else {
                if (!index_fetch_heap(h->scan, h->slot)) continue;
                ExecClearTuple(h->slot);
            }
            dh = index_getattr(h->scan->xs_itup, 1, h->scan->xs_itupdesc, &nh);
            di = index_getattr(h->scan->xs_itup, 2, h->scan->xs_itupdesc, &ni);
        } else {
            if (!index_getnext_slot(h->scan, direction, h->slot)) return false;
            if (budget && --*budget == 0) { ExecClearTuple(h->slot); return false; }
            if (!lp_pg_entity_eligible(batch, h->slot, h->a_mask)) {
                ExecClearTuple(h->slot);
                continue;
            }
            dh = slot_getattr(h->slot, h->a_hilb, &nh);
            di = slot_getattr(h->slot, h->a_id, &ni);
        }
        if (ni || nh) ereport(ERROR, (errmsg("Missing Hilbert key or entity ID")));
        *out = (HilbertNeighbor){.hilbert = DatumGetInt64(dh), .tier = -1};
        memcpy(out->id.b, DatumGetPointer(di), sizeof(lp_id));
        if (!h->index_only) ExecClearTuple(h->slot);
        return true;
    }
}

/* Unverified candidates cannot tighten the stopping key. A sparse
 * neighborhood grows its read window until a page of keys can be checked
 * together. Batch boundaries cannot change the final ID tie break. */
bool lp_pg_hilbert_seek(HilbPartHandle *h, Snapshot snap, int64 key, StrategyNumber strategy,
                         const lp_id *exclude, HilbertNeighbor *top, int *count, int k,
                         PgTierBatch *batch, size_t *budget)
{
    bool desc = strategy == BTLessStrategyNumber;
    ScanDirection direction = desc ? BackwardScanDirection : ForwardScanDirection;
    RegProcedure op = desc ? F_INT8LT : strategy == BTEqualStrategyNumber ? F_INT8EQ : F_INT8GE;
    ScanKeyData sk;
    ScanKeyEntryInitialize(&sk, 0, 1, strategy, INT8OID, h->idx->rd_indcollation[0], op, Int64GetDatum(key));
    h->scan = index_beginscan(h->part, h->idx, snap, NULL, 1, 0);
    h->scan->xs_want_itup = h->index_only;
    index_rescan(h->scan, &sk, 1, NULL, 0);
    HilbertNeighbor *pending = palloc_array(HilbertNeighbor, batch->capacity);
    size_t width = Min(batch->capacity, (size_t)k);
    bool stop = false;
    while (!stop) {
        size_t n = 0;
        while (n < width) {
            HilbertNeighbor cand;
            if (!lp_pg_hilbert_next(h, direction, batch, budget, &cand)) { stop = true; break; }
            if (exclude && lp_id_eq(&cand.id, exclude)) continue;
            if (*count >= k && (desc ? cmp_hilb_desc : cmp_hilb_asc)(&cand, &top[k - 1]) >= 0) {
                stop = true;
                break;
            }
            batch->keys[n].id = cand.id;
            pending[n++] = cand;
        }
        lp_pg_tier_batch_match(batch, n);
        for (size_t i = 0; i < n; i++) {
            if (!batch->defer) {
                if (batch->tiers[i] < 0) continue;
                pending[i].tier = batch->tiers[i];
            }
            insert_hilb_topk(top, count, k, &pending[i], desc);
        }
        width = Min(batch->capacity, width * 2);
    }
    pfree(pending);
    index_endscan(h->scan);
    h->scan = NULL;
    return !budget || *budget > 0;
}

static void hilbert_neighbors_seek(Oid part_oid, Oid parent_index, Snapshot snap, int64 anchor,
                                    const lp_id *exclude, int k, PgTierBatch *batch,
                                    HilbertNeighbor *upper, int *n_upper, HilbertNeighbor *lower, int *n_lower)
{
    Relation part = table_open(part_oid, AccessShareLock);
    Relation idx = hilbert_index(part, parent_index, get_attnum(part_oid, "hilbert"), get_attnum(part_oid, "id"));
    HilbPartHandle h;
    lp_pg_hilbert_open(&h, part, idx, batch);
    lp_pg_hilbert_seek(&h, snap, anchor, lower ? BTGreaterEqualStrategyNumber : BTEqualStrategyNumber,
                        exclude, upper, n_upper, k, batch, NULL);
    if (lower)
        lp_pg_hilbert_seek(&h, snap, anchor, BTLessStrategyNumber, exclude, lower, n_lower, k + 1, batch, NULL);
    lp_pg_hilbert_close(&h);
}

/* Both endpoints are inclusive. A range nominates identities only. The
 * caller must apply its complete eligibility and standing order. */
void lp_pg_hilbert_range(int64 lo, int64 hi, bool atoms_only,
                         void (*visit)(const lp_id *, void *), void *context)
{
    const char *cols[] = {"id","hilbert"}, *col = NULL;
    Relation parent = lp_pg_read_parent(lp_pg_relation("entity"), &col, cols, lengthof(cols));
    const char *name = atoms_only ? "entity_atom_hilbert" : "entity_hilbert";
    Oid parent_index = get_relname_relid(name, RelationGetNamespace(parent));
    if (!OidIsValid(parent_index)) elog(ERROR,"Missing %s index",name);
    const Oid *parts = NULL;
    int n = lp_pg_canonical_partitions("entity", &parts, NULL, NULL, NULL);
    Snapshot snap = GetActiveSnapshot();
    PgTierBatch batch = {0};
    for (int p=0;p<n;p++) {
        Relation part = table_open(parts[p], AccessShareLock);
        Relation idx = hilbert_index(part,parent_index,get_attnum(parts[p],"hilbert"),get_attnum(parts[p],"id"));
        HilbPartHandle h;
        lp_pg_hilbert_open(&h,part,idx,&batch);
        ScanKeyData keys[2];
        ScanKeyInit(keys,1,BTGreaterEqualStrategyNumber,F_INT8GE,Int64GetDatum(lo));
        ScanKeyInit(keys+1,1,BTLessEqualStrategyNumber,F_INT8LE,Int64GetDatum(hi));
        h.scan = index_beginscan(part,idx,snap,NULL,2,0);
        h.scan->xs_want_itup=h.index_only;
        index_rescan(h.scan,keys,2,NULL,0);
        HilbertNeighbor next;
        while (lp_pg_hilbert_next(&h,ForwardScanDirection,&batch,NULL,&next)) visit(&next.id,context);
        lp_pg_hilbert_close(&h);
    }
    table_close(parent,NoLock);
}

PG_FUNCTION_INFO_V1(laplace_hilbert_neighbors);
Datum laplace_hilbert_neighbors(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_hilbert_neighbors", &td);
    if (PG_ARGISNULL(0)) return (Datum)0;
    ScopedGeo g = geo_of(PG_GETARG_DATUM(0));
    if (g.type != 1 || g.p.n != 1) ereport(ERROR, (errmsg("laplace_hilbert_neighbors: expected a POINT ZM")));
    lp_coord anchor_c;
    lp_coord_trunc(xyzm(&g), &anchor_c);
    int64 anchor_key = (int64)lp_hilbert_key(lp_hilbert4(&anchor_c));

    bool has_excl = (PG_NARGS() > 1 && !PG_ARGISNULL(1));
    lp_id excl = {0};
    if (has_excl) memcpy(excl.b, PG_GETARG_POINTER(1), sizeof(lp_id));
    int32 k = (PG_NARGS() > 2 && !PG_ARGISNULL(2)) ? PG_GETARG_INT32(2) : 16;
    int16 tier = (PG_NARGS() > 3 && !PG_ARGISNULL(3)) ? PG_GETARG_INT16(3) : 0;
    if (k <= 0) return (Datum)0;
    if ((Size)k + 1 > MaxAllocSize / sizeof(HilbertNeighbor))
        ereport(ERROR, (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
                        errmsg("requested Hilbert neighborhood exceeds addressable memory")));

    Oid target = lp_pg_relation("entity");
    lp_mask256 required = {0}, forbidden = {0};
    if (PG_NARGS() > 4 && !PG_ARGISNULL(4)) lp_pg_gin_read_mask_bits(PG_GETARG_ARRAYTYPE_P(4), &required);
    if (PG_NARGS() > 5 && !PG_ARGISNULL(5)) lp_pg_gin_read_mask_bits(PG_GETARG_ARRAYTYPE_P(5), &forbidden);
    PgTierBatch batch;
    if (tier < 0) ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                                  errmsg("laplace_hilbert_neighbors: target_tier must be nonnegative")));
    lp_pg_tier_batch_open(&batch, tier, tier, k, &required, &forbidden);
    if (tier == 0 && batch.masked)
        ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                       errmsg("laplace_hilbert_neighbors: physicality mask selection requires a stored tier")));
    if (batch.impossible) { lp_pg_tier_batch_close(&batch); return (Datum)0; }
    const char *cols[] = { "id", "hilbert", "mask" };
    const char *col = NULL;
    Relation parent = lp_pg_read_parent(target, &col, cols, lp_pg_needs_entity_mask(&batch) ? 3 : 2);
    Oid parent_index = get_relname_relid(tier ? "entity_hilbert" : "entity_atom_hilbert", RelationGetNamespace(parent));
    if (!OidIsValid(parent_index))
        ereport(ERROR, (errmsg("laplace_hilbert_neighbors: missing Hilbert index; reconcile the extension")));
    table_close(parent, NoLock);

    const Oid *parts = NULL;
    int nparts = lp_pg_canonical_partitions("entity", &parts, NULL, NULL, NULL);
    Snapshot snap = GetActiveSnapshot();

    HilbertNeighbor *upper = palloc((Size)k * sizeof(*upper));
    HilbertNeighbor *lower = palloc((Size)(k + 1) * sizeof(*lower));
    int n_upper = 0, n_lower = 0;
    bool has_tie = false;
    int64 tie_key = 0;
    HilbertNeighbor *tie_rows = NULL;
    int n_tie = 0;
    for (int p = 0; p < nparts; p++)
        hilbert_neighbors_seek(parts[p], parent_index, snap, anchor_key, has_excl ? &excl : NULL,
                               k, &batch, upper, &n_upper, lower, &n_lower);

    has_tie = (n_lower == k + 1 && lower[k - 1].hilbert == lower[k].hilbert);
    tie_key = has_tie ? lower[k - 1].hilbert : 0;
    tie_rows = has_tie ? palloc((Size)k * sizeof(*tie_rows)) : NULL;
    n_tie = 0;

    if (has_tie) {
        for (int p = 0; p < nparts; p++)
            hilbert_neighbors_seek(parts[p], parent_index, snap, tie_key, has_excl ? &excl : NULL,
                                   k, &batch, tie_rows, &n_tie, NULL, NULL);
    }
    lp_pg_tier_batch_close(&batch);

    for (int i = 0; i < n_upper; i++) {
        Datum v[3] = { id_datum(&upper[i].id), Int64GetDatum(upper[i].hilbert), Int64GetDatum(anchor_key) };
        bool nl[3] = { false, false, false };
        set_put(fcinfo, ts, td, v, nl);
        pfree(DatumGetPointer(v[0]));
    }
    int lower_keep = Min(n_lower, k);
    int lower_emitted = 0;
    for (int i = 0; i < lower_keep; i++) {
        if (has_tie && lower[i].hilbert == tie_key) continue;
        lower_emitted++;
        Datum v[3] = { id_datum(&lower[i].id), Int64GetDatum(lower[i].hilbert), Int64GetDatum(anchor_key) };
        bool nl[3] = { false, false, false };
        set_put(fcinfo, ts, td, v, nl);
        pfree(DatumGetPointer(v[0]));
    }
    for (int i = 0; i < Min(n_tie, lower_keep - lower_emitted); i++) {
        Datum v[3] = { id_datum(&tie_rows[i].id), Int64GetDatum(tie_rows[i].hilbert), Int64GetDatum(anchor_key) };
        bool nl[3] = { false, false, false };
        set_put(fcinfo, ts, td, v, nl);
        pfree(DatumGetPointer(v[0]));
    }

    if (tie_rows) pfree(tie_rows);
    pfree(upper);
    pfree(lower);
    return (Datum)0;
}

typedef struct {
    lp_id id;
    double c[4];
    int64 hilbert;
    int32 path_len;
    bool found;
} ConstellationPick;

static void constellation_path_len(const lp_id *id, Datum path, Datum mask, void *context)
{
    (void)mask;
    lp_idmap *lens = context;
    ScopedGeo g = geo_of(path);
    int32 len = (int32)Min((size_t)PG_INT32_MAX, lp_path_len(g.p));
    *(int32 *)lp_idmap_get(lens, id, NULL) = len;
}

static void constellation_stride_id(int32 i, int32 n, lp_id *out)
{
    memset(out->b, 0, sizeof(out->b));
    if (i <= 0 || n <= 0) return;
    unsigned __int128 num = ((unsigned __int128)(uint32)i) << 64;
    uint64 hi = (uint64)(num / (uint32)n);
    uint64 rem = (uint64)(num % (uint32)n);
    uint64 lo = (uint64)((((unsigned __int128)rem) << 64) / (uint32)n);
    lp_put_be(out->b, hi, 8);
    lp_put_be(out->b + 8, lo, 8);
}

/* Direct-AM equi-width BLAKE3 identity-stride constellation sampler over entity pkeys (100% inside B^4). */
PG_FUNCTION_INFO_V1(laplace_constellation_sample);
Datum laplace_constellation_sample(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_constellation_sample", &td);
    int32 n = PG_ARGISNULL(0) ? 64 : PG_GETARG_INT32(0);
    if (n < 0) n = 0;
    if (n > 1024) n = 1024;
    if (n == 0) return (Datum)0;

    Oid target = lp_pg_relation("entity");
    const char *cols[] = { "id", "coord", "hilbert" }, *col = NULL;
    Relation parent = lp_pg_read_parent(target, &col, cols, 3);
    Oid native_id = get_atttype(target, get_attnum(target, "id"));
    AttrNumber parent_id_att = get_attnum(target, "id");
    PartitionKey pkey = RelationGetPartitionKey(parent);
    PartitionDesc pdesc = pkey ? RelationGetPartitionDesc(parent, true) : NULL;
    bool by_id_range = (pkey && pdesc && pkey->strategy == PARTITION_STRATEGY_RANGE &&
                        pkey->partnatts == 1 && pkey->partattrs[0] == parent_id_att);

    const Oid *parts = NULL, *pks = NULL;
    int nparts = lp_pg_canonical_partitions("entity", &parts, &pks, NULL, NULL);
    Snapshot snap = GetActiveSnapshot();

    typedef struct {
        Relation part, idx;
        TupleTableSlot *slot;
        IndexScanDesc scan;
        Oid part_oid;
        RegProcedure ge_proc;
        AttrNumber a_id, a_coord, a_hilb;
    } IdPart;
    IdPart *hp = palloc0((Size)nparts * sizeof(*hp));
    int *ordered = palloc(sizeof(int) * (Size)(nparts > 0 ? nparts : 1));
    int n_ordered = 0;
    ConstellationPick *picks = palloc0((Size)n * sizeof(*picks));
    lp_idmap *seen = lp_idmap_new();
    lp_idmap *lens = lp_idmap_sized(sizeof(int32));
    lp_vec(lp_id) distinct_ids = {0};

    PG_TRY();
    {
        for (int p = 0; p < nparts; p++) {
            hp[p].part_oid = parts[p];
            Relation part = table_open(parts[p], AccessShareLock);
            if (RelationGetNumberOfBlocks(part) == 0) {
                table_close(part, NoLock);
                continue;
            }
            hp[p].part = part;
            hp[p].a_id = get_attnum(parts[p], "id");
            hp[p].a_coord = get_attnum(parts[p], "coord");
            hp[p].a_hilb = get_attnum(parts[p], "hilbert");
            Oid idx_oid = (pks && OidIsValid(pks[p])) ? pks[p] : find_btree_on(part, hp[p].a_id, 1, InvalidAttrNumber);
            if (!OidIsValid(idx_oid))
                ereport(ERROR, (errmsg("laplace_constellation_sample: entity partition missing (id) unique index")));
            hp[p].idx = index_open(idx_oid, AccessShareLock);
            Oid ge_op = get_opfamily_member(hp[p].idx->rd_opfamily[0], native_id, native_id, BTGreaterEqualStrategyNumber);
            if (!OidIsValid(ge_op))
                ereport(ERROR, (errmsg("laplace_constellation_sample: entity (id) index missing >= operator")));
            hp[p].ge_proc = get_opcode(ge_op);
            hp[p].slot = table_slot_create(hp[p].part, NULL);
            hp[p].scan = index_beginscan(hp[p].part, hp[p].idx, snap, NULL, 1, 0);
        }

        if (by_id_range && pdesc->boundinfo && pdesc->boundinfo->ndatums >= 2) {
            PartitionBoundInfo bi = pdesc->boundinfo;
            for (int b = 0; b + 1 < bi->ndatums; b++) {
                int pi = bi->indexes[b + 1];
                if (pi < 0 || pi >= pdesc->nparts) continue;
                Oid poid = pdesc->oids[pi];
                for (int p = 0; p < nparts; p++) {
                    if (hp[p].part_oid == poid) {
                        ordered[n_ordered++] = p;
                        break;
                    }
                }
            }
        }
        if (n_ordered == 0) {
            for (int p = 0; p < nparts; p++) ordered[n_ordered++] = p;
        }

        for (int32 i = 0; i < n; i++) {
            CHECK_FOR_INTERRUPTS();
            lp_id lo_id, hi_id;
            constellation_stride_id(i, n, &lo_id);
            bool has_hi = (i + 1 < n);
            if (has_hi) constellation_stride_id(i + 1, n, &hi_id);

            int start_k = 0;
            if (by_id_range) {
                Oid start_oid = lp_pg_enrichment_partition(target, pkey, pdesc, PointerGetDatum(&lo_id));
                for (int k = 0; k < n_ordered; k++) {
                    if (hp[ordered[k]].part_oid == start_oid) { start_k = k; break; }
                }
            }

            ConstellationPick best = { .found = false };
            for (int k = start_k; k < n_ordered; k++) {
                int p = ordered[k];
                if (!hp[p].scan) continue;
                ScanKeyData sk;
                ScanKeyEntryInitialize(&sk, 0, 1, BTGreaterEqualStrategyNumber, native_id,
                                       hp[p].idx->rd_indcollation[0], hp[p].ge_proc, PointerGetDatum(&lo_id));
                index_rescan(hp[p].scan, &sk, 1, NULL, 0);
                bool done_bucket = false;
                while (index_getnext_slot(hp[p].scan, ForwardScanDirection, hp[p].slot)) {
                    bool ni = true, nc = true, nh = true;
                    Datum di = slot_getattr(hp[p].slot, hp[p].a_id, &ni);
                    Datum dc = slot_getattr(hp[p].slot, hp[p].a_coord, &nc);
                    Datum dh = slot_getattr(hp[p].slot, hp[p].a_hilb, &nh);
                    if (ni || nc || nh) { ExecClearTuple(hp[p].slot); continue; }
                    lp_id cid;
                    memcpy(cid.b, DatumGetPointer(di), sizeof(lp_id));
                    if (has_hi && memcmp(cid.b, hi_id.b, sizeof(lp_id)) >= 0) {
                        ExecClearTuple(hp[p].slot);
                        if (by_id_range) done_bucket = true;
                        break;
                    }
                    if (!best.found || memcmp(cid.b, best.id.b, sizeof(lp_id)) < 0) {
                        const double *pt = point_of(dc);
                        best.id = cid;
                        memcpy(best.c, pt, sizeof(best.c));
                        best.hilbert = DatumGetInt64(dh);
                        best.found = true;
                    }
                    ExecClearTuple(hp[p].slot);
                    if (by_id_range) done_bucket = true;
                    break;
                }
                if (done_bucket) break;
            }

            if (best.found) {
                bool fresh = false;
                lp_idmap_put(seen, &best.id, &fresh);
                if (fresh) {
                    picks[i] = best;
                    lp_push(&distinct_ids, best.id);
                }
            }
        }

        if (distinct_ids.n > 0)
            lp_pg_lookup_paths(distinct_ids.v, distinct_ids.n, false, constellation_path_len, lens);

        int32 ord = 0;
        for (int32 i = 0; i < n; i++) {
            if (!picks[i].found) continue;
            ord++;
            const ConstellationPick *pk = &picks[i];
            int32 *pl = lp_idmap_lookup(lens, &pk->id);
            int32 plen = pl ? *pl : 0;
            double r = sqrt(((pk->c[0] * pk->c[0] + pk->c[1] * pk->c[1]) + pk->c[2] * pk->c[2]) + pk->c[3] * pk->c[3]);
            Datum v[9] = {
                Int32GetDatum(ord),
                id_datum(&pk->id),
                Float8GetDatum(pk->c[0]),
                Float8GetDatum(pk->c[1]),
                Float8GetDatum(pk->c[2]),
                Float8GetDatum(pk->c[3]),
                Float8GetDatum(r),
                Int32GetDatum(plen),
                Int64GetDatum(pk->hilbert)
            };
            bool nl[9] = { false };
            set_put(fcinfo, ts, td, v, nl);
            pfree(DatumGetPointer(v[1]));
        }
    }
    PG_FINALLY();
    {
        for (int p = 0; p < nparts; p++) {
            if (hp[p].scan) index_endscan(hp[p].scan);
            if (hp[p].slot) ExecDropSingleTupleTableSlot(hp[p].slot);
            if (hp[p].idx) index_close(hp[p].idx, NoLock);
            if (hp[p].part) table_close(hp[p].part, NoLock);
        }
        table_close(parent, NoLock);
        pfree(ordered);
        pfree(hp);
        pfree(picks);
        lp_vec_free(&distinct_ids);
        lp_idmap_free(seen);
        lp_idmap_free(lens);
    }
    PG_END_TRY();
    return (Datum)0;
}
