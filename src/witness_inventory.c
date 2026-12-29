/* Fast zero-SPI witness inventory: structural umbrella->group witness hierarchy
 * from the Merkle DAG plus sub-10ms B-tree/MCV testimony estimation with zero
 * attestation heap scans. */
#include "realize_internal.h"
#include "access/nbtree.h"
#include "access/relation.h"
#include "access/table.h"
#include "catalog/pg_statistic.h"
#include "storage/bufmgr.h"
#include "utils/lsyscache.h"
#include "utils/syscache.h"
#include <ctype.h>
#include <math.h>
#include <string.h>

typedef struct {
    lp_id witness;
    lp_id lineage;
    lp_id record_id;
    lp_id content_id;
    lp_id parent_witness;
    double trust;
    int64 content_parts;
    int64 testimony_approx;
    bool has_lin;
    bool has_path;
    bool has_content;
    bool has_parent;
} WitnessInvRow;

typedef struct {
    lp_vec(WitnessInvRow) rows;
    lp_vec(lp_id) wids;
    lp_vec(lp_id) cids;
    lp_idmap *by_w;
    lp_idmap *by_content;   /* content_id -> owner row index (first seen) */
    lp_idmap *rec_counts;
} WitnessInvCollect;

static void inv_witness_visit(const lp_id *id, const lp_id *lineage, double trust, void *context)
{
    WitnessInvCollect *c = context;
    size_t idx = c->rows.n;
    WitnessInvRow r = {
        .witness = *id,
        .trust = trust,
        .has_lin = (lineage != NULL),
    };
    if (lineage) r.lineage = *lineage;
    lp_push(&c->rows, r);
    lp_push(&c->wids, *id);
    *(size_t *)lp_idmap_get(c->by_w, id, NULL) = idx;
}

static void inv_trunk_path(const lp_id *id, Datum path, Datum mask, void *context)
{
    (void)mask;
    WitnessInvCollect *c = context;
    size_t *pidx = lp_idmap_lookup(c->by_w, id);
    if (!pidx) return;
    ScopedGeo g = geo_of(path);
    if (g.p.n == 0) { geo_free(&g); return; }
    WitnessInvRow *r = &c->rows.v[*pidx];
    r->record_id = lp_path_id(g.p, 0);
    size_t plen = lp_path_len(g.p);
    r->content_parts = plen > PG_INT64_MAX ? PG_INT64_MAX : (int64)plen;
    r->has_path = true;
    (*(int64 *)lp_idmap_get(c->rec_counts, &r->record_id, NULL))++;
    if (g.p.n >= 2) {
        r->content_id = lp_path_id(g.p, 1);
        r->has_content = true;
        bool fresh = false;
        size_t *owner = lp_idmap_get(c->by_content, &r->content_id, &fresh);
        if (fresh) {
            *owner = *pidx;
            lp_push(&c->cids, r->content_id);
        }
    }
    geo_free(&g);
}

static void inv_content_path(const lp_id *id, Datum path, Datum mask, void *context)
{
    (void)mask;
    WitnessInvCollect *c = context;
    size_t *pidx = lp_idmap_lookup(c->by_content, id);
    if (!pidx) return;
    ScopedGeo g = geo_of(path);
    if (g.p.n == 0) { geo_free(&g); return; }
    WitnessInvRow *owner = &c->rows.v[*pidx];
    size_t clen = lp_path_len(g.p);
    owner->content_parts = clen > PG_INT64_MAX ? PG_INT64_MAX : (int64)clen;
    /* Structural parent discovery: if any child vertex of this witness's
     * content composition is itself a registered witness (e.g. witness_groups
     * from source_group_trunks), link that child to this umbrella witness. */
    for (size_t i = 0; i < g.p.n; i++) {
        lp_id child = lp_path_id(g.p, i);
        size_t *cidx = lp_idmap_lookup(c->by_w, &child);
        if (cidx && *cidx != *pidx) {
            WitnessInvRow *ch = &c->rows.v[*cidx];
            if (!ch->has_parent) {
                ch->parent_witness = owner->witness;
                ch->has_parent = true;
            }
        }
    }
    geo_free(&g);
}

static int cmp_id_bytes(const lp_id *a, const lp_id *b)
{
    return memcmp(a->b, b->b, sizeof(lp_id));
}

static bool bt_item_key(IndexTuple itup, TupleDesc desc, lp_id *out)
{
    bool isnull = true;
    Datum d = index_getattr(itup, 1, desc, &isnull);
    if (isnull) return false;
    memcpy(out->b, DatumGetPointer(d), sizeof(lp_id));
    return true;
}

