/* Bounded O(1) display preview realization for all entity shapes:
 *   - Tier-0 Unicode codepoints -> exact UTF-8
 *   - Files (file kind or pathname/filename metadata, unwrapping packaging layers) -> pathname / filename
 *   - Witness / source trunks (LP_SAID_METADATA header without file pathname) -> realized header name
 *   - Small words, phrases, tuples, claims -> readable label (with O(1) preview of opaque parts)
 *   - Large plain-text bodies -> bounded leading text snippet + ellipsis
 *   - File collections, large records, LP_SAID_HOLDS storage blocks -> leading representative(s) + (+N)
 *
 * Strictly O(1) work per input ID (bounded depth, bounded width, batched PK lookups),
 * never expanding full corpus subtrees and never emitting bare hex IDs for stored physicalities. */
#include "pg_core.h"
#include "geo.h"
#include "catalog/pg_type.h"
#include "lib/stringinfo.h"
#include "utils/builtins.h"
#include <string.h>

#define PREVIEW_HEAD_CAP  32u
#define PREVIEW_TEXT_CAP  24u
#define PREVIEW_MAX_DEPTH 8

typedef lp_vec(lp_id) PrevIdVec;
typedef struct { lp_id owner; lp_id rec; } PendingMeta;
typedef lp_vec(PendingMeta) PendMetaVec;

typedef struct {
    lp_id   kid[PREVIEW_HEAD_CAP];
    uint32  run[PREVIEW_HEAD_CAP];
    uint32  said[PREVIEW_HEAD_CAP];
    uint32  nkid;
    uint64  total_len;
    size_t  raw_n;
    lp_mask mask;
    char   *inline_text;
    int     inline_len;
    bool    inline_truncated;
    bool    present;
    bool    is_file;
    bool    is_tuple;
    bool    is_claim;
    bool    is_record;
    bool    has_meta;
    bool    has_holds;
    bool    has_rec_said;
    bool    has_claim_said;
    bool    scalar_text;
    int32   meta_idx;
} PreviewNode;

typedef struct {
    lp_id   pathname_id;
    lp_id   filename_id;
    bool    has_pathname;
    bool    has_filename;
    bool    seg_pathname;
    bool    resolved;
} PreviewFileMeta;

typedef struct {
    lp_idmap     *nodes;
    MemoryContext ctx;
    lp_mask       tuple_mask;
    lp_mask       file_mask;
    lp_mask       record_mask;
    lp_mask       claim_mask;
    int32         max_chars;
    const lp_tier0_record *t0;
    const lp_highway      *hw;
} PreviewFetchCtx;

static int utf8_truncate_chars(const char *s, int len, int max_chars)
{
    if (max_chars <= 0 || len <= 0) return 0;
    int pos = 0, chars = 0;
    while (pos < len) {
        unsigned char c = (unsigned char)s[pos];
        int step = (c < 0x80) ? 1 : ((c & 0xE0) == 0xC0) ? 2 : ((c & 0xF0) == 0xE0) ? 3 : 4;
        if (pos + step > len) break;
        if (chars >= max_chars) return pos;
        pos += step;
        chars++;
    }
    return pos;
}

static int utf8_count_chars(const char *s, int len)
{
    int pos = 0, chars = 0;
    while (pos < len) {
        unsigned char c = (unsigned char)s[pos];
        int step = (c < 0x80) ? 1 : ((c & 0xE0) == 0xC0) ? 2 : ((c & 0xF0) == 0xE0) ? 3 : 4;
        if (pos + step > len) break;
        pos += step;
        chars++;
    }
    return chars;
}

static void format_u64_commas(uint64 val, char *buf, size_t cap)
{
    char raw[32];
    int rlen = snprintf(raw, sizeof(raw), UINT64_FORMAT, val);
    if (rlen <= 0) { buf[0] = '\0'; return; }
    size_t out = 0;
    for (int i = 0; i < rlen && out + 2 < cap; i++) {
        if (i > 0 && ((rlen - i) % 3) == 0) buf[out++] = ',';
        buf[out++] = raw[i];
    }
    buf[out] = '\0';
}

