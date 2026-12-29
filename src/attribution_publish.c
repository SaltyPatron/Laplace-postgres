#include "attribution_internal.h"
#include "publication_batch.h"

static int publish_attest_cmp(const void *a, const void *b)
{
    const MeasureAttestItem *x = a, *y = b;
    int c = (x->partition > y->partition) - (x->partition < y->partition);
    if (c) return c;
    c = lp_id_cmp(&x->claim, &y->claim);
    if (c) return c;
    c = lp_id_cmp(&x->witness, &y->witness);
    if (c) return c;
    if (x->has_lin != y->has_lin) return (int)x->has_lin - (int)y->has_lin;
    return x->has_lin ? lp_id_cmp(&x->lineage, &y->lineage) : 0;
}

static void fold_publish_attest_items(MeasureAttestItemVec *items)
{
    if (items->n <= 1) return;
    lp_sort(items->v, items->n, sizeof(*items->v), publish_attest_cmp);
    size_t keep = 0;
    for (size_t i = 0; i < items->n; i++) {
        if (keep > 0 && items->v[keep - 1].partition == items->v[i].partition
            && lp_id_eq(&items->v[keep - 1].claim, &items->v[i].claim)
            && lp_id_eq(&items->v[keep - 1].witness, &items->v[i].witness)
            && items->v[keep - 1].has_lin == items->v[i].has_lin
            && (!items->v[i].has_lin || lp_id_eq(&items->v[keep - 1].lineage, &items->v[i].lineage))) {
            MeasureAttestItem *dst = &items->v[keep - 1];
            const MeasureAttestItem *src = &items->v[i];
            if (dst->claim_tier != src->claim_tier) dst->claim_tier = 0;
            if (dst->games > PG_INT64_MAX - src->games || dst->tokens > PG_INT64_MAX - src->tokens)
                lp_pg_attr_series_invalid();
            int64 total_games = dst->games + src->games;
            double dst_wins = dst->has_wins ? dst->wins : dst->score * (double)dst->games;
            double src_wins = src->has_wins ? src->wins : src->score * (double)src->games;
            double total_wins = dst_wins + src_wins;
            dst->games = total_games;
            dst->tokens += src->tokens;
            dst->wins = total_wins;
            dst->has_wins = (dst->has_wins && src->has_wins);
            dst->score = total_games > 0 ? fmin(1.0, fmax(0.0, total_wins / (double)total_games)) : 0.0;
            if (src->has_pos && (!dst->has_pos || src->pos < dst->pos)) { dst->pos = src->pos; dst->has_pos = true; }
            if (src->has_trust) {
                dst->trust = dst->has_trust ? fmax(dst->trust, src->trust) : src->trust;
                dst->has_trust = true;
            }
        } else {
            items->v[keep++] = items->v[i];
        }
    }
    items->n = keep;
}

/* Disjoint half-open ranges are independent. A claim's entire series
 * belongs to exactly one transaction, including repeated observations. */
typedef struct {
    const lp_id *lo, *hi;
    int64 rows;
} PublishRange;

static IndexScanDesc pending_range_scan(Relation rel, AttrNumber claim, Oid native_id,
                                        Snapshot snap, const PublishRange *range, Relation *index)
{
    Oid oid = lp_pg_attr_find_claim_btree_index(rel, claim);
    if (!OidIsValid(oid))
        ereport(ERROR, (errmsg("range publication requires the stage claim index")));
    Relation idx = *index = index_open(oid, AccessShareLock);
    ScanKeyData keys[2];
    int nkeys = 0;
    for (int side = 0; side < 2; side++) {
        const lp_id *bound = side ? range->hi : range->lo;
        if (!bound) continue;
        StrategyNumber strategy = side ? BTLessStrategyNumber : BTGreaterEqualStrategyNumber;
        Oid op = get_opfamily_member(idx->rd_opfamily[0], native_id, native_id, strategy);
        ScanKeyEntryInitialize(&keys[nkeys], 0, 1, strategy, native_id,
                               idx->rd_indcollation[0], get_opcode(op), PointerGetDatum(bound));
        nkeys++;
    }
    IndexScanDesc scan = index_beginscan(rel, idx, snap, NULL, nkeys, 0);
    index_rescan(scan, keys, nkeys, NULL, 0);
    return scan;
}

