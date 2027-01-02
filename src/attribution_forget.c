#include "attribution_internal.h"
#include "witness_record.h"

int64 lp_pg_attr_sweep_orphan_map(lp_idmap *cand, Oid native_id);

typedef struct ForgetWitness {
    lp_id lineage;
    double trust;
    bool has_lineage;
    bool named;
    struct ForgetWitness *next_parent;
} ForgetWitness;

static void forget_collect_wit(const lp_id *id, const lp_id *lineage, double trust, void *context)
{
    ForgetWitness *w = lp_idmap_get(context, id, NULL);
    *w = (ForgetWitness){.trust=trust, .has_lineage=lineage != NULL};
    if (lineage) w->lineage = *lineage;
}

typedef struct {
    lp_idmap *registered;
    lp_idmap *parents;
    lp_idmap *members;
} ForgetGroups;

typedef struct {
    ForgetGroups *groups;
    const lp_id *exclude;
    lp_idmap *id_map;
    lp_idmap *rec_map;
    lp_idmap *witness_started_recs;
    lp_idmap *roots;
    lp_idmap *protected_roots;
    size_t resolved_ids;
    bool invert;
} ForgetWitSelectCtx;

static void forget_wit_path_visit(const lp_id *id, Datum path, Datum mask, void *context)
{
    (void)mask;
    ForgetWitSelectCtx *c = context;
    ScopedGeo g = geo_of(path);
    ForgetWitness *w = lp_idmap_lookup(c->groups->registered, id);
    lp_id first;
    w->named = lp_pg_witness_record(g.p, &first);
    uint32_t *matched = lp_idmap_lookup(c->id_map, id);
    bool matches_id = matched != NULL;
    bool matches_rec = w->named && lp_idmap_find(c->rec_map, &first) >= 0;
    if (matched && !*matched) {
        *matched = 1;
        c->resolved_ids++;
    }
    if (matches_rec)
        lp_idmap_put(c->witness_started_recs, &first, NULL);

    if ((matches_id || matches_rec) == c->invert) {
        if (c->invert) lp_idmap_put(c->protected_roots, id, NULL);
        return;
    }
    if (c->exclude && lp_id_eq(id, c->exclude)) return;
    bool fresh;
    lp_idmap_put(c->roots, id, &fresh);

    /* source_group_trunks puts one group trunk or the list of group
     * trunks at position two, before optional metadata claims. Registry
     * storage is stable once the registration scan has finished. */
    if (fresh && w->named && (g.p.n == 2 || g.p.n == 3) &&
        lp_path_run(g.p, 0) == 1 && lp_path_run(g.p, 1) == 1 && !lp_path_said(g.p, 1)) {
        lp_id content = lp_path_id(g.p, 1);
        ForgetWitness **parents = lp_idmap_get(c->groups->parents, &content, NULL);
        w->next_parent = *parents;
        *parents = w;
    }
}

static bool same_registration(const ForgetWitness *a, const ForgetWitness *b)
{
    return b && b->named && a->trust == b->trust && a->has_lineage == b->has_lineage &&
           (!a->has_lineage || lp_id_eq(&a->lineage, &b->lineage));
}

/* A reference in a claim, file or arbitrary descendant does not transfer
 * authority. Validate the entire group before selecting any of its members. */
static void forget_group_visit(ForgetGroups *groups, const lp_id *id, lp_path path)
{
    ForgetWitness **owners = lp_idmap_lookup(groups->parents, id);
    if (!owners || !path.n) return;
    ForgetWitness *member = lp_idmap_lookup(groups->registered, id);
    if (member) {
        for (ForgetWitness *p = *owners; p; p = p->next_parent)
            if (same_registration(p, member)) {
                lp_idmap_put(groups->members, id, NULL);
                return;
            }
        return;
    }
    for (size_t i = 0; i < path.n; i++) {
        if (lp_path_said(path, i)) return;
        lp_id child = lp_path_id(path, i);
        ForgetWitness *w = lp_idmap_lookup(groups->registered, &child);
        if (!w || !w->named || (member && !same_registration(member, w))) return;
        member = w;
    }
    for (ForgetWitness *p = *owners; p; p = p->next_parent)
        if (same_registration(p, member)) {
            for (size_t i = 0; i < path.n; i++) {
                lp_id child = lp_path_id(path, i);
                lp_idmap_put(groups->members, &child, NULL);
            }
            return;
        }
}

