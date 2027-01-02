/* Zero-SPI Native C entity facets, classification, statement claims, testimony,
 * trajectory vertex decoding, and highway division operators:
 *   - laplace_entity_facets
 *   - laplace_named_entities
 *   - laplace_trajectory_vertices
 *   - laplace_entity_claims
 *   - laplace_claim_testimony_labeled
 *   - laplace_entity_record
 *   - laplace_highway_divisions
 */
#include "facet_internal.h"

/* Shared entity classifier: decodes manifest/banks.tsv 256-bit mask + highway.bin list membership */
void lp_pg_classify_entity(const lp_id *id, lp_mask emask, const lp_mask256 *pform,
                           MemoryContext ctx, PgEntityClass *out)
{
    memset(out, 0, sizeof(*out));
    const lp_highway *hw = lp_pg_highway();
    const lp_tier0_record *t0 = lp_pg_tier0();
    lp_mask256 cmask;
    lp_mask256_from64(emask, &cmask);
    if (pform) lp_mask256_or(&cmask, pform, &cmask);
    bool has_mask = lp_mask256_intersects(&cmask, &cmask);

    const char *primary_kind = NULL;
    const char *primary_upos = NULL;
    const char *primary_enum = NULL;

    if (hw && lp_highway_contains(hw, id)) {
        for (size_t li = 0; li < hw->nlists; li++) {
            if (lp_highway_slot(hw, &hw->list[li], id) >= 0) {
                out->highway_list = hw->list[li].name;
                out->highway_say = hw->list[li].say[0] ? hw->list[li].say : NULL;
                break;
            }
        }
    }

    if (hw && has_mask) {
        StringInfoData bj;
        initStringInfo(&bj);
        appendStringInfoChar(&bj, '{');
        bool any_bank = false;

        for (size_t bi = 0; bi < hw->nbanks; bi++) {
            const lp_bank *bk = &hw->bank[bi];
            if (!bk->list) continue;
            if (bk->flags) {
                uint32 lim = bk->width < bk->list->count ? bk->width : bk->list->count;
                bool any_flag = false;
                for (uint32 s = 0; s < lim; s++) {
                    if (!lp_mask256_has(&cmask, bk, s)) continue;
                    const char *ident = lp_highway_identifier(hw, bk->list, s);
                    if (!ident || !*ident) continue;
                    if (!any_flag) {
                        if (any_bank) appendStringInfoChar(&bj, ',');
                        facet_json_str(&bj, bk->name, (int)strlen(bk->name));
                        appendStringInfoString(&bj, ":[");
                        any_bank = true;
                        any_flag = true;
                    } else {
                        appendStringInfoChar(&bj, ',');
                    }
                    facet_json_str(&bj, ident, (int)strlen(ident));
                    if (strcmp(bk->name, "kind") == 0 && !primary_kind)
                        primary_kind = ident;
                    else if (strcmp(bk->name, "upos") == 0 && !primary_upos)
                        primary_upos = ident;
                }
                if (any_flag) appendStringInfoChar(&bj, ']');
            } else {
                int64_t slot = lp_mask256_get(&cmask, bk);
                if (slot >= 0 && (uint32)slot < bk->list->count) {
                    const char *ident = lp_highway_identifier(hw, bk->list, (uint32)slot);
                    if (ident && *ident) {
                        if (any_bank) appendStringInfoChar(&bj, ',');
                        facet_json_str(&bj, bk->name, (int)strlen(bk->name));
                        appendStringInfoChar(&bj, ':');
                        facet_json_str(&bj, ident, (int)strlen(ident));
                        any_bank = true;
                        if (!primary_enum) primary_enum = ident;
                    }
                }
            }
        }
        appendStringInfoChar(&bj, '}');
        if (any_bank) {
            out->banks_json = (char *)MemoryContextAlloc(ctx, (Size)bj.len + 1);
            memcpy(out->banks_json, bj.data, (Size)bj.len);
            out->banks_json[bj.len] = '\0';
        }
        pfree(bj.data);
    } else if (has_mask) {
        /* Fallback when highway.bin is unmapped: decode frozen kind bits 0..3 */
        if (lp_mask256_has_bit(&cmask, LP_KIND_CLAIM)) primary_kind = "claim";
        else if (lp_mask256_has_bit(&cmask, LP_KIND_RECORD)) primary_kind = "record";
        else if (lp_mask256_has_bit(&cmask, LP_KIND_TUPLE)) primary_kind = "tuple";
        else if (lp_mask256_has_bit(&cmask, LP_KIND_FILE)) primary_kind = "file";
    }

    if (primary_kind) out->category = primary_kind;
    else if (out->highway_list) out->category = out->highway_list;
    else if (primary_upos) out->category = primary_upos;
    else if (primary_enum) out->category = primary_enum;
    else if (t0 && lp_tier0_codepoint(t0, id) >= 0) out->category = "codepoint";
    else out->category = NULL;
}

