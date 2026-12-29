#include "realize_internal.h"
#include "unicode/uchar.h"
#include <string.h>
#define tnode lp_pg_realize_tnode
#define read_levels lp_pg_realize_read_levels
#define render lp_pg_realize_render

/* ---------------------------------------------------------------- single-pass code AST outline, paths & source text */
typedef lp_vec(lp_id) RealizeIdVec;
typedef struct { lp_vertex *v; size_t n; } CodeAstNode;
typedef struct { lp_idmap *nodes; RealizeIdVec *meta_next; MemoryContext ctx; bool record_roles; } CodeAstCollect;

static void code_ast_visit(const lp_id *id, Datum path, Datum mask, void *context){
    (void)mask;
    CodeAstCollect *c = context;
    bool fresh;
    CodeAstNode *entry = lp_idmap_get(c->nodes, id, &fresh);
    if (!fresh) return;
    ScopedGeo g = geo_of(path);
    entry->n = g.p.n;
    entry->v = NULL;
    if (!g.p.n) return;
    entry->v = MemoryContextAlloc(c->ctx, sizeof(lp_vertex) * g.p.n);
    if (lp_path_decode(g.p, entry->v, g.p.n) != g.p.n)
        ereport(ERROR, (errcode(ERRCODE_DATA_EXCEPTION), errmsg("laplace_code_symbols: invalid stored path")));
    if (c->record_roles && c->meta_next) {
        for (size_t k = 0; k < entry->n; k++) {
            uint32 sd = entry->v[k].said;
            if ((sd == LP_SAID_RECORD || sd == LP_SAID_HOLDS) && lp_idmap_find(c->nodes, &entry->v[k].id) < 0)
                lp_push(c->meta_next, entry->v[k].id);
        }
    }
}

static void code_fetch_missing(CodeAstCollect *c, const lp_id *ids, size_t n){
    if (!n) return;
    lp_idmap *uniq = lp_idmap_new();
    for (size_t i = 0; i < n; i++)
        if (lp_idmap_find(c->nodes, &ids[i]) < 0) lp_idmap_put(uniq, &ids[i], NULL);
    if (lp_idmap_count(uniq) > 0)
        lp_pg_lookup_paths(lp_idmap_keys(uniq), lp_idmap_count(uniq), false, code_ast_visit, c);
    lp_idmap_free(uniq);
}

static void render_exact(lp_realizer *walk, lp_idmap *t, const lp_id *id, StringInfo out){
    if (lp_tier0_codepoint(lp_pg_tier0(), id) >= 0 || lp_idmap_find(t, id) >= 0) {
        render(walk, t, id, out);
        return;
    }
    char hex[33]; lp_id_hex(id, hex);
    appendStringInfoString(out, hex);
}

