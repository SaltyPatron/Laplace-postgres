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
#include "pg_core.h"
#include "geo.h"
#include "catalog/pg_type.h"
#include "lib/stringinfo.h"
#include "utils/builtins.h"
#include <math.h>
#include <string.h>

static void facet_json_str(StringInfo out, const char *s, int len)
{
    lp_pg_append_json_escaped(out, s, len);
}

static int facet_utf8_trunc(const char *s, int len, int32 max_bytes)
{
    if (max_bytes <= 0 || len <= max_bytes) return len;
    return (int)lp_utf8_truncate(s, (size_t)len, (size_t)max_bytes);
}

static lp_id *facet_parse_bytea_ids(ArrayType *arr, int *out_n, const char *fn)
{
    return lp_pg_parse_bytea_ids(arr, out_n, fn, true, true);
}

/* Shared entity classifier: decodes manifest/banks.tsv 64-bit mask + highway.bin list membership */
void lp_pg_classify_entity(const lp_id *id, lp_mask emask, lp_mask pmask,
                           MemoryContext ctx, PgEntityClass *out)
{
    memset(out, 0, sizeof(*out));
    const lp_highway *hw = lp_pg_highway();
    const lp_tier0_record *t0 = lp_pg_tier0();
    lp_mask cmask = emask | pmask;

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

    if (hw && cmask != 0) {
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
                    if (!lp_mask_has(cmask, bk, s)) continue;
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
                int64_t slot = lp_mask_get(cmask, bk);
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
    } else if (cmask != 0) {
        /* Fallback when highway.bin is unmapped: decode frozen kind bits 0..3 */
        if (cmask & (UINT64_C(1) << LP_KIND_CLAIM)) primary_kind = "claim";
        else if (cmask & (UINT64_C(1) << LP_KIND_RECORD)) primary_kind = "record";
        else if (cmask & (UINT64_C(1) << LP_KIND_TUPLE)) primary_kind = "tuple";
        else if (cmask & (UINT64_C(1) << LP_KIND_FILE)) primary_kind = "file";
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
    Geo g = geo_of(path);
    if (g.p.n == 0) return;
    c->rows.v[*pidx].record_id = lp_path_id(g.p, 0);
}

void lp_pg_load_witness_names(MemoryContext ctx, lp_idmap *out_by_witness, lp_idmap *out_by_record)
{
    WitnessLoadCollect c = { .rows = { 0 }, .by_w_idx = lp_idmap_sized(sizeof(size_t)) };
    lp_pg_scan_all_witnesses(witness_load_visit, &c);
    if (c.rows.n > 0) {
        lp_id *wids = (lp_id *)palloc(sizeof(lp_id) * c.rows.n);
        for (size_t i = 0; i < c.rows.n; i++) wids[i] = c.rows.v[i].witness;
        lp_pg_lookup_paths(wids, c.rows.n, false, witness_load_path, &c);
        pfree(wids);

        lp_idmap *rec_set = lp_idmap_new();
        static const lp_id zero_id = { { 0 } };
        for (size_t i = 0; i < c.rows.n; i++) {
            if (!lp_id_eq(&c.rows.v[i].record_id, &zero_id))
                lp_idmap_put(rec_set, &c.rows.v[i].record_id, NULL);
        }
        lp_idmap *rec_lbls = lp_idmap_sized(sizeof(PgLabelEntry));
        if (lp_idmap_count(rec_set) > 0)
            lp_pg_realize_labels_map(lp_idmap_keys(rec_set), lp_idmap_count(rec_set), 160, false, ctx, rec_lbls);
        lp_idmap_free(rec_set);

        for (size_t i = 0; i < c.rows.n; i++) {
            PgWitnessNameEntry e = c.rows.v[i];
            const PgLabelEntry *le = (const PgLabelEntry *)lp_idmap_lookup(rec_lbls, &e.record_id);
            if (le && !le->is_hex && le->text && le->len > 0) {
                e.name = le->text;
                e.name_len = le->len;
            } else {
                char *hx = (char *)MemoryContextAlloc(ctx, 33);
                lp_id_hex(&e.witness, hx);
                e.name = hx;
                e.name_len = 32;
            }
            if (out_by_witness)
                *(PgWitnessNameEntry *)lp_idmap_get(out_by_witness, &e.witness, NULL) = e;
            if (out_by_record && !lp_id_eq(&e.record_id, &zero_id)) {
                bool fr = false;
                PgWitnessNameEntry *re = (PgWitnessNameEntry *)lp_idmap_get(out_by_record, &e.record_id, &fr);
                if (fr || e.trust > re->trust) *re = e;
            }
        }
        lp_idmap_free(rec_lbls);
    }
    lp_idmap_free(c.by_w_idx);
    lp_vec_free(&c.rows);
}

/* ---------------------------------------------------------------- 1. laplace_entity_facets */

typedef struct {
    bool has_coord;
    int16 tier;
    double x, y, z, m;
    int64 hilbert;
} FacetCoordEntry;

static void facet_coord_visit(int64 ordinal, const lp_id *id, int16 tier, Datum coord, int64 hilbert, void *ctx)
{
    (void)ordinal;
    lp_idmap *cmap = (lp_idmap *)ctx;
    FacetCoordEntry *ce = (FacetCoordEntry *)lp_idmap_get(cmap, id, NULL);
    ce->has_coord = true;
    ce->tier = tier;
    ce->hilbert = hilbert;
    if (coord) {
        Geo g = geo_of(coord);
        if (g.p.n >= 1) {
            double pts[4] = { 0 };
            memcpy(pts, g.p.v, sizeof(pts));
            ce->x = pts[0]; ce->y = pts[1]; ce->z = pts[2]; ce->m = pts[3];
        }
    }
}

typedef struct {
    bool has_path;
    bool has_claim;
    lp_mask mask;
    int32 path_len;
    int32 nparts;
    lp_claim_parts claim;
    lp_vertex *parts;
} FacetPathEntry;

typedef struct {
    lp_idmap *pmap;
    MemoryContext parts_ctx;
} FacetPathCtx;

static void facet_path_visit(const lp_id *id, Datum path, Datum mask, void *ctx)
{
    FacetPathCtx *c = (FacetPathCtx *)ctx;
    FacetPathEntry *pe = (FacetPathEntry *)lp_idmap_get(c->pmap, id, NULL);
    pe->has_path = true;
    pe->mask = lp_pg_phys_mask_w0(mask);
    if (path) {
        Geo g = geo_of(path);
        size_t plen = lp_path_len(g.p);
        pe->has_claim = lp_claim_decode(g.p, &pe->claim);
        if (c->parts_ctx) {
            if (plen > PG_INT32_MAX)
                ereport(ERROR, (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED), errmsg("facet length exceeds int4 range")));
            pe->path_len = (int32)plen;
            pe->parts = MemoryContextAlloc(c->parts_ctx, sizeof(lp_vertex) * g.p.n);
            pe->nparts = (int32)lp_path_decode(g.p, pe->parts, g.p.n);
        }
        geo_free(&g);
    }
}

typedef struct { lp_id claim, trunk; } FacetAttPair;
static int cmp_facet_att_pair(const void *a, const void *b)
{
    const FacetAttPair *x = (const FacetAttPair *)a, *y = (const FacetAttPair *)b;
    int c = memcmp(x->claim.b, y->claim.b, sizeof(lp_id));
    if (c) return c;
    return memcmp(x->trunk.b, y->trunk.b, sizeof(lp_id));
}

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
            lp_mask cm = (pe ? pe->mask : 0) | (em && em->present ? (lp_mask)em->mask : 0);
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
                                             lbl_map, "eng", 3, max_text, fctx, ili_map);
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
            int64 pmask = (pe && pe->has_path) ? (int64)pe->mask : 0;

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
            lp_pg_classify_entity(id, (lp_mask)emask, (lp_mask)pmask, fctx, &cls);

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
            v[5]  = Int64GetDatum(pmask);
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

