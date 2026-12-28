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

typedef lp_vec(BrowseCand) BrowsePage;

/* Mask postings arrive in heap order. Qualify and rank every batch with the
 * final comparator. A row behind need others in its batch cannot enter the
 * global page. Count all qualifying rows, including displaced candidates. */
static void browse_merge_mask(BrowsePage *page, BrowsePage *pending,
                              const BrowseFilter *filter, size_t need,
                              lp_idmap *standings, int64 *total)
{
    size_t n = pending->n;
    if (!n) return;
    lp_id *ids = palloc_array(lp_id, n);
    int16 *tiers = palloc_array(int16, n);
    for (size_t i = 0; i < n; i++) ids[i] = pending->v[i].id;
    lp_pg_lookup_entity_tiers(ids, n, tiers);
    size_t keep = 0;
    size_t *keep_idx = palloc_array(size_t, n);
    for (size_t i = 0; i < n; i++) {
        int16 t = Max(tiers[i], 0);
        if (!browse_tier_ok(filter, t)) continue;
        ids[keep] = pending->v[i].id;
        keep_idx[keep++] = i;
    }
    if (keep) {
        lp_idmap_clear(standings);
        lp_pg_lookup_standings(ids, keep, standings);
        for (size_t k = 0; k < keep; k++) {
            size_t i = keep_idx[k];
            BrowseCand bc = pending->v[i];
            bc.tier = Max(tiers[i], 0);
            (*total)++;
            const PgStandingEntry *se = lp_idmap_lookup(standings, &bc.id);
            if (se && se->present) {
                bc.has_standing = true;
                bc.rating = se->rating;
                bc.deviation = se->deviation;
                bc.confidence = lp_pg_ro_standing_confidence(se->rating, se->deviation);
                bc.matches = se->matches;
            }
            lp_push(page, bc);
        }
    }
    pfree(keep_idx); pfree(tiers); pfree(ids);
    pending->n = 0;
    if (page->n > 1) lp_sort(page->v, page->n, sizeof(BrowseCand), cmp_browse_cand);
    page->n = Min(page->n, need);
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
    const uint8_t *text;
    const lp_layout *flags;
    const lp_field *whitespace;
    uint32_t yes;
    lp_idmap *cands;
} BrowseSegments;

/* A trunk's children can be codepoints or whole sentences. Word occurrences
 * come from the decomposer at every height. Layout stays in the root ID. */
static void browse_segment(void *sink, size_t offset, size_t length, const lp_ref *value)
{
    BrowseSegments *s = sink;
    size_t pos = 0;
    uint32_t cp;
    while (pos < length && lp_utf8_next(s->text + offset, length, &pos, &cp)) {
        if (lp_flags_get(s->flags, cp, s->whitespace) == s->yes) continue;
        bool fresh;
        BrowseCand *bc = lp_idmap_get(s->cands, &value->id, &fresh);
        if (fresh) *bc = (BrowseCand){.id=value->id, .match_kind=BROWSE_KIND_CONSTITUENT};
        break;
    }
}

typedef struct {
    lp_idmap *cands; /* lp_id -> BrowseCand */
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
        bc->match_kind = BROWSE_KIND_MEMBER;
    }
}