/* Descend nbtree `idx` from `root` down to `target_level` (0 = leaf, 1 = level-1
 * internal), returning a pinned & share-locked buffer at `target_level` whose
 * subtree is the leftmost one that may contain `target`, or InvalidBuffer. */
static Buffer bt_descend_left(Relation idx, BlockNumber root, uint32 target_level, const lp_id *target)
{
    TupleDesc desc = RelationGetDescr(idx);
    BlockNumber cur = root;
    while (cur != P_NONE) {
        CHECK_FOR_INTERRUPTS();
        Buffer buf = ReadBuffer(idx, cur);
        LockBuffer(buf, BUFFER_LOCK_SHARE);
        Page page = BufferGetPage(buf);
        BTPageOpaque opaque = BTPageGetOpaque(page);

        if (P_IGNORE(opaque)) {
            BlockNumber next = opaque->btpo_next;
            UnlockReleaseBuffer(buf);
            cur = next;
            continue;
        }
        /* Handle concurrent right-splits: move right only if high key < target. */
        if (!P_RIGHTMOST(opaque)) {
            ItemId hi = PageGetItemId(page, P_HIKEY);
            if (ItemIdIsNormal(hi)) {
                lp_id hk;
                if (bt_item_key((IndexTuple)PageGetItem(page, hi), desc, &hk) &&
                    cmp_id_bytes(&hk, target) < 0) {
                    BlockNumber next = opaque->btpo_next;
                    UnlockReleaseBuffer(buf);
                    cur = next;
                    continue;
                }
            }
        }
        if (opaque->btpo_level <= target_level)
            return buf;

        OffsetNumber first = P_FIRSTDATAKEY(opaque);
        OffsetNumber maxoff = PageGetMaxOffsetNumber(page);
        if (maxoff < first) {
            UnlockReleaseBuffer(buf);
            return InvalidBuffer;
        }
        /* Binary search [first+1 .. maxoff] for the rightmost pivot strictly < target. */
        OffsetNumber chosen = first;
        if (maxoff > first) {
            OffsetNumber lo = first + 1, hi = maxoff;
            while (lo <= hi) {
                OffsetNumber mid = lo + (hi - lo) / 2;
                IndexTuple itup = (IndexTuple)PageGetItem(page, PageGetItemId(page, mid));
                lp_id pk;
                if (!bt_item_key(itup, desc, &pk) || cmp_id_bytes(&pk, target) < 0) {
                    chosen = mid;
                    lo = mid + 1;
                } else {
                    if (mid == first + 1) break;
                    hi = mid - 1;
                }
            }
        }
        IndexTuple down = (IndexTuple)PageGetItem(page, PageGetItemId(page, chosen));
        cur = BTreeTupleGetDownLink(down);
        UnlockReleaseBuffer(buf);
    }
    return InvalidBuffer;
}

/* Count level-1 internal downlinks whose key range can contain `target`. */
static int64 bt_count_level1_leaves(Relation idx, BlockNumber root, const lp_id *target)
{
    TupleDesc desc = RelationGetDescr(idx);
    Buffer buf = bt_descend_left(idx, root, 1, target);
    int64 leaves = 0;
    int pages = 0;
    const int MAX_INTERNAL_PAGES = 4096;

    while (BufferIsValid(buf) && pages < MAX_INTERNAL_PAGES) {
        CHECK_FOR_INTERRUPTS();
        pages++;
        Page page = BufferGetPage(buf);
        BTPageOpaque opaque = BTPageGetOpaque(page);
        if (P_IGNORE(opaque)) {
            BlockNumber next = opaque->btpo_next;
            UnlockReleaseBuffer(buf);
            buf = (next != P_NONE) ? ReadBuffer(idx, next) : InvalidBuffer;
            if (BufferIsValid(buf)) LockBuffer(buf, BUFFER_LOCK_SHARE);
            continue;
        }
        OffsetNumber first = P_FIRSTDATAKEY(opaque);
        OffsetNumber maxoff = PageGetMaxOffsetNumber(page);
        bool done = false;
        OffsetNumber last_lt = InvalidOffsetNumber;
        for (OffsetNumber off = first; off <= maxoff; off++) {
            IndexTuple itup = (IndexTuple)PageGetItem(page, PageGetItemId(page, off));
            lp_id pk;
            int c;
            if (off == first && BTreeTupleGetNAtts(itup, idx) == 0) {
                c = -1;
            } else if (!bt_item_key(itup, desc, &pk)) {
                c = -1;
            } else {
                c = cmp_id_bytes(&pk, target);
            }
            if (c < 0) {
                last_lt = off;
            } else if (c == 0) {
                if (last_lt != InvalidOffsetNumber && leaves == 0) {
                    leaves++;
                    last_lt = InvalidOffsetNumber;
                }
                leaves++;
            } else {
                if (last_lt != InvalidOffsetNumber && leaves == 0)
                    leaves++;
                done = true;
                break;
            }
        }
        if (!done && last_lt != InvalidOffsetNumber && leaves == 0)
            leaves++;

        if (done || P_RIGHTMOST(opaque)) {
            UnlockReleaseBuffer(buf);
            buf = InvalidBuffer;
            break;
        }
        /* Check high key before moving right. */
        ItemId hi = PageGetItemId(page, P_HIKEY);
        if (ItemIdIsNormal(hi)) {
            lp_id hk;
            if (bt_item_key((IndexTuple)PageGetItem(page, hi), desc, &hk) &&
                cmp_id_bytes(&hk, target) > 0) {
                UnlockReleaseBuffer(buf);
                buf = InvalidBuffer;
                break;
            }
        }
        BlockNumber next = opaque->btpo_next;
        UnlockReleaseBuffer(buf);
        buf = InvalidBuffer;
        if (next == P_NONE) break;
        buf = ReadBuffer(idx, next);
        LockBuffer(buf, BUFFER_LOCK_SHARE);
    }
    if (BufferIsValid(buf))
        UnlockReleaseBuffer(buf);
    return leaves;
}

