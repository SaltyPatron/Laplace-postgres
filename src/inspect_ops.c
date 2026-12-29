/* Zero-SPI native inspection operators:
 *   - laplace_file_metadata:     unwrap file -> metadata -> packaging -> pathname/filename/syntax
 *   - laplace_slot_variations:   sibling container slot variation analysis around shared anchors
 *   - laplace_witness_role_diff: structural membership and role-mask diff between two witnesses */
#include "pg_core.h"
#include "geo.h"
#include "utils/builtins.h"
#include "miscadmin.h"
#include "lib/stringinfo.h"
#include <string.h>

/* Read only the first vertex of a trunk. Metadata records and path segments
 * are a separate traversal. An input may itself also be another file's child. */
typedef struct {
    lp_id record;
    bool file;
} FileHeader;
typedef struct {
    lp_idmap *headers;
    lp_mask file_mask;
} HeaderCtx;
static void header_visit(const lp_id *id, Datum path, Datum mask, void *ctx)
{
    if (!path) return;
    HeaderCtx *c = ctx;
    ScopedGeo g = geo_of(path);
    bool file = mask && (lp_pg_phys_mask_w0(mask) & c->file_mask) != 0;
    if (g.p.n && (file || lp_path_said(g.p, 0) == LP_SAID_METADATA)) {
        FileHeader *h = lp_idmap_get(c->headers, id, NULL);
        h->file = file;
        h->record = lp_path_id(g.p, 0);
    }
    geo_free(&g);
}

typedef struct {
    lp_id *parts;
    uint32 *saids;
    int32 n;
} InspPath;

/* The unmarked file header can precede thousands of tagged annotation
 * tuples. Those belong to individual records and cannot name the file. */
static int32 file_fields(const InspPath *p)
{
    /* The second field can be the retained source. Later annotation
     * tuples cannot supply file fields. */
    return p->n > 1 && !p->saids[0] && p->saids[1] == LP_SAID_TUPLE ? 2 : p->n;
}

typedef struct {
    lp_idmap *map;
    MemoryContext ctx;
} InspPathCtx;
static void insp_path_visit(const lp_id *id, Datum path, Datum mask, void *ctx)
{
    InspPathCtx *c = ctx;
    bool fresh = false;
    InspPath *ip = lp_idmap_get(c->map, id, &fresh);
    if (!fresh || !path) return;
    ScopedGeo g = geo_of(path);
    size_t total = lp_path_len(g.p);
    if (total > MaxAllocSize / sizeof(lp_id))
        ereport(ERROR, (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
                        errmsg("laplace_file_metadata: metadata path too large")));
    if (total) {
        ip->parts = MemoryContextAlloc(c->ctx, sizeof(lp_id) * total);
        ip->saids = MemoryContextAlloc(c->ctx, sizeof(uint32) * total);
        if (lp_path_expand_saids(g.p, ip->parts, ip->saids, total) != total)
            ereport(ERROR, (errmsg("laplace_file_metadata: incomplete metadata path")));
        ip->n = (int32)total;
    }
    geo_free(&g);
}

/* ---------------------------------------------------------------- 1. laplace_file_metadata */

typedef struct {
    lp_id entity;
    lp_id record;
    lp_id pathname_id;
    lp_id filename_id;
    lp_id syntax_id;
    bool has_record;
    bool has_pathname;
    bool has_filename;
    bool has_syntax;
    bool is_file;
} FileMetaState;