static void scan_pending_leaf(bytea *payload, Oid scan_oid, Oid native_id, Oid att_oid, PartitionKey att_pkey, PartitionDesc att_pdesc,
                              Snapshot snap, uint16_t bucket_mask, uint16_t sub_mask,
                              bool has_wit_override, const lp_id *wit_override,
                              MeasureAttestItemVec *items, size_t *fold_threshold, PublishRange *range)
{
    Oid types[] = {native_id, native_id, native_id, INT8OID, INT8OID, FLOAT8OID, INT4OID, FLOAT8OID, FLOAT8OID, INT2OID};
    LpBatchReader *batch = payload ? lp_batch_open(payload, lengthof(types), types) : NULL;
    Relation rel = batch ? NULL : table_open(scan_oid, AccessShareLock);
    if (!batch && (rel->rd_rel->relkind != RELKIND_RELATION || rel->rd_rel->relpersistence != RELPERSISTENCE_UNLOGGED)) {
        table_close(rel, NoLock);
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_stage_publish_attestations requires UNLOGGED pending leaf partitions")));
    }
    AttrNumber pc = batch ? 1 : lp_pg_attr_require_attnum(scan_oid, "claim", native_id, NULL);
    AttrNumber pw = batch ? 2 : lp_pg_attr_require_attnum(scan_oid, "witness", native_id, NULL);
    AttrNumber pl = batch ? 3 : lp_pg_attr_require_attnum(scan_oid, "lineage", native_id, NULL);
    AttrNumber pg_col = batch ? 4 : lp_pg_attr_require_attnum(scan_oid, "games", InvalidOid, NULL);
    AttrNumber ptok = batch ? 5 : lp_pg_attr_require_attnum(scan_oid, "tokens", InvalidOid, NULL);
    AttrNumber pscore = batch ? 6 : lp_pg_attr_require_attnum(scan_oid, "score", InvalidOid, NULL);
    AttrNumber ppos = batch ? 7 : lp_pg_attr_require_attnum(scan_oid, "position", INT4OID, NULL);
    AttrNumber ptrust = batch ? 8 : lp_pg_attr_require_attnum(scan_oid, "trust", InvalidOid, NULL);
    AttrNumber pwins = batch ? 9 : get_attnum(scan_oid, "wins");
    AttrNumber ptier = batch ? 10 : get_attnum(scan_oid, "claim_tier");
    if (!batch && ptier != InvalidAttrNumber && get_atttype(scan_oid, ptier) != INT2OID)
        ereport(ERROR, (errcode(ERRCODE_DATATYPE_MISMATCH), errmsg("pending claim_tier must be smallint")));
    Oid tg = batch ? INT8OID : get_atttype(scan_oid, pg_col);
    Oid ttok = batch ? INT8OID : get_atttype(scan_oid, ptok);
    Oid tscore = batch ? FLOAT8OID : get_atttype(scan_oid, pscore);
    Oid ttrust = batch ? FLOAT8OID : get_atttype(scan_oid, ptrust);
    Oid twins = batch ? FLOAT8OID : (pwins != InvalidAttrNumber) ? get_atttype(scan_oid, pwins) : InvalidOid;

    Relation idx = NULL;
    IndexScanDesc ordered = range && (range->lo || range->hi)
        ? pending_range_scan(rel, pc, native_id, snap, range, &idx) : NULL;
    TableScanDesc pscan = batch || ordered ? NULL : table_beginscan(rel, snap, 0, NULL);
    TupleTableSlot *pslot = batch ? lp_batch_slot(batch) : table_slot_create(rel, NULL);
    while (batch ? lp_batch_next(batch) : ordered ? index_getnext_slot(ordered, ForwardScanDirection, pslot)
                   : table_scan_getnextslot(pscan, ForwardScanDirection, pslot)) {
        CHECK_FOR_INTERRUPTS();
        bool nc = false, nw = false, nl = false, ng = false, nt = false, ns = false, np = false, ntr = false;
        MeasureAttestItem m = {0};
        Datum v = slot_getattr(pslot, pc, &nc);
        if (nc) lp_pg_attr_series_invalid();
        memcpy(m.claim.b, DatumGetPointer(v), sizeof(lp_id));
        if (!((bucket_mask >> (m.claim.b[0] >> 4)) & 1u)) { ExecClearTuple(pslot); continue; }
        if (sub_mask != 0xFFFFu && !((sub_mask >> (m.claim.b[0] & 0x0Fu)) & 1u)) { ExecClearTuple(pslot); continue; }
        if (range) range->rows++;
        if (ptier != InvalidAttrNumber) {
            bool missing = false;
            Datum value = slot_getattr(pslot, ptier, &missing);
            if (!missing) {
                int16 tier = DatumGetInt16(value);
                if (tier < 1 || tier > 255) lp_pg_attr_series_invalid();
                m.claim_tier = (uint8)tier;
            }
        }
        if (has_wit_override) {
            m.witness = *wit_override;
        } else {
            v = slot_getattr(pslot, pw, &nw);
            if (nw) lp_pg_attr_series_invalid();
            memcpy(m.witness.b, DatumGetPointer(v), sizeof(lp_id));
        }
        v = slot_getattr(pslot, pl, &nl);
        m.has_lin = !nl;
        if (!nl) memcpy(m.lineage.b, DatumGetPointer(v), sizeof(lp_id));
        m.games = lp_pg_attr_read_int64_slot(pslot, pg_col, tg, &ng);
        if (ng || m.games <= 0) lp_pg_attr_series_invalid();
        m.tokens = lp_pg_attr_read_int64_slot(pslot, ptok, ttok, &nt);
        if (nt) lp_pg_attr_series_invalid();
        m.tokens = Max(m.tokens, m.games);
        m.score = lp_pg_attr_read_float8_slot(pslot, pscore, tscore, &ns);
        if (ns) lp_pg_attr_series_invalid();
        if (pwins != InvalidAttrNumber) {
            bool nwi = false;
            double wv = lp_pg_attr_read_float8_slot(pslot, pwins, twins, &nwi);
            if (!nwi) { m.wins = wv; m.has_wins = true; }
        }
        v = slot_getattr(pslot, ppos, &np);
        m.has_pos = !np;
        if (!np) m.pos = DatumGetInt32(v);
        m.trust = lp_pg_attr_read_float8_slot(pslot, ptrust, ttrust, &ntr);
        if (ntr || !isfinite(m.score) || m.score < 0 || m.score > 1 ||
            !isfinite(m.trust) || m.trust < -1 || m.trust > 1 ||
            (m.has_wins && (!isfinite(m.wins) || m.wins < 0 || m.wins > m.games)))
            lp_pg_attr_series_invalid();
        m.has_trust = true;
        m.partition = lp_pg_enrichment_partition(att_oid, att_pkey, att_pdesc, PointerGetDatum(&m.claim));
        lp_push(items, m);
        if (items->n >= *fold_threshold) {
            fold_publish_attest_items(items);
            size_t grow = items->n / 2u;
            if (grow < 262144u) grow = 262144u;
            size_t next_thresh = items->n + grow;
            if (next_thresh < 524288u) next_thresh = 524288u;
            *fold_threshold = next_thresh;
        }
        ExecClearTuple(pslot);
    }
    if (batch) { lp_batch_close(batch); return; }
    ExecDropSingleTupleTableSlot(pslot);
    if (ordered) {
        index_endscan(ordered);
        index_close(idx, NoLock);
    } else table_endscan(pscan);
    table_close(rel, NoLock);
}