static void preview_node_visit(const lp_id *id, Datum path, Datum mask, void *context)
{
    PreviewFetchCtx *c = (PreviewFetchCtx *)context;
    if (!path) return;

    bool fresh = false;
    PreviewNode *pn = (PreviewNode *)lp_idmap_get(c->nodes, id, &fresh);
    ScopedGeo geo = geo_of(path);
    lp_path p = geo.p;
    lp_mask w0 = mask ? lp_pg_phys_mask_w0(mask) : 0;
    bool is_file = (w0 & c->file_mask) != 0;

    int32 meta_idx = -1;
    bool has_holds = false, has_rec_said = false, has_claim_said = false;
    bool all_tuple_said = (p.n >= 2);
    size_t scan = p.n < 64 ? p.n : 64;
    for (size_t i = 0; i < scan; i++) {
        uint32 s = lp_path_said(p, i);
        if (s == LP_SAID_METADATA && meta_idx < 0) meta_idx = (int32)i;
        if (s == LP_SAID_HOLDS) has_holds = true;
        if (s == LP_SAID_RECORD) has_rec_said = true;
        if (s == LP_SAID_CLAIM) has_claim_said = true;
        if (s != LP_SAID_TUPLE) all_tuple_said = false;
    }
    bool has_meta = (meta_idx >= 0);

    /* When an entity has multiple tiers, prefer metadata/file carriers over
     * lower tiers, otherwise retain the lowest tier (first visited). */
    if (!fresh && pn->present) {
        if ((pn->is_file || pn->has_meta) || !(is_file || has_meta)) {
            geo_free(&geo);
            return;
        }
    }

    memset(pn, 0, sizeof(*pn));
    pn->present = true;
    pn->mask = w0;
    pn->raw_n = p.n;
    pn->total_len = lp_path_len(p);
    pn->is_file = is_file;
    pn->is_claim = (w0 & c->claim_mask) != 0;
    pn->is_record = (w0 & c->record_mask) != 0;
    pn->has_meta = has_meta;
    pn->meta_idx = meta_idx;
    pn->has_holds = has_holds;
    pn->has_rec_said = has_rec_said;
    pn->has_claim_said = has_claim_said;

    /* Fast path: pure Tier-0 scalar text (words, URLs, identifiers of any length).
     * Decoded directly in one pass without further DB lookups. */
    if (c->t0 && p.n > 0 && !has_meta && !has_holds && !has_rec_said && !has_claim_said) {
        bool all_t0 = true;
        size_t check_lim = p.n < 256 ? p.n : 256;
        for (size_t i = 0; i < check_lim; i++) {
            lp_id cid = lp_path_id(p, i);
            if (lp_tier0_codepoint(c->t0, &cid) < 0) { all_t0 = false; break; }
        }
        if (all_t0 && p.n <= 256) {
            pn->scalar_text = true;
            StringInfoData sb;
            initStringInfo(&sb);
            int emitted_chars = 0;
            int cap_chars = c->max_chars + 4;
            bool cut = false;
            for (size_t i = 0; i < p.n && !cut; i++) {
                lp_id cid = lp_path_id(p, i);
                int64_t cp = lp_tier0_codepoint(c->t0, &cid);
                uint32 r = lp_path_run(p, i);
                uint8_t u8[4];
                size_t ulen = lp_utf8_put((uint32_t)cp, u8);
                for (uint32 k = 0; k < r; k++) {
                    if (emitted_chars >= cap_chars) { cut = true; break; }
                    appendBinaryStringInfo(&sb, (const char *)u8, (int)ulen);
                    emitted_chars++;
                }
            }
            pn->inline_text = (char *)MemoryContextAlloc(c->ctx, (Size)sb.len + 1);
            if (sb.len > 0) memcpy(pn->inline_text, sb.data, (Size)sb.len);
            pn->inline_text[sb.len] = '\0';
            pn->inline_len = sb.len;
            pn->inline_truncated = cut;
            pfree(sb.data);
            geo_free(&geo);
            return;
        }
    }

    bool is_tuple = (w0 & c->tuple_mask) != 0;
    if (!is_tuple && !is_file && !has_meta && !has_holds && !has_rec_said && !has_claim_said) {
        if (all_tuple_said && p.n <= 64) {
            is_tuple = true;
        } else if (c->hw && p.n >= 2 && p.n <= 16) {
            bool all_hw = true;
            size_t chk = p.n < 4 ? p.n : 4;
            for (size_t i = 0; i < chk; i++) {
                lp_id ci = lp_path_id(p, i);
                if (lp_path_run(p, i) > 1 ||
                    (c->t0 && lp_tier0_codepoint(c->t0, &ci) >= 0) ||
                    !lp_highway_contains(c->hw, &ci)) {
                    all_hw = false;
                    break;
                }
            }
            if (all_hw) is_tuple = true;
        }
    }
    pn->is_tuple = is_tuple;

    uint32 take = (uint32)(p.n < PREVIEW_HEAD_CAP ? p.n : PREVIEW_HEAD_CAP);
    pn->nkid = take;
    for (uint32 i = 0; i < take; i++) {
        pn->kid[i] = lp_path_id(p, i);
        pn->run[i] = lp_path_run(p, i);
        pn->said[i] = lp_path_said(p, i);
    }
    geo_free(&geo);
}

static bool preview_is_large_or_opaque(const PreviewNode *pn)
{
    if (!pn || !pn->present) return false;
    if (pn->scalar_text) return false;
    if (pn->is_file || pn->has_meta) return true;
    if (pn->has_holds || pn->has_rec_said || pn->has_claim_said) return true;
    if (pn->is_record && pn->total_len > 4) return true;
    if (pn->total_len > 64) return true;
    return false;
}

static void preview_fetch_missing(PreviewFetchCtx *fctx, PrevIdVec *want)
{
    if (want->n == 0) return;
    size_t n = lp_ids_unique(want->v, want->n);
    size_t out = 0;
    for (size_t i = 0; i < n; i++) {
        if (fctx->t0 && lp_tier0_codepoint(fctx->t0, &want->v[i]) >= 0) continue;
        if (lp_idmap_find(fctx->nodes, &want->v[i]) >= 0) continue;
        want->v[out++] = want->v[i];
    }
    if (out > 0)
        lp_pg_lookup_paths(want->v, out, true, preview_node_visit, fctx);
    want->n = 0;
}

/* Unwrap file metadata ([record, [packaging, ...]] -> pathname/filename) for any
 * fetched nodes with is_file or has_meta. Purely bounded, zero full-tree scans. */
