/* Zero-SPI indexed entity browsing across prefix, entity_mask GIN, and
 * consensus_standing 16-way merge (laplace_browse_entities). */
#include "read_ops_internal.h"

enum {
    BROWSE_KIND_EXACT = 0,
    BROWSE_KIND_CASE_VARIANT = 1,
    BROWSE_KIND_PREFIX = 2,
    BROWSE_KIND_CONSTITUENT = 3,
    BROWSE_KIND_MEMBER = 4,
    BROWSE_KIND_MASK = 5,
    BROWSE_KIND_STANDING = 6,
    BROWSE_KIND_ENTITY = 7
};

static const char *browse_kind_name(int kind)
{
    switch (kind) {
        case BROWSE_KIND_EXACT:        return "exact";
        case BROWSE_KIND_CASE_VARIANT: return "case_variant";
        case BROWSE_KIND_PREFIX:       return "prefix";
        case BROWSE_KIND_CONSTITUENT:  return "constituent";
        case BROWSE_KIND_MEMBER:       return "member";
        case BROWSE_KIND_MASK:         return "mask";
        case BROWSE_KIND_STANDING:     return "standing";
        default:                       return "entity";
    }
}

typedef struct {
    lp_id id;
    int16 tier;
    int64 mask;
    bool has_standing;
    double rating;
    double deviation;
    double confidence;
    int64 matches;
    double sal_score;
    int match_kind;
} BrowseCand;

static int cmp_browse_cand(const void *a, const void *b)
{
    const BrowseCand *x = a, *y = b;
    if (x->match_kind != y->match_kind) return x->match_kind < y->match_kind ? -1 : 1;
    if (x->sal_score != y->sal_score) return x->sal_score > y->sal_score ? -1 : 1;
    if (x->has_standing != y->has_standing) return x->has_standing ? -1 : 1;
    if (x->has_standing) {
        if (x->confidence != y->confidence) return x->confidence > y->confidence ? -1 : 1;
        if (x->matches != y->matches) return x->matches > y->matches ? -1 : 1;
    }
    if (x->tier != y->tier) return x->tier < y->tier ? -1 : 1;
    return memcmp(x->id.b, y->id.b, sizeof(lp_id));
}

typedef struct {
    bool has_tiers;
    bool want_tier[256];
    int16 max_tier_filter;
    bool has_mask;
    lp_mask want_mask;
    ArrayType *mask_arr;
} BrowseFilter;

static inline bool browse_tier_ok(const BrowseFilter *f, int16 tier)
{
    if (!f->has_tiers) return true;
    return tier >= 0 && tier <= 255 && f->want_tier[tier];
}

static inline bool browse_part_tier_ok(const BrowseFilter *f, int16 lo, int16 hi)
{
    if (!f->has_tiers) return true;
    int a = lo < 0 ? 0 : (lo > 255 ? 255 : lo);
    int b = hi < 0 ? 0 : (hi > 255 ? 255 : hi);
    for (int t = a; t <= b; t++)
        if (f->want_tier[t]) return true;
    return false;
}

static inline bool browse_mask_ok(const BrowseFilter *f, int64 mask)
{
    if (!f->has_mask) return true;
    return (((lp_mask)mask) & f->want_mask) != 0;
}

typedef struct {
    lp_idmap *cands; /* lp_id -> BrowseCand */
    double sal_score;
    const BrowseFilter *filter;
} BrowseHolderCollect;

static void browse_holder_hit(const PgHolderHit *hit, void *context)
{
    BrowseHolderCollect *c = context;
    if (hit->hub || !hit->path) return;
    if (c->filter->has_tiers && !browse_tier_ok(c->filter, hit->tier)) return;
    bool fresh = false;
    BrowseCand *bc = lp_idmap_get(c->cands, &hit->entity, &fresh);
    if (fresh) {
        memset(bc, 0, sizeof(*bc));
        bc->id = hit->entity;
        bc->tier = hit->tier;
        bc->sal_score = c->sal_score;
        bc->match_kind = BROWSE_KIND_MEMBER;
    }
}

static bool ascii_is_ws_only(const char *s, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c != ' ' && c != '\t' && c != '\n' && c != '\r' && c != '\f' && c != '\v')
            return false;
    }
    return true;
}

static bool str_starts_with_ci(const char *hay, int hay_len, const char *needle, int needle_len)
{
    if (needle_len <= 0 || hay_len < needle_len) return false;
    for (int i = 0; i < needle_len; i++) {
        unsigned char a = (unsigned char)hay[i];
        unsigned char b = (unsigned char)needle[i];
        if (pg_tolower(a) != pg_tolower(b)) return false;
    }
    return true;
}