/* Shared witness display-name map loader */
typedef struct {
    lp_vec(PgWitnessNameEntry) rows;
    lp_idmap *by_w_idx;
} WitnessLoadCollect;

static void witness_load_visit(const lp_id *id, const lp_id *lineage, double trust, void *ctx)
{
    (void)lineage;
    WitnessLoadCollect *c = (WitnessLoadCollect *)ctx;
    size_t idx = c->rows.n;
    PgWitnessNameEntry e = { 0 };
    e.witness = *id;
    e.trust = trust;
    lp_push(&c->rows, e);
    *(size_t *)lp_idmap_get(c->by_w_idx, id, NULL) = idx;
}

static void witness_load_path(const lp_id *id, Datum path, Datum mask, void *ctx)
{
    (void)mask;
    WitnessLoadCollect *c = (WitnessLoadCollect *)ctx;
    const size_t *pidx = (const size_t *)lp_idmap_lookup(c->by_w_idx, id);
    if (!pidx || !path) return;
    ScopedGeo g = geo_of(path);
    if (g.p.n) c->rows.v[*pidx].record_id = lp_path_id(g.p, 0);
    geo_free(&g);
}

void lp_pg_witness_entries(const lp_idmap *wanted, lp_idmap *by_witness, lp_idmap *by_record)
{
    WitnessLoadCollect c = { .by_w_idx = lp_idmap_sized(sizeof(size_t)) };
    /* The inverse record lookup needs the registry, never every display name. */
    if (wanted)
        lp_pg_lookup_witnesses(lp_idmap_keys(wanted), lp_idmap_count(wanted), true, witness_load_visit, &c);
    else
        lp_pg_scan_all_witnesses(witness_load_visit, &c);
    lp_pg_lookup_paths(lp_idmap_keys(c.by_w_idx), lp_idmap_count(c.by_w_idx), false, witness_load_path, &c);
    static const lp_id zero = {{0}};
    for (size_t i = 0; i < c.rows.n; i++) {
        PgWitnessNameEntry *e = &c.rows.v[i];
        *(PgWitnessNameEntry *)lp_idmap_get(by_witness, &e->witness, NULL) = *e;
        if (by_record && !lp_id_eq(&e->record_id, &zero)) {
            bool fresh;
            PgWitnessNameEntry *prior = lp_idmap_get(by_record, &e->record_id, &fresh);
            if (fresh || e->trust > prior->trust ||
                (e->trust == prior->trust && memcmp(e->witness.b, prior->witness.b, sizeof(lp_id)) < 0))
                *prior = *e;
        }
    }
    lp_idmap_free(c.by_w_idx);
    lp_vec_free(&c.rows);
}