PG_FUNCTION_INFO_V1(laplace_code_symbols);
Datum laplace_code_symbols(PG_FUNCTION_ARGS){
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_code_symbols", &td);
    if (PG_ARGISNULL(0)) return (Datum)0;
    int nf = 0;
    lp_id *files = ids_of(PG_GETARG_ARRAYTYPE_P(0), &nf);
    if (nf <= 0) { pfree(files); return (Datum)0; }
    bool include_text = PG_NARGS() > 1 && !PG_ARGISNULL(1) ? PG_GETARG_BOOL(1) : true;

    const bool handles = PG_NARGS() == 3;
    lp_id id_declared = {0};
    if (handles) {
        if (PG_ARGISNULL(2)) ereport(ERROR, (errmsg("laplace_code_symbols requires a declaration predicate")));
        memcpy(&id_declared, PG_GETARG_POINTER(2), sizeof(lp_id));
    } else if (!lp_text_id(lp_pg_text_context(), "declared identifier", 19, &id_declared))
        ereport(ERROR, (errmsg("laplace_code_symbols: tier0 lacks ASCII lookup atoms")));

    MemoryContext caller = CurrentMemoryContext;
    MemoryContext symctx = AllocSetContextCreate(caller, "laplace_code_symbols", ALLOCSET_DEFAULT_SIZES);
    lp_idmap *nodes = lp_idmap_sized(sizeof(CodeAstNode));
    lp_idmap *text_tree = handles ? NULL : lp_idmap_sized(sizeof(TNode));
    lp_realizer *walk = handles ? NULL : lp_realizer_new();

    typedef struct { lp_id kind, name, source; } DeclIds;
    typedef struct { lp_id file; bool present;
                     lp_vec(lp_id) text_parts; lp_vec(uint32) text_runs; lp_vec(DeclIds) decls; } FileSym;

    PG_TRY(); {
        RealizeIdVec ast_front = {0}, ast_next = {0};
        CodeAstCollect collect = { .nodes = nodes, .meta_next = &ast_next, .ctx = symctx, .record_roles = true };

        for (int i = 0; i < nf; i++) lp_push(&ast_front, files[i]);
        while (ast_front.n > 0) {
            CHECK_FOR_INTERRUPTS();
            ast_next.n = 0;
            code_fetch_missing(&collect, ast_front.v, ast_front.n);
            ast_front.n = 0;
            for (size_t i = 0; i < ast_next.n; i++) lp_push(&ast_front, ast_next.v[i]);
        }

        /* File names are metadata. Use the same role-aware packaging
         * traversal and run-aware rendering as laplace_file_metadata. */
        collect.record_roles = false; collect.meta_next = NULL;
        PgFileMetadata *meta = palloc0_array(PgFileMetadata, nf);
        if (!handles) lp_pg_file_metadata(files, nf, meta);
        else if (include_text) lp_pg_file_originals(files, nf, meta);

        FileSym *fsyms = MemoryContextAllocZero(symctx, sizeof(FileSym) * (size_t)nf);
        RealizeIdVec all_claims = {0}, all_subjects = {0};
        lp_vec(RealizeIdVec) raw_claims = {0};
        typedef struct { lp_id id; uint32 role; } Pend;
        lp_vec(Pend) pend = {0};

        for (int i = 0; i < nf; i++) {
            FileSym *fs = &fsyms[i];
            fs->file = files[i];
            const CodeAstNode *fn = lp_idmap_lookup(nodes, &files[i]);
            if (!fn) continue;
            fs->present = true;


            /* Retain every occurrence, including runs at the file root. */
            pend.n = 0;
            for (size_t k = fn->n; k-- > 0;) {
                uint32 sd = fn->v[k].said;
                if (sd != LP_SAID_RECORD && sd != LP_SAID_HOLDS && sd != LP_SAID_CLAIM) continue;
                uint32 run = fn->v[k].run ? fn->v[k].run : 1;
                while (run--) lp_push(&pend, ((Pend){fn->v[k].id, sd}));
            }
            RealizeIdVec fclaims = {0};
            while (pend.n > 0) {
                Pend cur = pend.v[--pend.n];
                if (cur.role == LP_SAID_CLAIM) {
                    lp_push(&fclaims, cur.id);
                    lp_push(&all_claims, cur.id);
                    continue;
                }
                const CodeAstNode *cn = lp_idmap_lookup(nodes, &cur.id);
                size_t marked = 0;
                if (cn) {
                    for (size_t k = cn->n; k-- > 0;) {
                        uint32 sd = cn->v[k].said;
                        if (sd != LP_SAID_RECORD && sd != LP_SAID_HOLDS && sd != LP_SAID_CLAIM) continue;
                        marked++;
                        uint32 run = cn->v[k].run ? cn->v[k].run : 1;
                        while (run--) lp_push(&pend, ((Pend){cn->v[k].id, sd}));
                    }
                }
                if (!marked && cur.role == LP_SAID_RECORD) {
                    lp_push(&fclaims, cur.id);
                    lp_push(&all_claims, cur.id);
                }
            }
            /* Records can omit punctuation and contain attestations. When
             * the grammar retained the source, realize its exact path once. */
            if (include_text && meta[i].has_original) {
                lp_push(&fs->text_parts, meta[i].original);
                lp_push(&fs->text_runs, 1);
                if (!handles) tnode(text_tree, &meta[i].original);
            } else if (include_text) {
                for (size_t k = 0; k < fn->n; k++) {
                    uint32 sd = fn->v[k].said;
                    if (sd == LP_SAID_METADATA || sd == LP_SAID_CLAIM) continue;
                    if (sd == LP_SAID_RECORD) {
                        const CodeAstNode *rn = lp_idmap_lookup(nodes, &fn->v[k].id);
                        bool has_claim = false;
                        if (rn) for (size_t z = 0; z < rn->n; z++) if (rn->v[z].said == LP_SAID_CLAIM) { has_claim = true; break; }
                        if (!has_claim) continue;
                    }
                    lp_push(&fs->text_parts, fn->v[k].id);
                    lp_push(&fs->text_runs, fn->v[k].run ? fn->v[k].run : 1);
                    if (!handles) tnode(text_tree, &fn->v[k].id);
                }
            }
            lp_push(&raw_claims, fclaims);
        }

        /* Batch-fetch all claims and declared-identifier subjects */
        code_fetch_missing(&collect, all_claims.v, all_claims.n);
        for (size_t i = 0; i < all_claims.n; i++) {
            const CodeAstNode *cn = lp_idmap_lookup(nodes, &all_claims.v[i]);
            if (cn && cn->n == 3 && lp_id_eq(&cn->v[1].id, &id_declared))
                lp_push(&all_subjects, cn->v[0].id);
        }
        code_fetch_missing(&collect, all_subjects.v, all_subjects.n);

        for (int i = 0, ri = 0; i < nf; i++) {
            FileSym *fs = &fsyms[i];
            if (!fs->present) continue;
            RealizeIdVec *fclaims = &raw_claims.v[ri++];
            for (size_t k = 0; k < fclaims->n; k++) {
                const CodeAstNode *cn = lp_idmap_lookup(nodes, &fclaims->v[k]);
                if (!cn || cn->n != 3 || !lp_id_eq(&cn->v[1].id, &id_declared)) continue;
                const CodeAstNode *sn = lp_idmap_lookup(nodes, &cn->v[0].id);
                if (!sn || sn->n != 2) continue;
                DeclIds d = { sn->v[0].id, cn->v[2].id, sn->v[1].id };
                lp_push(&fs->decls, d);
                if (!handles) tnode(text_tree, &d.kind);
                if (!handles) tnode(text_tree, &d.name);
                if (!handles) tnode(text_tree, &d.source);
            }
            lp_vec_free(fclaims);
        }

        /* Realize all needed leaves in one shared text frontier */
        if (!handles) read_levels(text_tree, symctx, false, NULL);

        for (int i = 0; i < nf; i++) {
            FileSym *fs = &fsyms[i];
            if (!fs->present) continue;
            if (handles) {
                /* Two independent ordered spans, never a declarations × parts join.
                 * Emit an empty row for a present file with no declarations or source. */
                size_t length = Max((size_t)1, Max(fs->decls.n, fs->text_parts.n));
                if (length > PG_INT32_MAX)
                    ereport(ERROR, (errmsg("laplace_code_symbols: span exceeds ordinal range")));
                for (size_t k = 0; k < length; k++) {
                    CHECK_FOR_INTERRUPTS();
                    const DeclIds *d = k < fs->decls.n ? &fs->decls.v[k] : NULL;
                    bool part = k < fs->text_parts.n;
                    Datum values[] = {
                        Int32GetDatum(i + 1), PointerGetDatum(&fs->file), Int32GetDatum(d ? (int32)k + 1 : 0),
                        d ? PointerGetDatum(&d->kind) : 0, d ? PointerGetDatum(&d->name) : 0,
                        d ? PointerGetDatum(&d->source) : 0, Int32GetDatum(part ? (int32)k + 1 : 0),
                        part ? PointerGetDatum(&fs->text_parts.v[k]) : 0,
                        Int64GetDatum(part ? (int64)fs->text_runs.v[k] : 0)
                    };
                    bool missing[] = {false, false, false, !d, !d, !d, false, !part, false};
                    set_put(fcinfo, ts, td, values, missing);
                }
                lp_vec_free(&fs->text_parts);
                lp_vec_free(&fs->text_runs);
                lp_vec_free(&fs->decls);
                continue;
            }
            text *fp_t = meta[i].pathname ? meta[i].pathname : meta[i].filename;
            if (!fp_t) fp_t = cstring_to_text("");
            StringInfoData stxt; initStringInfo(&stxt);
            if (include_text) {
                for (size_t v = 0; v < fs->text_parts.n; v++) {
                    StringInfoData part; initStringInfo(&part);
                    render_exact(walk, text_tree, &fs->text_parts.v[v], &part);
                    for (uint32 r = 0; r < fs->text_runs.v[v]; r++)
                        appendBinaryStringInfo(&stxt, part.data, part.len);
                    pfree(part.data);
                }
            }

            text *st_t = include_text ? cstring_to_text_with_len(stxt.data, stxt.len) : NULL;

            if (fs->decls.n == 0) {
                Datum v[7] = {
                    id_datum(&fs->file),
                    PointerGetDatum(fp_t),
                    include_text ? PointerGetDatum(st_t) : (Datum)0,
                    Int32GetDatum(0),
                    (Datum)0, (Datum)0, (Datum)0
                };
                bool nl[7] = { false, false, !include_text, false, true, true, true };
                set_put(fcinfo, ts, td, v, nl);
                pfree(DatumGetPointer(v[0]));
            } else {
                for (size_t d = 0; d < fs->decls.n; d++) {
                    CHECK_FOR_INTERRUPTS();
                    StringInfoData dk, dn, ds;
                    initStringInfo(&dk); initStringInfo(&dn); initStringInfo(&ds);
                    render_exact(walk, text_tree, &fs->decls.v[d].kind, &dk);
                    render_exact(walk, text_tree, &fs->decls.v[d].name, &dn);
                    render_exact(walk, text_tree, &fs->decls.v[d].source, &ds);
                    text *dk_t = cstring_to_text_with_len(dk.data, dk.len);
                    text *dn_t = cstring_to_text_with_len(dn.data, dn.len);
                    text *ds_t = cstring_to_text_with_len(ds.data, ds.len);
                    bool emit_src = (include_text && d == 0);
                    Datum v[7] = {
                        id_datum(&fs->file),
                        PointerGetDatum(fp_t),
                        emit_src ? PointerGetDatum(st_t) : (Datum)0,
                        Int32GetDatum((int32)(d + 1)),
                        PointerGetDatum(dk_t),
                        PointerGetDatum(dn_t),
                        PointerGetDatum(ds_t)
                    };
                    bool nl[7] = { false, false, !emit_src, false, false, false, false };
                    set_put(fcinfo, ts, td, v, nl);
                    pfree(DatumGetPointer(v[0]));
                    pfree(dk_t); pfree(dn_t); pfree(ds_t);
                    pfree(dk.data); pfree(dn.data); pfree(ds.data);
                }
            }
            if (st_t) pfree(st_t);
            pfree(stxt.data);
            lp_vec_free(&fs->text_parts);
            lp_vec_free(&fs->text_runs); lp_vec_free(&fs->decls);
        }

        lp_vec_free(&ast_front); lp_vec_free(&ast_next);
        lp_vec_free(&all_claims); lp_vec_free(&all_subjects);
        lp_vec_free(&raw_claims); lp_vec_free(&pend);
    } PG_FINALLY(); {
        if (walk) lp_realizer_free(walk);
        if (text_tree) lp_idmap_free(text_tree);
        lp_idmap_free(nodes);
        MemoryContextDelete(symctx);
        pfree(files);
    } PG_END_TRY();
    return (Datum)0;
}