static void preview_resolve_file_headers(PreviewFetchCtx *fctx, lp_idmap *file_meta,
                                         const lp_id *k_pathname, const lp_id *k_filename,
                                         const lp_id *k_packaging,
                                         const lp_id *roots, size_t nroots)
{
    PendMetaVec pend = { 0 };
    for (size_t i = 0; i < nroots; i++) {
        const PreviewNode *pn = (const PreviewNode *)lp_idmap_lookup(fctx->nodes, &roots[i]);
        if (!pn || !pn->present || pn->nkid == 0) continue;
        if (pn->is_file || pn->has_meta) {
            int32 idx = pn->has_meta ? pn->meta_idx : 0;
            if (idx >= 0 && (uint32)idx < pn->nkid) {
                PendingMeta pm = { roots[i], pn->kid[idx] };
                lp_push(&pend, pm);
            }
        }
    }
    if (pend.n == 0) return;

    PrevIdVec want = { 0 };
    for (int depth = 0; depth < 12 && pend.n > 0; depth++) {
        CHECK_FOR_INTERRUPTS();
        for (size_t i = 0; i < pend.n; i++) lp_push(&want, pend.v[i].rec);
        preview_fetch_missing(fctx, &want);

        /* Fetch children of metadata records so [key, value] pairs are inspected. */
        for (size_t i = 0; i < pend.n; i++) {
            const PreviewNode *rp = (const PreviewNode *)lp_idmap_lookup(fctx->nodes, &pend.v[i].rec);
            if (!rp || !rp->present || rp->scalar_text) continue;
            for (uint32 k = 0; k < rp->nkid; k++) lp_push(&want, rp->kid[k]);
        }
        preview_fetch_missing(fctx, &want);

        PendMetaVec next = { 0 };
        for (size_t i = 0; i < pend.n; i++) {
            const PreviewNode *rp = (const PreviewNode *)lp_idmap_lookup(fctx->nodes, &pend.v[i].rec);
            if (!rp || !rp->present || rp->scalar_text || rp->nkid == 0) continue;
            bool wrapped = false;
            PreviewFileMeta fm = { 0 };
            /* A one-field metadata record collapses to the [key, value] pair itself. */
            for (int32 k = -1; k < (int32)rp->nkid; k++) {
                const PreviewNode *kv = (k < 0)
                    ? rp
                    : (const PreviewNode *)lp_idmap_lookup(fctx->nodes, &rp->kid[k]);
                if (!kv || !kv->present || kv->scalar_text || kv->total_len != 2 || kv->nkid != 2) continue;
                if (lp_id_eq(&kv->kid[0], k_pathname) && !fm.has_pathname) {
                    fm.pathname_id = kv->kid[1];
                    fm.has_pathname = true;
                } else if (lp_id_eq(&kv->kid[0], k_filename) && !fm.has_filename) {
                    fm.filename_id = kv->kid[1];
                    fm.has_filename = true;
                } else if (lp_id_eq(&kv->kid[0], k_packaging)) {
                    wrapped = true;
                }
            }
            if (fm.has_pathname || fm.has_filename) {
                fm.resolved = true;
                *(PreviewFileMeta *)lp_idmap_get(file_meta, &pend.v[i].owner, NULL) = fm;
            } else if (wrapped) {
                PendingMeta pm = { pend.v[i].owner, rp->kid[0] };
                lp_push(&next, pm);
            }
        }
        lp_vec_free(&pend);
        pend = next;
    }
    lp_vec_free(&pend);

    /* Fetch pathname/filename values (and segment children when pathname is segmented). */
    for (size_t i = 0; i < lp_idmap_count(file_meta); i++) {
        PreviewFileMeta *fm = (PreviewFileMeta *)lp_idmap_at(file_meta, i);
        if (fm->has_pathname) lp_push(&want, fm->pathname_id);
        if (fm->has_filename) lp_push(&want, fm->filename_id);
    }
    preview_fetch_missing(fctx, &want);

    for (size_t i = 0; i < lp_idmap_count(file_meta); i++) {
        PreviewFileMeta *fm = (PreviewFileMeta *)lp_idmap_at(file_meta, i);
        if (!fm->has_pathname) continue;
        if (fm->has_filename && lp_id_eq(&fm->pathname_id, &fm->filename_id)) continue;
        const PreviewNode *pp = (const PreviewNode *)lp_idmap_lookup(fctx->nodes, &fm->pathname_id);
        if (!pp || !pp->present || pp->scalar_text || pp->nkid <= 1) continue;
        int32 last_seg = -1, seg_cnt = 0;
        for (uint32 k = 0; k < pp->nkid; k++) {
            if (pp->said[k] != LP_SAID_CLAIM && pp->said[k] != LP_SAID_VOICE) {
                last_seg = (int32)k;
                seg_cnt++;
            }
        }
        if (seg_cnt >= 2 && last_seg >= 0 &&
            (!fm->has_filename || lp_id_eq(&pp->kid[last_seg], &fm->filename_id))) {
            fm->seg_pathname = true;
            for (uint32 k = 0; k < pp->nkid; k++) {
                if (pp->said[k] != LP_SAID_CLAIM && pp->said[k] != LP_SAID_VOICE)
                    lp_push(&want, pp->kid[k]);
            }
        }
    }
    preview_fetch_missing(fctx, &want);

    /* Ensure multi-token filename/pathname values (e.g. "main.tex" = [main, ., tex])
     * have their text constituents fetched up to 3 levels so render_file_path never drops parts. */
    PrevIdVec val_front = { 0 };
    for (size_t i = 0; i < lp_idmap_count(file_meta); i++) {
        const PreviewFileMeta *fm = (const PreviewFileMeta *)lp_idmap_at(file_meta, i);
        if (fm->has_pathname) {
            if (fm->seg_pathname) {
                const PreviewNode *pp = (const PreviewNode *)lp_idmap_lookup(fctx->nodes, &fm->pathname_id);
                if (pp && pp->present) {
                    for (uint32 k = 0; k < pp->nkid; k++) {
                        if (pp->said[k] != LP_SAID_CLAIM && pp->said[k] != LP_SAID_VOICE)
                            lp_push(&val_front, pp->kid[k]);
                    }
                }
            } else {
                lp_push(&val_front, fm->pathname_id);
            }
        }
        if (fm->has_filename) lp_push(&val_front, fm->filename_id);
    }
    for (int d = 0; d < 3 && val_front.n > 0; d++) {
        PrevIdVec vnext = { 0 };
        for (size_t i = 0; i < val_front.n; i++) {
            const PreviewNode *vn = (const PreviewNode *)lp_idmap_lookup(fctx->nodes, &val_front.v[i]);
            if (!vn || !vn->present || vn->scalar_text || vn->nkid == 0) continue;
            for (uint32 k = 0; k < vn->nkid; k++) {
                lp_push(&want, vn->kid[k]);
                lp_push(&vnext, vn->kid[k]);
            }
        }
        preview_fetch_missing(fctx, &want);
        lp_vec_free(&val_front);
        val_front = vnext;
    }
    lp_vec_free(&val_front);
    lp_vec_free(&want);
}