static void file_metadata(const lp_id *ids, int n, PgFileMetadata *out, bool render)
{
    MemoryContext fctx = AllocSetContextCreate(CurrentMemoryContext, "laplace_file_metadata", ALLOCSET_DEFAULT_SIZES);
    lp_idmap *headers = lp_idmap_sized(sizeof(FileHeader));
    lp_idmap *pmap = lp_idmap_sized(sizeof(InspPath));
    lp_idmap *tmap = lp_idmap_sized(sizeof(PgLabelEntry));

    PG_TRY();
    {
        lp_text *tx = lp_pg_text_context();
        lp_id k_pathname, k_filename, k_syntax, k_packaging;
        lp_text_id(tx, "pathname", 8, &k_pathname);
        lp_text_id(tx, "filename", 8, &k_filename);
        lp_text_id(tx, "syntax", 6, &k_syntax);
        lp_text_id(tx, "packaging", 9, &k_packaging);
        lp_mask file_mask = lp_pg_kind_mask(LP_KIND_FILE);

        FileMetaState *st = (FileMetaState *)MemoryContextAllocZero(fctx, sizeof(FileMetaState) * (Size)n);
        HeaderCtx hctx = { headers, file_mask };
        InspPathCtx pctx = { pmap, fctx };
        lp_pg_lookup_paths(ids, (size_t)n, true, header_visit, &hctx);

        lp_vec(lp_id) level = { 0 };
        for (int i = 0; i < n; i++) {
            st[i].entity = ids[i];
            const FileHeader *header = lp_idmap_lookup(headers, &ids[i]);
            if (!header) continue;
            st[i].is_file = header->file;
            st[i].record = header->record;
            st[i].has_record = true;
            lp_push(&level, header->record);
        }

        /* The file record precedes packaging and per-record metadata.
         * Content-defined blocks can nest it under several first children. */
        for (size_t depth = 0; level.n > 0; depth++) {
            CHECK_FOR_INTERRUPTS();
            if (depth > lp_idmap_count(pmap))
                ereport(ERROR, (errmsg("laplace_file_metadata: cyclic packaging")));
            size_t nl = lp_ids_unique(level.v, level.n);
            lp_pg_lookup_paths(level.v, nl, false, insp_path_visit, &pctx);

            lp_vec(lp_id) kv_nodes = { 0 };
            for (size_t i = 0; i < nl; i++) {
                const InspPath *rp = (const InspPath *)lp_idmap_lookup(pmap, &level.v[i]);
                if (!rp) continue;
                int32 fields = file_fields(rp);
                for (int32 k = 0; k < fields; k++) {
                    if (lp_idmap_find(pmap, &rp->parts[k]) < 0)
                        lp_push(&kv_nodes, rp->parts[k]);
                }
            }
            if (kv_nodes.n > 0) {
                size_t nk = lp_ids_unique(kv_nodes.v, kv_nodes.n);
                lp_pg_lookup_paths(kv_nodes.v, nk, false, insp_path_visit, &pctx);
            }
            lp_vec_free(&kv_nodes);

            level.n = 0;
            for (int i = 0; i < n; i++) {
                if (!st[i].has_record) continue;
                st[i].has_record = false;
                const InspPath *rp = (const InspPath *)lp_idmap_lookup(pmap, &st[i].record);
                if (!rp || rp->n <= 0) continue;
                bool wrapped = false;
                /* A one-field record collapses to the pair itself. */
                int32 fields = file_fields(rp);
                for (int32 k = -1; k < fields; k++) {
                    const InspPath *kv = k < 0 ? rp : lp_idmap_lookup(pmap, &rp->parts[k]);
                    if (!kv || kv->n != 2) continue;
                    if (lp_id_eq(&kv->parts[0], &k_pathname) && !st[i].has_pathname) {
                        st[i].pathname_id = kv->parts[1];
                        st[i].has_pathname = true;
                    } else if (lp_id_eq(&kv->parts[0], &k_filename) && !st[i].has_filename) {
                        st[i].filename_id = kv->parts[1];
                        st[i].has_filename = true;
                    } else if (lp_id_eq(&kv->parts[0], &k_syntax) && !st[i].has_syntax) {
                        st[i].syntax_id = kv->parts[1];
                        st[i].has_syntax = true;
                    } else if (lp_id_eq(&kv->parts[0], &k_packaging)) {
                        wrapped = true;
                        if (!out[i].has_original) {
                            out[i].original = kv->parts[1];
                            out[i].has_original = true;
                        }
                    }
                }
                if ((wrapped || !rp->saids[0]) &&
                    !st[i].has_pathname && !st[i].has_filename && !st[i].has_syntax) {
                    st[i].record = rp->parts[0];
                    st[i].has_record = true;
                    lp_push(&level, st[i].record);
                }
            }
        }
        lp_vec_free(&level);

        for (int i = 0; i < n; i++) {
            PgFileMetadata *m = out + i;
            m->is_file = st[i].is_file || st[i].has_pathname || st[i].has_filename;
            m->has_pathname = st[i].has_pathname;
            m->has_filename = st[i].has_filename;
            m->has_syntax = st[i].has_syntax;
            if (m->has_pathname) m->pathname_id = st[i].pathname_id;
            if (m->has_filename) m->filename_id = st[i].filename_id;
            if (m->has_syntax) m->syntax_id = st[i].syntax_id;
        }

        if (render) {
        /* Look up physicality of pathname_id when distinct from filename_id so
         * multi-segment pathnames [dir1, dir2, ..., filename] join with '/'. */
        lp_vec(lp_id) path_ids = { 0 };
        for (int i = 0; i < n; i++) {
            if (st[i].has_pathname && !(st[i].has_filename && lp_id_eq(&st[i].pathname_id, &st[i].filename_id)) &&
                lp_idmap_find(pmap, &st[i].pathname_id) < 0)
                lp_push(&path_ids, st[i].pathname_id);
        }
        if (path_ids.n > 0) {
            size_t np = lp_ids_unique(path_ids.v, path_ids.n);
            lp_pg_lookup_paths(path_ids.v, np, false, insp_path_visit, &pctx);
        }
        lp_vec_free(&path_ids);

        bool *seg_flags = (bool *)MemoryContextAllocZero(fctx, sizeof(bool) * (Size)n);
        lp_vec(lp_id) val_ids = { 0 };
        for (int i = 0; i < n; i++) {
            if (st[i].has_pathname) {
                const InspPath *pp = NULL;
                if (st[i].has_filename && !lp_id_eq(&st[i].pathname_id, &st[i].filename_id)) {
                    pp = (const InspPath *)lp_idmap_lookup(pmap, &st[i].pathname_id);
                    if (pp && pp->n > 1) {
                        int32 last_seg = -1, seg_count = 0;
                        for (int32 k = 0; k < pp->n; k++) {
                            if (pp->saids[k] != LP_SAID_CLAIM && pp->saids[k] != LP_SAID_VOICE) {
                                last_seg = k;
                                seg_count++;
                            }
                        }
                        if (seg_count >= 2 && last_seg >= 0 && lp_id_eq(&pp->parts[last_seg], &st[i].filename_id))
                            seg_flags[i] = true;
                    }
                }
                if (seg_flags[i]) {
                    for (int32 k = 0; k < pp->n; k++) {
                        if (pp->saids[k] != LP_SAID_CLAIM && pp->saids[k] != LP_SAID_VOICE)
                            lp_push(&val_ids, pp->parts[k]);
                    }
                } else {
                    lp_push(&val_ids, st[i].pathname_id);
                }
            }
            if (st[i].has_filename) lp_push(&val_ids, st[i].filename_id);
            if (st[i].has_syntax)   lp_push(&val_ids, st[i].syntax_id);
        }
        if (val_ids.n > 0) {
            size_t nv = lp_ids_unique(val_ids.v, val_ids.n);
            lp_pg_realize_text_map(val_ids.v, nv, 0, fctx, tmap);
        }
        lp_vec_free(&val_ids);

        for (int i = 0; i < n; i++) {
            PgFileMetadata *m = out + i;
            if (st[i].has_pathname) {
                if (seg_flags[i]) {
                    const InspPath *pp = (const InspPath *)lp_idmap_lookup(pmap, &st[i].pathname_id);
                    StringInfoData sb;
                    initStringInfo(&sb);
                    bool first_seg = true, complete = true;
                    for (int32 k = 0; pp && k < pp->n; k++) {
                        if (pp->saids[k] == LP_SAID_CLAIM || pp->saids[k] == LP_SAID_VOICE) continue;
                        const PgLabelEntry *se = (const PgLabelEntry *)lp_idmap_lookup(tmap, &pp->parts[k]);
                        if (!first_seg) appendStringInfoChar(&sb, '/');
                        first_seg = false;
                        if (!se || !se->text) { complete = false; break; }
                        appendBinaryStringInfo(&sb, se->text, se->len);
                    }
                    if (complete) {
                        m->pathname = cstring_to_text_with_len(sb.data, sb.len);
                    }
                    pfree(sb.data);
                } else {
                    const PgLabelEntry *e = (const PgLabelEntry *)lp_idmap_lookup(tmap, &st[i].pathname_id);
                    if (e && e->text) { m->pathname = cstring_to_text_with_len(e->text, e->len); }
                }
            }
            if (st[i].has_filename) {
                const PgLabelEntry *e = (const PgLabelEntry *)lp_idmap_lookup(tmap, &st[i].filename_id);
                if (e && e->text) { m->filename = cstring_to_text_with_len(e->text, e->len); }
            }
            if (st[i].has_syntax) {
                const PgLabelEntry *e = (const PgLabelEntry *)lp_idmap_lookup(tmap, &st[i].syntax_id);
                if (e && e->text) { m->syntax = cstring_to_text_with_len(e->text, e->len); }
            }
        }
        }
    }
    PG_FINALLY();
    {
        lp_idmap_free(tmap);
        lp_idmap_free(pmap);
        lp_idmap_free(headers);
        MemoryContextDelete(fctx);
    }
    PG_END_TRY();
}