/* ---------------------------------------------------------------- zero-SPI code search with real file_path metadata */
typedef struct {
    lp_id file, unit, excerpt;
    uint64 keys;
    int64 total_hits;
    int32 matched_key_count;
    int16 unit_tier;
    char *file_path;
    int file_path_len;
} CodeSearchCand;
typedef lp_vec(CodeSearchCand) CodeSearchVec;

static void code_search_hit(const PgHeldFileHit *hit, void *context){
    CodeSearchVec *v = context;
    CodeSearchCand c = {
        .file = hit->file,
        .unit = hit->unit,
        .excerpt = hit->excerpt,
        .keys = hit->keys,
        .total_hits = hit->total_hits,
        .matched_key_count = __builtin_popcountll(hit->keys),
        .unit_tier = hit->unit_tier,
        .file_path = NULL,
        .file_path_len = 0
    };
    lp_push(v, c);
}

static int cmp_code_cand_score(const void *pa, const void *pb){
    const CodeSearchCand *a = pa, *b = pb;
    if (a->matched_key_count != b->matched_key_count)
        return a->matched_key_count > b->matched_key_count ? -1 : 1;
    if (a->total_hits != b->total_hits)
        return a->total_hits > b->total_hits ? -1 : 1;
    return 0;
}

static int cmp_code_cand_final(const void *pa, const void *pb){
    const CodeSearchCand *a = pa, *b = pb;
    if (a->matched_key_count != b->matched_key_count)
        return a->matched_key_count > b->matched_key_count ? -1 : 1;
    if (a->total_hits != b->total_hits)
        return a->total_hits > b->total_hits ? -1 : 1;
    int lmin = a->file_path_len < b->file_path_len ? a->file_path_len : b->file_path_len;
    int cmp = lmin > 0 ? memcmp(a->file_path, b->file_path, (size_t)lmin) : 0;
    if (cmp != 0) return cmp;
    if (a->file_path_len != b->file_path_len) return a->file_path_len < b->file_path_len ? -1 : 1;
    return memcmp(a->file.b, b->file.b, sizeof(lp_id));
}