typedef struct {
    PreviewFetchCtx *fctx;
    lp_idmap        *file_meta;
    lp_id            stack[PREVIEW_MAX_DEPTH + 4];
    int              sp;
} PreviewRenderCtx;

static bool render_preview(PreviewRenderCtx *rc, const lp_id *id, int depth,
                           int max_chars, bool allow_suffix, StringInfo out);

static bool render_file_path(PreviewRenderCtx *rc, const PreviewFileMeta *fm,
                             int depth, int max_chars, StringInfo out)
{
    if (!fm || !fm->resolved) return false;
    if (fm->has_pathname) {
        if (fm->seg_pathname) {
            const PreviewNode *pp = (const PreviewNode *)lp_idmap_lookup(rc->fctx->nodes, &fm->pathname_id);
            if (pp && pp->present && pp->nkid > 0) {
                StringInfoData sb;
                initStringInfo(&sb);
                bool first = true;
                for (uint32 k = 0; k < pp->nkid; k++) {
                    if (pp->said[k] == LP_SAID_CLAIM || pp->said[k] == LP_SAID_VOICE) continue;
                    StringInfoData seg;
                    initStringInfo(&seg);
                    if (render_preview(rc, &pp->kid[k], depth + 1, max_chars, false, &seg) && seg.len > 0) {
                        if (!first) appendStringInfoChar(&sb, '/');
                        first = false;
                        appendBinaryStringInfo(&sb, seg.data, seg.len);
                    }
                    pfree(seg.data);
                }
                if (sb.len > 0) {
                    int cut = utf8_truncate_chars(sb.data, sb.len, max_chars);
                    appendBinaryStringInfo(out, sb.data, cut);
                    if (cut < sb.len) appendStringInfoString(out, "\xE2\x80\xA6");
                    pfree(sb.data);
                    return true;
                }
                pfree(sb.data);
            }
        }
        StringInfoData pval;
        initStringInfo(&pval);
        if (render_preview(rc, &fm->pathname_id, depth + 1, max_chars, false, &pval) && pval.len > 0) {
            appendBinaryStringInfo(out, pval.data, pval.len);
            pfree(pval.data);
            return true;
        }
        pfree(pval.data);
    }
    if (fm->has_filename) {
        StringInfoData fval;
        initStringInfo(&fval);
        if (render_preview(rc, &fm->filename_id, depth + 1, max_chars, false, &fval) && fval.len > 0) {
            appendBinaryStringInfo(out, fval.data, fval.len);
            pfree(fval.data);
            return true;
        }
        pfree(fval.data);
    }
    return false;
}