typedef struct {
    ForgetGroups *groups;
    lp_idmap *seen;
    lp_idmap *next;
    lp_idmap *claims;
    lp_mask claim_bit;
} ForgetBfsCtx;

static void forget_bfs_visit(const lp_id *id, Datum path, Datum mask, void *context)
{
    ForgetBfsCtx *c = context;
    ScopedGeo g = geo_of(path);
    if (c->groups) forget_group_visit(c->groups, id, g.p);
    for (size_t i = 0; i < g.p.n; i++) {
        lp_id child = lp_path_id(g.p, i);
        bool fresh = false;
        lp_idmap_put(c->seen, &child, &fresh);
        if (fresh) lp_idmap_put(c->next, &child, NULL);
    }

    if (c->claims && (lp_pg_phys_mask_w0(mask) & c->claim_bit) != 0 && lp_path_len(g.p) >= 2)
        lp_idmap_put(c->claims, id, NULL);
    geo_free(&g);
}

/* Compare whole frontiers before fetching paths. A shared composition
 * retains all descendants, even when another path reaches it at a different
 * depth. The orphan sweep still checks incoming references outside both
 * sources. Structural sharing says nothing about the witness's votes. */
static lp_idmap *forget_advance(lp_idmap *frontier, lp_idmap *seen,
                                lp_idmap *other, lp_idmap *claims, lp_mask claim_bit,
                                ForgetGroups *groups)
{
    lp_idmap *next = lp_idmap_new();
    ForgetBfsCtx ctx = {.groups=groups, .seen=seen, .next=next, .claims=claims, .claim_bit=claim_bit};
    const lp_id *keys = lp_idmap_keys(frontier);
    size_t n = lp_idmap_count(frontier);
    lp_id *unique = NULL;
    if (other && n) {
        unique = palloc_extended(sizeof(*unique) * n, MCXT_ALLOC_HUGE);
        size_t count = 0;
        for (size_t i = 0; i < n; i++)
            if (lp_idmap_find(other, keys+i) < 0) unique[count++] = keys[i];
        keys = unique;
        n = count;
    }
    if (n) lp_pg_lookup_paths(keys, n, claims != NULL, forget_bfs_visit, &ctx);
    if (unique) pfree(unique);
    lp_idmap_free(frontier);
    return next;
}

typedef struct {
    lp_id id;
    Oid partition;
} PartProbeItem;

static int forget_tid_cmp(const void *a, const void *b)
{
    return (int)ItemPointerCompare((ItemPointer)a, (ItemPointer)b);
}

static void forget_testimony_batch(Oid part, ItemPointerData *tids, size_t count)
{
    PgRelWriter w;
    lp_pg_attr_writer_open(&w, part, false);
    if (count > 1) lp_sort(tids, count, sizeof(*tids), forget_tid_cmp);
    for (size_t i = 0; i < count; i++) {
        CHECK_FOR_INTERRUPTS();
        if (!lp_pg_attr_writer_delete_tid(&w, tids + i))
            ereport(ERROR, (errcode(ERRCODE_T_R_SERIALIZATION_FAILURE),
                            errmsg("witness testimony changed during retirement")));
    }
    lp_pg_attr_writer_close(&w);
}

static int part_probe_cmp(const void *a, const void *b)
{
    const PartProbeItem *x = a, *y = b;
    int c = (x->partition > y->partition) - (x->partition < y->partition);
    return c ? c : lp_id_cmp(&x->id, &y->id);
}