void lp_pg_file_originals(const lp_id *ids, int n, PgFileMetadata *out)
{
    file_metadata(ids, n, out, false);
}

void lp_pg_file_metadata(const lp_id *ids, int n, PgFileMetadata *out)
{
    file_metadata(ids, n, out, true);
}

PG_FUNCTION_INFO_V1(laplace_file_metadata);
Datum laplace_file_metadata(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_file_metadata", &td);
    if (PG_ARGISNULL(0)) PG_RETURN_NULL();

    ArrayType *arr = PG_GETARG_ARRAYTYPE_P(0);
    if (ARR_NDIM(arr) > 1)
        ereport(ERROR, (errcode(ERRCODE_ARRAY_SUBSCRIPT_ERROR),
                        errmsg("laplace_file_metadata: ids must be a 1-D array")));
    int n = 0;
    lp_id *ids = ids_of(arr, &n);
    if (n <= 0) {
        pfree(ids);
        PG_RETURN_NULL();
    }
    PgFileMetadata *metadata = palloc0_array(PgFileMetadata, n);
    const bool handles = td->natts == 6;
    file_metadata(ids, n, metadata, !handles);
    for (int i = 0; i < n; i++) {
        PgFileMetadata *m = metadata + i;
        if (handles) {
            Datum keys[] = {PointerGetDatum(ids + i), PointerGetDatum(&m->pathname_id),
                            PointerGetDatum(&m->filename_id), PointerGetDatum(&m->syntax_id),
                            BoolGetDatum(m->is_file), PointerGetDatum(&m->original)};
            bool missing[] = {false, !m->has_pathname, !m->has_filename, !m->has_syntax, false, !m->has_original};
            set_put(fcinfo, ts, td, keys, missing);
            continue;
        }
        Datum v[] = {id_datum(ids + i), PointerGetDatum(m->pathname), PointerGetDatum(m->filename),
                     PointerGetDatum(m->syntax), BoolGetDatum(m->is_file)};
        bool nl[] = {false, !m->pathname, !m->filename, !m->syntax, false};
        set_put(fcinfo, ts, td, v, nl);
        for (int j = 0; j < 4; j++) if (!nl[j]) pfree(DatumGetPointer(v[j]));
    }
    pfree(metadata);
    pfree(ids);
    PG_RETURN_NULL();
}

