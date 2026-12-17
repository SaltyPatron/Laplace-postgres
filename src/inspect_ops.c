/* Read file metadata through indexed physical paths without expanding source content. */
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
    Geo g = geo_of(path);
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
    Geo g = geo_of(path);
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
        lp_mask file_mask = lp_pg_kind_mask("file");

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

        /* A packaging layer is [record, [packaging, ...]]. Follow every layer.
         * Acyclic chains cannot exceed the number of distinct records visited. */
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
                for (int32 k = 0; k < rp->n; k++) {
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
                for (int32 k = -1; k < rp->n; k++) {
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
                    }
                }
                if (wrapped && !st[i].has_pathname && !st[i].has_filename) {
                    st[i].record = rp->parts[0];
                    st[i].has_record = true;
                    lp_push(&level, st[i].record);
                }
            }
        }
        lp_vec_free(&level);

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
            Datum v[5] = { 0 };
            bool nl[5] = { false, true, true, true, false };
            v[0] = id_datum(&st[i].entity);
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
                        v[1] = PointerGetDatum(cstring_to_text_with_len(sb.data, sb.len));
                        nl[1] = false;
                    }
                    pfree(sb.data);
                } else {
                    const PgLabelEntry *e = (const PgLabelEntry *)lp_idmap_lookup(tmap, &st[i].pathname_id);
                    if (e && e->text) { v[1] = PointerGetDatum(cstring_to_text_with_len(e->text, e->len)); nl[1] = false; }
                }
            }
            if (st[i].has_filename) {
                const PgLabelEntry *e = (const PgLabelEntry *)lp_idmap_lookup(tmap, &st[i].filename_id);
                if (e && e->text) { v[2] = PointerGetDatum(cstring_to_text_with_len(e->text, e->len)); nl[2] = false; }
            }
            if (st[i].has_syntax) {
                const PgLabelEntry *e = (const PgLabelEntry *)lp_idmap_lookup(tmap, &st[i].syntax_id);
                if (e && e->text) { v[3] = PointerGetDatum(cstring_to_text_with_len(e->text, e->len)); nl[3] = false; }
            }
            /* Witness trunks also carry metadata. A label on its own is
             * insufficient evidence that a trunk represents a file. */
            v[4] = BoolGetDatum(st[i].is_file || st[i].has_pathname || st[i].has_filename);
            set_put(fcinfo, ts, td, v, nl);
            pfree(DatumGetPointer(v[0]));
            if (!nl[1]) pfree(DatumGetPointer(v[1]));
            if (!nl[2]) pfree(DatumGetPointer(v[2]));
            if (!nl[3]) pfree(DatumGetPointer(v[3]));
        }
    }
    PG_FINALLY();
    {
        lp_idmap_free(tmap);
        lp_idmap_free(pmap);
        lp_idmap_free(headers);
        MemoryContextDelete(fctx);
        pfree(ids);
    }
    PG_END_TRY();
    PG_RETURN_NULL();
}