static bool render_preview(PreviewRenderCtx *rc, const lp_id *id, int depth,
                           int max_chars, bool allow_suffix, StringInfo out)
{
    CHECK_FOR_INTERRUPTS();
    if (max_chars <= 0) return false;
    if (depth > PREVIEW_MAX_DEPTH) return false;

    /* Cycle guard */
    for (int s = 0; s < rc->sp; s++) {
        if (lp_id_eq(&rc->stack[s], id)) return false;
    }

    /* 1. Tier-0 Unicode codepoint */
    if (rc->fctx->t0) {
        int64_t cp = lp_tier0_codepoint(rc->fctx->t0, id);
        if (cp >= 0) {
            uint8_t u8[4];
            size_t ulen = lp_utf8_put((uint32_t)cp, u8);
            appendBinaryStringInfo(out, (const char *)u8, (int)ulen);
            return true;
        }
    }

    const PreviewNode *pn = (const PreviewNode *)lp_idmap_lookup(rc->fctx->nodes, id);
    if (!pn || !pn->present) {
        /* For child nodes inside an already-verified stored parent (depth > 0),
         * resolve canonical Highway identifiers directly from the mapped ROM
         * without fetching their child physicality paths merely to render them (#61). */
        if (depth > 0 && rc->fctx->hw) {
            const char *const *hparts = NULL;
            size_t nhp = lp_highway_identifier_parts_for_id(rc->fctx->hw, id, &hparts);
            if (nhp == 1 && hparts && hparts[0]) {
                int hlen = (int)strlen(hparts[0]);
                int hchars = utf8_count_chars(hparts[0], hlen);
                if (hchars <= max_chars) {
                    appendBinaryStringInfo(out, hparts[0], hlen);
                } else {
                    int keep = max_chars > 1 ? max_chars - 1 : 1;
                    int cut = utf8_truncate_chars(hparts[0], hlen, keep);
                    appendBinaryStringInfo(out, hparts[0], cut);
                    appendStringInfoString(out, "\xE2\x80\xA6");
                }
                return true;
            }
            if (nhp > 1 && hparts) {
                StringInfoData sb;
                initStringInfo(&sb);
                appendStringInfoChar(&sb, '[');
                for (size_t k = 0; k < nhp; k++) {
                    if (k > 0) appendStringInfoString(&sb, " \xC2\xB7 ");
                    if (hparts[k]) appendStringInfoString(&sb, hparts[k]);
                }
                appendStringInfoChar(&sb, ']');
                int hchars = utf8_count_chars(sb.data, sb.len);
                if (hchars <= max_chars) {
                    appendBinaryStringInfo(out, sb.data, sb.len);
                } else {
                    int cut = utf8_truncate_chars(sb.data, sb.len, max_chars > 2 ? max_chars - 2 : 1);
                    appendBinaryStringInfo(out, sb.data, cut);
                    appendStringInfoString(out, "\xE2\x80\xA6]");
                }
                pfree(sb.data);
                return true;
            }
        }
        return false;
    }

    /* 2. Pre-decoded Tier-1 scalar text */
    if (pn->scalar_text && pn->inline_text) {
        int chars = utf8_count_chars(pn->inline_text, pn->inline_len);
        if (!pn->inline_truncated && chars <= max_chars) {
            appendBinaryStringInfo(out, pn->inline_text, pn->inline_len);
        } else {
            int keep = max_chars > 1 ? max_chars - 1 : 1;
            int cut = utf8_truncate_chars(pn->inline_text, pn->inline_len, keep);
            appendBinaryStringInfo(out, pn->inline_text, cut);
            appendStringInfoString(out, "\xE2\x80\xA6");
        }
        return true;
    }

    rc->stack[rc->sp++] = *id;
    bool ok = false;

    /* 3. File pathname / filename metadata */
    const PreviewFileMeta *fm = (const PreviewFileMeta *)lp_idmap_lookup(rc->file_meta, id);
    if (fm && fm->resolved) {
        ok = render_file_path(rc, fm, depth, max_chars, out);
        if (ok) { rc->sp--; return true; }
    }

    /* 4. Non-file metadata trunk (witness / source trunk): realize metadata header child */
    if (pn->has_meta && pn->meta_idx >= 0 && (uint32)pn->meta_idx < pn->nkid) {
        ok = render_preview(rc, &pn->kid[pn->meta_idx], depth + 1, max_chars, false, out);
        if (ok) { rc->sp--; return true; }
    }

    if (pn->nkid == 0) {
        rc->sp--;
        return false;
    }

    /* Check if this node is a collection of files / trunks / opaque containers
     * (e.g. a corpus directory holding [deprecated.tsv, entities.jsonl, ...]). */
    bool child0_opaque = false;
    if (!pn->is_claim && !pn->is_tuple && pn->nkid >= 1) {
        const PreviewNode *c0 = (const PreviewNode *)lp_idmap_lookup(rc->fctx->nodes, &pn->kid[0]);
        const PreviewFileMeta *c0m = (const PreviewFileMeta *)lp_idmap_lookup(rc->file_meta, &pn->kid[0]);
        if ((c0m && c0m->resolved) || (c0 && preview_is_large_or_opaque(c0)))
            child0_opaque = true;
    }

    /* 5. Container / Collection / Large Record / LP_SAID_HOLDS block */
    if (pn->has_holds || pn->has_rec_said || pn->has_claim_said ||
        (pn->is_record && pn->total_len > 4) || child0_opaque) {
        /* Collect up to 2 non-metadata representative children */
        uint32 reps[2];
        int nrep = 0;
        bool is_collection = child0_opaque && !pn->has_holds && !pn->has_rec_said && !pn->has_claim_said;
        int want_reps = is_collection ? 2 : 1;
        for (uint32 k = 0; k < pn->nkid && nrep < want_reps; k++) {
            if (pn->said[k] == LP_SAID_METADATA) continue;
            reps[nrep++] = k;
        }
        if (nrep > 0) {
            /* Reserve room for " (+N)" suffix when allow_suffix is active */
            uint64 shown = (uint64)nrep;
            uint64 rem = pn->total_len > shown ? (pn->total_len - shown) : 0;
            char suffix[32] = "";
            int suffix_chars = 0;
            if (allow_suffix && rem > 0) {
                char num[24];
                format_u64_commas(rem, num, sizeof(num));
                snprintf(suffix, sizeof(suffix), " (+%s)", num);
                suffix_chars = (int)strlen(suffix);
            }
            int body_budget = max_chars - suffix_chars;
            if (body_budget < 12) body_budget = max_chars;

            StringInfoData body;
            initStringInfo(&body);
            int actually_shown = 0;
            for (int r = 0; r < nrep; r++) {
                int used = utf8_count_chars(body.data, body.len);
                int left = body_budget - used - (actually_shown > 0 ? 2 : 0);
                if (left < 10 && actually_shown > 0) break;
                StringInfoData item;
                initStringInfo(&item);
                if (render_preview(rc, &pn->kid[reps[r]], depth + 1, left > 0 ? left : body_budget, false, &item) &&
                    item.len > 0) {
                    if (actually_shown > 0) appendStringInfoString(&body, ", ");
                    appendBinaryStringInfo(&body, item.data, item.len);
                    actually_shown++;
                }
                pfree(item.data);
            }
            if (body.len > 0) {
                /* Recompute suffix if only 1 of 2 collection items fit */
                if (allow_suffix && pn->total_len > (uint64)actually_shown) {
                    char num[24];
                    format_u64_commas(pn->total_len - (uint64)actually_shown, num, sizeof(num));
                    snprintf(suffix, sizeof(suffix), " (+%s)", num);
                    suffix_chars = (int)strlen(suffix);
                    int bmax = max_chars - suffix_chars;
                    if (bmax >= 12 && utf8_count_chars(body.data, body.len) > bmax) {
                        int cut = utf8_truncate_chars(body.data, body.len, bmax - 1);
                        body.len = cut;
                        body.data[cut] = '\0';
                        appendStringInfoString(&body, "\xE2\x80\xA6");
                    }
                    appendBinaryStringInfo(out, body.data, body.len);
                    appendStringInfoString(out, suffix);
                } else {
                    appendBinaryStringInfo(out, body.data, body.len);
                }
                ok = true;
            }
            pfree(body.data);
        }
        rc->sp--;
        return ok;
    }

    /* 6. Small tuple or claim -> "[a · b · c]" */
    if ((pn->is_tuple || pn->is_claim) && pn->total_len <= 16) {
        StringInfoData sb;
        initStringInfo(&sb);
        appendStringInfoChar(&sb, '[');
        bool any = false;
        int inner_budget = max_chars > 4 ? max_chars - 2 : max_chars;
        for (uint32 k = 0; k < pn->nkid; k++) {
            int used = utf8_count_chars(sb.data, sb.len);
            int left = inner_budget - used - (any ? 3 : 0);
            if (left < 6) {
                if (any) appendStringInfoString(&sb, " \xC2\xB7 \xE2\x80\xA6");
                break;
            }
            StringInfoData part;
            initStringInfo(&part);
            if (render_preview(rc, &pn->kid[k], depth + 1, left, true, &part) && part.len > 0) {
                if (any) appendStringInfoString(&sb, " \xC2\xB7 ");
                appendBinaryStringInfo(&sb, part.data, part.len);
                if (pn->run[k] > 1) appendStringInfo(&sb, " \xC3\x97 %u", pn->run[k]);
                any = true;
            }
            pfree(part.data);
        }
        if (any) {
            appendStringInfoChar(&sb, ']');
            int chars = utf8_count_chars(sb.data, sb.len);
            if (chars <= max_chars) {
                appendBinaryStringInfo(out, sb.data, sb.len);
            } else {
                int cut = utf8_truncate_chars(sb.data, sb.len, max_chars > 2 ? max_chars - 2 : 1);
                appendBinaryStringInfo(out, sb.data, cut);
                appendStringInfoString(out, "\xE2\x80\xA6]");
            }
            ok = true;
        }
        pfree(sb.data);
        rc->sp--;
        return ok;
    }

    /* 7. Plain text / phrase / bounded leading prefix of a long document */
    {
        StringInfoData sb;
        initStringInfo(&sb);
        uint32 max_k = pn->nkid < PREVIEW_TEXT_CAP ? pn->nkid : PREVIEW_TEXT_CAP;
        bool truncated = (pn->raw_n > pn->nkid) || (pn->nkid > max_k);
        bool overflow = false;
        int limit_chars = max_chars;
        for (uint32 k = 0; k < max_k; k++) {
            int used = utf8_count_chars(sb.data, sb.len);
            if (used >= limit_chars) { truncated = true; break; }
            int left = limit_chars - used;
            StringInfoData part;
            initStringInfo(&part);
            if (render_preview(rc, &pn->kid[k], depth + 1, left + 1, false, &part) && part.len > 0) {
                for (uint32 r = 0; r < pn->run[k]; r++) {
                    appendBinaryStringInfo(&sb, part.data, part.len);
                    if (utf8_count_chars(sb.data, sb.len) > limit_chars) {
                        truncated = true;
                        overflow = true;
                        break;
                    }
                }
            }
            pfree(part.data);
            if (overflow) break;
        }
        if (sb.len > 0) {
            int chars = utf8_count_chars(sb.data, sb.len);
            if (truncated || chars > max_chars) {
                int keep = max_chars > 1 ? max_chars - 1 : 1;
                int cut = utf8_truncate_chars(sb.data, sb.len, keep);
                appendBinaryStringInfo(out, sb.data, cut);
                appendStringInfoString(out, "\xE2\x80\xA6");
            } else {
                appendBinaryStringInfo(out, sb.data, sb.len);
            }
            ok = true;
        }
        pfree(sb.data);
    }

    rc->sp--;
    return ok;
}