static int64 bt_estimate_witness_in_partition(Relation idx, BlockNumber root, uint32 root_level,
                                              const lp_id *target, lp_idmap *mcv_map)
{
    if (root == P_NONE) return 0;
    TupleDesc desc = RelationGetDescr(idx);
    Buffer buf = bt_descend_left(idx, root, 0, target);
    if (!BufferIsValid(buf)) return 0;

    const int MAX_EXACT_LEAVES = 4;
    int64 exact_rows = 0;
    int visited = 0;
    int matched_leaves = 0;
    bool finished = false;

    while (BufferIsValid(buf) && visited < MAX_EXACT_LEAVES) {
        CHECK_FOR_INTERRUPTS();
        Page page = BufferGetPage(buf);
        BTPageOpaque opaque = BTPageGetOpaque(page);
        if (P_IGNORE(opaque)) {
            BlockNumber next = opaque->btpo_next;
            UnlockReleaseBuffer(buf);
            buf = (next != P_NONE) ? ReadBuffer(idx, next) : InvalidBuffer;
            if (BufferIsValid(buf)) LockBuffer(buf, BUFFER_LOCK_SHARE);
            continue;
        }
        visited++;
        OffsetNumber first = P_FIRSTDATAKEY(opaque);
        OffsetNumber maxoff = PageGetMaxOffsetNumber(page);
        int64 page_rows = 0;
        for (OffsetNumber off = first; off <= maxoff; off++) {
            ItemId iid = PageGetItemId(page, off);
            if (!ItemIdIsNormal(iid) || ItemIdIsDead(iid)) continue;
            IndexTuple itup = (IndexTuple)PageGetItem(page, iid);
            lp_id k;
            if (!bt_item_key(itup, desc, &k)) continue;
            int c = cmp_id_bytes(&k, target);
            if (c < 0) continue;
            if (c > 0) { finished = true; break; }
            page_rows += BTreeTupleIsPosting(itup) ? (int64)BTreeTupleGetNPosting(itup) : 1;
        }
        exact_rows += page_rows;
        if (page_rows > 0) matched_leaves++;

        if (finished || P_RIGHTMOST(opaque)) {
            finished = true;
            UnlockReleaseBuffer(buf);
            buf = InvalidBuffer;
            break;
        }
        BlockNumber next = opaque->btpo_next;
        UnlockReleaseBuffer(buf);
        buf = (next != P_NONE) ? ReadBuffer(idx, next) : InvalidBuffer;
        if (BufferIsValid(buf)) LockBuffer(buf, BUFFER_LOCK_SHARE);
    }
    if (BufferIsValid(buf))
        UnlockReleaseBuffer(buf);

    if (finished || matched_leaves == 0)
        return exact_rows;

    /* Large witness spanning > 4 leaf pages in this partition.
     * Prefer pg_statistic MCV estimate if available and consistent. */
    if (mcv_map) {
        int64 *mcv = lp_idmap_lookup(mcv_map, target);
        if (mcv && *mcv >= exact_rows)
            return *mcv;
    }

    /* Fallback without ANALYZE dependency: count level-1 leaf downlinks
     * multiplied by measured postings per matched leaf page. */
    if (root_level >= 1) {
        int64 leaf_span = bt_count_level1_leaves(idx, root, target);
        if (leaf_span > matched_leaves) {
            double per_leaf = (double)exact_rows / (double)matched_leaves;
            double est = per_leaf * (double)leaf_span;
            if (est >= (double)PG_INT64_MAX) return PG_INT64_MAX;
            int64 out = (int64)llround(est);
            return out > exact_rows ? out : exact_rows;
        }
    }
    return exact_rows;
}