/* ---------------------------------------------------------------- 2. laplace_slot_variations */

typedef struct {
    lp_id anchor;
    lp_id sample_container;
    lp_id variant;
    int32 slot_index;
    int64 count;
} SlotVarRow;

typedef struct { lp_idmap *anchors, *seen; lp_strmap *variants; } SlotHoldCtx;

/* Fold directly into the (ordinal, variant) counts. Position includes runs
 * and the sample is the lowest holder ID, independent of heap order. */
static void slot_holder_visit(const PgHolderHit *hit, void *ctx)
{
    SlotHoldCtx *c = ctx;
    if (!hit->path) return;
    bool fresh;
    lp_idmap_put(c->seen, &hit->entity, &fresh);
    if (!fresh) return;
    ScopedGeo g = geo_of(hit->path);
    size_t len = lp_path_len(g.p);
    if (len > PG_INT32_MAX)
        ereport(ERROR, (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED), errmsg("slot ordinal exceeds int4 range")));
    lp_id primary = *lp_idmap_key(c->anchors, 0);
    for (size_t k = 0; k < g.p.n; k++) {
        lp_id id = lp_path_id(g.p, k);
        if (lp_idmap_find(c->anchors, &id) >= 0) { primary = id; break; }
    }
    int32 pos = 0;
    for (size_t k = 0; k < g.p.n; k++) {
        lp_id id = lp_path_id(g.p, k);
        int32 end = pos + (int32)lp_path_run(g.p, k);
        if (lp_idmap_find(c->anchors, &id) >= 0) { pos = end; continue; }
        for (; pos < end; pos++) {
            CHECK_FOR_INTERRUPTS();
            uint8 key[sizeof(pos) + sizeof(id)];
            memcpy(key, &pos, sizeof(pos));
            memcpy(key + sizeof(pos), &id, sizeof(id));
            SlotVarRow *row = lp_strmap_get(c->variants, key, sizeof(key), &fresh);
            if (fresh) *row = (SlotVarRow){ primary, hit->entity, id, pos, 0 };
            else if (lp_id_cmp(&hit->entity, &row->sample_container) < 0) {
                row->sample_container = hit->entity;
                row->anchor = primary;
            }
            row->count++;
        }
    }
    geo_free(&g);
}