void lp_pg_preview_labels_map(const lp_id *ids, size_t count, int32 max_chars,
                              MemoryContext ctx, lp_idmap *out_map)
{
    if (!count || !out_map) return;
    if (max_chars < 16) max_chars = 16;

    MemoryContext keep = AllocSetContextCreate(CurrentMemoryContext, "lp_pg_preview_labels_map", ALLOCSET_DEFAULT_SIZES);
    lp_idmap *nodes = lp_idmap_sized(sizeof(PreviewNode));
    lp_idmap *file_meta = lp_idmap_sized(sizeof(PreviewFileMeta));

    PG_TRY();
    {
        PreviewFetchCtx fctx = {
            .nodes = nodes,
            .ctx = keep,
            .tuple_mask = lp_pg_kind_mask(LP_KIND_TUPLE),
            .file_mask = lp_pg_kind_mask(LP_KIND_FILE),
            .record_mask = lp_pg_kind_mask(LP_KIND_RECORD),
            .claim_mask = lp_pg_kind_mask(LP_KIND_CLAIM),
            .max_chars = max_chars,
            .t0 = lp_pg_tier0(),
            .hw = lp_pg_highway(),
        };

        lp_text *tx = lp_pg_text_context();
        lp_id k_pathname = { 0 }, k_filename = { 0 }, k_packaging = { 0 };
        lp_text_id(tx, "pathname", 8, &k_pathname);
        lp_text_id(tx, "filename", 8, &k_filename);
        lp_text_id(tx, "packaging", 9, &k_packaging);

        /* Deduplicate unmapped inputs */
        PrevIdVec frontier = { 0 };
        for (size_t i = 0; i < count; i++) {
            if (lp_idmap_find(out_map, &ids[i]) < 0)
                lp_push(&frontier, ids[i]);
        }
        size_t nroot = lp_ids_unique(frontier.v, frontier.n);
        frontier.n = nroot;

        /* Bounded level-by-level frontier fetch (at most PREVIEW_MAX_DEPTH rounds) */
        PrevIdVec want = { 0 };
        for (size_t i = 0; i < frontier.n; i++) lp_push(&want, frontier.v[i]);
        preview_fetch_missing(&fctx, &want);

        PrevIdVec meta_candidates = { 0 };
        for (int depth = 0; depth < PREVIEW_MAX_DEPTH && frontier.n > 0; depth++) {
            CHECK_FOR_INTERRUPTS();
            /* Resolve any file metadata headers found at this level */
            meta_candidates.n = 0;
            for (size_t i = 0; i < frontier.n; i++) {
                const PreviewNode *pn = (const PreviewNode *)lp_idmap_lookup(nodes, &frontier.v[i]);
                if (pn && pn->present && (pn->is_file || pn->has_meta) &&
                    lp_idmap_find(file_meta, &frontier.v[i]) < 0)
                    lp_push(&meta_candidates, frontier.v[i]);
            }
            if (meta_candidates.n > 0)
                preview_resolve_file_headers(&fctx, file_meta, &k_pathname, &k_filename, &k_packaging,
                                             meta_candidates.v, meta_candidates.n);

            PrevIdVec next = { 0 };
            for (size_t i = 0; i < frontier.n; i++) {
                const PreviewNode *pn = (const PreviewNode *)lp_idmap_lookup(nodes, &frontier.v[i]);
                if (!pn || !pn->present || pn->scalar_text || pn->nkid == 0) continue;
                const PreviewFileMeta *fm = (const PreviewFileMeta *)lp_idmap_lookup(file_meta, &frontier.v[i]);
                if (fm && fm->resolved) continue;

                if (pn->has_meta && pn->meta_idx >= 0 && (uint32)pn->meta_idx < pn->nkid) {
                    lp_push(&next, pn->kid[pn->meta_idx]);
                    continue;
                }
                if (pn->has_holds || pn->has_rec_said || pn->has_claim_said ||
                    (pn->is_record && pn->total_len > 4)) {
                    int pushed = 0;
                    for (uint32 k = 0; k < pn->nkid && pushed < 2; k++) {
                        if (pn->said[k] == LP_SAID_METADATA) continue;
                        lp_push(&next, pn->kid[k]);
                        pushed++;
                    }
                    continue;
                }
                uint32 lim = pn->nkid;
                if (pn->total_len > 64 && lim > PREVIEW_TEXT_CAP) lim = PREVIEW_TEXT_CAP;
                for (uint32 k = 0; k < lim; k++) lp_push(&next, pn->kid[k]);
            }

            if (next.n == 0) { lp_vec_free(&next); break; }
            size_t nu = lp_ids_unique(next.v, next.n);
            next.n = nu;

            PrevIdVec unfetched = { 0 };
            for (size_t i = 0; i < next.n; i++) {
                if (fctx.t0 && lp_tier0_codepoint(fctx.t0, &next.v[i]) >= 0) continue;
                if (fctx.hw && lp_highway_identifier_parts_for_id(fctx.hw, &next.v[i], NULL) > 0) continue;
                if (lp_idmap_find(nodes, &next.v[i]) >= 0) continue;
                lp_push(&unfetched, next.v[i]);
            }
            if (unfetched.n == 0) {
                lp_vec_free(&unfetched);
                lp_vec_free(&next);
                break;
            }
            for (size_t i = 0; i < unfetched.n; i++) lp_push(&want, unfetched.v[i]);
            preview_fetch_missing(&fctx, &want);
            lp_vec_free(&frontier);
            frontier = unfetched;
            lp_vec_free(&next);
        }

        /* Resolve any file metadata headers on the final fetched layer */
        if (frontier.n > 0) {
            meta_candidates.n = 0;
            for (size_t i = 0; i < frontier.n; i++) {
                const PreviewNode *pn = (const PreviewNode *)lp_idmap_lookup(nodes, &frontier.v[i]);
                if (pn && pn->present && (pn->is_file || pn->has_meta) &&
                    lp_idmap_find(file_meta, &frontier.v[i]) < 0)
                    lp_push(&meta_candidates, frontier.v[i]);
            }
            if (meta_candidates.n > 0)
                preview_resolve_file_headers(&fctx, file_meta, &k_pathname, &k_filename, &k_packaging,
                                             meta_candidates.v, meta_candidates.n);
        }

        lp_vec_free(&meta_candidates);
        lp_vec_free(&frontier);
        lp_vec_free(&want);

        PreviewRenderCtx rc = { .fctx = &fctx, .file_meta = file_meta, .sp = 0 };
        for (size_t i = 0; i < count; i++) {
            bool fresh = false;
            PgLabelEntry *ent = (PgLabelEntry *)lp_idmap_get(out_map, &ids[i], &fresh);
            if (!fresh) continue;

            StringInfoData out;
            initStringInfo(&out);
            rc.sp = 0;
            bool ok = render_preview(&rc, &ids[i], 0, max_chars, true, &out);
            if (ok && out.len > 0) {
                char *copy = (char *)MemoryContextAlloc(ctx, (Size)out.len + 1);
                memcpy(copy, out.data, (Size)out.len);
                copy[out.len] = '\0';
                ent->text = copy;
                ent->len = out.len;
                ent->is_hex = false;
            } else {
                const PreviewNode *pn = (const PreviewNode *)lp_idmap_lookup(nodes, &ids[i]);
                if (pn && pn->present && pn->total_len > 0) {
                    char num[24], desc[48];
                    format_u64_commas(pn->total_len, num, sizeof(num));
                    int dlen = snprintf(desc, sizeof(desc), "%s parts", num);
                    char *copy = (char *)MemoryContextAlloc(ctx, (Size)dlen + 1);
                    memcpy(copy, desc, (Size)dlen + 1);
                    ent->text = copy;
                    ent->len = dlen;
                    ent->is_hex = false;
                } else {
                    ent->text = NULL;
                    ent->len = 0;
                    ent->is_hex = true;
                }
            }
            pfree(out.data);
        }
    }
    PG_FINALLY();
    {
        lp_idmap_free(file_meta);
        lp_idmap_free(nodes);
        MemoryContextDelete(keep);
    }
    PG_END_TRY();
}