static void estimate_testimony_counts(WitnessInvCollect *c, const bool *keep)
{
    const Oid *parts = NULL;
    int nparts = lp_pg_canonical_partitions("attestation", &parts, NULL, NULL, NULL);
    for (int p = 0; p < nparts; p++) {
        CHECK_FOR_INTERRUPTS();
        Relation part = table_open(parts[p], AccessShareLock);
        AttrNumber aw = get_attnum(parts[p], "witness");
        AttrNumber ag = get_attnum(parts[p], "games");
        Relation idx = lp_pg_testimony_index(part, aw, ag);
        if (!idx) {
            table_close(part, NoLock);
            continue;
        }

        BlockNumber root = P_NONE;
        uint32 root_level = 0;
        if (RelationGetNumberOfBlocks(idx) > BTREE_METAPAGE) {
            Buffer metabuf = ReadBuffer(idx, BTREE_METAPAGE);
            LockBuffer(metabuf, BUFFER_LOCK_SHARE);
            BTMetaPageData *metad = BTPageGetMeta(BufferGetPage(metabuf));
            root = metad->btm_fastroot;
            root_level = metad->btm_fastlevel;
            UnlockReleaseBuffer(metabuf);
        }

        lp_idmap *mcv_map = NULL;
        float4 reltuples = part->rd_rel->reltuples;
        if (root != P_NONE && reltuples > 0.0f) {
            HeapTuple stup = SearchSysCache3(STATRELATTINH,
                                             ObjectIdGetDatum(parts[p]),
                                             Int16GetDatum(aw),
                                             BoolGetDatum(false));
            if (HeapTupleIsValid(stup)) {
                AttStatsSlot sslot;
                if (get_attstatsslot(&sslot, stup, STATISTIC_KIND_MCV, InvalidOid,
                                     ATTSTATSSLOT_VALUES | ATTSTATSSLOT_NUMBERS)) {
                    if (sslot.nvalues > 0 && sslot.nnumbers == sslot.nvalues) {
                        mcv_map = lp_idmap_sized(sizeof(int64));
                        for (int k = 0; k < sslot.nvalues; k++) {
                            lp_id wid;
                            memcpy(wid.b, DatumGetPointer(sslot.values[k]), sizeof(lp_id));
                            int64 est = (int64)llround((double)sslot.numbers[k] * (double)reltuples);
                            if (est > 0)
                                *(int64 *)lp_idmap_get(mcv_map, &wid, NULL) = est;
                        }
                    }
                    free_attstatsslot(&sslot);
                }
                ReleaseSysCache(stup);
            }
        }

        if (root != P_NONE) {
            for (size_t i = 0; i < c->rows.n; i++) {
                if (keep && !keep[i]) continue;
                int64 add = bt_estimate_witness_in_partition(idx, root, root_level,
                                                             &c->rows.v[i].witness, mcv_map);
                if (add > 0) {
                    if (c->rows.v[i].testimony_approx > PG_INT64_MAX - add)
                        c->rows.v[i].testimony_approx = PG_INT64_MAX;
                    else
                        c->rows.v[i].testimony_approx += add;
                }
            }
        }

        if (mcv_map) lp_idmap_free(mcv_map);
        index_close(idx, NoLock);
        table_close(part, NoLock);
    }
}

static bool ascii_ci_eq(const char *a, size_t alen, const char *b, size_t blen)
{
    if (alen != blen) return false;
    for (size_t i = 0; i < alen; i++) {
        if (tolower((unsigned char)a[i]) != tolower((unsigned char)b[i]))
            return false;
    }
    return true;
}

static void id_to_hex32(const lp_id *id, char out[33])
{
    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < 16; i++) {
        out[2 * i]     = hex[id->b[i] >> 4];
        out[2 * i + 1] = hex[id->b[i] & 0x0f];
    }
    out[32] = '\0';
}