/* ---------------------------------------------------------------- 2. laplace_named_entities */

typedef struct {
    lp_id id;
    lp_id matched;
    int16 tier;
    lp_mask mask;
    int kind_rank; /* 3=exact, 2=case_variant, 1=constituent, 0=member */
    const char *match_kind;
    double sal_score;
    bool has_standing;
    double rating, deviation, confidence;
    int64 matches;
} NamedCand;

static int cmp_named_cand(const void *a, const void *b)
{
    const NamedCand *x = (const NamedCand *)a, *y = (const NamedCand *)b;
    if (x->kind_rank != y->kind_rank) return x->kind_rank > y->kind_rank ? -1 : 1;
    if (x->sal_score != y->sal_score) return x->sal_score > y->sal_score ? -1 : 1;
    double cx = x->has_standing ? x->confidence : -1e9;
    double cy = y->has_standing ? y->confidence : -1e9;
    if (cx != cy) return cx > cy ? -1 : 1;
    if (x->matches != y->matches) return x->matches > y->matches ? -1 : 1;
    if (x->tier != y->tier) return x->tier < y->tier ? -1 : 1;
    return memcmp(x->id.b, y->id.b, sizeof(lp_id));
}

typedef lp_vec(NamedCand) NamedCandVec;

typedef struct {
    const lp_id *salient_ids;
    int n_salient;
    lp_id fallback_matched;
    double max_sal;
    lp_idmap *exclude;
    lp_idmap *holders_seen;
    NamedCandVec *cands;
} NamedHolderCtx;

static void named_holder_hit(const PgHolderHit *hit, void *ctx)
{
    NamedHolderCtx *c = (NamedHolderCtx *)ctx;
    if (hit->hub) return;
    if (lp_idmap_find(c->exclude, &hit->entity) >= 0) return;
    bool fresh = false;
    lp_idmap_put(c->holders_seen, &hit->entity, &fresh);
    if (!fresh) return;

    int src = (int)hit->ordinal - 1;
    lp_id matched = (src >= 0 && src < c->n_salient) ? c->salient_ids[src] : c->fallback_matched;
    NamedCand nc = { 0 };
    nc.id = hit->entity;
    nc.matched = matched;
    nc.tier = hit->tier >= 0 ? hit->tier : 0;
    nc.kind_rank = 0;
    nc.match_kind = "member";
    nc.sal_score = c->max_sal;
    lp_push(c->cands, nc);
}