PG_FUNCTION_INFO_V1(laplace_preview_labels);
Datum laplace_preview_labels(PG_FUNCTION_ARGS)
{
    if (PG_ARGISNULL(0)) PG_RETURN_ARRAYTYPE_P(construct_empty_array(TEXTOID));
    ArrayType *arr = PG_GETARG_ARRAYTYPE_P(0);
    if (ARR_NDIM(arr) > 1)
        ereport(ERROR, (errcode(ERRCODE_ARRAY_SUBSCRIPT_ERROR),
                        errmsg("laplace_preview_labels: expected 1-D bytea[]")));
    int32 max_chars = (PG_NARGS() > 1 && !PG_ARGISNULL(1)) ? PG_GETARG_INT32(1) : 128;
    if (max_chars < 16)
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_preview_labels: max_chars must be at least 16 (got %d)", max_chars)));

    Datum *elems = NULL;
    bool *nulls = NULL;
    int count = 0;
    deconstruct_array(arr, BYTEAOID, -1, false, TYPALIGN_INT, &elems, &nulls, &count);
    if (count <= 0) {
        if (elems) pfree(elems);
        if (nulls) pfree(nulls);
        PG_RETURN_ARRAYTYPE_P(construct_empty_array(TEXTOID));
    }

    lp_id *ids = palloc0(sizeof(lp_id) * (Size)count);
    bool *valid = palloc0(sizeof(bool) * (Size)count);
    lp_vec(lp_id) req = { 0 };
    for (int i = 0; i < count; i++) {
        if (nulls[i]) continue;
        bytea *b = DatumGetByteaPP(elems[i]);
        if (VARSIZE_ANY_EXHDR(b) != sizeof(lp_id))
            ereport(ERROR, (errcode(ERRCODE_INVALID_BINARY_REPRESENTATION),
                            errmsg("a blake3 ID is 16 bytes (got %zu)", (size_t)VARSIZE_ANY_EXHDR(b))));
        memcpy(ids[i].b, VARDATA_ANY(b), sizeof(lp_id));
        valid[i] = true;
        lp_push(&req, ids[i]);
    }

    MemoryContext keep = AllocSetContextCreate(CurrentMemoryContext, "laplace_preview_labels", ALLOCSET_DEFAULT_SIZES);
    lp_idmap *lmap = lp_idmap_sized(sizeof(PgLabelEntry));
    Datum *out_elems = palloc0(sizeof(Datum) * (Size)count);
    bool *out_nulls = palloc0(sizeof(bool) * (Size)count);

    PG_TRY();
    {
        if (req.n > 0)
            lp_pg_preview_labels_map(req.v, req.n, max_chars, keep, lmap);

        for (int i = 0; i < count; i++) {
            if (!valid[i]) {
                out_nulls[i] = true;
                continue;
            }
            const PgLabelEntry *ent = (const PgLabelEntry *)lp_idmap_lookup(lmap, &ids[i]);
            if (!ent || ent->is_hex || !ent->text || ent->len <= 0) {
                out_nulls[i] = true;
            } else {
                out_elems[i] = PointerGetDatum(cstring_to_text_with_len(ent->text, ent->len));
                out_nulls[i] = false;
            }
        }
    }
    PG_FINALLY();
    {
        lp_vec_free(&req);
        lp_idmap_free(lmap);
        MemoryContextDelete(keep);
    }
    PG_END_TRY();

    int dims[1] = { count }, lbs[1] = { 1 };
    ArrayType *res = construct_md_array(out_elems, out_nulls, 1, dims, lbs, TEXTOID, -1, false, TYPALIGN_INT);
    pfree(ids); pfree(valid); pfree(out_elems); pfree(out_nulls);
    pfree(elems); pfree(nulls);
    PG_RETURN_ARRAYTYPE_P(res);
}