PG_FUNCTION_INFO_V1(laplace_witness_inventory);
Datum laplace_witness_inventory(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_witness_inventory", &td);
    char *filter = NULL;
    size_t filter_len = 0;
    if (PG_NARGS() > 0 && !PG_ARGISNULL(0)) {
        filter = text_to_cstring(PG_GETARG_TEXT_PP(0));
        filter_len = strlen(filter);
    }

    WitnessInvCollect c = {
        .by_w = lp_idmap_sized(sizeof(size_t)),
        .by_content = lp_idmap_sized(sizeof(size_t)),
        .rec_counts = lp_idmap_sized(sizeof(int64)),
    };
    lp_idmap *t = lp_idmap_sized(sizeof(TNode));
    lp_realizer *walk = lp_realizer_new();
    StringInfoData *names = NULL;
    bool *keep = NULL;

    PG_TRY(); {
        lp_pg_scan_all_witnesses(inv_witness_visit, &c);
        if (c.wids.n > 0) {
            lp_pg_lookup_paths_tiers(c.wids.v, c.wids.n, false, 1, -1, inv_trunk_path, &c);
            if (c.cids.n > 0)
                lp_pg_lookup_paths_tiers(c.cids.v, c.cids.n, false, 1, -1, inv_content_path, &c);
            for (size_t i = 0; i < c.rows.n; i++)
                if (c.rows.v[i].has_path) lp_pg_realize_tnode(t, &c.rows.v[i].record_id);
            lp_pg_realize_read_levels(t, CurrentMemoryContext, true, NULL);

            names = palloc0(sizeof(StringInfoData) * c.rows.n);
            if (filter) keep = palloc0(sizeof(bool) * c.rows.n);
            for (size_t i = 0; i < c.rows.n; i++) {
                initStringInfo(&names[i]);
                if (c.rows.v[i].has_path)
                    lp_pg_realize_render(walk, t, &c.rows.v[i].record_id, &names[i]);
                if (filter) {
                    char whex[33], rhex[33];
                    id_to_hex32(&c.rows.v[i].witness, whex);
                    if (ascii_ci_eq(names[i].data, (size_t)names[i].len, filter, filter_len) ||
                        ascii_ci_eq(whex, 32, filter, filter_len)) {
                        keep[i] = true;
                    } else if (c.rows.v[i].has_path) {
                        id_to_hex32(&c.rows.v[i].record_id, rhex);
                        if (ascii_ci_eq(rhex, 32, filter, filter_len))
                            keep[i] = true;
                    }
                }
            }
            estimate_testimony_counts(&c, keep);
        }

        for (size_t i = 0; i < c.rows.n; i++) {
            if (keep && !keep[i]) continue;
            const WitnessInvRow *r = &c.rows.v[i];
            text *name_t = cstring_to_text_with_len(names[i].data, names[i].len);
            int64 readings = 0;
            if (r->has_path) {
                int64 *cnt = lp_idmap_lookup(c.rec_counts, &r->record_id);
                if (cnt) readings = *cnt;
            }
            Datum v[9] = {
                id_datum(&r->witness),
                Float8GetDatum(r->trust),
                r->has_lin ? id_datum(&r->lineage) : (Datum)0,
                r->has_path ? id_datum(&r->record_id) : (Datum)0,
                r->has_parent ? id_datum(&r->parent_witness) : (Datum)0,
                PointerGetDatum(name_t),
                Int64GetDatum(r->content_parts),
                Int64GetDatum(readings),
                Int64GetDatum(r->testimony_approx),
            };
            bool nl[9] = {
                false, false, !r->has_lin, !r->has_path, !r->has_parent,
                false, false, false, false,
            };
            set_put(fcinfo, ts, td, v, nl);
            pfree(DatumGetPointer(v[0]));
            if (r->has_lin) pfree(DatumGetPointer(v[2]));
            if (r->has_path) pfree(DatumGetPointer(v[3]));
            if (r->has_parent) pfree(DatumGetPointer(v[4]));
            pfree(name_t);
        }
    } PG_FINALLY(); {
        if (names) {
            for (size_t i = 0; i < c.rows.n; i++)
                if (names[i].data) pfree(names[i].data);
            pfree(names);
        }
        if (keep) pfree(keep);
        if (filter) pfree(filter);
        lp_idmap_free(t);
        lp_realizer_free(walk);
        lp_idmap_free(c.by_w);
        lp_idmap_free(c.by_content);
        lp_idmap_free(c.rec_counts);
        lp_vec_free(&c.rows);
        lp_vec_free(&c.wids);
        lp_vec_free(&c.cids);
    } PG_END_TRY();
    return (Datum)0;
}