static void collect_present_consensus_claims(const lp_id *ids, size_t n, Oid native_id, lp_idmap *present_out)
{
    if (!n) return;

    Oid con_oid = lp_pg_relation("consensus");
    Relation parent = table_open(con_oid, AccessShareLock);
    PartitionKey pkey = RelationGetPartitionKey(parent);
    PartitionDesc pdesc = pkey ? RelationGetPartitionDesc(parent, true) : NULL;

    PartProbeItem *items = palloc_extended(sizeof(*items) * n, MCXT_ALLOC_HUGE);
    for (size_t i = 0; i < n; i++) {
        items[i] = (PartProbeItem){
            .id = ids[i],
            .partition = lp_pg_enrichment_partition(con_oid, pkey, pdesc, PointerGetDatum(&ids[i]))
        };
    }
    table_close(parent, NoLock);
    lp_sort(items, n, sizeof(*items), part_probe_cmp);

    const Oid *parts = NULL, *pks = NULL;
    int nparts = lp_pg_canonical_partitions("consensus", &parts, &pks, NULL, NULL);
    size_t array_ids = Min((MaxAllocSize - ARR_OVERHEAD_NONULLS(1)) / sizeof(lp_id), (size_t)262144u);
    Snapshot snap = GetActiveSnapshot();

    for (size_t begin = 0; begin < n;) {
        CHECK_FOR_INTERRUPTS();
        size_t end = begin + 1;
        while (end < n && items[end].partition == items[begin].partition) end++;
        if (end - begin > array_ids) end = begin + array_ids;
        size_t len = end - begin;

        Oid partOid = items[begin].partition;
        Relation part = table_open(partOid, AccessShareLock);
        Oid pkOid = InvalidOid;
        for (int p = 0; p < nparts; p++) if (parts[p] == partOid) { pkOid = pks[p]; break; }
        if (!OidIsValid(pkOid)) pkOid = RelationGetPrimaryKeyIndex(part, false);
        if (!OidIsValid(pkOid)) ereport(ERROR, (errmsg("Native consensus: partition has no primary index")));
        Relation idx = index_open(pkOid, AccessShareLock);
        AttrNumber ac = get_attnum(partOid, "claim");

        Datum *vals = palloc(sizeof(Datum) * len);
        for (size_t k = 0; k < len; k++) vals[k] = PointerGetDatum(&items[begin + k].id);
        ArrayType *wanted = construct_array(vals, (int)len, native_id, sizeof(lp_id), false, TYPALIGN_CHAR);
        pfree(vals);

        Oid eq_op = get_opfamily_member(idx->rd_opfamily[0], native_id, native_id, BTEqualStrategyNumber);
        ScanKeyData sk;
        ScanKeyEntryInitialize(&sk, SK_SEARCHARRAY, 1, BTEqualStrategyNumber, native_id,
                               idx->rd_indcollation[0], get_opcode(eq_op), PointerGetDatum(wanted));
        IndexScanDesc scan = index_beginscan(part, idx, snap, NULL, 1, 0);
        index_rescan(scan, &sk, 1, NULL, 0);
        TupleTableSlot *slot = table_slot_create(part, NULL);
        while (index_getnext_slot(scan, ForwardScanDirection, slot)) {
            bool nul = false;
            Datum vc = slot_getattr(slot, ac, &nul);
            if (!nul) lp_idmap_put(present_out, (const lp_id *)DatumGetPointer(vc), NULL);
            ExecClearTuple(slot);
        }
        ExecDropSingleTupleTableSlot(slot);
        index_endscan(scan);
        pfree(wanted);
        index_close(idx, NoLock);
        table_close(part, NoLock);
        begin = end;
    }
    pfree(items);
}