PG_FUNCTION_INFO_V1(laplace_named_entities);
Datum laplace_named_entities(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_named_entities", &td);
    if (PG_ARGISNULL(1)) PG_RETURN_NULL();

    bytea *eb = PG_GETARG_BYTEA_PP(1);
    if (VARSIZE_ANY_EXHDR(eb) != sizeof(lp_id))
        ereport(ERROR, (errcode(ERRCODE_INVALID_BINARY_REPRESENTATION),
                        errmsg("laplace_named_entities: exact_id must be 16 bytes")));
    lp_id exact_id;
    memcpy(exact_id.b, VARDATA_ANY(eb), sizeof(lp_id));

    int n_mem = 0, n_var = 0;
    lp_id *mem_ids = PG_ARGISNULL(0) ? NULL : facet_parse_bytea_ids(PG_GETARG_ARRAYTYPE_P(0), &n_mem, "laplace_named_entities");
    lp_id *var_ids = (PG_NARGS() > 2 && !PG_ARGISNULL(2)) ? facet_parse_bytea_ids(PG_GETARG_ARRAYTYPE_P(2), &n_var, "laplace_named_entities") : NULL;
    bool discover = (PG_NARGS() > 3 && !PG_ARGISNULL(3)) ? PG_GETARG_BOOL(3) : true;
    int32 off = (PG_NARGS() > 4 && !PG_ARGISNULL(4)) ? PG_GETARG_INT32(4) : 0;
    int32 lim = (PG_NARGS() > 5 && !PG_ARGISNULL(5)) ? PG_GETARG_INT32(5) : 25;
    int32 cap = (PG_NARGS() > 6 && !PG_ARGISNULL(6)) ? PG_GETARG_INT32(6) : 2048;
    int32 max_text = (PG_NARGS() > 7 && !PG_ARGISNULL(7)) ? PG_GETARG_INT32(7) : 160;
    if (off < 0 || lim < 0 || cap < 1 || max_text < 0)
        ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),errmsg("invalid named entity controls")));

    MemoryContext nctx = AllocSetContextCreate(CurrentMemoryContext, "laplace_named_entities", ALLOCSET_DEFAULT_SIZES);
    NamedCandVec cands = { 0 };
    lp_idmap *exclude = lp_idmap_new();
    lp_idmap *all_lookup = lp_idmap_new();
    lp_idmap *meta_map = lp_idmap_sized(sizeof(PgEntityMeta));
    lp_idmap *st_map = lp_idmap_sized(sizeof(PgStandingEntry));
    lp_idmap *lbl_map = lp_idmap_sized(sizeof(PgLabelEntry));

    PG_TRY();
    {
        for (int i = 0; i < n_mem; i++) lp_idmap_put(all_lookup, &mem_ids[i], NULL);
        if (discover) {
            for (int i = 0; i < n_var; i++) {
                if (!lp_id_eq(&var_ids[i], &exact_id))
                    lp_idmap_put(all_lookup, &var_ids[i], NULL);
            }
        }

        lp_idmap *check_ids = lp_idmap_new();
        lp_idmap_put(check_ids, &exact_id, NULL);
        for (size_t i = 0; i < lp_idmap_count(all_lookup); i++)
            lp_idmap_put(check_ids, lp_idmap_key(all_lookup, i), NULL);
        lp_pg_lookup_entity_meta(lp_idmap_keys(check_ids), lp_idmap_count(check_ids), meta_map);
        lp_idmap_free(check_ids);

        const lp_tier0_record *t0 = lp_pg_tier0();
        const PgEntityMeta *em_exact = (const PgEntityMeta *)lp_idmap_lookup(meta_map, &exact_id);
        bool exact_present = (em_exact && em_exact->present) || (t0 && lp_tier0_codepoint(t0, &exact_id) >= 0);
        if (exact_present) {
            NamedCand nc = { 0 };
            nc.id = exact_id;
            nc.matched = exact_id;
            nc.tier = (em_exact && em_exact->present) ? em_exact->tier : 0;
            nc.mask = (em_exact && em_exact->present) ? (lp_mask)em_exact->mask : 0;
            nc.kind_rank = 3;
            nc.match_kind = "exact";
            nc.sal_score = 1e6;
            lp_push(&cands, nc);
            lp_idmap_put(exclude, &exact_id, NULL);
        }

        if (discover) {
            for (int i = 0; i < n_var; i++) {
                if (lp_idmap_find(exclude, &var_ids[i]) >= 0) continue;
                const PgEntityMeta *em = (const PgEntityMeta *)lp_idmap_lookup(meta_map, &var_ids[i]);
                bool pres = (em && em->present) || (t0 && lp_tier0_codepoint(t0, &var_ids[i]) >= 0);
                if (!pres) continue;
                NamedCand nc = { 0 };
                nc.id = var_ids[i];
                nc.matched = var_ids[i];
                nc.tier = (em && em->present) ? em->tier : 0;
                nc.mask = (em && em->present) ? (lp_mask)em->mask : 0;
                nc.kind_rank = 2;
                nc.match_kind = "case_variant";
                nc.sal_score = 5e5;
                lp_push(&cands, nc);
                lp_idmap_put(exclude, &var_ids[i], NULL);
            }
        }

        size_t nal = lp_idmap_count(all_lookup);
        double max_sal = 0.0;
        lp_vec(lp_id) salient = { 0 };
        if (nal > 0) {
            const lp_id *al_keys = lp_idmap_keys(all_lookup);
            PgSalience *sals = (PgSalience *)palloc0(sizeof(PgSalience) * nal);
            lp_pg_salience_df(al_keys, (int)nal, sals);
            for (size_t i = 0; i < nal; i++) {
                if (sals[i].salience > max_sal) max_sal = sals[i].salience;
            }
            if (nal > 1) {
                for (size_t i = 0; i < nal; i++) {
                    if (lp_idmap_find(exclude, &al_keys[i]) >= 0) continue;
                    const PgEntityMeta *em = (const PgEntityMeta *)lp_idmap_lookup(meta_map, &al_keys[i]);
                    bool pres = (em && em->present) || (t0 && lp_tier0_codepoint(t0, &al_keys[i]) >= 0);
                    if (!pres) continue;
                    NamedCand nc = { 0 };
                    nc.id = al_keys[i];
                    nc.matched = al_keys[i];
                    nc.tier = (em && em->present) ? em->tier : 0;
                    nc.mask = (em && em->present) ? (lp_mask)em->mask : 0;
                    nc.kind_rank = 1;
                    nc.match_kind = "constituent";
                    nc.sal_score = sals[i].salience;
                    lp_push(&cands, nc);
                    lp_idmap_put(exclude, &al_keys[i], NULL);
                }
            }
            /* Every member is an operand of exact containment. Discarding
             * less salient members would broaden the requested intersection. */
            for (size_t i = 0; i < nal; i++) lp_push(&salient, al_keys[i]);
            pfree(sals);
        }

        if (salient.n > 0) {
            lp_idmap *hseen = lp_idmap_new();
            NamedHolderCtx nhc = {
                .salient_ids = salient.v,
                .n_salient = (int)salient.n,
                .fallback_matched = salient.v[0],
                .max_sal = max_sal,
                .exclude = exclude,
                .holders_seen = hseen,
                .cands = &cands
            };
            /* cap reports capacity_hit after counting distinct matches. A
             * bounded holder read instead drops whole overflowing postings. */
            lp_pg_holders_direct(salient.v, (int)salient.n,
                                 discover ? NULL : salient.v, discover ? 0 : (int)salient.n,
                                 true, -1, -1, 2, 0, 0,
                                 named_holder_hit, &nhc);
            lp_idmap_free(hseen);
        }
        lp_vec_free(&salient);

        if (cands.n > 0) {
            lp_id *cids = (lp_id *)palloc(sizeof(lp_id) * cands.n);
            for (size_t i = 0; i < cands.n; i++) cids[i] = cands.v[i].id;
            lp_pg_lookup_standings(cids, cands.n, st_map);
            lp_pg_lookup_entity_meta(cids, cands.n, meta_map);
            pfree(cids);

            for (size_t i = 0; i < cands.n; i++) {
                const PgStandingEntry *se = (const PgStandingEntry *)lp_idmap_lookup(st_map, &cands.v[i].id);
                if (se && se->present) {
                    cands.v[i].has_standing = true;
                    cands.v[i].rating = se->rating;
                    cands.v[i].deviation = se->deviation;
                    lp_rating cr_tmp = { se->rating, se->deviation, se->volatility };
                    cands.v[i].confidence = lp_confidence(&cr_tmp, 2.0);
                    cands.v[i].matches = se->matches;
                }
                const PgEntityMeta *em = (const PgEntityMeta *)lp_idmap_lookup(meta_map, &cands.v[i].id);
                if (em && em->present) {
                    cands.v[i].tier = em->tier;
                    cands.v[i].mask = (lp_mask)em->mask;
                }
            }

            if (cands.n > 1)
                lp_sort(cands.v, cands.n, sizeof(NamedCand), cmp_named_cand);

            size_t total = cands.n;
            size_t from = (size_t)off < total ? (size_t)off : total;
            size_t to = from + (size_t)lim < total ? from + (size_t)lim : total;

            if (to > from) {
                size_t npage = to - from;
                lp_id *pids = (lp_id *)palloc(sizeof(lp_id) * npage);
                for (size_t i = 0; i < npage; i++) pids[i] = cands.v[from + i].id;
                lp_pg_realize_labels_map(pids, npage, max_text, false, nctx, lbl_map);
                pfree(pids);

                for (size_t i = from; i < to; i++) {
                    const NamedCand *nc = &cands.v[i];
                    PgEntityClass cls;
                    lp_pg_classify_entity(&nc->id, nc->mask, 0, nctx, &cls);

                    const PgLabelEntry *le = (const PgLabelEntry *)lp_idmap_lookup(lbl_map, &nc->id);
                    char hex[33];
                    lp_id_hex(&nc->id, hex);
                    text *t_lbl = (le && le->text && le->len > 0)
                                ? cstring_to_text_with_len(le->text, le->len)
                                : cstring_to_text_with_len(hex, 32);
                    const char *cat_str = cls.category ? cls.category
                                        : (nc->tier == 0 ? "codepoint" : "entity");
                    text *t_cat = cstring_to_text(cat_str);
                    text *t_mk = cstring_to_text(nc->match_kind);
                    bytea *b_id = bytes_datum(nc->id.b, sizeof(lp_id));
                    bytea *b_mat = bytes_datum(nc->matched.b, sizeof(lp_id));

                    Datum v[12];
                    bool nl[12] = { false };
                    v[0]  = PointerGetDatum(b_id);
                    v[1]  = PointerGetDatum(t_lbl);
                    v[2]  = Int16GetDatum(nc->tier);
                    v[3]  = PointerGetDatum(t_cat);
                    v[4]  = PointerGetDatum(b_mat);
                    v[5]  = PointerGetDatum(t_mk);
                    v[6]  = nc->has_standing ? Float8GetDatum(nc->rating) : (Datum)0;     nl[6] = !nc->has_standing;
                    v[7]  = nc->has_standing ? Float8GetDatum(nc->deviation) : (Datum)0;  nl[7] = !nc->has_standing;
                    v[8]  = nc->has_standing ? Float8GetDatum(nc->confidence) : (Datum)0; nl[8] = !nc->has_standing;
                    v[9]  = Int64GetDatum(nc->matches);
                    v[10] = Int64GetDatum((int64)total);
                    v[11] = BoolGetDatum((int64)total >= (int64)cap);

                    set_put(fcinfo, ts, td, v, nl);
                    pfree(b_id); pfree(b_mat); pfree(t_lbl); pfree(t_cat); pfree(t_mk);
                }
            }
        }
    }
    PG_FINALLY();
    {
        lp_idmap_free(lbl_map);
        lp_idmap_free(st_map);
        lp_idmap_free(meta_map);
        lp_idmap_free(all_lookup);
        lp_idmap_free(exclude);
        lp_vec_free(&cands);
        MemoryContextDelete(nctx);
        if (mem_ids) pfree(mem_ids);
        if (var_ids) pfree(var_ids);
    }
    PG_END_TRY();
    PG_RETURN_NULL();
}

/* ---------------------------------------------------------------- 3. laplace_trajectory_vertices */

typedef struct {
    lp_id child;
    int32 run_len;
    int64 flags;
    double cx, cy, cz, cm;
} TrajVertRaw;

typedef struct {
    lp_vec(TrajVertRaw) verts;
} TrajVertCollect;

static void traj_vert_path_visit(const lp_id *id, Datum path, Datum mask, void *ctx)
{
    (void)id;
    TrajVertCollect *c = (TrajVertCollect *)ctx;
    if (!path) return;
    Geo g = geo_of(path);
    bool is_tuple = (lp_pg_phys_mask_w0(mask) & lp_pg_kind_mask(LP_KIND_TUPLE)) != 0;
    for (size_t i = 0; i < g.p.n; i++) {
        TrajVertRaw tv = { 0 };
        tv.child = lp_path_id(g.p, i);
        tv.run_len = (int32)lp_path_run(g.p, i);
        double xyzm[4] = { 0 };
        memcpy(xyzm, g.p.v + i * 4 * sizeof(double), sizeof(xyzm));
        tv.cx = xyzm[0]; tv.cy = xyzm[1]; tv.cz = xyzm[2]; tv.cm = xyzm[3];
        uint64 bits = lp_m_bits(xyzm[3]);
        if (is_tuple && !lp_m_said(xyzm[3])) bits |= (uint64)LP_SAID_TUPLE << LP_M_RUN_BITS;
        tv.flags = (int64)bits;
        lp_push(&c->verts, tv);
    }
}