static int cmp_slot_var_row(const void *a, const void *b)
{
    const SlotVarRow *x = (const SlotVarRow *)a, *y = (const SlotVarRow *)b;
    if (x->count != y->count) return x->count > y->count ? -1 : 1;
    if (x->slot_index != y->slot_index) return x->slot_index < y->slot_index ? -1 : 1;
    return lp_id_cmp(&x->variant, &y->variant);
}

PG_FUNCTION_INFO_V1(laplace_slot_variations);
Datum laplace_slot_variations(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_slot_variations", &td);
    if (PG_ARGISNULL(0)) PG_RETURN_NULL();

    ArrayType *arr = PG_GETARG_ARRAYTYPE_P(0);
    if (ARR_NDIM(arr) > 1)
        ereport(ERROR, (errcode(ERRCODE_ARRAY_SUBSCRIPT_ERROR),
                        errmsg("laplace_slot_variations: anchors must be a 1-D array")));
    int na = 0;
    lp_id *anchors = ids_of(arr, &na);
    int32 max_res = (PG_NARGS() > 1 && !PG_ARGISNULL(1)) ? PG_GETARG_INT32(1) : 64;
    if (na <= 0 || max_res <= 0) {
        pfree(anchors);
        PG_RETURN_NULL();
    }
    lp_idmap *anchor_set = lp_idmap_new();
    lp_strmap *var_map = lp_strmap_sized(sizeof(SlotVarRow));
    SlotHoldCtx hctx = { anchor_set, lp_idmap_new(), var_map };

    PG_TRY();
    {
        for (int i = 0; i < na; i++) lp_idmap_put(anchor_set, &anchors[i], NULL);

        lp_pg_holders_direct(anchors, 1, na > 1 ? anchors + 1 : NULL, na - 1,
                             true, -1, -1, 3, 0, 0, slot_holder_visit, &hctx);
        size_t nv = lp_strmap_count(var_map);
        if (nv > 0) {
            SlotVarRow *rows = (SlotVarRow *)palloc(sizeof(SlotVarRow) * nv);
            for (size_t i = 0; i < nv; i++) rows[i] = *(const SlotVarRow *)lp_strmap_at(var_map, i);
            if (nv > 1) lp_sort(rows, nv, sizeof(SlotVarRow), cmp_slot_var_row);
            size_t emit = nv < (size_t)max_res ? nv : (size_t)max_res;
            for (size_t i = 0; i < emit; i++) {
                Datum v[5] = {
                    id_datum(&rows[i].anchor),
                    id_datum(&rows[i].sample_container),
                    Int32GetDatum(rows[i].slot_index),
                    id_datum(&rows[i].variant),
                    Int64GetDatum(rows[i].count)
                };
                bool nl[5] = { false, false, false, false, false };
                set_put(fcinfo, ts, td, v, nl);
                pfree(DatumGetPointer(v[0]));
                pfree(DatumGetPointer(v[1]));
                pfree(DatumGetPointer(v[3]));
            }
            pfree(rows);
        }
    }
    PG_FINALLY();
    {
        lp_strmap_free(var_map);
        lp_idmap_free(anchor_set);
        lp_idmap_free(hctx.seen);
        pfree(anchors);
    }
    PG_END_TRY();
    PG_RETURN_NULL();
}