typedef struct {
    lp_vec(lp_id) ids;
} PubWitVec;

static void pub_collect_wit(const lp_id *id, const lp_id *lineage, double trust, void *context)
{
    (void)lineage; (void)trust;
    PubWitVec *v = context;
    lp_push(&v->ids, *id);
}

typedef struct {
    lp_id trunk;
    bool from_new;
    bool ambiguous;
} PubAliasEntry;

typedef struct {
    lp_idmap *new_wmap;
    lp_idmap *by_first;
} PubAliasCtx;

static void pub_visit_wit_path(const lp_id *id, Datum path, Datum mask, void *context)
{
    (void)mask;
    PubAliasCtx *c = context;
    bytea *ewkb = lp_pg_path_ewkb(path);
    lp_pg_path_ends ends = lp_pg_path_endpoints(ewkb);
    pfree(ewkb);
    if (!ends.found) return;
    bool is_new = (c->new_wmap && lp_idmap_find(c->new_wmap, id) >= 0);
    bool fresh = false;
    PubAliasEntry *e = lp_idmap_get(c->by_first, &ends.first, &fresh);
    if (fresh) {
        *e = (PubAliasEntry){ .trunk = *id, .from_new = is_new, .ambiguous = false };
    } else if (is_new && !e->from_new) {
        *e = (PubAliasEntry){ .trunk = *id, .from_new = true, .ambiguous = false };
    } else if (is_new == e->from_new && !lp_id_eq(&e->trunk, id)) {
        e->ambiguous = true;
    }
}