static Oid find_entity_mask_gin(Relation part, AttrNumber a_mask, int *out_col, Oid *out_op)
{
    Oid mask_type = get_atttype(RelationGetRelid(part), a_mask);
    List *idxs = RelationGetIndexList(part);
    ListCell *lc;
    Oid found = InvalidOid;
    foreach(lc, idxs) {
        Oid ioid = lfirst_oid(lc);
        Relation idx = index_open(ioid, AccessShareLock);
        if (idx->rd_rel->relam == GIN_AM_OID && idx->rd_index &&
            idx->rd_index->indisvalid && idx->rd_index->indisready && idx->rd_index->indislive &&
            heap_attisnull(idx->rd_indextuple, Anum_pg_index_indpred, NULL)) {
            for (int i = 0; i < idx->rd_index->indnkeyatts; i++) {
                if (idx->rd_index->indkey.values[i] == a_mask) {
                    /* Strategy 3 = ?| (mask has ANY bit in int2[]) */
                    Oid op = get_opfamily_member(idx->rd_opfamily[i], mask_type, INT2ARRAYOID, 3);
                    if (OidIsValid(op)) {
                        found = ioid;
                        *out_col = i + 1;
                        *out_op = get_opcode(op);
                        break;
                    }
                }
            }
        }
        index_close(idx, NoLock);
        if (OidIsValid(found)) break;
    }
    list_free(idxs);
    return found;
}

static Oid find_entity_browse_btree(Relation part, AttrNumber a_tier, AttrNumber a_id)
{
    List *idxs = RelationGetIndexList(part);
    ListCell *lc;
    Oid tier_idx = InvalidOid, id_idx = InvalidOid;
    foreach(lc, idxs) {
        Oid ioid = lfirst_oid(lc);
        Relation idx = index_open(ioid, AccessShareLock);
        if (idx->rd_rel->relam == BTREE_AM_OID && idx->rd_index &&
            idx->rd_index->indisvalid && idx->rd_index->indisready && idx->rd_index->indislive &&
            idx->rd_index->indnkeyatts >= 1) {
            if (a_tier != InvalidAttrNumber && !OidIsValid(tier_idx) && idx->rd_index->indkey.values[0] == a_tier)
                tier_idx = ioid;
            if (!OidIsValid(id_idx) && idx->rd_index->indkey.values[0] == a_id)
                id_idx = ioid;
        }
        index_close(idx, NoLock);
    }
    list_free(idxs);
    return OidIsValid(tier_idx) ? tier_idx : id_idx;
}