PG_FUNCTION_INFO_V1(laplace_trajectory_vertices);
Datum laplace_trajectory_vertices(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_trajectory_vertices", &td);
    if (PG_ARGISNULL(0)) PG_RETURN_NULL();

    bytea *ib = PG_GETARG_BYTEA_PP(0);
    if (VARSIZE_ANY_EXHDR(ib) != sizeof(lp_id))
        ereport(ERROR, (errcode(ERRCODE_INVALID_BINARY_REPRESENTATION),
                        errmsg("laplace_trajectory_vertices: id must be 16 bytes")));
    lp_id id;
    memcpy(id.b, VARDATA_ANY(ib), sizeof(lp_id));
    int32 max_text = (PG_NARGS() > 1 && !PG_ARGISNULL(1)) ? PG_GETARG_INT32(1) : 160;

    MemoryContext vctx = AllocSetContextCreate(CurrentMemoryContext, "laplace_trajectory_vertices", ALLOCSET_DEFAULT_SIZES);
    TrajVertCollect tvc = { { 0 } };
    lp_idmap *cmap = lp_idmap_sized(sizeof(FacetCoordEntry));
    lp_idmap *lmap = lp_idmap_sized(sizeof(PgLabelEntry));

    PG_TRY();
    {
        lp_pg_lookup_paths(&id, 1, true, traj_vert_path_visit, &tvc);
        if (tvc.verts.n > 0) {
            lp_idmap *uniq = lp_idmap_new();
            for (size_t i = 0; i < tvc.verts.n; i++) lp_idmap_put(uniq, &tvc.verts.v[i].child, NULL);
            lp_pg_lookup_entity_coords(lp_idmap_keys(uniq), lp_idmap_count(uniq), facet_coord_visit, cmap);
            lp_pg_realize_labels_map(lp_idmap_keys(uniq), lp_idmap_count(uniq), max_text, false, vctx, lmap);
            lp_idmap_free(uniq);

            const lp_tier0_record *t0 = lp_pg_tier0();
            for (size_t i = 0; i < tvc.verts.n; i++) {
                CHECK_FOR_INTERRUPTS();
                const TrajVertRaw *tv = &tvc.verts.v[i];
                const FacetCoordEntry *ce = (const FacetCoordEntry *)lp_idmap_lookup(cmap, &tv->child);
                double ex = 0, ey = 0, ez = 0, em = 0;
                if (ce && ce->has_coord) {
                    ex = ce->x; ey = ce->y; ez = ce->z; em = ce->m;
                } else if (t0) {
                    double point[4];
                    if (lp_pg_atom_point(t0, &tv->child, point)) {
                        ex = point[0]; ey = point[1]; ez = point[2]; em = point[3];
                    }
                }
                double rad = sqrt(ex * ex + ey * ey + ez * ez + em * em);
                char hex[33];
                lp_id_hex(&tv->child, hex);
                const PgLabelEntry *le = (const PgLabelEntry *)lp_idmap_lookup(lmap, &tv->child);
                text *t_lbl = (le && le->text && le->len > 0)
                            ? cstring_to_text_with_len(le->text, le->len)
                            : cstring_to_text_with_len(hex, 32);
                bytea *b_child = bytes_datum(tv->child.b, sizeof(lp_id));

                Datum v[14] = {
                    Int32GetDatum((int32)(i + 1)),
                    PointerGetDatum(b_child),
                    PointerGetDatum(t_lbl),
                    Int32GetDatum(tv->run_len),
                    Int64GetDatum(tv->flags),
                    Float8GetDatum(tv->cx),
                    Float8GetDatum(tv->cy),
                    Float8GetDatum(tv->cz),
                    Float8GetDatum(tv->cm),
                    Float8GetDatum(ex),
                    Float8GetDatum(ey),
                    Float8GetDatum(ez),
                    Float8GetDatum(em),
                    Float8GetDatum(rad)
                };
                bool nl[14] = { false };
                set_put(fcinfo, ts, td, v, nl);
                pfree(b_child);
                pfree(t_lbl);
            }
        }
    }
    PG_FINALLY();
    {
        lp_idmap_free(lmap);
        lp_idmap_free(cmap);
        lp_vec_free(&tvc.verts);
        MemoryContextDelete(vctx);
    }
    PG_END_TRY();
    PG_RETURN_NULL();
}

/* ---------------------------------------------------------------- 4. laplace_entity_record */

typedef struct {
    int64 confirmed, contested, refuted, thin;
} EntRecAcc;

static void ent_rec_claim_hit(const PgClaimHit *hit, void *ctx)
{
    EntRecAcc *a = (EntRecAcc *)ctx;
    if (hit->matches < 2) {
        a->thin++;
    } else {
        lp_verdict v = lp_claim_verdict(hit->rating, hit->deviation, (uint64_t)hit->matches);
        if (v == LP_VERDICT_REFUTED) a->refuted++;
        else if (v == LP_VERDICT_CONFIRMED) a->confirmed++;
        else a->contested++;
    }
}

PG_FUNCTION_INFO_V1(laplace_entity_record);
Datum laplace_entity_record(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    if (get_call_result_type(fcinfo, NULL, &td) != TYPEFUNC_COMPOSITE)
        ereport(ERROR, (errmsg("laplace_entity_record: composite result expected")));
    td = BlessTupleDesc(td);

    EntRecAcc acc = { 0, 0, 0, 0 };
    if (!PG_ARGISNULL(0)) {
        bytea *ib = PG_GETARG_BYTEA_PP(0);
        if (VARSIZE_ANY_EXHDR(ib) != sizeof(lp_id))
            ereport(ERROR, (errcode(ERRCODE_INVALID_BINARY_REPRESENTATION),
                            errmsg("laplace_entity_record: id must be 16 bytes")));
        lp_id id;
        memcpy(id.b, VARDATA_ANY(ib), sizeof(lp_id));
        /* Verdict totals include every scored claim. Sampling is invalid for counts. */
        lp_pg_claims_each_direct(&id, 1, -1, lp_pg_kind_mask(LP_KIND_CLAIM),
                                 NULL, 0, 0, NULL, 0, 0, NULL, 0,
                                 ent_rec_claim_hit, &acc);
    }

    Datum v[4] = {
        Int64GetDatum(acc.confirmed),
        Int64GetDatum(acc.contested),
        Int64GetDatum(acc.refuted),
        Int64GetDatum(acc.thin)
    };
    bool nl[4] = { false, false, false, false };
    PG_RETURN_DATUM(HeapTupleGetDatum(heap_form_tuple(td, v, nl)));
}

/* ---------------------------------------------------------------- 5. laplace_entity_claims & laplace_claim_testimony_labeled */

static bool is_grammar_meta_rel(const char *s)
{
    if (!s || !*s) return true;
    static const char *const skip[] = {
        "upos", "xpos", "lexfile", "deprel",
        "part of speech", "part_of_speech", "part of speech annotation",
        "grammatical property category", "variety of language",
        "HAS_SENSE_FREQUENCY", "HAS SENSE FREQUENCY",
        "sense_key", "sense key", "I hold"
    };
    for (size_t i = 0; i < lengthof(skip); i++) {
        if (pg_strcasecmp(s, skip[i]) == 0) return true;
    }
    if (pg_strncasecmp(s, "type of pointer that lemma", 26) == 0) return true;
    return false;
}