static void publish_rows(MeasureAttestItemVec items, Oid native_id, lp_idmap *new_wmap,
                         bool has_wit_override, lp_id wit_override, bool ranged, PublishRange range,
                         bool derive_affected, Oid affected_oid, uint16_t bucket_mask, uint16_t sub_mask,
                         bool interactive, LpBatchResult *result)
{
    const Oid *parts = NULL, *pks = NULL;
    int nparts = lp_pg_canonical_partitions("attestation", &parts, &pks, NULL, NULL);

    int64 admitted = 0;
    if (items.n > 0) {
        /* Resolve witness self-registrations and strip redundant witness-level (lineage, trust)
         * from normal testimony rows; dependence-class overrides retain explicit (lineage, trust). */
        lp_idmap *item_wits = lp_idmap_new();
        for (size_t i = 0; i < items.n; i++) lp_idmap_put(item_wits, &items.v[i].witness, NULL);
        lp_idmap *reg_map = lp_idmap_sized(sizeof(PgSeriesWitness));
        lp_pg_lookup_witnesses(lp_idmap_keys(item_wits), lp_idmap_count(item_wits), true, lp_pg_witness_metadata, reg_map);

        /* Multi-witness template sources (e.g. witness {dir}) stage provisional
         * witness-name IDs while streaming before the final Merkle trunks exist.
         * When no scalar witness_override is active and an unregistered pending
         * witness matches the first metadata vertex of a registered witness trunk,
         * resolve it cleanly to that registered trunk (preferring new_wmap). */
        if (!interactive && !has_wit_override && lp_idmap_count(reg_map) < lp_idmap_count(item_wits)) {
            PubWitVec all_wits = {0};
            lp_pg_scan_all_witnesses(pub_collect_wit, &all_wits);
            if (all_wits.ids.n > 0) {
                PubAliasCtx actx = {
                    .new_wmap = new_wmap,
                    .by_first = lp_idmap_sized(sizeof(PubAliasEntry))
                };
                lp_pg_lookup_paths(all_wits.ids.v, all_wits.ids.n, false, pub_visit_wit_path, &actx);
                lp_idmap *resolved_wits = lp_idmap_new();
                for (size_t i = 0; i < items.n; i++) {
                    if (lp_idmap_find(reg_map, &items.v[i].witness) >= 0) continue;
                    const PubAliasEntry *e = lp_idmap_lookup(actx.by_first, &items.v[i].witness);
                    if (e && !e->ambiguous) {
                        items.v[i].witness = e->trunk;
                        lp_idmap_put(resolved_wits, &e->trunk, NULL);
                    }
                }
                if (lp_idmap_count(resolved_wits) > 0) {
                    lp_pg_lookup_witnesses(lp_idmap_keys(resolved_wits), lp_idmap_count(resolved_wits),
                                           true, lp_pg_witness_metadata, reg_map);
                }
                lp_idmap_free(resolved_wits);
                lp_idmap_free(actx.by_first);
            }
            lp_vec_free(&all_wits.ids);
        }

        lp_vec(WitnessRegItem) to_reg = {0};
        lp_idmap *inferred = lp_idmap_sized(sizeof(WitnessRegItem));
        lp_idmap *fresh_wits = lp_idmap_new();
        for (size_t i = 0; i < items.n; i++) {
            const MeasureAttestItem *m = &items.v[i];
            if (lp_idmap_find(reg_map, &m->witness) >= 0) continue;
            lp_idmap_put(fresh_wits, &m->witness, NULL);
            bool fresh = false;
            WitnessRegItem *inf = lp_idmap_get(inferred, &m->witness, &fresh);
            if (fresh || (inf->has_lin && !m->has_lin)) {
                *inf = (WitnessRegItem){
                    .id = m->witness,
                    .lineage = m->lineage,
                    .trust = m->trust,
                    .has_lin = m->has_lin
                };
            }
        }
        for (size_t i = 0; i < lp_idmap_count(inferred); i++) {
            const WitnessRegItem *inf = lp_idmap_at(inferred, i);
            PgSeriesWitness *rw = lp_idmap_get(reg_map, &inf->id, NULL);
            *rw = (PgSeriesWitness){
                .trust = inf->trust,
                .lineage = inf->lineage,
                .has_lineage = inf->has_lin ? 1 : 0
            };
            if ((bucket_mask == 0xFFFFu || ((bucket_mask >> (inf->id.b[0] >> 4)) & 1u))
                && (sub_mask == 0xFFFFu || ((sub_mask >> (inf->id.b[0] & 0x0Fu)) & 1u)))
                lp_push(&to_reg, *inf);
        }
        if (to_reg.n > 0) lp_pg_attr_upsert_witness_registrations(to_reg.v, to_reg.n, native_id);
        lp_vec_free(&to_reg);
        lp_idmap_free(inferred);
        lp_idmap_free(item_wits);

        for (size_t i = 0; i < items.n; i++) {
            MeasureAttestItem *m = &items.v[i];
            const PgSeriesWitness *rw = lp_idmap_lookup(reg_map, &m->witness);
            if (rw && m->has_lin == (rw->has_lineage != 0)
                && (!m->has_lin || lp_id_eq(&m->lineage, &rw->lineage))
                && m->trust == rw->trust) {
                m->has_lin = false;
                m->has_trust = false;
            }
        }
        lp_idmap_free(reg_map);

        fold_publish_attest_items(&items);

        /* Count distinct (witness, claim) admitted for new witnesses directly from sorted items. */
        if (new_wmap && lp_idmap_count(new_wmap) > 0) {
            for (size_t i = 0; i < items.n; i++) {
                if (lp_idmap_find(new_wmap, &items.v[i].witness) < 0) continue;
                if (i == 0
                    || !lp_id_eq(&items.v[i - 1].claim, &items.v[i].claim)
                    || !lp_id_eq(&items.v[i - 1].witness, &items.v[i].witness))
                    admitted++;
            }
        }

        size_t array_ids = Min((MaxAllocSize - ARR_OVERHEAD_NONULLS(1)) / sizeof(lp_id), (size_t)LP_PG_SEARCH_ARRAY_CHUNK);
        for (size_t begin = 0; begin < items.n;) {
            CHECK_FOR_INTERRUPTS();
            size_t end = begin + 1;
            while (end < items.n && items.v[end].partition == items.v[begin].partition) end++;

            Oid partOid = items.v[begin].partition;
            PgRelWriter w;
            lp_pg_attr_writer_open(&w, partOid, false);
            Oid pkOid = InvalidOid;
            for (int p = 0; p < nparts; p++) if (parts[p] == partOid) { pkOid = pks[p]; break; }
            if (!OidIsValid(pkOid)) pkOid = RelationGetPrimaryKeyIndex(w.rel, false);
            if (!OidIsValid(pkOid)) ereport(ERROR, (errmsg("Native attestation: partition has no primary index")));

            AttrNumber ac = get_attnum(partOid, "claim");
            AttrNumber aw = get_attnum(partOid, "witness");
            AttrNumber al = get_attnum(partOid, "lineage");
            AttrNumber ag = get_attnum(partOid, "games");
            AttrNumber atok = get_attnum(partOid, "tokens");
            AttrNumber ascore = get_attnum(partOid, "score");
            AttrNumber apos = get_attnum(partOid, "position");
            AttrNumber atrust = get_attnum(partOid, "trust");

            lp_vec(lp_id) probe_claims = {0};
            lp_id single_w = {0};
            bool has_single_w = false, multi_w = false;
            for (size_t i = begin; i < end; i++) {
                if (lp_idmap_find(fresh_wits, &items.v[i].witness) >= 0) continue;
                if (!has_single_w) { single_w = items.v[i].witness; has_single_w = true; }
                else if (!multi_w && !lp_id_eq(&single_w, &items.v[i].witness)) multi_w = true;
                if (!probe_claims.n || !lp_id_eq(&probe_claims.v[probe_claims.n - 1], &items.v[i].claim))
                    lp_push(&probe_claims, items.v[i].claim);
            }
            if (probe_claims.n > 0) {
                /* A whole leaf for one named reading can be compared in
                 * witness order. Subranges must use claim keys to avoid
                 * reading that same witness once for every interval. */
                bool whole = ranged && !range.lo && !range.hi && has_wit_override &&
                    has_single_w && !multi_w && lp_id_eq(&wit_override, &single_w);
                Relation idx = whole ? lp_pg_testimony_index(w.rel, aw, ag) : NULL;
                bool by_witness = idx != NULL;
                if (!idx) idx = index_open(pkOid, AccessShareLock);
                Oid eq_op = get_opfamily_member(idx->rd_opfamily[0], native_id, native_id, BTEqualStrategyNumber);
                RegProcedure eq_proc = get_opcode(eq_op);
                bool use_witness_key = (!by_witness && has_single_w && !multi_w && idx->rd_index &&
                                        idx->rd_index->indnkeyatts >= 2 &&
                                        idx->rd_index->indkey.values[0] == ac &&
                                        idx->rd_index->indkey.values[1] == aw);
                int nkeys = use_witness_key ? 2 : 1;
                Oid weq_op = use_witness_key ? get_opfamily_member(idx->rd_opfamily[1], native_id, native_id, BTEqualStrategyNumber) : InvalidOid;
                RegProcedure weq_proc = use_witness_key ? get_opcode(weq_op) : InvalidOid;
                IndexScanDesc iscan = index_beginscan(w.rel, idx, w.snap, NULL, nkeys, 0);
                size_t stride = by_witness ? probe_claims.n : array_ids;
                for (size_t off = 0; off < probe_claims.n; off += stride) {
                    CHECK_FOR_INTERRUPTS();
                    ArrayType *wanted = NULL;
                    ScanKeyData sk[2];
                    if (by_witness) {
                        ScanKeyEntryInitialize(&sk[0], 0, 1, BTEqualStrategyNumber, native_id,
                                               idx->rd_indcollation[0], eq_proc, PointerGetDatum(&single_w));
                    } else {
                        size_t chunk = Min(array_ids, probe_claims.n - off);
                        wanted = id_array_of(native_id, probe_claims.v + off, (int)chunk);
                        ScanKeyEntryInitialize(&sk[0], SK_SEARCHARRAY, 1, BTEqualStrategyNumber, native_id,
                                               idx->rd_indcollation[0], eq_proc, PointerGetDatum(wanted));
                    }
                    if (use_witness_key) {
                        ScanKeyEntryInitialize(&sk[1], 0, 2, BTEqualStrategyNumber, native_id,
                                               idx->rd_indcollation[1], weq_proc, PointerGetDatum(&single_w));
                    }
                    index_rescan(iscan, sk, nkeys, NULL, 0);
                    while (index_getnext_slot(iscan, ForwardScanDirection, w.old_slot)) {
                        CHECK_FOR_INTERRUPTS();
                        bool mc = false, mw = false, ml = false;
                        Datum vc = slot_getattr(w.old_slot, ac, &mc);
                        Datum vw = slot_getattr(w.old_slot, aw, &mw);
                        Datum vl = slot_getattr(w.old_slot, al, &ml);
                        if (!mc && !mw) {
                            MeasureAttestItem key_item = {
                                .partition = partOid,
                                .claim = *(const lp_id *)DatumGetPointer(vc),
                                .witness = *(const lp_id *)DatumGetPointer(vw),
                                .has_lin = !ml
                            };
                            if (!ml) key_item.lineage = *(const lp_id *)DatumGetPointer(vl);
                            MeasureAttestItem *hit = bsearch(&key_item, items.v + begin, end - begin,
                                                             sizeof(*items.v), publish_attest_cmp);
                            if (hit) {
                                hit->tid = w.old_slot->tts_tid;
                                hit->found = true;
                                MeasureFillCtx proposed = {hit, ac, aw, al, ag, atok, ascore, apos, atrust, false};
                                hit->unchanged = lp_pg_attr_row_matches(&w, lp_pg_attr_fill_attestation_slot, &proposed);
                            }
                        }
                        ExecClearTuple(w.old_slot);
                    }
                    if (wanted) pfree(wanted);
                }
                index_endscan(iscan);
                index_close(idx, NoLock);
            }
            lp_vec_free(&probe_claims);

            MeasureFillCtx fctx = { NULL, ac, aw, al, ag, atok, ascore, apos, atrust, false };
            for (size_t i = begin; i < end; i++) {
                CHECK_FOR_INTERRUPTS();
                fctx.item = &items.v[i];
                if (items.v[i].found) {
                    if (!items.v[i].unchanged)
                        lp_pg_attr_writer_update_tid(&w, &items.v[i].tid, lp_pg_attr_fill_attestation_slot, &fctx, false);
                } else {
                    if (interactive) admitted++;
                    TupleTableSlot *ins_slot = lp_pg_attr_writer_acquire_insert_slot(&w);
                    lp_pg_attr_fill_attestation_slot(NULL, ins_slot, &fctx);
                    lp_pg_attr_writer_commit_insert_slot(&w);
                }
            }
            lp_pg_attr_writer_flush_inserts(&w);
            lp_pg_attr_writer_close(&w);
            begin = end;
        }
        lp_idmap_free(fresh_wits);
        CommandCounterIncrement();
    }

    lp_idmap *derived_claims = NULL;
    uint16_t derived_buckets = 0;
    if (derive_affected && bucket_mask != 0 && items.n > 0) {
        derived_claims = lp_idmap_sized(sizeof(uint8));
        for (size_t i = 0; i < items.n; i++) {
            bool fresh;
            uint8 *tier = lp_idmap_get(derived_claims, &items.v[i].claim, &fresh);
            if (fresh) *tier = items.v[i].claim_tier;
            else if (*tier != items.v[i].claim_tier) *tier = 0;
            derived_buckets |= (uint16_t)(1u << (items.v[i].claim.b[0] >> 4));
        }
    }
    lp_vec_free(&items);
    if (new_wmap) lp_idmap_free(new_wmap);

    int64 consensus_rows = 0;
    if (derive_affected) {
        if (derived_claims && lp_idmap_count(derived_claims) > 0)
            consensus_rows = lp_pg_attr_attest_tiered_ex(InvalidOid, native_id, derived_claims, derived_buckets,
                                                         derived_claims, ranged ? PG_RIVALRY_ISOLATED : PG_RIVALRY_EXPAND);
        if (derived_claims) lp_idmap_free(derived_claims);
    } else if (OidIsValid(affected_oid) && bucket_mask != 0 && sub_mask != 0) {
        lp_idmap *claims = lp_idmap_new();
        uint16_t buckets = 0;
        lp_pg_attr_collect_stage_claims_masked(affected_oid, native_id, bucket_mask, sub_mask, claims, &buckets);
        if (lp_idmap_count(claims) > 0)
            consensus_rows = lp_pg_attr_attest_stage_core(InvalidOid, native_id, claims, buckets);
        lp_idmap_free(claims);
    }

    result->admitted = admitted;
    result->standings = consensus_rows;
}