PG_FUNCTION_INFO_V1(laplace_forget_witnesses);
Datum laplace_forget_witnesses(PG_FUNCTION_ARGS)
{
    Oid att_oid = lp_pg_relation("attestation");
    Oid con_oid = lp_pg_relation("consensus");
    Oid path_oid = lp_pg_relation("physicality");
    Oid ent_oid = lp_pg_relation("entity");
    lp_pg_attr_require_rel_priv(att_oid, ACL_SELECT | ACL_DELETE);
    lp_pg_attr_require_rel_priv(con_oid, ACL_SELECT | ACL_INSERT | ACL_UPDATE | ACL_DELETE);
    lp_pg_attr_require_rel_priv(path_oid, ACL_SELECT | ACL_DELETE);
    lp_pg_attr_require_rel_priv(ent_oid, ACL_SELECT | ACL_DELETE);

    DirectFunctionCall2(pg_advisory_xact_lock_int4, Int32GetDatum(1279348803), Int32GetDatum(-2));
    LockRelationOid(att_oid, ShareRowExclusiveLock);
    /* A direct SQL call may have waited on a publisher since its statement
     * snapshot. Resolve the exclusions and the deletion in the same view. */
    PushActiveSnapshot(GetTransactionSnapshot());

    Oid native_id = get_atttype(ent_oid, get_attnum(ent_oid, "id"));
    lp_idmap *id_map = lp_idmap_new();
    lp_idmap *rec_map = lp_idmap_new();
    if (PG_NARGS() > 0 && !PG_ARGISNULL(0)) {
        int n = 0; lp_id *ids = ids_of(PG_GETARG_ARRAYTYPE_P(0), &n);
        for (int i = 0; i < n; i++) lp_idmap_put(id_map, &ids[i], NULL);
        pfree(ids);
    }
    if (PG_NARGS() > 1 && !PG_ARGISNULL(1)) {
        int n = 0; lp_id *recs = ids_of(PG_GETARG_ARRAYTYPE_P(1), &n);
        for (int i = 0; i < n; i++) lp_idmap_put(rec_map, &recs[i], NULL);
        pfree(recs);
    }
    bool invert = (PG_NARGS() > 2 && !PG_ARGISNULL(2)) ? PG_GETARG_BOOL(2) : false;
    bool has_exclude = (PG_NARGS() > 3 && !PG_ARGISNULL(3));
    lp_id exclude_trunk = {0};
    if (has_exclude) memcpy(exclude_trunk.b, DatumGetPointer(PG_GETARG_DATUM(3)), sizeof(lp_id));

    /* A positive selector can only resolve through registration. In
     * particular an ordinary holder starting with the same text is not
     * a source, even if it contains a registered witness. */
    ForgetGroups groups = {
        .registered=lp_idmap_sized(sizeof(ForgetWitness)),
        .parents=lp_idmap_sized(sizeof(ForgetWitness *)),
        .members=lp_idmap_new()
    };
    lp_pg_scan_all_witnesses(forget_collect_wit, groups.registered);
    bool retained = has_exclude && lp_idmap_find(groups.registered, &exclude_trunk) >= 0;

    lp_idmap *witness_started_recs = lp_idmap_new();
    lp_idmap *roots = lp_idmap_new();
    lp_idmap *protected_roots = invert ? lp_idmap_new() : NULL;
    ForgetWitSelectCtx sctx = {
        .groups = &groups,
        .exclude = has_exclude ? &exclude_trunk : NULL,
        .id_map = id_map,
        .rec_map = rec_map,
        .witness_started_recs = witness_started_recs,
        .roots = roots,
        .protected_roots = protected_roots,
        .invert = invert
    };
    if (lp_idmap_count(groups.registered))
        lp_pg_lookup_paths(lp_idmap_keys(groups.registered), lp_idmap_count(groups.registered),
                           false, forget_wit_path_visit, &sctx);

    /* Negative selectors can expand a withdrawal. Every distinct selector
     * must resolve to a registered witness, including in direct SQL calls. */
    if ((has_exclude && !retained) ||
        (invert && (!lp_idmap_count(protected_roots) ||
                    sctx.resolved_ids != lp_idmap_count(id_map) ||
                    lp_idmap_count(witness_started_recs) != lp_idmap_count(rec_map))))
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("unresolved witness exclusion")));

    lp_idmap_free(witness_started_recs);
    lp_idmap_free(id_map);
    lp_idmap_free(rec_map);

    lp_vec(lp_id) root_list = {0};
    for (size_t i = 0; i < lp_idmap_count(roots); i++) {
        const lp_id *r = lp_idmap_key(roots, i);
        lp_push(&root_list, *r);
    }

    int64 wit_removed = (int64)root_list.n;
    int64 ent_removed = 0, stand_recomputed = 0, orphaned = 0;

    if (root_list.n > 0) {
        /* 1. Traverse downward structural closure from selected witness roots. */
        lp_idmap *seen = lp_idmap_new();
        lp_idmap *frontier = lp_idmap_new();
        lp_idmap *valid_claims = lp_idmap_new();
        for (size_t i = 0; i < root_list.n; i++) {
            lp_idmap_put(seen, &root_list.v[i], NULL);
            lp_idmap_put(frontier, &root_list.v[i], NULL);
        }
        lp_mask claim_bit = lp_pg_kind_mask(LP_KIND_CLAIM);
        lp_idmap *keep = NULL, *keep_frontier = NULL;
        if (retained) {
            keep = lp_idmap_new();
            keep_frontier = lp_idmap_new();
            lp_idmap_put(keep, &exclude_trunk, NULL);
            lp_idmap_put(keep_frontier, &exclude_trunk, NULL);
        }
        size_t depth = 0;
        while (lp_idmap_count(frontier) > 0) {
            CHECK_FOR_INTERRUPTS();
            if (keep_frontier && lp_idmap_count(keep_frontier))
                keep_frontier = forget_advance(keep_frontier, keep, seen, NULL, 0, NULL);
            frontier = forget_advance(frontier, seen, keep, valid_claims, claim_bit,
                                      depth == 1 ? &groups : NULL);
            depth++;
        }
        lp_idmap_free(frontier);
        if (keep_frontier) lp_idmap_free(keep_frontier);

        for (size_t i = 0; i < lp_idmap_count(groups.members); i++) {
            const lp_id *w = lp_idmap_key(groups.members, i);
            if (lp_idmap_find(roots, w) >= 0) continue;
            if (protected_roots && lp_idmap_find(protected_roots, w) >= 0)
                ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                                errmsg("withdrawal includes a retained witness")));
            if (keep && lp_idmap_find(keep, w) >= 0) continue;
            lp_push(&root_list, *w);
        }
        wit_removed = (int64)root_list.n;

        /* Keep only candidates present in entity (matching JOIN entity in forget.c). */
        size_t nseen = lp_idmap_count(seen);
        const lp_id *seen_keys = lp_idmap_keys(seen);
        bool *present = palloc0(nseen ? nseen : 1);
        if (nseen > 0) lp_pg_present(seen_keys, nseen, present);
        lp_idmap *candidates = lp_idmap_new();
        for (size_t i = 0; i < nseen; i++)
            if (present[i] && (!keep || lp_idmap_find(keep, &seen_keys[i]) < 0))
                lp_idmap_put(candidates, &seen_keys[i], NULL);
        if (keep) lp_idmap_free(keep);
        pfree(present);
        lp_idmap_free(seen);

        /* Also inspect any consensus claims among candidates. */
        lp_idmap *cons_in_cand = lp_idmap_new();
        collect_present_consensus_claims(lp_idmap_keys(candidates), lp_idmap_count(candidates), native_id, cons_in_cand);
        lp_vec(lp_id) stale_cons = {0};
        for (size_t i = 0; i < lp_idmap_count(cons_in_cand); i++) {
            const lp_id *cid = lp_idmap_key(cons_in_cand, i);
            if (lp_idmap_find(valid_claims, cid) < 0)
                lp_push(&stale_cons, *cid);
        }
        lp_idmap_free(cons_in_cand);

        /* The witness index supplies both the exact rows to retire and the
         * claims to recompute, including testimony outside a structural path.
         * Do not seek every shared claim again through the primary key. */
        lp_idmap *claims_to_replay = lp_idmap_new();
        uint16_t claim_buckets = 0;
        lp_pg_testimony_claims(root_list.v, root_list.n, claims_to_replay, forget_testimony_batch);
        for (size_t i = 0; i < lp_idmap_count(claims_to_replay); i++)
            claim_buckets |= (uint16_t)(1u << (lp_idmap_key(claims_to_replay, i)->b[0] >> 4));
        elog(DEBUG1,"Laplace retirement: %zu structural candidates, %zu distinct testimony claims",
             lp_idmap_count(candidates),lp_idmap_count(claims_to_replay));
        for (size_t i = 0; i < lp_idmap_count(valid_claims); i++) {
            const lp_id *cid = lp_idmap_key(valid_claims, i);
            if (lp_idmap_find(candidates, cid) >= 0) {
                lp_idmap_put(claims_to_replay, cid, NULL);
                claim_buckets |= (uint16_t)(1u << (cid->b[0] >> 4));
            }
        }
        lp_idmap_free(valid_claims);

        /* The partial witness index omits registrations. Look up only the
         * selected roots here and require claim = witness for each row. */
        {
            const Oid *att_parts = NULL, *att_pks = NULL;
            int n_att = lp_pg_canonical_partitions("attestation", &att_parts, &att_pks, NULL, NULL);
            size_t ndel = root_list.n;

            Relation att_parent = table_open(att_oid, AccessShareLock);
            PartitionKey pkey = RelationGetPartitionKey(att_parent);
            PartitionDesc pdesc = pkey ? RelationGetPartitionDesc(att_parent, true) : NULL;
            PartProbeItem *pitems = palloc_extended(sizeof(*pitems) * ndel, MCXT_ALLOC_HUGE);
            for (size_t i = 0; i < ndel; i++) {
                const lp_id *kid = root_list.v + i;
                pitems[i] = (PartProbeItem){
                    .id = *kid,
                    .partition = lp_pg_enrichment_partition(att_oid, pkey, pdesc, PointerGetDatum(kid))
                };
            }
            table_close(att_parent, NoLock);
            lp_sort(pitems, ndel, sizeof(*pitems), part_probe_cmp);

            size_t array_ids = Min((MaxAllocSize - ARR_OVERHEAD_NONULLS(1)) / sizeof(lp_id), (size_t)262144u);
            for (size_t begin = 0; begin < ndel;) {
                CHECK_FOR_INTERRUPTS();
                size_t end = begin + 1;
                while (end < ndel && pitems[end].partition == pitems[begin].partition) end++;
                Oid partOid = pitems[begin].partition;
                Oid pkOid = InvalidOid;
                for (int p = 0; p < n_att; p++) if (att_parts[p] == partOid) { pkOid = att_pks[p]; break; }
                PgRelWriter w;
                lp_pg_attr_writer_open(&w, partOid, false);
                if (!OidIsValid(pkOid)) pkOid = RelationGetPrimaryKeyIndex(w.rel, false);
                if (!OidIsValid(pkOid)) ereport(ERROR, (errmsg("Native attestation: partition has no primary index")));
                AttrNumber ac = get_attnum(partOid, "claim");
                AttrNumber aw = get_attnum(partOid, "witness");
                Relation idx = index_open(pkOid, AccessShareLock);
                Oid eq_op = get_opfamily_member(idx->rd_opfamily[0], native_id, native_id, BTEqualStrategyNumber);
                RegProcedure eq_proc = get_opcode(eq_op);
                bool single_root_key = (root_list.n == 1 && idx->rd_index &&
                                        idx->rd_index->indnkeyatts >= 2 &&
                                        idx->rd_index->indkey.values[0] == ac &&
                                        idx->rd_index->indkey.values[1] == aw);
                int nkeys = single_root_key ? 2 : 1;
                Oid weq_op = single_root_key ? get_opfamily_member(idx->rd_opfamily[1], native_id, native_id, BTEqualStrategyNumber) : InvalidOid;
                RegProcedure weq_proc = single_root_key ? get_opcode(weq_op) : InvalidOid;
                IndexScanDesc iscan = index_beginscan(w.rel, idx, w.snap, NULL, nkeys, 0);
                lp_vec(ItemPointerData) tids = {0};
                for (size_t c0 = begin; c0 < end; c0 += array_ids) {
                    CHECK_FOR_INTERRUPTS();
                    size_t len = Min(array_ids, end - c0);
                    Datum *vals = palloc(sizeof(Datum) * len);
                    for (size_t k = 0; k < len; k++) vals[k] = PointerGetDatum(&pitems[c0 + k].id);
                    ArrayType *wanted = construct_array(vals, (int)len, native_id, sizeof(lp_id), false, TYPALIGN_CHAR);
                    pfree(vals);
                    ScanKeyData sk[2];
                    ScanKeyEntryInitialize(&sk[0], SK_SEARCHARRAY, 1, BTEqualStrategyNumber, native_id,
                                           idx->rd_indcollation[0], eq_proc, PointerGetDatum(wanted));
                    if (single_root_key) {
                        ScanKeyEntryInitialize(&sk[1], 0, 2, BTEqualStrategyNumber, native_id,
                                               idx->rd_indcollation[1], weq_proc, PointerGetDatum(&root_list.v[0]));
                    }
                    index_rescan(iscan, sk, nkeys, NULL, 0);
                    while (index_getnext_slot(iscan, ForwardScanDirection, w.old_slot)) {
                        bool nw = false, nc = false;
                        Datum dw = slot_getattr(w.old_slot, aw, &nw);
                        Datum dc = slot_getattr(w.old_slot, ac, &nc);
                        if (!nw && !nc && lp_id_eq((const lp_id *)DatumGetPointer(dw),
                                                   (const lp_id *)DatumGetPointer(dc)))
                            lp_push(&tids, w.old_slot->tts_tid);
                        ExecClearTuple(w.old_slot);
                    }
                    pfree(wanted);
                }
                index_endscan(iscan);
                index_close(idx, NoLock);
                if (tids.n > 1) lp_sort(tids.v, tids.n, sizeof(ItemPointerData), forget_tid_cmp);
                for (size_t k = 0; k < tids.n; k++) {
                    CHECK_FOR_INTERRUPTS();
                    lp_pg_attr_writer_delete_tid(&w, &tids.v[k]);
                }
                lp_vec_free(&tids);
                lp_pg_attr_writer_close(&w);
                begin = end;
            }
            pfree(pitems);
        }

        if (stale_cons.n > 0)
            lp_pg_attr_delete_ids_from_partitioned("consensus", "claim", native_id, stale_cons.v, stale_cons.n);
        lp_vec_free(&stale_cons);

        CommandCounterIncrement();

        /* 3. Recompute consensus standings for affected claims while closures are still intact. */
        size_t nclaims = lp_idmap_count(claims_to_replay);
        if (nclaims > 0) {
            lp_pg_attr_attest_stage_core(InvalidOid, native_id, claims_to_replay, claim_buckets);
            CommandCounterIncrement();

            lp_idmap *after_cons = lp_idmap_new();
            PushActiveSnapshot(GetTransactionSnapshot());
            collect_present_consensus_claims(lp_idmap_keys(claims_to_replay), nclaims, native_id, after_cons);
            PopActiveSnapshot();
            stand_recomputed = (int64)lp_idmap_count(after_cons);
            orphaned = (int64)nclaims - stand_recomputed;
            lp_idmap_free(after_cons);
        }
        lp_idmap_free(claims_to_replay);

        /* 4. Sweep newly orphaned closure entities. */
        ent_removed = lp_pg_attr_sweep_orphan_map(candidates, native_id);
        lp_idmap_free(candidates);
    }

    lp_idmap_free(protected_roots);
    lp_idmap_free(roots);
    lp_idmap_free(groups.registered);
    lp_idmap_free(groups.parents);
    lp_idmap_free(groups.members);
    lp_vec_free(&root_list);
    PopActiveSnapshot();

    TupleDesc desc;
    if (get_call_result_type(fcinfo, NULL, &desc) != TYPEFUNC_COMPOSITE)
        ereport(ERROR, (errmsg("laplace_forget_witnesses requires composite result")));
    Datum vals[4] = {
        Int64GetDatum(wit_removed),
        Int64GetDatum(ent_removed),
        Int64GetDatum(stand_recomputed),
        Int64GetDatum(orphaned)
    };
    bool nulls[4] = { false, false, false, false };
    PG_RETURN_DATUM(HeapTupleGetDatum(heap_form_tuple(BlessTupleDesc(desc), vals, nulls)));
}