typedef struct {
    int64 ord;
    lp_id claim, subj, rel, obj;
    uint32 nparts;
    double rating, deviation, confidence;
    int64 matches;
} ParsedClaimRow;

typedef struct {
    lp_id id_member;
    lp_vec(ParsedClaimRow) rows;
} ParsedClaimCollect;

static void parsed_claim_hit(const PgClaimHit *hit, void *ctx)
{
    ParsedClaimCollect *c = (ParsedClaimCollect *)ctx;
    if (!hit->path) return;
    Geo g = geo_of(hit->path);
    lp_claim_parts claim;
    bool decoded=lp_claim_decode(g.p,&claim);
    geo_free(&g);
    if (!decoded) return;
    ParsedClaimRow r = { 0 };
    r.ord = hit->i;
    r.claim = hit->entity;
    r.subj = claim.subj;
    r.rel = claim.has_relation ? claim.rel : c->id_member;
    r.obj = claim.obj;
    r.nparts = claim.arity;
    r.rating = hit->rating;
    r.deviation = hit->deviation;
    {
        lp_rating pr_tmp = { hit->rating, hit->deviation, hit->volatility };
        r.confidence = lp_confidence(&pr_tmp, 2.0);
    }
    r.matches = hit->matches;
    lp_push(&c->rows, r);
}

static int cmp_parsed_claim_desc(const void *a, const void *b)
{
    const ParsedClaimRow *x = (const ParsedClaimRow *)a, *y = (const ParsedClaimRow *)b;
    if (x->ord != y->ord) return x->ord < y->ord ? -1 : 1;
    if (x->confidence != y->confidence) return x->confidence > y->confidence ? -1 : 1;
    if (x->matches != y->matches) return x->matches > y->matches ? -1 : 1;
    return memcmp(x->claim.b, y->claim.b, sizeof(lp_id));
}

PG_FUNCTION_INFO_V1(laplace_entity_claims);
Datum laplace_entity_claims(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_entity_claims", &td);
    if (PG_ARGISNULL(0)) PG_RETURN_NULL();

    int n_ids = 0;
    lp_id *ids = facet_parse_bytea_ids(PG_GETARG_ARRAYTYPE_P(0), &n_ids, "laplace_entity_claims");
    if (n_ids <= 0) {
        pfree(ids);
        PG_RETURN_NULL();
    }
    int16 direction = (PG_NARGS() > 1 && !PG_ARGISNULL(1)) ? PG_GETARG_INT16(1) : 0; /* 0=any, 1=out, 2=in */
    int32 lim = (PG_NARGS() > 2 && !PG_ARGISNULL(2)) ? PG_GETARG_INT32(2) : 64;
    bool filter_meta = (PG_NARGS() > 3 && !PG_ARGISNULL(3)) ? PG_GETARG_BOOL(3) : false;
    bool with_sources = (PG_NARGS() > 4 && !PG_ARGISNULL(4)) ? PG_GETARG_BOOL(4) : false;
    int32 max_text = (PG_NARGS() > 5 && !PG_ARGISNULL(5)) ? PG_GETARG_INT32(5) : 160;
    bool unbounded = (lim < 0);
    if (lim == 0) { pfree(ids); PG_RETURN_NULL(); }

    MemoryContext cctx = AllocSetContextCreate(CurrentMemoryContext, "laplace_entity_claims", ALLOCSET_DEFAULT_SIZES);
    ParsedClaimCollect col = { { { 0 } }, { 0 } };
    lp_text_id(lp_pg_text_context(), "member", 6, &col.id_member);
    lp_idmap *lmap = lp_idmap_sized(sizeof(PgLabelEntry));
    lp_idmap *wmap = lp_idmap_sized(sizeof(PgWitnessNameEntry));

    PG_TRY();
    {
        /* Metadata filtering and matches tie-breaking follow the probe. */
        lp_pg_claims_each_direct(ids, n_ids, -1, lp_pg_kind_mask(LP_KIND_CLAIM),
                                 NULL, 0, direction, NULL, 0, 0, NULL, 0,
                                 parsed_claim_hit, &col);
        if (col.rows.n > 0) {
            if (col.rows.n > 1)
                lp_sort(col.rows.v, col.rows.n, sizeof(ParsedClaimRow), cmp_parsed_claim_desc);

            lp_idmap *req = lp_idmap_new();
            for (size_t i = 0; i < col.rows.n; i++) {
                lp_idmap_put(req, &col.rows.v[i].subj, NULL);
                lp_idmap_put(req, &col.rows.v[i].rel, NULL);
                lp_idmap_put(req, &col.rows.v[i].obj, NULL);
            }
            lp_pg_realize_labels_map(lp_idmap_keys(req), lp_idmap_count(req), max_text, false, cctx, lmap);
            lp_idmap_free(req);

            /* Filter & limit per input ordinal (unbounded when lim < 0) */
            lp_vec(ParsedClaimRow) kept = { 0 };
            int32 *per_ord = (int32 *)palloc0(sizeof(int32) * (Size)(n_ids + 1));
            for (size_t i = 0; i < col.rows.n; i++) {
                const ParsedClaimRow *r = &col.rows.v[i];
                if (r->ord < 1 || r->ord > n_ids) continue;
                if (!unbounded && per_ord[r->ord] >= lim) continue;
                if (filter_meta) {
                    const PgLabelEntry *rl = (const PgLabelEntry *)lp_idmap_lookup(lmap, &r->rel);
                    const PgLabelEntry *ol = (const PgLabelEntry *)lp_idmap_lookup(lmap, &r->obj);
                    const PgLabelEntry *sl = (const PgLabelEntry *)lp_idmap_lookup(lmap, &r->subj);
                    if (r->nparts >= 3 && rl && is_grammar_meta_rel(rl->text)) continue;
                    if (ol && ol->text && strncmp(ol->text, "I hold \"", 8) == 0) continue;
                    if (sl && sl->text && strncmp(sl->text, "I hold \"", 8) == 0) continue;
                }
                per_ord[r->ord]++;
                lp_push(&kept, *r);
            }
            pfree(per_ord);

            lp_idmap *src_csv_map = lp_idmap_sized(sizeof(char *));
            lp_idmap *wit_cnt_map = lp_idmap_sized(sizeof(int64));
            if (with_sources && kept.n > 0) {
                lp_pg_load_witness_names(cctx, wmap, NULL);
                lp_idmap *cset = lp_idmap_new();
                for (size_t i = 0; i < kept.n; i++) lp_idmap_put(cset, &kept.v[i].claim, NULL);
                PgAttrRows att = { 0 };
                lp_pg_read_attestation_pk(lp_idmap_keys(cset), (int)lp_idmap_count(cset), NULL, &att, NULL);
                lp_idmap_free(cset);

                if (att.n > 0) {
                    FacetAttPair *pairs = (FacetAttPair *)palloc(sizeof(FacetAttPair) * att.n);
                    for (size_t i = 0; i < att.n; i++)
                        pairs[i] = (FacetAttPair){ att.v[i].claim, att.v[i].trunk };
                    if (att.n > 1) lp_sort(pairs, att.n, sizeof(FacetAttPair), cmp_facet_att_pair);
                    size_t i = 0;
                    while (i < att.n) {
                        StringInfoData csv;
                        initStringInfo(&csv);
                        int64 wcnt = 0;
                        size_t j = i;
                        while (j < att.n && lp_id_eq(&pairs[j].claim, &pairs[i].claim)) {
                            if (j == i || !lp_id_eq(&pairs[j].trunk, &pairs[j - 1].trunk)) {
                                if (wcnt > 0) appendStringInfoString(&csv, ", ");
                                const PgWitnessNameEntry *wn = (const PgWitnessNameEntry *)lp_idmap_lookup(wmap, &pairs[j].trunk);
                                if (wn && wn->name) appendBinaryStringInfo(&csv, wn->name, wn->name_len);
                                else {
                                    char whx[33]; lp_id_hex(&pairs[j].trunk, whx);
                                    appendBinaryStringInfo(&csv, whx, 32);
                                }
                                wcnt++;
                            }
                            j++;
                        }
                        char *copy = (char *)MemoryContextAlloc(cctx, (Size)csv.len + 1);
                        memcpy(copy, csv.data, (Size)csv.len);
                        copy[csv.len] = '\0';
                        pfree(csv.data);
                        *(char **)lp_idmap_get(src_csv_map, &pairs[i].claim, NULL) = copy;
                        *(int64 *)lp_idmap_get(wit_cnt_map, &pairs[i].claim, NULL) = wcnt;
                        i = j;
                    }
                    pfree(pairs);
                }
                lp_vec_free(&att);
            }

            for (size_t i = 0; i < kept.n; i++) {
                const ParsedClaimRow *r = &kept.v[i];
                char shx[33], rhx[33], ohx[33];
                lp_id_hex(&r->subj, shx); lp_id_hex(&r->rel, rhx); lp_id_hex(&r->obj, ohx);
                const PgLabelEntry *sl = (const PgLabelEntry *)lp_idmap_lookup(lmap, &r->subj);
                const PgLabelEntry *rl = (const PgLabelEntry *)lp_idmap_lookup(lmap, &r->rel);
                const PgLabelEntry *ol = (const PgLabelEntry *)lp_idmap_lookup(lmap, &r->obj);

                text *t_sl = (sl && sl->text && sl->len > 0) ? cstring_to_text_with_len(sl->text, sl->len) : cstring_to_text_with_len(shx, 32);
                text *t_rl = (rl && rl->text && rl->len > 0) ? cstring_to_text_with_len(rl->text, rl->len) : cstring_to_text_with_len(rhx, 32);
                text *t_ol = (ol && ol->text && ol->len > 0) ? cstring_to_text_with_len(ol->text, ol->len) : cstring_to_text_with_len(ohx, 32);

                int64 wits = r->matches;
                const int64 *wc = (const int64 *)lp_idmap_lookup(wit_cnt_map, &r->claim);
                if (wc && *wc > 0) wits = *wc;
                char * const *scsv = (char * const *)lp_idmap_lookup(src_csv_map, &r->claim);
                text *t_csv = (scsv && *scsv) ? cstring_to_text(*scsv) : NULL;

                bytea *b_cl = bytes_datum(r->claim.b, sizeof(lp_id));
                bytea *b_sb = bytes_datum(r->subj.b, sizeof(lp_id));
                bytea *b_rl = bytes_datum(r->rel.b, sizeof(lp_id));
                bytea *b_ob = bytes_datum(r->obj.b, sizeof(lp_id));

                Datum v[14];
                bool nl[14] = { false };
                v[0]  = Int64GetDatum(r->ord);
                v[1]  = PointerGetDatum(b_cl);
                v[2]  = PointerGetDatum(b_sb);
                v[3]  = PointerGetDatum(t_sl);
                v[4]  = PointerGetDatum(b_rl);
                v[5]  = PointerGetDatum(t_rl);
                v[6]  = PointerGetDatum(b_ob);
                v[7]  = PointerGetDatum(t_ol);
                v[8]  = Float8GetDatum(r->confidence);
                v[9]  = Float8GetDatum(r->rating);
                v[10] = Float8GetDatum(r->deviation);
                v[11] = Int64GetDatum(r->matches);
                v[12] = Int64GetDatum(wits);
                v[13] = t_csv ? PointerGetDatum(t_csv) : (Datum)0; nl[13] = (t_csv == NULL);

                set_put(fcinfo, ts, td, v, nl);
                pfree(b_cl); pfree(b_sb); pfree(b_rl); pfree(b_ob);
                pfree(t_sl); pfree(t_rl); pfree(t_ol);
                if (t_csv) pfree(t_csv);
            }
            lp_idmap_free(wit_cnt_map);
            lp_idmap_free(src_csv_map);
            lp_vec_free(&kept);
        }
    }
    PG_FINALLY();
    {
        lp_idmap_free(wmap);
        lp_idmap_free(lmap);
        lp_vec_free(&col.rows);
        MemoryContextDelete(cctx);
        pfree(ids);
    }
    PG_END_TRY();
    PG_RETURN_NULL();
}