void lp_batch_testimony(bytea *observations, LpBatchResult *result)
{
    Oid att_oid = lp_pg_relation("attestation");
    lp_pg_attr_require_rel_priv(att_oid, ACL_SELECT | ACL_INSERT | ACL_UPDATE);
    Oid native_id = get_atttype(att_oid, get_attnum(att_oid, "claim"));
    Relation parent = table_open(att_oid, RowExclusiveLock);
    PartitionKey key = RelationGetPartitionKey(parent);
    PartitionDesc parts = key ? RelationGetPartitionDesc(parent, true) : NULL;
    MeasureAttestItemVec items = {0};
    size_t threshold = SIZE_MAX;
    scan_pending_leaf(observations, InvalidOid, native_id, att_oid, key, parts, GetActiveSnapshot(),
                      UINT16_MAX, UINT16_MAX, false, NULL, &items, &threshold, NULL);
    table_close(parent, NoLock);
    publish_rows(items, native_id, NULL, false, (lp_id){0}, false, (PublishRange){0},
                 true, InvalidOid, UINT16_MAX, UINT16_MAX, true, result);
}

PG_FUNCTION_INFO_V1(laplace_stage_publish_attestations);
Datum laplace_stage_publish_attestations(PG_FUNCTION_ARGS)
{
    if (PG_ARGISNULL(0))
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_stage_publish_attestations requires an UNLOGGED pending stage table")));
    Oid pending_oid = PG_GETARG_OID(0);
    lp_pg_attr_require_stage_kind_ex(pending_oid, false, true, "laplace_stage_publish_attestations requires an UNLOGGED pending stage table");
    lp_pg_attr_require_rel_priv(pending_oid, ACL_SELECT);

    Oid affected_oid = (PG_NARGS() > 1 && !PG_ARGISNULL(1)) ? PG_GETARG_OID(1) : InvalidOid;
    bool derive_affected = (OidIsValid(affected_oid) && affected_oid == pending_oid);
    if (OidIsValid(affected_oid) && !derive_affected) {
        lp_pg_attr_require_stage_kind(affected_oid, true, "laplace_stage_publish_attestations requires an UNLOGGED affected stage table");
        lp_pg_attr_require_rel_priv(affected_oid, ACL_SELECT);
    }

    bool has_wit_override = (PG_NARGS() > 4 && !PG_ARGISNULL(4));
    lp_id wit_override = {0};
    if (has_wit_override) memcpy(wit_override.b, DatumGetPointer(PG_GETARG_DATUM(4)), sizeof(lp_id));

    Oid att_oid = lp_pg_relation("attestation");
    lp_pg_attr_require_rel_priv(att_oid, ACL_SELECT | ACL_INSERT | ACL_UPDATE);
    Oid native_id = get_atttype(att_oid, get_attnum(att_oid, "claim"));

    Relation pending_rel = table_open(pending_oid, AccessShareLock);
    bool pending_partitioned = (pending_rel->rd_rel->relkind == RELKIND_PARTITIONED_TABLE);

    Relation att_parent = table_open(att_oid, AccessShareLock);
    PartitionKey pkey = RelationGetPartitionKey(att_parent);
    PartitionDesc pdesc = pkey ? RelationGetPartitionDesc(att_parent, true) : NULL;

    uint16_t bucket_mask = 0xFFFFu;
    if (PG_NARGS() > 3 && !PG_ARGISNULL(3)) {
        int32 raw_mask = PG_GETARG_INT32(3);
        if (raw_mask < 0 || raw_mask > 0xFFFF)
            ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                            errmsg("laplace_stage_publish_attestations: bucket_mask must be in 0..65535")));
        bucket_mask = (uint16_t)raw_mask;
    }

    uint16_t sub_mask = 0xFFFFu;
    if (PG_NARGS() == 6 && !PG_ARGISNULL(5)) {
        int32 raw_sub = PG_GETARG_INT32(5);
        if (raw_sub < 0 || raw_sub > 0xFFFF)
            ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                            errmsg("laplace_stage_publish_attestations: sub_mask must be in 0..65535")));
        sub_mask = (uint16_t)raw_sub;
    }

    PublishRange range = {0};
    bool ranged = PG_NARGS() == 7;
    if (ranged) {
        if (get_fn_expr_argtype(fcinfo->flinfo, 6) != native_id)
            ereport(ERROR, (errcode(ERRCODE_DATATYPE_MISMATCH),
                            errmsg("claim range requires two blake3 bounds")));
        if (pending_partitioned || (OidIsValid(affected_oid) && !derive_affected))
            ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                            errmsg("range publication requires one pending leaf and derived or null affected claims")));
        if (!PG_ARGISNULL(5)) range.lo = (const lp_id *)PG_GETARG_POINTER(5);
        if (!PG_ARGISNULL(6)) range.hi = (const lp_id *)PG_GETARG_POINTER(6);
        if (range.lo && range.hi && memcmp(range.lo, range.hi, sizeof(lp_id)) >= 0)
            ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                            errmsg("claim range must be increasing")));
    }
    MeasureAttestItemVec items = {0};
    size_t fold_threshold = 524288u;
    Snapshot snap = GetActiveSnapshot();
    if (bucket_mask != 0 && sub_mask != 0) {
        if (pending_partitioned) {
            PartitionKey ppkey = RelationGetPartitionKey(pending_rel);
            PartitionDesc ppdesc = ppkey ? RelationGetPartitionDesc(pending_rel, true) : NULL;
            Oid targets[16];
            int nt = 0;
            if (ppdesc && ppdesc->nparts > 0) {
                for (int b = 0; b < 16; b++) {
                    if (!((bucket_mask >> b) & 1u)) continue;
                    lp_id probe = {{0}};
                    probe.b[0] = (uint8_t)(b << 4);
                    Oid part = lp_pg_enrichment_partition(pending_oid, ppkey, ppdesc, PointerGetDatum(&probe));
                    if (!OidIsValid(part)) continue;
                    bool dup = false;
                    for (int k = 0; k < nt; k++) if (targets[k] == part) { dup = true; break; }
                    if (!dup && nt < 16) targets[nt++] = part;
                }
            }
            for (int k = 0; k < nt; k++)
                scan_pending_leaf(NULL, targets[k], native_id, att_oid, pkey, pdesc, snap,
                                  bucket_mask, sub_mask, has_wit_override, &wit_override, &items, &fold_threshold, NULL);
        } else {
            scan_pending_leaf(NULL, pending_oid, native_id, att_oid, pkey, pdesc, snap,
                              bucket_mask, sub_mask, has_wit_override, &wit_override, &items, &fold_threshold, ranged ? &range : NULL);
        }
    }
    table_close(pending_rel, NoLock);
    table_close(att_parent, NoLock);

    lp_idmap *new_wmap = NULL;
    if (PG_NARGS() > 2 && !PG_ARGISNULL(2)) {
        int nw = 0;
        lp_id *wids = ids_of(PG_GETARG_ARRAYTYPE_P(2), &nw);
        if (nw > 0) {
            new_wmap = lp_idmap_new();
            for (int i = 0; i < nw; i++) lp_idmap_put(new_wmap, &wids[i], NULL);
        }
        pfree(wids);
    }

    LpBatchResult result = {0};
    publish_rows(items, native_id, new_wmap, has_wit_override, wit_override, ranged, range,
                 derive_affected, affected_oid, bucket_mask, sub_mask, false, &result);
    TupleDesc desc;
    if (get_call_result_type(fcinfo, NULL, &desc) != TYPEFUNC_COMPOSITE)
        ereport(ERROR, (errmsg("laplace_stage_publish_attestations requires composite result")));
    Datum vals[3] = { Int64GetDatum(result.admitted), Int64GetDatum(result.standings), Int64GetDatum(range.rows) };
    bool nulls[3] = { false, false, false };
    PG_RETURN_DATUM(HeapTupleGetDatum(heap_form_tuple(BlessTupleDesc(desc), vals, nulls)));
}