/* ---------------------------------------------------------------- 3. laplace_witness_role_diff */

typedef struct {
    uint8 present_mask; /* bit 0 = A, bit 1 = B */
    lp_mask256 mask_a;
    lp_mask256 mask_b;
} RoleDiffEntry;

typedef lp_vec(lp_id) RoleIdVec;

typedef struct {
    lp_idmap *diff;
    RoleIdVec next_wave;
    uint8 side_bit;
    size_t node_limit;
} RoleWalkCtx;

static void role_walk_visit(const lp_id *id, Datum path, Datum mask, void *ctx)
{
    RoleWalkCtx *c = (RoleWalkCtx *)ctx;
    lp_mask256 form = lp_pg_phys_mask256(mask);
    RoleDiffEntry *e = (RoleDiffEntry *)lp_idmap_get(c->diff, id, NULL);
    e->present_mask |= c->side_bit;
    lp_mask256 *out = c->side_bit == 1u ? &e->mask_a : &e->mask_b;
    for (int w=0;w<LP_MASK256_WORDS;w++) out->w[w] |= form.w[w];

    if (!path || lp_idmap_count(c->diff) >= c->node_limit) return;
    ScopedGeo g = geo_of(path);
    for (size_t i = 0; i < g.p.n; i++) {
        lp_id ch = lp_path_id(g.p, i);
        bool fresh = false;
        RoleDiffEntry *ce = (RoleDiffEntry *)lp_idmap_get(c->diff, &ch, &fresh);
        uint8 had = ce->present_mask;
        ce->present_mask |= c->side_bit;
        if ((had & c->side_bit) == 0 && lp_idmap_count(c->diff) < c->node_limit)
            lp_push(&c->next_wave, ch);
    }
    geo_free(&g);
}

typedef struct {
    lp_id entity;
    bool in_a, in_b;
    lp_mask256 mask_a, mask_b;
} RoleDiffRow;

static int cmp_role_diff_row(const void *a, const void *b)
{
    const RoleDiffRow *x = (const RoleDiffRow *)a, *y = (const RoleDiffRow *)b;
    int sx = (x->in_a && x->in_b) ? 1 : 0;
    int sy = (y->in_a && y->in_b) ? 1 : 0;
    if (sx != sy) return sy - sx;
    return lp_id_cmp(&x->entity, &y->entity);
}