static bool utf8_icontains(const char *hay, int hlen, const char *needle, int nlen){
    if (nlen <= 0) return true;
    if (hlen <= 0) return false;
    size_t h_off = 0, hs = (size_t)hlen, ns = (size_t)nlen;
    while (h_off < hs) {
        size_t hp = h_off, np = 0;
        bool ok = true;
        while (np < ns) {
            if (hp >= hs) { ok = false; break; }
            uint32_t hc = 0, nc = 0;
            if (!lp_utf8_next((const uint8_t *)hay, hs, &hp, &hc)) { ok = false; break; }
            if (!lp_utf8_next((const uint8_t *)needle, ns, &np, &nc)) { ok = false; break; }
            if (u_foldCase((UChar32)hc, U_FOLD_CASE_DEFAULT) != u_foldCase((UChar32)nc, U_FOLD_CASE_DEFAULT)) {
                ok = false;
                break;
            }
        }
        if (ok) return true;
        uint32_t skip_cp = 0;
        if (!lp_utf8_next((const uint8_t *)hay, hs, &h_off, &skip_cp)) h_off++;
    }
    return false;
}

PG_FUNCTION_INFO_V1(laplace_search_code);
Datum laplace_search_code(PG_FUNCTION_ARGS){
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_search_code", &td);
    if (PG_ARGISNULL(0)) PG_RETURN_NULL();

    ArrayType *arr = PG_GETARG_ARRAYTYPE_P(0);
    const bool handles = PG_NARGS() == 3;
    int nt = 0;
    lp_id *terms = NULL;
    if (handles) terms = ids_of(arr, &nt);
    else {
    Datum *elems = NULL; bool *nulls = NULL; int raw_n = 0;
    deconstruct_array(arr, BYTEAOID, -1, false, TYPALIGN_INT, &elems, &nulls, &raw_n);
    if (raw_n <= 0) {
        if (elems) pfree(elems);
        if (nulls) pfree(nulls);
        PG_RETURN_NULL();
    }
    terms = palloc(sizeof(lp_id) * (Size)raw_n);
    for (int i = 0; i < raw_n; i++) {
        if (nulls[i]) continue;
        bytea *b = DatumGetByteaPP(elems[i]);
        if (VARSIZE_ANY_EXHDR(b) != sizeof(lp_id))
            ereport(ERROR, (errcode(ERRCODE_INVALID_BINARY_REPRESENTATION),
                            errmsg("laplace_search_code: term ID must be 16 bytes")));
        memcpy(terms[nt++].b, VARDATA_ANY(b), sizeof(lp_id));
    }
    if (elems) pfree(elems);
    if (nulls) pfree(nulls);
    }
    if (nt <= 0) { pfree(terms); PG_RETURN_NULL(); }
    nt = (int)lp_ids_unique(terms, (size_t)nt);

    const char *filter_ptr = NULL; int filter_len = 0;
    if (!handles && PG_NARGS() > 1 && !PG_ARGISNULL(1)) {
        text *ft = PG_GETARG_TEXT_PP(1);
        const char *s = VARDATA_ANY(ft);
        int sl = VARSIZE_ANY_EXHDR(ft);
        while (sl > 0 && (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n')) { s++; sl--; }
        while (sl > 0 && (s[sl - 1] == ' ' || s[sl - 1] == '\t' || s[sl - 1] == '\r' || s[sl - 1] == '\n')) sl--;
        if (sl > 0) { filter_ptr = s; filter_len = sl; }
    }
    int page_arg = handles ? 1 : 2;
    bool paged = !PG_ARGISNULL(page_arg);
    int32 lim = paged ? PG_GETARG_INT32(page_arg) : 0;
    int32 off = !PG_ARGISNULL(page_arg + 1) ? PG_GETARG_INT32(page_arg + 1) : 0;
    if (handles && !paged)
        ereport(ERROR, (errmsg("laplace_search_code: binary search requires a page size")));
    if (lim < 0 || off < 0)
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_search_code: lim and off must be non-negative")));
    if (paged && lim == 0) { pfree(terms); PG_RETURN_NULL(); }

    MemoryContext caller = CurrentMemoryContext;
    MemoryContext sctx = AllocSetContextCreate(caller, "laplace_search_code", ALLOCSET_DEFAULT_SIZES);
    CodeSearchVec cands = {0};
    lp_idmap *unit_texts = handles ? NULL : lp_idmap_sized(sizeof(PgLabelEntry));

    PG_TRY(); {
        /* This SQL result has no partial-result flags. Unlike held_files it
         * must not skip common keys or silently return an incomplete page. */
        bool cut = false;
        lp_pg_held_files_direct(terms, nt, NULL, 0, -1, PG_INT64_MAX, true, NULL, NULL, &cut, code_search_hit, &cands);
        if (cut) ereport(ERROR, (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
                                errmsg("laplace_search_code: containment walk exceeded index capacity")));
        if (handles && cands.n > (size_t)off) {
            /* Stable ID order inside complete score groups. The client filters
             * paths and orders equal scores by pathname before pagination. */
            lp_sort(cands.v, cands.n, sizeof(CodeSearchCand), cmp_code_cand_final);
            size_t end = Min(cands.n, (size_t)off + (size_t)lim);
            while (end < cands.n && !cmp_code_cand_score(cands.v + end - 1, cands.v + end)) end++;
            for (size_t i = (size_t)off; i < end; i++) {
                CHECK_FOR_INTERRUPTS();
                CodeSearchCand *cs = cands.v + i;
                Datum v[] = {PointerGetDatum(&cs->file), PointerGetDatum(&cs->unit),
                             Int16GetDatum(cs->unit_tier), Int64GetDatum((int64)cs->keys),
                             Int64GetDatum(cs->total_hits), PointerGetDatum(&cs->excerpt)};
                bool nl[6] = {false};
                set_put(fcinfo, ts, td, v, nl);
            }
        } else if (!handles && cands.n > 0) {
            /* When no path filter is active, primary ordering is strictly
             * (matched_key_count DESC, total_hits DESC) with file_path only
             * breaking ties. Trim below the tie group straddling (off + lim)
             * before path resolution. With a filter every path is required. */
            if (paged && !filter_ptr) {
                size_t need = (size_t)off + (size_t)lim;
                if (cands.n > need) {
                    lp_sort(cands.v, cands.n, sizeof(CodeSearchCand), cmp_code_cand_score);
                    size_t cut_end = need;
                    int32 cut_mkc = cands.v[need - 1].matched_key_count;
                    int64 cut_hits = cands.v[need - 1].total_hits;
                    while (cut_end < cands.n &&
                           cands.v[cut_end].matched_key_count == cut_mkc &&
                           cands.v[cut_end].total_hits == cut_hits)
                        cut_end++;
                    cands.n = cut_end;
                }
            }

            /* A path must come from the file's metadata. Falling back to
             * the source body can make a path filter match ordinary text. */
            if (cands.n > PG_INT32_MAX)
                ereport(ERROR, (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
                                errmsg("file count exceeds metadata reader range")));
            lp_id *file_ids = palloc_array(lp_id, cands.n);
            for (size_t i = 0; i < cands.n; i++) file_ids[i] = cands.v[i].file;
            PgFileMetadata *meta = palloc0_array(PgFileMetadata, cands.n);
            lp_pg_file_metadata(file_ids, (int)cands.n, meta);
            pfree(file_ids);
            size_t kept = 0;
            for (size_t i = 0; i < cands.n; i++) {
                text *label = meta[i].pathname ? meta[i].pathname : meta[i].filename;
                char *path = label ? VARDATA_ANY(label) : "";
                int length = label ? VARSIZE_ANY_EXHDR(label) : 0;
                if (filter_ptr && !utf8_icontains(path, length, filter_ptr, filter_len)) continue;
                cands.v[kept] = cands.v[i];
                cands.v[kept].file_path = path;
                cands.v[kept].file_path_len = length;
                kept++;
            }
            cands.n = kept;

            if (cands.n > (size_t)off) {
                lp_sort(cands.v, cands.n, sizeof(CodeSearchCand), cmp_code_cand_final);
                size_t end = paged ? Min(cands.n, (size_t)off + (size_t)lim) : cands.n;
                lp_idmap *uids = lp_idmap_new();
                for (size_t i = (size_t)off; i < end; i++)
                    lp_idmap_put(uids, &cands.v[i].excerpt, NULL);
                for (int k = 0; k < nt; k++) lp_idmap_put(uids, &terms[k], NULL);

                lp_pg_realize_text_map(lp_idmap_keys(uids), lp_idmap_count(uids), 0, sctx, unit_texts);
                lp_idmap_free(uids);

                for (size_t i = (size_t)off; i < end; i++) {
                    CHECK_FOR_INTERRUPTS();
                    const CodeSearchCand *cs = &cands.v[i];
                    const PgLabelEntry *snip = lp_idmap_lookup(unit_texts, &cs->excerpt);
                    const char *s_txt = (snip && !snip->is_hex && snip->len > 0) ? snip->text : cs->file_path;
                    int s_len = (snip && !snip->is_hex && snip->len > 0) ? snip->len : cs->file_path_len;
                    /* A flat source path may have a very long prefix before
                     * the matching token. Select a UTF-8-safe preview around
                     * the earliest realized hit. Match evidence and ordering
                     * come exclusively from the held keys above. */
                    const int preview = 2048;
                    if (snip && !snip->is_hex && s_len > preview) {
                        const char *first = NULL;
                        int width = 0;
                        for (int k = 0; k < nt; k++) {
                            if (!(cs->keys & (UINT64_C(1) << k))) continue;
                            const PgLabelEntry *key = lp_idmap_lookup(unit_texts, terms + k);
                            if (!key || key->is_hex || key->len <= 0) continue;
                            const char *hit = strstr(s_txt, key->text);
                            if (hit && (!first || hit < first)) { first = hit; width = key->len; }
                        }
                        int start = first ? Max(0, (int)(first - s_txt) - Max(0, preview - width) / 2) : 0;
                        while (start < s_len && ((unsigned char)s_txt[start] & 0xc0) == 0x80) start++;
                        s_txt += start;
                        s_len = (int)lp_utf8_truncate(s_txt, (size_t)(s_len - start), (size_t)preview);
                    }
                    text *t_fp = cstring_to_text_with_len(cs->file_path, cs->file_path_len);
                    text *t_sn = cstring_to_text_with_len(s_txt, s_len);
                    Datum v[6] = {
                        PointerGetDatum(bytes_datum(cs->file.b, sizeof(lp_id))),
                        PointerGetDatum(t_fp),
                        PointerGetDatum(bytes_datum(cs->unit.b, sizeof(lp_id))),
                        Int16GetDatum(cs->unit_tier),
                        Int64GetDatum((int64)cs->keys),
                        PointerGetDatum(t_sn)
                    };
                    bool nl[6] = { false, false, false, false, false, false };
                    set_put(fcinfo, ts, td, v, nl);
                    pfree(DatumGetPointer(v[0]));
                    pfree(t_fp);
                    pfree(DatumGetPointer(v[2]));
                    pfree(t_sn);
                }
            }
        }
    } PG_FINALLY(); {
        if (unit_texts) lp_idmap_free(unit_texts);
        lp_vec_free(&cands);
        MemoryContextDelete(sctx);
        pfree(terms);
    } PG_END_TRY();
    PG_RETURN_NULL();
}