void lp_pg_witness_labels(MemoryContext ctx, const lp_idmap *wanted, lp_idmap *by_witness)
{
    static const lp_id zero = {{0}};
    lp_idmap *records = lp_idmap_new();
    lp_idmap *labels = lp_idmap_sized(sizeof(PgLabelEntry));
    for (size_t i = 0; i < lp_idmap_count(wanted); i++) {
        const PgWitnessNameEntry *e = lp_idmap_lookup(by_witness, lp_idmap_key(wanted, i));
        if (e && !lp_id_eq(&e->record_id, &zero)) lp_idmap_put(records, &e->record_id, NULL);
    }
    if (lp_idmap_count(records))
        lp_pg_realize_labels_map(lp_idmap_keys(records), lp_idmap_count(records), 160, false, ctx, labels);
    for (size_t i = 0; i < lp_idmap_count(wanted); i++) {
        PgWitnessNameEntry *e = lp_idmap_lookup(by_witness, lp_idmap_key(wanted, i));
        if (!e) continue;
        const PgLabelEntry *label = lp_idmap_lookup(labels, &e->record_id);
        if (label && !label->is_hex && label->text && label->len > 0) {
            e->name = label->text;
            e->name_len = label->len;
        } else {
            e->name = MemoryContextAlloc(ctx, 33);
            lp_id_hex(&e->witness, e->name);
            e->name_len = 32;
        }
    }
    elog(DEBUG1, "Laplace witness projection: %zu requested, %zu record labels",
         lp_idmap_count(wanted), lp_idmap_count(records));
    lp_idmap_free(labels);
    lp_idmap_free(records);
}

/* ---------------------------------------------------------------- 1. laplace_entity_facets */