typedef struct {
    size_t idx, origin;
    int64 ord;
    double confidence;
    int64 matches;
    double games;
    double score;
    lp_id claim;
    lp_id trunk;
} TestimonySortItem;

static int cmp_testimony_sort_item(const void *a, const void *b)
{
    const TestimonySortItem *x = (const TestimonySortItem *)a;
    const TestimonySortItem *y = (const TestimonySortItem *)b;
    if (x->ord != y->ord) return x->ord < y->ord ? -1 : 1;
    if (x->confidence != y->confidence) return x->confidence > y->confidence ? -1 : 1;
    if (x->matches != y->matches) return x->matches > y->matches ? -1 : 1;
    if (x->games != y->games) return x->games > y->games ? -1 : 1;
    if (x->score != y->score) return x->score > y->score ? -1 : 1;
    int c = memcmp(x->claim.b, y->claim.b, sizeof(lp_id));
    if (c) return c;
    return memcmp(x->trunk.b, y->trunk.b, sizeof(lp_id));
}

PG_FUNCTION_INFO_V1(laplace_claim_testimony_labeled);
Datum laplace_claim_testimony_labeled(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_claim_testimony_labeled", &td);
    if (PG_ARGISNULL(0)) PG_RETURN_NULL();

    int n_ids = 0;
    lp_id *ids = facet_parse_bytea_ids(PG_GETARG_ARRAYTYPE_P(0), &n_ids, "laplace_claim_testimony_labeled");
    if (n_ids <= 0) { pfree(ids); PG_RETURN_NULL(); }

    int16 direction = (PG_NARGS() > 1 && !PG_ARGISNULL(1)) ? PG_GETARG_INT16(1) : 1; /* 0=any, 1=out, 2=in */
    int32 lim = (PG_NARGS() > 2 && !PG_ARGISNULL(2)) ? PG_GETARG_INT32(2) : 64;
    bool by_claim = (PG_NARGS() > 3 && !PG_ARGISNULL(3)) ? PG_GETARG_BOOL(3) : false;
    int32 max_text = (PG_NARGS() > 4 && !PG_ARGISNULL(4)) ? PG_GETARG_INT32(4) : 160;
    bool unbounded = (lim < 0);
    if (lim == 0) { pfree(ids); PG_RETURN_NULL(); }

    MemoryContext tctx = AllocSetContextCreate(CurrentMemoryContext, "laplace_claim_testimony_labeled", ALLOCSET_DEFAULT_SIZES);
    ParsedClaimCollect col = { { { 0 } }, { 0 } };
    lp_text_id(lp_pg_text_context(), "member", 6, &col.id_member);
    lp_idmap *claim_meta = lp_idmap_sized(sizeof(size_t));
    lp_idmap *inputs=lp_idmap_new();
    lp_vec(TestimonySortItem) ranked={0};
    lp_idmap *lmap = lp_idmap_sized(sizeof(PgLabelEntry));
    lp_idmap *wmap = lp_idmap_sized(sizeof(PgWitnessNameEntry));
    PgAttrRows att = { 0 };

    PG_TRY();
    {
        size_t *slots=palloc_extended((Size)n_ids*sizeof *slots,MCXT_ALLOC_HUGE);
        for (int i=0;i<n_ids;i++) slots[i]=lp_idmap_put(inputs,ids+i,NULL);
        int ninputs=(int)lp_idmap_count(inputs);
        const lp_id *distinct=lp_idmap_keys(inputs);
        if (by_claim) {
            lp_idmap *pmap = lp_idmap_sized(sizeof(FacetPathEntry));
            lp_idmap *smap = lp_idmap_sized(sizeof(PgStandingEntry));
            FacetPathCtx fpc = { pmap, NULL };
            lp_pg_lookup_paths(distinct, (size_t)ninputs, true, facet_path_visit, &fpc);
            lp_pg_lookup_standings(distinct, (size_t)ninputs, smap);
            for (int i = 0; i < ninputs; i++) {
                ParsedClaimRow r = { 0 };
                r.ord = i + 1;
                r.claim = distinct[i];
                const FacetPathEntry *pe = (const FacetPathEntry *)lp_idmap_lookup(pmap, &distinct[i]);
                if (pe && pe->has_claim) {
                    r.subj = pe->claim.subj;
                    r.rel = pe->claim.has_relation ? pe->claim.rel : col.id_member;
                    r.obj = pe->claim.obj;
                    r.nparts = pe->claim.arity;
                } else {
                    r.subj = distinct[i]; r.rel = col.id_member; r.obj = distinct[i]; r.nparts = 1;
                }
                const PgStandingEntry *se = (const PgStandingEntry *)lp_idmap_lookup(smap, &distinct[i]);
                if (se && se->present) {
                    r.rating = se->rating; r.deviation = se->deviation;
                    lp_rating tr_tmp = { se->rating, se->deviation, se->volatility };
                    r.confidence = lp_confidence(&tr_tmp, 2.0);
                    r.matches = se->matches;
                } else {
                    r.confidence = 0.5;
                }
                lp_push(&col.rows,r);
            }
            lp_idmap_free(smap);
            lp_idmap_free(pmap);
        } else {
            /* The caller limits testimony rows, not claims before the witness join. */
            lp_pg_claims_each_direct(distinct, ninputs, -1, lp_pg_kind_mask(LP_KIND_CLAIM),
                                     NULL, 0, direction, NULL, 0, 0, NULL, 0,
                                     parsed_claim_hit, &col);
        }

        /* Store one list of originating input slots per claim. Opposite
         * endpoints can request the very same claim. Read its testimony
         * once and join all qualifying origins before ranking. Links are
         * one-based so the map's zero-initialized head is the empty list. */
        size_t *links=palloc_extended(col.rows.n*sizeof *links,MCXT_ALLOC_HUGE);
        for (size_t i=0;i<col.rows.n;i++) {
            ParsedClaimRow *cr=col.rows.v+i;
            if (cr->ord<1 || cr->ord>ninputs) elog(ERROR,"invalid testimony input ordinal");
            size_t *head=lp_idmap_get(claim_meta,&cr->claim,NULL);
            links[i]=*head;
            *head=i+1;
        }
        if (lp_idmap_count(claim_meta)>0) {
            if (lp_idmap_count(claim_meta)>INT_MAX) elog(ERROR,"testimony claim count exceeds native ordinal range");
            lp_pg_load_witness_names(tctx, wmap, NULL);
            lp_pg_read_attestation_rows(lp_idmap_keys(claim_meta),(int)lp_idmap_count(claim_meta),
                                        NULL,&att,NULL);
            for (size_t i=0;i<att.n;i++) {
                const PgAttrRow *ar=att.v+i;
                const size_t *head=lp_idmap_lookup(claim_meta,&ar->claim);
                for (size_t at=head ? *head : 0;at;at=links[at-1]) {
                    const ParsedClaimRow *cr=col.rows.v+at-1;
                    lp_push(&ranked,((TestimonySortItem){
                        .idx=i,.origin=at-1,.ord=cr->ord,
                        .confidence=cr->confidence,.matches=cr->matches,.games=ar->games,
                        .score=ar->score,.claim=ar->claim,.trunk=ar->trunk
                    }));
                }
            }
            TestimonySortItem *order=ranked.v;
            size_t n_order=ranked.n;
            if (n_order>1) lp_sort(order,n_order,sizeof *order,cmp_testimony_sort_item);

            /* 'lim' specifies returned witness rows per original input.
             * Rank once per distinct key, then replay its complete selected
             * interval for every occurrence, in the caller's input order. */
            typedef struct { size_t start, count; } Interval;
            Interval *groups=palloc_extended((Size)ninputs*sizeof *groups,MCXT_ALLOC_HUGE|MCXT_ALLOC_ZERO);
            lp_idmap *req = lp_idmap_new();
            for (size_t i=0;i<n_order;i++){
                Interval *g=groups+order[i].ord-1;
                if (!g->count) g->start=i;
                if (!unbounded && g->count>=(size_t)lim) continue;
                g->count++;
                const PgAttrRow *ar=att.v+order[i].idx;
                const ParsedClaimRow *cr=col.rows.v+order[i].origin;
                lp_idmap_put(req, &cr->subj, NULL);
                lp_idmap_put(req, &cr->rel, NULL);
                lp_idmap_put(req, &cr->obj, NULL);
                lp_idmap_put(req, &ar->trunk, NULL);
            }
            if (max_text > 0 && lp_idmap_count(req) > 0)
                lp_pg_realize_labels_map(lp_idmap_keys(req), lp_idmap_count(req), max_text, false, tctx, lmap);
            lp_idmap_free(req);

            for (int input=0;input<n_ids;input++) {
              const Interval *range=groups+slots[input];
              for (size_t j=0;j<range->count;j++) {
                CHECK_FOR_INTERRUPTS();
                const TestimonySortItem *item=order+range->start+j;
                const PgAttrRow *ar=att.v+item->idx;
                const ParsedClaimRow *cr=col.rows.v+item->origin;
                lp_id peer = (direction == 2) ? cr->subj : cr->obj;
                if (direction == 0 && lp_id_eq(&cr->obj, &ids[input]) && !lp_id_eq(&cr->subj, &ids[input]))
                    peer = cr->subj;
                char rhx[33], phx[33], shx[33];
                lp_id_hex(&cr->rel, rhx); lp_id_hex(&peer, phx); lp_id_hex(&ar->trunk, shx);

                const PgLabelEntry *rl = (const PgLabelEntry *)lp_idmap_lookup(lmap, &cr->rel);
                const PgLabelEntry *pl = (const PgLabelEntry *)lp_idmap_lookup(lmap, &peer);
                const PgWitnessNameEntry *wn = (const PgWitnessNameEntry *)lp_idmap_lookup(wmap, &ar->trunk);
                const PgLabelEntry *sl = (const PgLabelEntry *)lp_idmap_lookup(lmap, &ar->trunk);

                text *t_rl = (rl && rl->text && rl->len > 0) ? cstring_to_text_with_len(rl->text, rl->len) : cstring_to_text_with_len(rhx, 32);
                text *t_pl = (pl && pl->text && pl->len > 0) ? cstring_to_text_with_len(pl->text, pl->len) : cstring_to_text_with_len(phx, 32);
                text *t_sl = (wn && wn->name && wn->name_len > 0)
                           ? cstring_to_text_with_len(wn->name, wn->name_len)
                           : ((sl && !sl->is_hex && sl->text && sl->len > 0)
                              ? cstring_to_text_with_len(sl->text, sl->len)
                              : cstring_to_text_with_len(shx, 32));

                bytea *b_cl = bytes_datum(ar->claim.b, sizeof(lp_id));
                bytea *b_rl = bytes_datum(cr->rel.b, sizeof(lp_id));
                bytea *b_pr = bytes_datum(peer.b, sizeof(lp_id));
                bytea *b_sr = bytes_datum(ar->trunk.b, sizeof(lp_id));
                bytea *b_dp = ar->has_dependence ? bytes_datum(ar->dependence.b, sizeof(lp_id)) : NULL;

                int16 outcome = (ar->score > 0.66) ? 0 : ((ar->score < 0.34) ? 2 : 1);
                bool has_pos = (ar->position != UINT32_MAX);

                Datum v[16];
                bool nl[16] = { false };
                v[0]  = Int64GetDatum((int64)input+1);
                v[1]  = PointerGetDatum(b_cl);
                v[2]  = PointerGetDatum(b_rl);
                v[3]  = PointerGetDatum(t_rl);
                v[4]  = PointerGetDatum(b_pr);
                v[5]  = PointerGetDatum(t_pl);
                v[6]  = Float8GetDatum(cr->confidence);
                v[7]  = PointerGetDatum(b_sr);
                v[8]  = PointerGetDatum(t_sl);
                v[9]  = Int16GetDatum(outcome);
                v[10] = Float8GetDatum(ar->games);
                v[11] = Float8GetDatum(ar->tokens);
                v[12] = Float8GetDatum(ar->score);
                v[13] = Float8GetDatum(ar->trust);
                v[14] = b_dp ? PointerGetDatum(b_dp) : (Datum)0; nl[14] = (b_dp == NULL);
                v[15] = has_pos ? Int32GetDatum((int32)ar->position) : (Datum)0; nl[15] = !has_pos;

                set_put(fcinfo, ts, td, v, nl);
                pfree(b_cl); pfree(b_rl); pfree(b_pr); pfree(b_sr);
                if (b_dp) pfree(b_dp);
                pfree(t_rl); pfree(t_pl); pfree(t_sl);
              }
            }
            pfree(groups);
        }
        pfree(links);
        pfree(slots);
    }
    PG_FINALLY();
    {
        lp_vec_free(&att);
        lp_idmap_free(wmap);
        lp_idmap_free(lmap);
        lp_idmap_free(claim_meta);
        lp_idmap_free(inputs);
        lp_vec_free(&ranked);
        lp_vec_free(&col.rows);
        MemoryContextDelete(tctx);
        pfree(ids);
    }
    PG_END_TRY();
    PG_RETURN_NULL();
}