static void browse_discover_holders(lp_idmap *cands, const BrowseFilter *filter)
{
    size_t n = lp_idmap_count(cands);
    if (n > INT_MAX || n > MaxAllocSize / sizeof(lp_id))
        ereport(ERROR, (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED), errmsg("Browse input exceeds key array capacity")));
    /* Holder insertion can grow the candidate map. Keep its input independent. */
    lp_id *ids = palloc(n * sizeof(*ids));
    memcpy(ids, lp_idmap_keys(cands), n * sizeof(*ids));
    /* Only constituents are ordered by salience. For a single word every
     * holder has the same match class, so no posting count is needed. */
    bool rank_constituents = false;
    for (size_t i = 0; i < n; i++) {
        const BrowseCand *bc = lp_idmap_at(cands, i);
        if (bc->match_kind == BROWSE_KIND_CONSTITUENT) {
            rank_constituents = true;
            break;
        }
    }
    if (rank_constituents) {
        PgSalience *sal = palloc0_array(PgSalience, n);
        lp_pg_salience(ids, (int)n, NULL, 0, sal);
        for (size_t j = 0; j < n; j++) {
            BrowseCand *candidate = lp_idmap_lookup(cands, &ids[j]);
            if (candidate->match_kind == BROWSE_KIND_CONSTITUENT)
                candidate->sal_score = sal[j].salience;
        }
        pfree(sal);
    }
    /* One union, one visit per holder. Pagination is applied to the sorted
     * qualified set and cannot affect which paths enter it. */
    int16 floor = -1, ceil = -1;
    if (filter->has_tiers) {
        int16 min_t = 256;
        for (int t = 0; t <= 255; t++) {
            if (filter->want_tier[t]) { min_t = (int16)t; break; }
        }
        if (min_t <= 255) {
            floor = min_t > 0 ? (int16)(min_t - 1) : -1;
            ceil = filter->max_tier_filter;
        }
    }
    BrowseHolderCollect hc = {cands, filter};
    lp_pg_holders_direct(ids, (int)n, NULL, 0, false, floor, ceil, 3, 0, 0, browse_holder_hit, &hc);
    pfree(ids);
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
                bc->match_kind = BROWSE_KIND_EXACT;
            } else {
                lp_text *tx = lp_pg_text_context();
                const lp_layout *flags = lp_pg_flags();
                const lp_field *ws = flags ? lp_flags_field(flags, "White_Space") : NULL;
                int32 yes = ws ? lp_flags_value(flags, ws, "Yes") : -1;
                if (ws && yes < 0) yes = lp_flags_value(flags, ws, "Y");
                if (yes < 0) ereport(ERROR, (errmsg("Missing Unicode White_Space property")));
                BrowseSegments segments = {(const uint8_t *)prefix, flags, ws, (uint32_t)yes, cand_map};
                lp_ref root = lp_text_segments(tx, segments.text, (size_t)prefix_len, browse_segment, &segments);
                BrowseCand *exact = lp_idmap_get(cand_map, &root.id, NULL);
                *exact = (BrowseCand){.id=root.id, .match_kind=BROWSE_KIND_EXACT};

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
                        !lp_id_eq(&vid, &root.id)) {
                        bool fresh = false;
                        BrowseCand *bc = lp_idmap_get(cand_map, &vid, &fresh);
                        if (fresh || bc->match_kind == BROWSE_KIND_CONSTITUENT) {
                            memset(bc, 0, sizeof(*bc));
                            bc->id = vid;
                            bc->match_kind = BROWSE_KIND_CASE_VARIANT;
                        }
                    }
                }
                pfree(vbuf);

                browse_discover_holders(cand_map, &filter);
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
            Size bm_mem = (Size)work_mem * 1024;
            size_t batch_size = Max((size_t)1, Min(bm_mem, MaxAllocSize) / sizeof(BrowseCand));
            BrowsePage pool = { 0 }, pending = { 0 };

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
                                Datum di = slot_getattr(slot, a_id, &ni);
                                if (!ni) {
                                    BrowseCand bc = { 0 };
                                    memcpy(bc.id.b, DatumGetPointer(di), sizeof(lp_id));
                                    bc.tier = -1;
                                    bc.mask = DatumGetInt64(dm);
                                    bc.match_kind = BROWSE_KIND_MASK;
                                    lp_push(&pending, bc);
                                    if (pending.n == batch_size)
                                        browse_merge_mask(&pool, &pending, &filter, need, st_map, &total_count);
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
                            Datum di = slot_getattr(slot, a_id, &ni);
                            if (!ni) {
                                BrowseCand bc = { 0 };
                                memcpy(bc.id.b, DatumGetPointer(di), sizeof(lp_id));
                                bc.tier = -1;
                                bc.mask = DatumGetInt64(dm);
                                bc.match_kind = BROWSE_KIND_MASK;
                                lp_push(&pending, bc);
                                if (pending.n == batch_size)
                                    browse_merge_mask(&pool, &pending, &filter, need, st_map, &total_count);
                            }
                        }
                        ExecClearTuple(slot);
                    }
                    ExecDropSingleTupleTableSlot(slot);
                    table_endscan(tscan);
                }
                table_close(part, NoLock);
            }

            browse_merge_mask(&pool, &pending, &filter, need, st_map, &total_count);
            lp_vec_free(&pending);
            if (pool.n > 0) {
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
            /* Exhaust the ordered standing stream before falling back to
             * unrated entities. Batch width only controls metadata I/O. */
            const size_t BATCH = 256;
            StandingRow *batch = palloc(sizeof(StandingRow) * BATCH);
            lp_id *batch_ids = palloc(sizeof(lp_id) * BATCH);

            while (page.n < need) {
                CHECK_FOR_INTERRUPTS();
                size_t nb = 0;
                while (nb < BATCH && lp_pg_ro_standing_merge_next(&merge, &batch[nb])) {
                    batch_ids[nb] = batch[nb].claim;
                    nb++;
                }
                if (nb == 0) break;
                lp_idmap_clear(meta_map);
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
        /* The successful merge closes above. On ERROR the resource owner
         * owns any partial index scan, including its buffer pins. */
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