PG_FUNCTION_INFO_V1(laplace_browse_entities);
Datum laplace_browse_entities(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_browse_entities", &td);

    int32 lim = (PG_NARGS() > 3 && !PG_ARGISNULL(3)) ? PG_GETARG_INT32(3) : 50;
    int32 off = (PG_NARGS() > 4 && !PG_ARGISNULL(4)) ? PG_GETARG_INT32(4) : 0;
    int32 max_text = (PG_NARGS() > 5 && !PG_ARGISNULL(5)) ? PG_GETARG_INT32(5) : 160;

    if (lim < 0)
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_browse_entities: lim must be >= 0 (got %d)", lim)));
    if (off < 0)
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_browse_entities: off must be >= 0 (got %d)", off)));
    if (max_text < 0)
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_browse_entities: max_text must be >= 0 (got %d)", max_text)));

    BrowseFilter filter = { 0 };
    if (!PG_ARGISNULL(0)) {
        ArrayType *ta = PG_GETARG_ARRAYTYPE_P(0);
        if (ARR_NDIM(ta) > 1)
            ereport(ERROR, (errcode(ERRCODE_ARRAY_SUBSCRIPT_ERROR),
                            errmsg("laplace_browse_entities: tiers must be 1-D smallint[]")));
        Datum *elems = NULL; bool *nulls = NULL; int nt = 0;
        deconstruct_array(ta, INT2OID, sizeof(int16), true, TYPALIGN_SHORT, &elems, &nulls, &nt);
        filter.has_tiers = true;
        for (int i = 0; i < nt; i++) {
            if (nulls[i]) {
                pfree(elems); pfree(nulls);
                ereport(ERROR, (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
                                errmsg("laplace_browse_entities: tiers cannot contain NULL")));
            }
            int16 t = DatumGetInt16(elems[i]);
            if (t < 0 || t > 255) {
                pfree(elems); pfree(nulls);
                ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                                errmsg("laplace_browse_entities: tier %d out of range [0, 255]", (int)t)));
            }
            filter.want_tier[t] = true;
            if (t > filter.max_tier_filter) filter.max_tier_filter = t;
        }
        if (elems) pfree(elems);
        if (nulls) pfree(nulls);
        if (nt == 0) PG_RETURN_NULL();
    }

    if (!PG_ARGISNULL(1)) {
        ArrayType *ma = PG_GETARG_ARRAYTYPE_P(1);
        if (ARR_NDIM(ma) > 1)
            ereport(ERROR, (errcode(ERRCODE_ARRAY_SUBSCRIPT_ERROR),
                            errmsg("laplace_browse_entities: mask_bits must be 1-D int4[]")));
        Datum *elems = NULL; bool *nulls = NULL; int nm = 0;
        deconstruct_array(ma, INT4OID, sizeof(int32), true, TYPALIGN_INT, &elems, &nulls, &nm);
        filter.has_mask = true;
        Datum bit_vals[64];
        int nbits = 0;
        for (int i = 0; i < nm; i++) {
            if (nulls[i]) {
                pfree(elems); pfree(nulls);
                ereport(ERROR, (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
                                errmsg("laplace_browse_entities: mask_bits cannot contain NULL")));
            }
            int32 b = DatumGetInt32(elems[i]);
            if (b < 0 || b >= 64) {
                pfree(elems); pfree(nulls);
                ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                                errmsg("laplace_browse_entities: mask bit %d out of range [0, 63]", b)));
            }
            if ((filter.want_mask & (UINT64_C(1) << b)) == 0) {
                filter.want_mask |= (UINT64_C(1) << b);
                bit_vals[nbits++] = Int16GetDatum((int16)b);
            }
        }
        if (elems) pfree(elems);
        if (nulls) pfree(nulls);
        if (nbits == 0) PG_RETURN_NULL();
        filter.mask_arr = construct_array(bit_vals, nbits, INT2OID, sizeof(int16), true, TYPALIGN_SHORT);
    }

    char *prefix = NULL;
    int prefix_len = 0;
    if (PG_NARGS() > 2 && !PG_ARGISNULL(2)) {
        text *pt = PG_GETARG_TEXT_PP(2);
        int raw_len = VARSIZE_ANY_EXHDR(pt);
        if (raw_len > 0) {
            prefix = pnstrdup(VARDATA_ANY(pt), (Size)raw_len);
            prefix_len = raw_len;
        }
    }

    if (lim == 0) {
        if (prefix) pfree(prefix);
        if (filter.mask_arr) pfree(filter.mask_arr);
        PG_RETURN_NULL();
    }

    /* Check SELECT privilege on entity once up front. */
    {
        const char *selected_nt[] = { "id", "mask" };
        const char *column = NULL;
        Relation ep = lp_pg_read_parent(lp_pg_relation("entity"), &column, selected_nt, 2);
        table_close(ep, NoLock);
    }

    MemoryContext bctx = AllocSetContextCreate(CurrentMemoryContext, "laplace_browse_entities", ALLOCSET_DEFAULT_SIZES);
    lp_idmap *cand_map = lp_idmap_sized(sizeof(BrowseCand));
    lp_idmap *meta_map = lp_idmap_sized(sizeof(PgEntityMeta));
    lp_idmap *st_map = lp_idmap_sized(sizeof(PgStandingEntry));
    lp_idmap *label_map = lp_idmap_sized(sizeof(PgLabelEntry));
    StandingMerge merge = { 0 };
    int64 total_count = 0;

    PG_TRY();
    {
        size_t need = (size_t)off + (size_t)lim;

        if (prefix != NULL) {
            /* ---- Path 1: prefix / named-entity indexed lookup & holder discovery ---- */
            lp_id hex_id;
            if (prefix_len == 32 && lp_id_unhex(prefix, &hex_id)) {
                BrowseCand *bc = lp_idmap_get(cand_map, &hex_id, NULL);
                memset(bc, 0, sizeof(*bc));
                bc->id = hex_id;
                bc->sal_score = 1e6;
                bc->match_kind = BROWSE_KIND_EXACT;
            } else {
                lp_text *tx = lp_pg_text_context();
                lp_id exact_id = { { 0 } };
                bool has_exact = lp_text_id(tx, prefix, (size_t)prefix_len, &exact_id);
                lp_vec(lp_id) lookup_ids = { 0 };

                if (has_exact) {
                    BrowseCand *bc = lp_idmap_get(cand_map, &exact_id, NULL);
                    memset(bc, 0, sizeof(*bc));
                    bc->id = exact_id;
                    bc->sal_score = 1e6;
                    bc->match_kind = BROWSE_KIND_EXACT;
                    lp_push(&lookup_ids, exact_id);
                }

                /* Case variants (lowercase, Titlecase, UPPERCASE) preserving pure BLAKE3 identity. */
                char *vbuf = palloc((Size)prefix_len + 1);
                for (int mode = 0; mode < 3; mode++) {
                    for (int i = 0; i < prefix_len; i++) {
                        unsigned char c = (unsigned char)prefix[i];
                        if (mode == 0) vbuf[i] = (char)pg_tolower(c);
                        else if (mode == 1) vbuf[i] = (char)(i == 0 ? pg_toupper(c) : pg_tolower(c));
                        else vbuf[i] = (char)pg_toupper(c);
                    }
                    vbuf[prefix_len] = '\0';
                    lp_id vid;
                    if (lp_text_id(tx, vbuf, (size_t)prefix_len, &vid) &&
                        (!has_exact || !lp_id_eq(&vid, &exact_id))) {
                        bool fresh = false;
                        BrowseCand *bc = lp_idmap_get(cand_map, &vid, &fresh);
                        if (fresh) {
                            memset(bc, 0, sizeof(*bc));
                            bc->id = vid;
                            bc->sal_score = 5e5;
                            bc->match_kind = BROWSE_KIND_CASE_VARIANT;
                            lp_push(&lookup_ids, vid);
                        }
                    }
                }
                pfree(vbuf);

                /* UAX #29 segments for multi-word queries. */
                lp_ref seg_stack[64];
                size_t nseg = 0;
                (void)lp_text_parts(tx, (const uint8_t *)prefix, (size_t)prefix_len, seg_stack, 64, &nseg);
                if (nseg > 1) {
                    size_t take = Min(nseg, (size_t)64);
                    for (size_t i = 0; i < take; i++) {
                        if (lp_idmap_find(cand_map, &seg_stack[i].id) >= 0) continue;
                        int32 cp = lp_tier0_codepoint(lp_pg_tier0(), &seg_stack[i].id);
                        if (cp >= 0 && (cp == ' ' || cp == '\t' || cp == '\n' || cp == '\r')) continue;
                        bool fresh = false;
                        BrowseCand *bc = lp_idmap_get(cand_map, &seg_stack[i].id, &fresh);
                        if (fresh) {
                            memset(bc, 0, sizeof(*bc));
                            bc->id = seg_stack[i].id;
                            bc->match_kind = BROWSE_KIND_CONSTITUENT;
                            lp_push(&lookup_ids, seg_stack[i].id);
                        }
                    }
                }

                /* Compute salience over lookup_ids and select salient members for GIN holder discovery. */
                if (lookup_ids.n > 0) {
                    size_t nl = lp_ids_unique(lookup_ids.v, lookup_ids.n);
                    PgSalience *sal = palloc0(sizeof(PgSalience) * nl);
                    lp_pg_salience(lookup_ids.v, (int)nl, NULL, 0, sal);
                    double max_sal = 0.0;
                    for (size_t i = 0; i < nl; i++) {
                        if (sal[i].salience > max_sal) max_sal = sal[i].salience;
                        BrowseCand *bc = lp_idmap_lookup(cand_map, &lookup_ids.v[i]);
                        if (bc && bc->match_kind == BROWSE_KIND_CONSTITUENT)
                            bc->sal_score = sal[i].salience;
                    }
                    lp_vec(lp_id) salient_ids = { 0 };
                    for (size_t i = 0; i < nl; i++) {
                        if (nl <= 1 || max_sal <= 0.0 || sal[i].salience >= 0.40 * max_sal)
                            lp_push(&salient_ids, lookup_ids.v[i]);
                    }
                    pfree(sal);

                    if (salient_ids.n > 0) {
                        int64 holder_cap = Max((int64)256, (int64)need * 8);
                        BrowseHolderCollect hc = { cand_map, max_sal, &filter };
                        lp_pg_holders_direct(salient_ids.v, (int)salient_ids.n, NULL, 0,
                                             true, -1, holder_cap, 3, 0, 0, browse_holder_hit, &hc);
                    }
                    lp_vec_free(&salient_ids);
                }
                lp_vec_free(&lookup_ids);
            }

            /* Batch-verify entity existence, tier, mask, and consensus standing. */
            size_t nc = lp_idmap_count(cand_map);
            if (nc > 0) {
                lp_pg_lookup_entity_meta(lp_idmap_keys(cand_map), nc, meta_map);
                lp_pg_lookup_standings(lp_idmap_keys(cand_map), nc, st_map);
            }

            lp_vec(BrowseCand) qualified = { 0 };
            for (size_t i = 0; i < nc; i++) {
                BrowseCand bc = *(BrowseCand *)lp_idmap_at(cand_map, i);
                const PgEntityMeta *em = lp_idmap_lookup(meta_map, &bc.id);
                if (!em || !em->present) continue;
                bc.tier = em->tier;
                bc.mask = em->mask;
                if (!browse_tier_ok(&filter, bc.tier)) continue;
                if (!browse_mask_ok(&filter, bc.mask)) continue;
                const PgStandingEntry *se = lp_idmap_lookup(st_map, &bc.id);
                if (se && se->present) {
                    bc.has_standing = true;
                    bc.rating = se->rating;
                    bc.deviation = se->deviation;
                    bc.confidence = lp_pg_ro_standing_confidence(se->rating, se->deviation);
                    bc.matches = se->matches;
                }
                lp_push(&qualified, bc);
            }

            /* Realize labels for prefix-boost check (on member hits) and output. */
            if (qualified.n > 0) {
                lp_id *qids = palloc(sizeof(lp_id) * qualified.n);
                for (size_t i = 0; i < qualified.n; i++) qids[i] = qualified.v[i].id;
                lp_pg_realize_labels_map(qids, qualified.n, max_text, false, bctx, label_map);
                pfree(qids);

                if (!ascii_is_ws_only(prefix, (size_t)prefix_len)) {
                    for (size_t i = 0; i < qualified.n; i++) {
                        if (qualified.v[i].match_kind == BROWSE_KIND_MEMBER) {
                            const PgLabelEntry *le = lp_idmap_lookup(label_map, &qualified.v[i].id);
                            if (le && !le->is_hex && str_starts_with_ci(le->text, le->len, prefix, prefix_len))
                                qualified.v[i].match_kind = BROWSE_KIND_PREFIX;
                        }
                    }
                }
                if (qualified.n > 1)
                    lp_sort(qualified.v, qualified.n, sizeof(BrowseCand), cmp_browse_cand);
            }

            total_count = (int64)qualified.n;
            for (size_t i = (size_t)off; i < qualified.n && i < need; i++) {
                CHECK_FOR_INTERRUPTS();
                const BrowseCand *bc = &qualified.v[i];
                const PgLabelEntry *le = lp_idmap_lookup(label_map, &bc->id);
                char hex[33];
                text *t_lbl = NULL;
                if (le) t_lbl = cstring_to_text_with_len(le->text, le->len);
                else { lp_id_hex(&bc->id, hex); t_lbl = cstring_to_text_with_len(hex, 32); }
                text *t_kind = cstring_to_text(browse_kind_name(bc->match_kind));

                Datum v[10] = {
                    lp_pg_ro_id_bytea_datum(&bc->id),
                    Int16GetDatum(bc->tier),
                    Int64GetDatum(bc->mask),
                    bc->has_standing ? Float8GetDatum(bc->rating) : (Datum)0,
                    bc->has_standing ? Float8GetDatum(bc->deviation) : (Datum)0,
                    bc->has_standing ? Float8GetDatum(bc->confidence) : (Datum)0,
                    Int64GetDatum(bc->has_standing ? bc->matches : 0),
                    PointerGetDatum(t_lbl),
                    PointerGetDatum(t_kind),
                    Int64GetDatum(total_count)
                };
                bool nl[10] = { false, false, false, !bc->has_standing, !bc->has_standing, !bc->has_standing, false, false, false, false };
                set_put(fcinfo, ts, td, v, nl);
                pfree(DatumGetPointer(v[0]));
                pfree(t_lbl);
                pfree(t_kind);
            }
            lp_vec_free(&qualified);
        } else if (filter.has_mask) {
            /* ---- Path 2: entity_mask GIN (?|) bitmap scan across non-pruned entity partitions ---- */
            if (GinFuzzySearchLimit)
                ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                                errmsg("laplace_browse_entities: requires exact GIN search (gin_fuzzy_search_limit=0)")));

            const Oid *parts = NULL;
            int nparts = lp_pg_canonical_partitions("entity", &parts, NULL, NULL, NULL);
            Snapshot snap = GetActiveSnapshot();
            Size bm_mem = Min((Size)work_mem * 1024, (Size)16 * 1024 * 1024);
            size_t pool_cap = Max((size_t)4096, need * 16);
            lp_vec(BrowseCand) pool = { 0 };

            for (int p = 0; p < nparts; p++) {
                CHECK_FOR_INTERRUPTS();
                Relation part = table_open(parts[p], AccessShareLock);
                if (RelationGetNumberOfBlocks(part) == 0) {
                    table_close(part, NoLock);
                    continue;
                }
                AttrNumber a_id = get_attnum(parts[p], "id");
                AttrNumber a_mask = get_attnum(parts[p], "mask");

                int mask_col = 0;
                Oid mask_op = InvalidOid;
                Oid gin_oid = find_entity_mask_gin(part, a_mask, &mask_col, &mask_op);

                if (OidIsValid(gin_oid)) {
                    Relation idx = index_open(gin_oid, AccessShareLock);
                    TIDBitmap *bm = tbm_create(bm_mem, NULL);
                    ScanKeyData sk;
                    ScanKeyEntryInitialize(&sk, 0, mask_col, 3, INT2ARRAYOID,
                                           idx->rd_indcollation[mask_col - 1], mask_op,
                                           PointerGetDatum(filter.mask_arr));
                    IndexScanDesc iscan = index_beginscan_bitmap(idx, snap, NULL, 1);
                    index_rescan(iscan, &sk, 1, NULL, 0);
                    index_getbitmap(iscan, bm);
                    if (!tbm_is_empty(bm)) {
                        TableScanDesc heap = table_beginscan_bm(part, snap, 0, NULL);
                        heap->st.rs_tbmiterator = tbm_begin_iterate(bm, NULL, InvalidDsaPointer);
                        TupleTableSlot *slot = table_slot_create(part, NULL);
                        bool recheck = false;
                        uint64 lossy = 0, exact = 0;
                        while (table_scan_bitmap_next_tuple(heap, slot, &recheck, &lossy, &exact)) {
                            CHECK_FOR_INTERRUPTS();
                            bool ni = true, nm = true;
                            Datum dm = slot_getattr(slot, a_mask, &nm);
                            if (!nm && browse_mask_ok(&filter, DatumGetInt64(dm))) {
                                total_count++;
                                if (pool.n < pool_cap) {
                                    Datum di = slot_getattr(slot, a_id, &ni);
                                    if (!ni) {
                                        BrowseCand bc = { 0 };
                                        memcpy(bc.id.b, DatumGetPointer(di), sizeof(lp_id));
                                        bc.tier = -1;
                                        bc.mask = DatumGetInt64(dm);
                                        bc.match_kind = BROWSE_KIND_MASK;
                                        lp_push(&pool, bc);
                                    }
                                }
                            }
                            ExecClearTuple(slot);
                        }
                        ExecDropSingleTupleTableSlot(slot);
                        tbm_end_iterate(&heap->st.rs_tbmiterator);
                        table_endscan(heap);
                    }
                    tbm_free(bm);
                    index_endscan(iscan);
                    index_close(idx, NoLock);
                } else {
                    TableScanDesc tscan = table_beginscan(part, snap, 0, NULL);
                    TupleTableSlot *slot = table_slot_create(part, NULL);
                    while (table_scan_getnextslot(tscan, ForwardScanDirection, slot)) {
                        CHECK_FOR_INTERRUPTS();
                        bool ni = true, nm = true;
                        Datum dm = slot_getattr(slot, a_mask, &nm);
                        if (!nm && browse_mask_ok(&filter, DatumGetInt64(dm))) {
                            total_count++;
                            if (pool.n < pool_cap) {
                                Datum di = slot_getattr(slot, a_id, &ni);
                                if (!ni) {
                                    BrowseCand bc = { 0 };
                                    memcpy(bc.id.b, DatumGetPointer(di), sizeof(lp_id));
                                    bc.tier = -1;
                                    bc.mask = DatumGetInt64(dm);
                                    bc.match_kind = BROWSE_KIND_MASK;
                                    lp_push(&pool, bc);
                                }
                            }
                        }
                        ExecClearTuple(slot);
                    }
                    ExecDropSingleTupleTableSlot(slot);
                    table_endscan(tscan);
                }
                table_close(part, NoLock);
            }

            if (pool.n > 0) {
                lp_id *tids = palloc(sizeof(lp_id) * pool.n);
                int16 *ttiers = palloc(sizeof(int16) * pool.n);
                for (size_t i = 0; i < pool.n; i++) tids[i] = pool.v[i].id;
                lp_pg_lookup_entity_tiers(tids, pool.n, ttiers);
                pfree(tids);
                size_t kept = 0;
                bool filter_tier = filter.has_tiers;
                for (size_t i = 0; i < pool.n; i++) {
                    int16 t = ttiers[i] >= 0 ? ttiers[i] : 0;
                    if (filter_tier && !browse_tier_ok(&filter, t)) continue;
                    pool.v[kept] = pool.v[i];
                    pool.v[kept].tier = t;
                    kept++;
                }
                pfree(ttiers);
                if (filter_tier) total_count = (int64)kept;
                pool.n = kept;
            }
            if (pool.n > 0) {
                lp_id *pids = palloc(sizeof(lp_id) * pool.n);
                for (size_t i = 0; i < pool.n; i++) pids[i] = pool.v[i].id;
                lp_pg_lookup_standings(pids, pool.n, st_map);
                pfree(pids);
                for (size_t i = 0; i < pool.n; i++) {
                    const PgStandingEntry *se = lp_idmap_lookup(st_map, &pool.v[i].id);
                    if (se && se->present) {
                        pool.v[i].has_standing = true;
                        pool.v[i].rating = se->rating;
                        pool.v[i].deviation = se->deviation;
                        pool.v[i].confidence = lp_pg_ro_standing_confidence(se->rating, se->deviation);
                        pool.v[i].matches = se->matches;
                    }
                }
                if (pool.n > 1) lp_sort(pool.v, pool.n, sizeof(BrowseCand), cmp_browse_cand);

                size_t start = Min((size_t)off, pool.n);
                size_t stop = Min(need, pool.n);
                if (stop > start) {
                    lp_id *lids = palloc(sizeof(lp_id) * (stop - start));
                    for (size_t i = start; i < stop; i++) lids[i - start] = pool.v[i].id;
                    lp_pg_realize_labels_map(lids, stop - start, max_text, false, bctx, label_map);
                    pfree(lids);

                    for (size_t i = start; i < stop; i++) {
                        CHECK_FOR_INTERRUPTS();
                        const BrowseCand *bc = &pool.v[i];
                        const PgLabelEntry *le = lp_idmap_lookup(label_map, &bc->id);
                        char hex[33];
                        text *t_lbl = NULL;
                        if (le) t_lbl = cstring_to_text_with_len(le->text, le->len);
                        else { lp_id_hex(&bc->id, hex); t_lbl = cstring_to_text_with_len(hex, 32); }
                        text *t_kind = cstring_to_text(browse_kind_name(bc->match_kind));

                        Datum v[10] = {
                            lp_pg_ro_id_bytea_datum(&bc->id),
                            Int16GetDatum(bc->tier),
                            Int64GetDatum(bc->mask),
                            bc->has_standing ? Float8GetDatum(bc->rating) : (Datum)0,
                            bc->has_standing ? Float8GetDatum(bc->deviation) : (Datum)0,
                            bc->has_standing ? Float8GetDatum(bc->confidence) : (Datum)0,
                            Int64GetDatum(bc->has_standing ? bc->matches : 0),
                            PointerGetDatum(t_lbl),
                            PointerGetDatum(t_kind),
                            Int64GetDatum(total_count)
                        };
                        bool nl[10] = { false, false, false, !bc->has_standing, !bc->has_standing, !bc->has_standing, false, false, false, false };
                        set_put(fcinfo, ts, td, v, nl);
                        pfree(DatumGetPointer(v[0]));
                        pfree(t_lbl);
                        pfree(t_kind);
                    }
                }
            }
            lp_vec_free(&pool);
        } else {
            /* ---- Path 3: consensus_standing 16-way merge + indexed entity partition fallback ---- */
            lp_vec(BrowseCand) page = { 0 };
            lp_idmap *seen_ids = lp_idmap_new();

            lp_pg_ro_standing_merge_open(&merge, 1);
            size_t scan_budget = Max((size_t)4096, need * 32);
            size_t scanned = 0;
            const size_t BATCH = 256;
            StandingRow *batch = palloc(sizeof(StandingRow) * BATCH);
            lp_id *batch_ids = palloc(sizeof(lp_id) * BATCH);

            while (page.n < need && scanned < scan_budget) {
                CHECK_FOR_INTERRUPTS();
                size_t nb = 0;
                while (nb < BATCH && scanned < scan_budget && lp_pg_ro_standing_merge_next(&merge, &batch[nb])) {
                    batch_ids[nb] = batch[nb].claim;
                    nb++;
                    scanned++;
                }
                if (nb == 0) break;
                lp_pg_lookup_entity_meta(batch_ids, nb, meta_map);
                for (size_t i = 0; i < nb && page.n < need; i++) {
                    const PgEntityMeta *em = lp_idmap_lookup(meta_map, &batch[i].claim);
                    if (!em || !em->present) continue;
                    if (!browse_tier_ok(&filter, em->tier)) continue;
                    bool fresh = false;
                    lp_idmap_put(seen_ids, &batch[i].claim, &fresh);
                    if (!fresh) continue;
                    BrowseCand bc = {
                        .id = batch[i].claim,
                        .tier = em->tier,
                        .mask = em->mask,
                        .has_standing = true,
                        .rating = batch[i].rating,
                        .deviation = batch[i].deviation,
                        .confidence = batch[i].confidence,
                        .matches = batch[i].matches,
                        .match_kind = BROWSE_KIND_STANDING
                    };
                    lp_push(&page, bc);
                }
            }
            pfree(batch_ids);
            pfree(batch);
            lp_pg_ro_standing_merge_close(&merge);

            /* If standing rows didn't fill need (e.g., tier 0/1 entities without consensus),
             * fill remaining rows via indexed B-tree scan on matching partitions. */
            if (page.n < need) {
                bool use_phys_for_tier = (filter.has_tiers && !browse_tier_ok(&filter, 0));
                const char *scan_rel = use_phys_for_tier ? "physicality" : "entity";
                const Oid *parts = NULL;
                const int16 *min_t = NULL, *max_t = NULL;
                int nparts = lp_pg_canonical_partitions(scan_rel, &parts, NULL, NULL, NULL);
                (void)lp_pg_canonical_tier_bounds(scan_rel, &min_t, &max_t);
                Snapshot snap = GetActiveSnapshot();
                size_t pre_fill = page.n;

                for (int p = 0; p < nparts && page.n < need; p++) {
                    CHECK_FOR_INTERRUPTS();
                    if (min_t && max_t && !browse_part_tier_ok(&filter, min_t[p], max_t[p]))
                        continue;
                    Relation part = table_open(parts[p], AccessShareLock);
                    if (RelationGetNumberOfBlocks(part) == 0) {
                        table_close(part, NoLock);
                        continue;
                    }
                    AttrNumber a_id = get_attnum(parts[p], use_phys_for_tier ? "entity" : "id");
                    AttrNumber a_tier = get_attnum(parts[p], "tier");
                    AttrNumber a_mask = get_attnum(parts[p], "mask");
                    Oid btree_oid = find_entity_browse_btree(part, a_tier, a_id);
                    TupleTableSlot *slot = table_slot_create(part, NULL);

                    if (OidIsValid(btree_oid)) {
                        Relation idx = index_open(btree_oid, AccessShareLock);
                        IndexScanDesc iscan = index_beginscan(part, idx, snap, NULL, 0, 0);
                        index_rescan(iscan, NULL, 0, NULL, 0);
                        while (page.n < need && index_getnext_slot(iscan, ForwardScanDirection, slot)) {
                            CHECK_FOR_INTERRUPTS();
                            bool ni = true, nt = false, nm = true;
                            int16 tier = -1;
                            bool tier_ok = true;
                            if (a_tier != InvalidAttrNumber) {
                                Datum dt = slot_getattr(slot, a_tier, &nt);
                                tier_ok = !nt && browse_tier_ok(&filter, (tier = DatumGetInt16(dt)));
                            }
                            if (tier_ok) {
                                Datum di = slot_getattr(slot, a_id, &ni);
                                Datum dm = slot_getattr(slot, a_mask, &nm);
                                if (!ni) {
                                    lp_id id;
                                    memcpy(id.b, DatumGetPointer(di), sizeof(lp_id));
                                    bool fresh = false;
                                    lp_idmap_put(seen_ids, &id, &fresh);
                                    if (fresh) {
                                        BrowseCand bc = {
                                            .id = id,
                                            .tier = tier,
                                            .mask = nm ? 0 : (use_phys_for_tier ? (int64)lp_pg_phys_mask_w0(dm) : DatumGetInt64(dm)),
                                            .match_kind = BROWSE_KIND_ENTITY
                                        };
                                        lp_push(&page, bc);
                                    }
                                }
                            }
                            ExecClearTuple(slot);
                        }
                        index_endscan(iscan);
                        index_close(idx, NoLock);
                    } else {
                        TableScanDesc tscan = table_beginscan(part, snap, 0, NULL);
                        while (page.n < need && table_scan_getnextslot(tscan, ForwardScanDirection, slot)) {
                            CHECK_FOR_INTERRUPTS();
                            bool ni = true, nt = false, nm = true;
                            int16 tier = -1;
                            bool tier_ok = true;
                            if (a_tier != InvalidAttrNumber) {
                                Datum dt = slot_getattr(slot, a_tier, &nt);
                                tier_ok = !nt && browse_tier_ok(&filter, (tier = DatumGetInt16(dt)));
                            }
                            if (tier_ok) {
                                Datum di = slot_getattr(slot, a_id, &ni);
                                Datum dm = slot_getattr(slot, a_mask, &nm);
                                if (!ni) {
                                    lp_id id;
                                    memcpy(id.b, DatumGetPointer(di), sizeof(lp_id));
                                    bool fresh = false;
                                    lp_idmap_put(seen_ids, &id, &fresh);
                                    if (fresh) {
                                        BrowseCand bc = {
                                            .id = id,
                                            .tier = tier,
                                            .mask = nm ? 0 : (use_phys_for_tier ? (int64)lp_pg_phys_mask_w0(dm) : DatumGetInt64(dm)),
                                            .match_kind = BROWSE_KIND_ENTITY
                                        };
                                        lp_push(&page, bc);
                                    }
                                }
                            }
                            ExecClearTuple(slot);
                        }
                        table_endscan(tscan);
                    }
                    ExecDropSingleTupleTableSlot(slot);
                    table_close(part, NoLock);
                }
                if (!use_phys_for_tier && page.n > pre_fill) {
                    size_t nf = page.n - pre_fill;
                    lp_id *fids = palloc(sizeof(lp_id) * nf);
                    int16 *ftiers = palloc(sizeof(int16) * nf);
                    for (size_t i = 0; i < nf; i++) fids[i] = page.v[pre_fill + i].id;
                    lp_pg_lookup_entity_tiers(fids, nf, ftiers);
                    for (size_t i = 0; i < nf; i++) page.v[pre_fill + i].tier = ftiers[i] >= 0 ? ftiers[i] : 0;
                    pfree(ftiers);
                    pfree(fids);
                }
            }

            total_count = (int64)page.n;
            size_t start = Min((size_t)off, page.n);
            size_t stop = Min(need, page.n);
            if (stop > start) {
                lp_id *lids = palloc(sizeof(lp_id) * (stop - start));
                for (size_t i = start; i < stop; i++) lids[i - start] = page.v[i].id;
                lp_pg_realize_labels_map(lids, stop - start, max_text, false, bctx, label_map);
                pfree(lids);

                for (size_t i = start; i < stop; i++) {
                    CHECK_FOR_INTERRUPTS();
                    const BrowseCand *bc = &page.v[i];
                    const PgLabelEntry *le = lp_idmap_lookup(label_map, &bc->id);
                    char hex[33];
                    text *t_lbl = NULL;
                    if (le) t_lbl = cstring_to_text_with_len(le->text, le->len);
                    else { lp_id_hex(&bc->id, hex); t_lbl = cstring_to_text_with_len(hex, 32); }
                    text *t_kind = cstring_to_text(browse_kind_name(bc->match_kind));

                    Datum v[10] = {
                        lp_pg_ro_id_bytea_datum(&bc->id),
                        Int16GetDatum(bc->tier),
                        Int64GetDatum(bc->mask),
                        bc->has_standing ? Float8GetDatum(bc->rating) : (Datum)0,
                        bc->has_standing ? Float8GetDatum(bc->deviation) : (Datum)0,
                        bc->has_standing ? Float8GetDatum(bc->confidence) : (Datum)0,
                        Int64GetDatum(bc->has_standing ? bc->matches : 0),
                        PointerGetDatum(t_lbl),
                        PointerGetDatum(t_kind),
                        Int64GetDatum(total_count)
                    };
                    bool nl[10] = { false, false, false, !bc->has_standing, !bc->has_standing, !bc->has_standing, false, false, false, false };
                    set_put(fcinfo, ts, td, v, nl);
                    pfree(DatumGetPointer(v[0]));
                    pfree(t_lbl);
                    pfree(t_kind);
                }
            }
            lp_idmap_free(seen_ids);
            lp_vec_free(&page);
        }
    }
    PG_FINALLY();
    {
        lp_pg_ro_standing_merge_close(&merge);
        lp_idmap_free(label_map);
        lp_idmap_free(st_map);
        lp_idmap_free(meta_map);
        lp_idmap_free(cand_map);
        MemoryContextDelete(bctx);
        if (prefix) pfree(prefix);
        if (filter.mask_arr) pfree(filter.mask_arr);
    }
    PG_END_TRY();
    PG_RETURN_NULL();
}