typedef struct { int found; } WitValidCtx;
static void wit_valid_visit(const lp_id *id, const lp_id *lineage, double trust, void *ctx)
{
    (void)id; (void)lineage; (void)trust;
    ((WitValidCtx *)ctx)->found++;
}

PG_FUNCTION_INFO_V1(laplace_witness_role_diff);
Datum laplace_witness_role_diff(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_witness_role_diff", &td);
    if (PG_ARGISNULL(0) || PG_ARGISNULL(1)) PG_RETURN_NULL();

    lp_id wa = *(const lp_id *)PG_GETARG_POINTER(0);
    lp_id wb = *(const lp_id *)PG_GETARG_POINTER(1);
    int32 max_rows = (PG_NARGS() > 2 && !PG_ARGISNULL(2)) ? PG_GETARG_INT32(2) : 256;
    if (max_rows <= 0) PG_RETURN_NULL();
    if (max_rows > 16384) max_rows = 16384;

    lp_id roots[2] = { wa, wb };
    WitValidCtx vc = { 0 };
    lp_pg_lookup_witnesses(roots, lp_id_eq(&wa, &wb) ? 1u : 2u, false, wit_valid_visit, &vc);
    if (vc.found != (lp_id_eq(&wa, &wb) ? 1 : 2))
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_witness_role_diff: both arguments must be registered witness IDs")));

    lp_idmap *diff = lp_idmap_sized(sizeof(RoleDiffEntry));
    RoleIdVec wave = { 0 };

    PG_TRY();
    {
        for (int side = 0; side < 2; side++) {
            uint8 bit = (uint8)(1u << side);
            wave.n = 0;
            lp_push(&wave, roots[side]);
            RoleDiffEntry *re = (RoleDiffEntry *)lp_idmap_get(diff, &roots[side], NULL);
            re->present_mask |= bit;

            for (int depth = 0; depth < 32 && wave.n > 0; depth++) {
                CHECK_FOR_INTERRUPTS();
                size_t nw = lp_ids_unique(wave.v, wave.n);
                RoleWalkCtx wctx = { diff, { 0 }, bit, 200000u };
                lp_pg_lookup_paths(wave.v, nw, true, role_walk_visit, &wctx);
                lp_vec_free(&wave);
                wave = wctx.next_wave;
            }
            lp_vec_free(&wave);
        }

        lp_vec(RoleDiffRow) out = { 0 };
        size_t total = lp_idmap_count(diff);
        for (size_t i = 0; i < total; i++) {
            const RoleDiffEntry *e = (const RoleDiffEntry *)lp_idmap_at(diff, i);
            bool in_a = (e->present_mask & 1u) != 0;
            bool in_b = (e->present_mask & 2u) != 0;
            if (in_a == in_b && memcmp(&e->mask_a,&e->mask_b,sizeof(lp_mask256)) == 0) continue;
            RoleDiffRow r = { *lp_idmap_key(diff, i), in_a, in_b, e->mask_a, e->mask_b };
            lp_push(&out, r);
        }
        if (out.n > 1) lp_sort(out.v, out.n, sizeof(RoleDiffRow), cmp_role_diff_row);
        size_t emit = out.n < (size_t)max_rows ? out.n : (size_t)max_rows;
        for (size_t i = 0; i < emit; i++) {
            Datum v[5] = {
                id_datum(&out.v[i].entity),
                BoolGetDatum(out.v[i].in_a),
                BoolGetDatum(out.v[i].in_b),
                PointerGetDatum(&out.v[i].mask_a),
                PointerGetDatum(&out.v[i].mask_b)
            };
            bool nl[5] = { false, false, false, false, false };
            set_put(fcinfo, ts, td, v, nl);
            pfree(DatumGetPointer(v[0]));
        }
        lp_vec_free(&out);
    }
    PG_FINALLY();
    {
        lp_vec_free(&wave);
        lp_idmap_free(diff);
    }
    PG_END_TRY();
    PG_RETURN_NULL();
}