PG_FUNCTION_INFO_V1(laplace_entity_facets);
Datum laplace_entity_facets(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_entity_facets", &td);
    if (PG_ARGISNULL(0)) PG_RETURN_NULL();

    int n_in = 0;
    lp_id *ids = facet_parse_bytea_ids(PG_GETARG_ARRAYTYPE_P(0), &n_in, "laplace_entity_facets");
    if (n_in <= 0) {
        pfree(ids);
        PG_RETURN_NULL();
    }
    int32 max_text = (PG_NARGS() > 1 && !PG_ARGISNULL(1)) ? PG_GETARG_INT32(1) : 160;
    if (max_text < 0) ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE), errmsg("max_text must be nonnegative")));

    MemoryContext fctx = AllocSetContextCreate(CurrentMemoryContext, "laplace_entity_facets", ALLOCSET_DEFAULT_SIZES);
    lp_idmap *meta_map = lp_idmap_sized(sizeof(PgEntityMeta));
    lp_idmap *coord_map = lp_idmap_sized(sizeof(FacetCoordEntry));
    lp_idmap *path_map = lp_idmap_sized(sizeof(FacetPathEntry));
    lp_idmap *st_map = lp_idmap_sized(sizeof(PgStandingEntry));
    lp_idmap *wit_counts = lp_idmap_sized(sizeof(int64));
    lp_idmap *lbl_map = lp_idmap_sized(sizeof(PgLabelEntry));
    lp_idmap *txt_map = lp_idmap_sized(sizeof(PgLabelEntry));
    lp_idmap *ili_map = lp_idmap_sized(sizeof(PgLabelEntry));

    PG_TRY();
    {
        lp_idmap *uniq = lp_idmap_new();
        for (int i = 0; i < n_in; i++) lp_idmap_put(uniq, &ids[i], NULL);
        size_t nu = lp_idmap_count(uniq);
        const lp_id *ukeys = lp_idmap_keys(uniq);

        lp_pg_lookup_entity_meta(ukeys, nu, meta_map);
        lp_pg_lookup_entity_coords(ukeys, nu, facet_coord_visit, coord_map);
        FacetPathCtx fpc = { path_map, fctx };
        lp_pg_lookup_paths(ukeys, nu, true, facet_path_visit, &fpc);
        lp_pg_lookup_standings(ukeys, nu, st_map);

        /* Distinct witness counts for stood claims */
        lp_vec(lp_id) stood_ids = { 0 };
        for (size_t i = 0; i < nu; i++) {
            const PgStandingEntry *se = (const PgStandingEntry *)lp_idmap_lookup(st_map, &ukeys[i]);
            if (se && se->present && se->matches > 0) lp_push(&stood_ids, ukeys[i]);
        }
        if (stood_ids.n > 0) {
            PgAttrRows att = { 0 };
            lp_pg_read_attestation_pk(stood_ids.v, (int)stood_ids.n, NULL, &att, NULL);
            if (att.n > 0) {
                FacetAttPair *pairs = (FacetAttPair *)palloc(sizeof(FacetAttPair) * att.n);
                for (size_t i = 0; i < att.n; i++)
                    pairs[i] = (FacetAttPair){ att.v[i].claim, att.v[i].trunk };
                if (att.n > 1) lp_sort(pairs, att.n, sizeof(FacetAttPair), cmp_facet_att_pair);
                size_t i = 0;
                while (i < att.n) {
                    int64 cnt = 1;
                    size_t j = i + 1;
                    while (j < att.n && lp_id_eq(&pairs[j].claim, &pairs[i].claim)) {
                        if (!lp_id_eq(&pairs[j].trunk, &pairs[j - 1].trunk)) cnt++;
                        j++;
                    }
                    *(int64 *)lp_idmap_get(wit_counts, &pairs[i].claim, NULL) = cnt;
                    i = j;
                }
                pfree(pairs);
            }
            lp_vec_free(&att);
        }
        lp_vec_free(&stood_ids);

        /* Realize labels for root IDs and claim/tuple parts */
        lp_mask claim_mask = lp_pg_kind_mask(LP_KIND_CLAIM);
        lp_mask tuple_mask = lp_pg_kind_mask(LP_KIND_TUPLE);
        lp_idmap *all_lbl_req = lp_idmap_new();
        lp_idmap *all_txt_req = lp_idmap_new();
        for (size_t i = 0; i < nu; i++) {
            lp_idmap_put(all_lbl_req, &ukeys[i], NULL);
            const FacetPathEntry *pe = (const FacetPathEntry *)lp_idmap_lookup(path_map, &ukeys[i]);
            const PgEntityMeta *em = (const PgEntityMeta *)lp_idmap_lookup(meta_map, &ukeys[i]);
            lp_mask cm = (pe ? pe->mask.w[0] : 0) | (em && em->present ? (lp_mask)em->mask : 0);
            if (pe && pe->has_path && ((cm & (claim_mask | tuple_mask)) != 0)) {
                for (int32 k = 0; k < pe->nparts; k++) {
                    lp_idmap_put(all_lbl_req, &pe->parts[k].id, NULL);
                    lp_idmap_put(all_txt_req, &pe->parts[k].id, NULL);
                }
            }
        }
        if (lp_idmap_count(all_lbl_req) > 0)
            lp_pg_realize_labels_map(lp_idmap_keys(all_lbl_req), lp_idmap_count(all_lbl_req), max_text, false, fctx, lbl_map);
        /* Resolve opaque roots/parts (files, witness trunks, collections, large records, holds blocks)
         * via O(1) bounded preview instead of surfacing raw 32-char hex IDs. */
        {
            lp_vec(lp_id) opaque_ids = { 0 };
            for (size_t i = 0; i < lp_idmap_count(all_lbl_req); i++) {
                const lp_id *cid = lp_idmap_key(all_lbl_req, i);
                const PgLabelEntry *le = (const PgLabelEntry *)lp_idmap_lookup(lbl_map, cid);
                bool embedded_hex = false;
                if (le && !le->is_hex && le->text && le->len >= 34 && le->text[0] == '[') {
                    int hx = 0;
                    for (int p = 1; p < le->len && p <= 34; p++) {
                        char ch = le->text[p];
                        if (ch == '[') { hx = 0; continue; }
                        if ((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f')) hx++;
                        else break;
                    }
                    if (hx == 32) embedded_hex = true;
                }
                if (!le || le->is_hex || embedded_hex)
                    lp_push(&opaque_ids, *cid);
            }
            if (opaque_ids.n > 0) {
                lp_idmap *prev_map = lp_idmap_sized(sizeof(PgLabelEntry));
                lp_pg_preview_labels_map(opaque_ids.v, opaque_ids.n, max_text, fctx, prev_map);
                for (size_t i = 0; i < opaque_ids.n; i++) {
                    const PgLabelEntry *pe_lbl = (const PgLabelEntry *)lp_idmap_lookup(prev_map, &opaque_ids.v[i]);
                    if (pe_lbl && !pe_lbl->is_hex && pe_lbl->text && pe_lbl->len > 0) {
                        *(PgLabelEntry *)lp_idmap_get(lbl_map, &opaque_ids.v[i], NULL) = *pe_lbl;
                    }
                }
                lp_idmap_free(prev_map);
            }
            lp_vec_free(&opaque_ids);
        }
        if (lp_idmap_count(all_txt_req) > 0)
            lp_pg_realize_text_map(lp_idmap_keys(all_txt_req), lp_idmap_count(all_txt_req), max_text, fctx, txt_map);

        /* Check for CILI ILI IDs among roots or statement parts */
        lp_idmap *ili_set = lp_idmap_new();
        const lp_highway *hw = lp_pg_highway();
        const lp_list *ili_list = hw ? lp_highway_list(hw, "ili") : NULL;
        for (size_t i = 0; i < lp_idmap_count(all_lbl_req); i++) {
            const lp_id *cid = lp_idmap_key(all_lbl_req, i);
            const PgLabelEntry *le = (const PgLabelEntry *)lp_idmap_lookup(lbl_map, cid);
            if ((ili_list && lp_highway_slot(hw, ili_list, cid) >= 0) ||
                (le && !le->is_hex && le->text && lp_pg_is_cili_code(le->text, le->len))) {
                lp_idmap_put(ili_set, cid, NULL);
            }
        }
        if (lp_idmap_count(ili_set) > 0) {
            lp_pg_resolve_ili_labels_default(lp_idmap_keys(ili_set), lp_idmap_count(ili_set),
                                             lbl_map, NULL, 0, max_text, fctx, ili_map);
        }
        lp_idmap_free(ili_set);
        lp_idmap_free(all_txt_req);
        lp_idmap_free(all_lbl_req);
        lp_idmap_free(uniq);

        const lp_tier0_record *t0 = lp_pg_tier0();
        for (int i = 0; i < n_in; i++) {
            CHECK_FOR_INTERRUPTS();
            const lp_id *id = &ids[i];
            const PgEntityMeta *em = (const PgEntityMeta *)lp_idmap_lookup(meta_map, id);
            const FacetCoordEntry *ce = (const FacetCoordEntry *)lp_idmap_lookup(coord_map, id);
            const FacetPathEntry *pe = (const FacetPathEntry *)lp_idmap_lookup(path_map, id);
            const PgStandingEntry *se = (const PgStandingEntry *)lp_idmap_lookup(st_map, id);

            int64_t cp = t0 ? lp_tier0_codepoint(t0, id) : -1;
            bool present = (em && em->present) || (ce && ce->has_coord) || (cp >= 0);
            int16 tier = (em && em->present) ? em->tier : (cp >= 0 ? 0 : -1);
            int64 emask = (em && em->present) ? em->mask : 0;
            lp_mask256 form = (pe && pe->has_path) ? pe->mask : (lp_mask256){0};
            lp_mask pmask = form.w[0];

            double cx = 0, cy = 0, cz = 0, cm_val = 0;
            int64 hilbert = 0;
            bool has_xyzm = false;
            if (ce && ce->has_coord) {
                cx = ce->x; cy = ce->y; cz = ce->z; cm_val = ce->m;
                hilbert = ce->hilbert;
                has_xyzm = true;
            } else if (cp >= 0 && t0) {
                double point[4];
                const lp_tier0_record *rec = lp_pg_atom_point(t0, id, point);
                if (!rec) ereport(ERROR, (errmsg("Tier-0 ID and codepoint indexes disagree")));
                cx = point[0]; cy = point[1]; cz = point[2]; cm_val = point[3];
                hilbert = (int64)(rec->hilbert ^ UINT64_C(0x8000000000000000));
                has_xyzm = true;
            }
            double radius = has_xyzm ? sqrt(cx * cx + cy * cy + cz * cz + cm_val * cm_val) : 0.0;
            int32 path_len = (pe && pe->has_path) ? pe->path_len : (present ? 1 : 0);

            PgEntityClass cls;
            lp_pg_classify_entity(id, (lp_mask)emask, (pe && pe->has_path) ? &form : NULL, fctx, &cls);

            /* Build label: for CILI concepts, surface "i4559 (pareve — containing no meat...)" or raw label */
            char hex[33];
            lp_id_hex(id, hex);
            const PgLabelEntry *base_lbl = (const PgLabelEntry *)lp_idmap_lookup(lbl_map, id);
            const PgLabelEntry *ili_lbl = (const PgLabelEntry *)lp_idmap_lookup(ili_map, id);
            text *t_label = NULL;
            if (cp >= 0) {
                uint8_t u8[4];
                size_t ulen = lp_utf8_put((uint32_t)cp, u8);
                t_label = cstring_to_text_with_len((const char *)u8, (int)ulen);
            } else if (ili_lbl && !ili_lbl->is_hex && ili_lbl->text && base_lbl && !base_lbl->is_hex && base_lbl->text) {
                StringInfoData sb;
                initStringInfo(&sb);
                appendBinaryStringInfo(&sb, base_lbl->text, base_lbl->len);
                appendStringInfoString(&sb, " \xE2\x80\x94 ");
                appendBinaryStringInfo(&sb, ili_lbl->text, ili_lbl->len);
                int cut = facet_utf8_trunc(sb.data, sb.len, max_text);
                t_label = cstring_to_text_with_len(sb.data, cut);
                pfree(sb.data);
            } else if (base_lbl && base_lbl->text && base_lbl->len > 0) {
                t_label = cstring_to_text_with_len(base_lbl->text, base_lbl->len);
            } else {
                t_label = cstring_to_text_with_len(hex, 32);
            }

            /* Statement parts_json for claims & small tuples */
            text *t_parts = NULL;
            lp_mask comb = (lp_mask)emask | (lp_mask)pmask;
            if (pe && pe->has_path && pe->nparts > 0 &&
                ((comb & (claim_mask | tuple_mask)) != 0)) {
                StringInfoData pj;
                initStringInfo(&pj);
                appendStringInfoChar(&pj, '[');
                for (int32 k = 0; k < pe->nparts; k++) {
                    if (k > 0) appendStringInfoChar(&pj, ',');
                    char phex[33];
                    lp_id_hex(&pe->parts[k].id, phex);
                    const PgLabelEntry *pt = (const PgLabelEntry *)lp_idmap_lookup(txt_map, &pe->parts[k].id);
                    const PgLabelEntry *pl = (const PgLabelEntry *)lp_idmap_lookup(lbl_map, &pe->parts[k].id);
                    const PgLabelEntry *pili = (const PgLabelEntry *)lp_idmap_lookup(ili_map, &pe->parts[k].id);
                    const PgLabelEntry *chosen = (pt && !pt->is_hex && pt->text && pt->len > 0) ? pt : pl;

                    const char *role = "part";
                    if ((comb & claim_mask) != 0) {
                        if (pe->nparts == 3) role = (k == 0) ? "subject" : ((k == 1) ? "relation" : "object");
                        else if (pe->nparts == 2) role = (k == 0) ? "subject" : "object";
                    }
                    appendStringInfo(&pj, "{\"id\":\"%s\",\"label\":", phex);
                    if (chosen && chosen->text) facet_json_str(&pj, chosen->text, chosen->len);
                    else facet_json_str(&pj, phex, 32);
                    appendStringInfoString(&pj, ",\"gloss\":");
                    if (pili && !pili->is_hex && pili->text) facet_json_str(&pj, pili->text, pili->len);
                    else appendStringInfoString(&pj, "null");
                    appendStringInfo(&pj, ",\"role\":\"%s\",\"said\":%u,\"run\":%u}",
                                     role, pe->parts[k].said, pe->parts[k].run ? pe->parts[k].run : 1u);
                }
                appendStringInfoChar(&pj, ']');
                t_parts = cstring_to_text_with_len(pj.data, pj.len);
                pfree(pj.data);
            }

            bool has_st = (se && se->present);
            lp_rating sr_tmp = has_st ? (lp_rating){ se->rating, se->deviation, se->volatility } : (lp_rating){ 1500.0, 350.0, 0.06 };
            double conf = has_st ? lp_confidence(&sr_tmp, 2.0) : 0.0;
            int64 wits = has_st ? se->matches : 0;
            const int64 *wc = (const int64 *)lp_idmap_lookup(wit_counts, id);
            if (wc && *wc > 0) wits = *wc;

            bytea *b_id = bytes_datum(id->b, sizeof(lp_id));
            text *t_cat = cls.category ? cstring_to_text(cls.category) : NULL;
            text *t_hwl = cls.highway_list ? cstring_to_text(cls.highway_list) : NULL;
            text *t_hws = cls.highway_say ? cstring_to_text(cls.highway_say) : NULL;
            text *t_bnk = cls.banks_json ? cstring_to_text(cls.banks_json) : NULL;

            Datum v[24];
            bool nl[24] = { false };
            v[0]  = Int64GetDatum((int64)(i + 1));
            v[1]  = PointerGetDatum(b_id);
            v[2]  = BoolGetDatum(present);
            v[3]  = present ? Int16GetDatum(tier) : (Datum)0;              nl[3]  = !present;
            v[4]  = Int64GetDatum(emask);
            v[5]  = PointerGetDatum(&form);
            v[6]  = t_cat ? PointerGetDatum(t_cat) : (Datum)0;             nl[6]  = (t_cat == NULL);
            v[7]  = t_hwl ? PointerGetDatum(t_hwl) : (Datum)0;             nl[7]  = (t_hwl == NULL);
            v[8]  = t_hws ? PointerGetDatum(t_hws) : (Datum)0;             nl[8]  = (t_hws == NULL);
            v[9]  = t_bnk ? PointerGetDatum(t_bnk) : (Datum)0;             nl[9]  = (t_bnk == NULL);
            v[10] = PointerGetDatum(t_label);
            v[11] = has_xyzm ? Int64GetDatum(hilbert) : (Datum)0;          nl[11] = !has_xyzm;
            v[12] = has_xyzm ? Float8GetDatum(cx) : (Datum)0;              nl[12] = !has_xyzm;
            v[13] = has_xyzm ? Float8GetDatum(cy) : (Datum)0;              nl[13] = !has_xyzm;
            v[14] = has_xyzm ? Float8GetDatum(cz) : (Datum)0;              nl[14] = !has_xyzm;
            v[15] = has_xyzm ? Float8GetDatum(cm_val) : (Datum)0;          nl[15] = !has_xyzm;
            v[16] = has_xyzm ? Float8GetDatum(radius) : (Datum)0;          nl[16] = !has_xyzm;
            v[17] = present ? Int32GetDatum(path_len) : (Datum)0;          nl[17] = !present;
            v[18] = has_st ? Float8GetDatum(se->rating) : (Datum)0;        nl[18] = !has_st;
            v[19] = has_st ? Float8GetDatum(se->deviation) : (Datum)0;     nl[19] = !has_st;
            v[20] = has_st ? Float8GetDatum(conf) : (Datum)0;              nl[20] = !has_st;
            v[21] = Int64GetDatum(has_st ? se->matches : 0);
            v[22] = Int64GetDatum(wits);
            v[23] = t_parts ? PointerGetDatum(t_parts) : (Datum)0;         nl[23] = (t_parts == NULL);

            set_put(fcinfo, ts, td, v, nl);

            pfree(b_id);
            if (t_cat) pfree(t_cat);
            if (t_hwl) pfree(t_hwl);
            if (t_hws) pfree(t_hws);
            if (t_bnk) pfree(t_bnk);
            pfree(t_label);
            if (t_parts) pfree(t_parts);
        }
    }
    PG_FINALLY();
    {
        lp_idmap_free(ili_map);
        lp_idmap_free(txt_map);
        lp_idmap_free(lbl_map);
        lp_idmap_free(wit_counts);
        lp_idmap_free(st_map);
        lp_idmap_free(path_map);
        lp_idmap_free(coord_map);
        lp_idmap_free(meta_map);
        MemoryContextDelete(fctx);
        pfree(ids);
    }
    PG_END_TRY();
    PG_RETURN_NULL();
}