/* ---------------------------------------------------------------- 6. laplace_highway_divisions */

PG_FUNCTION_INFO_V1(laplace_highway_divisions);
Datum laplace_highway_divisions(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_highway_divisions", &td);
    const lp_highway *hw = lp_pg_highway();
    if (!hw) PG_RETURN_NULL();

    char *list_filter = NULL;
    if (PG_NARGS() > 0 && !PG_ARGISNULL(0)) {
        text *lt = PG_GETARG_TEXT_PP(0);
        int len = VARSIZE_ANY_EXHDR(lt);
        if (len > 0) list_filter = pnstrdup(VARDATA_ANY(lt), (Size)len);
    }
    int32 lim = (PG_NARGS() > 1 && !PG_ARGISNULL(1)) ? PG_GETARG_INT32(1) : 50;
    int32 off = (PG_NARGS() > 2 && !PG_ARGISNULL(2)) ? PG_GETARG_INT32(2) : 0;
    int32 max_text = (PG_NARGS() > 3 && !PG_ARGISNULL(3)) ? PG_GETARG_INT32(3) : 160;
    if (lim < 0 || off < 0)
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_highway_divisions: lim and off must be non-negative")));

    MemoryContext hctx = AllocSetContextCreate(CurrentMemoryContext, "laplace_highway_divisions", ALLOCSET_DEFAULT_SIZES);

    PG_TRY();
    {
        if (!list_filter) {
            /* Summary mode: one row per highway list with ROM slot count & bank flag */
            for (size_t li = 0; li < hw->nlists; li++) {
                const lp_list *lst = &hw->list[li];
                const char *bank_name = NULL;
                for (size_t bi = 0; bi < hw->nbanks; bi++) {
                    if (hw->bank[bi].list == lst) { bank_name = hw->bank[bi].name; break; }
                }
                text *t_name = cstring_to_text(lst->name);
                text *t_say = cstring_to_text(lst->say);
                text *t_bnk = bank_name ? cstring_to_text(bank_name) : NULL;
                Datum v[8];
                bool nl[8] = { false };
                v[0] = PointerGetDatum(t_name);
                v[1] = PointerGetDatum(t_say);
                v[2] = t_bnk ? PointerGetDatum(t_bnk) : (Datum)0; nl[2] = (t_bnk == NULL);
                v[3] = Int64GetDatum((int64)lst->count);
                v[4] = (Datum)0; nl[4] = true;
                v[5] = (Datum)0; nl[5] = true;
                v[6] = BoolGetDatum(false);
                v[7] = Int64GetDatum(0);
                set_put(fcinfo, ts, td, v, nl);
                pfree(t_name); pfree(t_say);
                if (t_bnk) pfree(t_bnk);
            }
        } else {
            const lp_list *lst = lp_highway_list(hw, list_filter);
            if (!lst)
                ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                                errmsg("laplace_highway_divisions: unknown highway list '%s'", list_filter)));
            uint32 total = lst->count;
            uint32 from = (uint32)off < total ? (uint32)off : total;
            uint32 to = from + (uint32)lim < total ? from + (uint32)lim : total;
            uint32 n = to - from;
            if (n > 0) {
                lp_id *sids = (lp_id *)palloc(sizeof(lp_id) * n);
                for (uint32 i = 0; i < n; i++) {
                    const lp_tier0_record *rec = lp_highway_at(hw, lst, from + i);
                    sids[i] = rec->id;
                }
                bool *present = (bool *)palloc0(sizeof(bool) * n);
                lp_pg_present(sids, n, present);

                lp_idmap *ili_map = lp_idmap_sized(sizeof(PgLabelEntry));
                lp_idmap *base_map = lp_idmap_sized(sizeof(PgLabelEntry));
                if (strcmp(lst->name, "ili") == 0) {
                    for (uint32 i = 0; i < n; i++) {
                        const char *ident = lp_highway_identifier(hw, lst, from + i);
                        if (ident) {
                            PgLabelEntry *be = (PgLabelEntry *)lp_idmap_get(base_map, &sids[i], NULL);
                            be->text = (char *)ident;
                            be->len = (int)strlen(ident);
                            be->is_hex = false;
                        }
                    }
                    lp_pg_resolve_ili_labels_default(sids, n, base_map, "eng", 3, max_text, hctx, ili_map);
                }

                int64 *hclaims = palloc(sizeof(int64) * n);
                lp_pg_claim_holder_counts(sids, (int)n, hclaims);
                text *t_name = cstring_to_text(lst->name);
                text *t_say = cstring_to_text(lst->say);
                for (uint32 i = 0; i < n; i++) {
                    const char *ident = lp_highway_identifier(hw, lst, from + i);
                    const PgLabelEntry *il = (const PgLabelEntry *)lp_idmap_lookup(ili_map, &sids[i]);
                    StringInfoData lbl;
                    initStringInfo(&lbl);
                    if (ident) appendStringInfoString(&lbl, ident);
                    if (il && !il->is_hex && il->text && il->len > 0) {
                        appendStringInfoString(&lbl, " \xE2\x80\x94 ");
                        appendBinaryStringInfo(&lbl, il->text, il->len);
                    }
                    text *t_lbl = cstring_to_text_with_len(lbl.data, lbl.len);
                    pfree(lbl.data);
                    bytea *b_id = bytes_datum(sids[i].b, sizeof(lp_id));

                    Datum v[8];
                    bool nl[8] = { false };
                    v[0] = PointerGetDatum(t_name);
                    v[1] = PointerGetDatum(t_say);
                    v[2] = (Datum)0; nl[2] = true;
                    v[3] = Int64GetDatum((int64)total);
                    v[4] = PointerGetDatum(b_id);
                    v[5] = PointerGetDatum(t_lbl);
                    v[6] = BoolGetDatum(present[i]);
                    v[7] = Int64GetDatum(hclaims[i]);
                    set_put(fcinfo, ts, td, v, nl);
                    pfree(b_id); pfree(t_lbl);
                }
                pfree(t_name); pfree(t_say);
                pfree(hclaims);
                lp_idmap_free(base_map);
                lp_idmap_free(ili_map);
                pfree(present); pfree(sids);
            }
        }
    }
    PG_FINALLY();
    {
        MemoryContextDelete(hctx);
        if (list_filter) pfree(list_filter);
    }
    PG_END_TRY();
    PG_RETURN_NULL();
}
