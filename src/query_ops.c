/* Zero-SPI Native C query, trace, roster, and prompt-language operators retiring
 * remaining inline SQL CTE pyramids across Laplace.Data, Laplace.Endpoints, and Laplace.Mcp:
 *   - laplace_converse_intent: governed conversational recall shapes (define, describe,
 *     what_is, is_a, related, reason, walk, walk_beam, band_facts, astar, complete, session)
 *   - laplace_walk_trace:      best-first rated beam walk with full chain + claim trace
 *   - laplace_forward_trace:   route + emit forward trace inspection
 *   - laplace_source_roster:   witness trunk contained claim roster
 *   - laplace_prompt_languages: UAX #29 prompt word -> witnessed ISO language tally
 */
#include "pg_core.h"
#include "geo.h"
#include "catalog/pg_type.h"
#include "lib/stringinfo.h"
#include "utils/builtins.h"
#include <ctype.h>
#include <math.h>
#include <string.h>

static const char *const Q_DEF_RELS[] = {
    "definition",
    "definition of the synset",
    "standard definition of the synset in the ILI",
    "English definition",
    "synset gloss",
    "skos:definition"
};

static const char *const Q_HYP_RELS[] = {
    "hypernym",
    "instance_hypernym",
    "subclass of",
    "instance of",
    "IS_A"
};

static const char *const Q_REASON_RELS[] = {
    "hypernym",
    "hyponym",
    "instance_hypernym",
    "instance_hyponym",
    "subclass of",
    "instance of",
    "IS_A",
    "synonym",
    "antonym",
    "similar",
    "also"
};

static const char *const Q_SENSE_RELS[] = {
    "lexical sense",
    "sense",
    "reference"
};

static const char *const Q_META_RELS[] = {
    "upos", "xpos", "lexfile", "deprel",
    "part of speech", "part_of_speech", "part of speech annotation",
    "grammatical property category", "variety of language",
    "HAS_SENSE_FREQUENCY", "HAS SENSE FREQUENCY", "sense_key", "sense key", "I hold",
    "pronunciation", "pronunciation of a form", "identifies",
    "syntactic behaviour", "type", "identifier vocabulary", "CLDR short name of sequence"
};

static inline double q_conf(double rating, double deviation)
{
    lp_rating r = { rating, deviation, LP_GLICKO_VOLATILITY };
    return lp_confidence(&r, 2.0);
}

static bool q_is_meta_rel(const char *s, int len)
{
    if (!s || len <= 0) return true;
    if (len >= 21 && pg_strncasecmp(s, "type of pointer that ", 21) == 0) return true;
    for (size_t i = 0; i < lengthof(Q_META_RELS); i++) {
        size_t mlen = strlen(Q_META_RELS[i]);
        if ((size_t)len == mlen && pg_strncasecmp(s, Q_META_RELS[i], mlen) == 0)
            return true;
    }
    return false;
}

static lp_id *q_parse_bytea_ids(ArrayType *arr, int *out_n, const char *fn)
{
    if (ARR_NDIM(arr) > 1)
        ereport(ERROR, (errcode(ERRCODE_ARRAY_SUBSCRIPT_ERROR),
                        errmsg("%s: expected 1-D bytea[]", fn)));
    Datum *elems = NULL; bool *nulls = NULL; int n = 0;
    deconstruct_array(arr, BYTEAOID, -1, false, TYPALIGN_INT, &elems, &nulls, &n);
    if (n <= 0) {
        if (elems) pfree(elems);
        if (nulls) pfree(nulls);
        *out_n = 0;
        return NULL;
    }
    lp_id *ids = (lp_id *)palloc(sizeof(lp_id) * (Size)n);
    int kept = 0;
    for (int i = 0; i < n; i++) {
        if (nulls[i]) continue;
        bytea *b = DatumGetByteaPP(elems[i]);
        if (VARSIZE_ANY_EXHDR(b) != sizeof(lp_id))
            ereport(ERROR, (errcode(ERRCODE_INVALID_BINARY_REPRESENTATION),
                            errmsg("%s: ID must be 16 bytes", fn)));
        memcpy(ids[kept++].b, VARDATA_ANY(b), sizeof(lp_id));
    }
    pfree(elems); pfree(nulls);
    *out_n = kept;
    return ids;
}

static int q_text_ids_from_names(const char *const *names, size_t count, lp_id *out)
{
    lp_text *tx = lp_pg_text_context();
    int n = 0;
    if (!tx) return 0;
    for (size_t i = 0; i < count; i++) {
        if (lp_text_id(tx, names[i], strlen(names[i]), &out[n]))
            n++;
    }
    return (int)lp_ids_unique(out, (size_t)n);
}

static bool q_hex_to_id(const char *hex, int len, lp_id *out)
{
    if (!hex || len != 32) return false;
    for (int i = 0; i < 16; i++) {
        int hi = -1, lo = -1;
        char c1 = hex[2 * i], c2 = hex[2 * i + 1];
        if (c1 >= '0' && c1 <= '9') hi = c1 - '0';
        else if (c1 >= 'a' && c1 <= 'f') hi = 10 + (c1 - 'a');
        else if (c1 >= 'A' && c1 <= 'F') hi = 10 + (c1 - 'A');
        if (c2 >= '0' && c2 <= '9') lo = c2 - '0';
        else if (c2 >= 'a' && c2 <= 'f') lo = 10 + (c2 - 'a');
        else if (c2 >= 'A' && c2 <= 'F') lo = 10 + (c2 - 'A');
        if (hi < 0 || lo < 0) return false;
        out->b[i] = (uint8_t)((hi << 4) | lo);
    }
    return true;
}

typedef struct {
    lp_id p0, p1, p2;
    int nparts;
} QPath3;

typedef lp_vec(lp_id) QIdVec;

static void q_expand_seq_visit(const lp_id *id, Datum path, Datum mask, void *ctx)
{
    (void)id; (void)mask;
    QIdVec *dst = (QIdVec *)ctx;
    if (!path) return;
    Geo g = geo_of(path);
    size_t pl = lp_path_len(g.p);
    if (pl == 0 || pl > 2048) return;
    lp_id *tmp = (lp_id *)palloc(sizeof(lp_id) * pl);
    size_t got = lp_path_expand(g.p, tmp, pl);
    for (size_t k = 0; k < got; k++) lp_push(dst, tmp[k]);
    pfree(tmp);
}

static void q_path3_visit(const lp_id *id, Datum path, Datum mask, void *ctx)
{
    (void)mask;
    lp_idmap *m = (lp_idmap *)ctx;
    if (!path) return;
    Geo g = geo_of(path);
    lp_id pts[16];
    size_t np = lp_path_expand(g.p, pts, 16);
    if (np == 0 || np > 16) return;
    QPath3 *e = (QPath3 *)lp_idmap_get(m, id, NULL);
    e->nparts = (int)np;
    e->p0 = pts[0];
    e->p1 = np >= 2 ? pts[1] : pts[0];
    e->p2 = pts[np - 1];
}

typedef struct {
    lp_id claim;
    lp_id subj, rel, obj;
    int nparts;
    double rating, deviation, volatility, conf;
    int64 matches;
    int src_idx;
} QClaimRow;
typedef lp_vec(QClaimRow) QClaimVec;

typedef struct {
    QClaimVec rows;
    lp_id id_member;
} QClaimCollect;

static void q_claim_hit(const PgClaimHit *hit, void *ctx)
{
    QClaimCollect *c = (QClaimCollect *)ctx;
    if (!hit->path) return;
    Geo g = geo_of(hit->path);
    lp_id pts[32];
    size_t np = lp_path_expand(g.p, pts, 32);
    if (np < 2 || np > 32) return;
    QClaimRow r = {
        .claim = hit->entity,
        .subj = pts[0],
        .rel = (np >= 3) ? pts[1] : c->id_member,
        .obj = pts[np - 1],
        .nparts = (int)np,
        .rating = hit->rating,
        .deviation = hit->deviation,
        .volatility = hit->volatility,
        .conf = q_conf(hit->rating, hit->deviation),
        .matches = hit->matches > 0 ? hit->matches : 1,
        .src_idx = (int)hit->i - 1
    };
    lp_push(&c->rows, r);
}

/* Expand ISO 639 equivalents for a language code into out_set */
static void q_expand_lang_codes(const char *lang, int lang_len, lp_idmap *out_set)
{
    lp_text *tx = lp_pg_text_context();
    lp_id lid;
    if (!tx || lang_len <= 0 || !lp_text_id(tx, lang, (size_t)lang_len, &lid)) return;
    lp_idmap_put(out_set, &lid, NULL);

    const char *const iso_names[] = { "Part1", "Part2b", "Part2t", "Equivalent 639-1 identifier" };
    lp_id iso_rels[4];
    int niso = q_text_ids_from_names(iso_names, lengthof(iso_names), iso_rels);
    if (niso <= 0) return;

    QClaimCollect col = { { 0 }, { { 0 } } };
    lp_text_id(tx, "member", 6, &col.id_member);
    lp_pg_claims_each_direct(&lid, 1, 16, lp_pg_kind_mask("claim"),
                             NULL, 0, 3, iso_rels, niso, 3, NULL, 0, q_claim_hit, &col);
    for (size_t i = 0; i < col.rows.n; i++) {
        lp_id other = lp_id_eq(&col.rows.v[i].subj, &lid) ? col.rows.v[i].obj : col.rows.v[i].subj;
        lp_idmap_put(out_set, &other, NULL);
    }
    lp_vec_free(&col.rows);
}

/* Expand topic into [topic, senses..., ili_synsets...], optionally filtered by lang_set */
static void q_expand_lexical_seeds(const lp_id *topic, const lp_idmap *lang_set,
                                   size_t max_seeds, lp_idmap *out_seeds)
{
    lp_idmap_put(out_seeds, topic, NULL);
    lp_id sense_rels[3];
    int nsense = q_text_ids_from_names(Q_SENSE_RELS, lengthof(Q_SENSE_RELS), sense_rels);
    if (nsense <= 0) return;

    QClaimCollect col = { { 0 }, { { 0 } } };
    lp_text_id(lp_pg_text_context(), "member", 6, &col.id_member);
    lp_pg_claims_each_direct(topic, 1, 32, lp_pg_kind_mask("claim"),
                             NULL, 0, 1, sense_rels, nsense, 3, NULL, 0, q_claim_hit, &col);
    if (col.rows.n == 0) return;

    lp_idmap *pmap = lp_idmap_sized(sizeof(QPath3));
    lp_vec(lp_id) sids = { 0 };
    for (size_t i = 0; i < col.rows.n; i++) lp_push(&sids, col.rows.v[i].obj);
    lp_pg_lookup_paths(sids.v, sids.n, false, q_path3_visit, pmap);

    lp_vec(lp_id) kept_senses = { 0 };
    for (size_t i = 0; i < sids.n && lp_idmap_count(out_seeds) < max_seeds; i++) {
        const QPath3 *sp = (const QPath3 *)lp_idmap_lookup(pmap, &sids.v[i]);
        if (lang_set && lp_idmap_count(lang_set) > 0) {
            if (!sp || sp->nparts < 2 || lp_idmap_find((lp_idmap *)lang_set, &sp->p1) < 0)
                continue;
        }
        lp_idmap_put(out_seeds, &sids.v[i], NULL);
        lp_push(&kept_senses, sids.v[i]);
        if (sp && sp->nparts >= 3 && lp_idmap_count(out_seeds) < max_seeds)
            lp_idmap_put(out_seeds, &sp->p2, NULL);
    }

    if (kept_senses.n > 0 && lp_idmap_count(out_seeds) < max_seeds) {
        lp_id id_ref;
        if (lp_text_id(lp_pg_text_context(), "reference", 9, &id_ref)) {
            QClaimCollect rcol = { { 0 }, col.id_member };
            lp_pg_claims_each_direct(kept_senses.v, (int)kept_senses.n, 4, lp_pg_kind_mask("claim"),
                                     NULL, 0, 1, &id_ref, 1, 3, NULL, 0, q_claim_hit, &rcol);
            for (size_t i = 0; i < rcol.rows.n && lp_idmap_count(out_seeds) < max_seeds; i++)
                lp_idmap_put(out_seeds, &rcol.rows.v[i].obj, NULL);
            lp_vec_free(&rcol.rows);
        }
    }

    lp_vec_free(&kept_senses);
    lp_vec_free(&sids);
    lp_idmap_free(pmap);
    lp_vec_free(&col.rows);
}

/* Compute context boost map (entity -> hit count) from context_ids */
static void q_build_context_boost(const lp_id *ctx_ids, int n_ctx, lp_idmap *boost_map)
{
    if (!ctx_ids || n_ctx <= 0) return;
    QClaimCollect col = { { 0 }, { { 0 } } };
    lp_text_id(lp_pg_text_context(), "member", 6, &col.id_member);
    lp_pg_claims_each_direct(ctx_ids, n_ctx, 32, lp_pg_kind_mask("claim"),
                             NULL, 0, 0, NULL, 0, 0, NULL, 0, q_claim_hit, &col);
    for (int i = 0; i < n_ctx; i++)
        (*(double *)lp_idmap_get(boost_map, &ctx_ids[i], NULL)) += 1.0;
    for (size_t i = 0; i < col.rows.n; i++) {
        (*(double *)lp_idmap_get(boost_map, &col.rows.v[i].subj, NULL)) += 1.0;
        (*(double *)lp_idmap_get(boost_map, &col.rows.v[i].obj, NULL)) += 1.0;
    }
    lp_vec_free(&col.rows);
}

static double q_ctx_score(lp_idmap *boost_map, const lp_id *id)
{
    if (!boost_map || lp_idmap_count(boost_map) == 0) return 0.0;
    const double *v = (const double *)lp_idmap_lookup(boost_map, id);
    return v ? *v : 0.0;
}

/* Format label with automatic CILI lemma resolution for i[0-9]+ IDs */
static void q_resolve_labels_with_ili(const lp_id *ids, size_t n, const char *lang, int lang_len,
                                      int32 max_text, MemoryContext ctx,
                                      lp_idmap *lmap, lp_idmap *ili_map)
{
    if (n == 0) return;
    lp_pg_realize_labels_map(ids, n, max_text, false, ctx, lmap);
    lp_vec(lp_id) ilis = { 0 };
    for (size_t i = 0; i < n; i++) {
        const PgLabelEntry *le = (const PgLabelEntry *)lp_idmap_lookup(lmap, &ids[i]);
        if (le && !le->is_hex && lp_pg_is_cili_code(le->text, le->len))
            lp_push(&ilis, ids[i]);
    }
    if (ilis.n > 0) {
        size_t u = lp_ids_unique(ilis.v, ilis.n);
        lp_pg_resolve_ili_labels_default(ilis.v, u, lmap, lang, lang_len, max_text, ctx, ili_map);
    }
    lp_vec_free(&ilis);
}

static const char *q_best_label(const lp_id *id, lp_idmap *lmap, lp_idmap *ili_map,
                                char hex_buf[33], int *out_len)
{
    if (ili_map) {
        const PgLabelEntry *ie = (const PgLabelEntry *)lp_idmap_lookup(ili_map, id);
        if (ie && ie->text && ie->len > 0) {
            *out_len = ie->len;
            return ie->text;
        }
    }
    if (lmap) {
        const PgLabelEntry *le = (const PgLabelEntry *)lp_idmap_lookup(lmap, id);
        if (le && le->text && le->len > 0) {
            *out_len = le->len;
            return le->text;
        }
    }
    lp_id_hex(id, hex_buf);
    *out_len = 32;
    return hex_buf;
}

typedef struct {
    char *reply;
    int reply_len;
    double eff_mu;
    int64 witnesses;
    double boost;
    int depth;
    double cost;
} QReplyCand;
typedef lp_vec(QReplyCand) QReplyVec;

static int cmp_qreply_dedup(const void *pa, const void *pb)
{
    const QReplyCand *a = (const QReplyCand *)pa, *b = (const QReplyCand *)pb;
    int m = Min(a->reply_len, b->reply_len);
    int c = m > 0 ? memcmp(a->reply, b->reply, (size_t)m) : 0;
    if (c != 0) return c;
    if (a->reply_len != b->reply_len) return a->reply_len < b->reply_len ? -1 : 1;
    if (a->depth != b->depth) return a->depth < b->depth ? -1 : 1;
    if (a->boost != b->boost) return a->boost > b->boost ? -1 : 1;
    if (a->cost != b->cost) return a->cost < b->cost ? -1 : 1;
    if (a->eff_mu != b->eff_mu) return a->eff_mu > b->eff_mu ? -1 : 1;
    if (a->witnesses != b->witnesses) return a->witnesses > b->witnesses ? -1 : 1;
    return 0;
}

static int cmp_qreply_rank(const void *pa, const void *pb)
{
    const QReplyCand *a = (const QReplyCand *)pa, *b = (const QReplyCand *)pb;
    if (a->depth != b->depth) return a->depth < b->depth ? -1 : 1;
    if (a->boost != b->boost) return a->boost > b->boost ? -1 : 1;
    if (a->cost != b->cost) return a->cost < b->cost ? -1 : 1;
    if (a->eff_mu != b->eff_mu) return a->eff_mu > b->eff_mu ? -1 : 1;
    if (a->witnesses != b->witnesses) return a->witnesses > b->witnesses ? -1 : 1;
    int m = Min(a->reply_len, b->reply_len);
    int c = m > 0 ? memcmp(a->reply, b->reply, (size_t)m) : 0;
    if (c != 0) return c;
    return a->reply_len < b->reply_len ? -1 : (a->reply_len > b->reply_len ? 1 : 0);
}

static void q_emit_dedup_replies(FunctionCallInfo fcinfo, Tuplestorestate *ts, TupleDesc td,
                                 QReplyVec *cands, int32 lim)
{
    if (cands->n == 0 || lim <= 0) return;
    if (cands->n > 1) {
        lp_sort(cands->v, cands->n, sizeof(QReplyCand), cmp_qreply_dedup);
        size_t kept = 0;
        for (size_t i = 0; i < cands->n; i++) {
            if (kept > 0 &&
                cands->v[i].reply_len == cands->v[kept - 1].reply_len &&
                memcmp(cands->v[i].reply, cands->v[kept - 1].reply, (size_t)cands->v[i].reply_len) == 0)
                continue;
            cands->v[kept++] = cands->v[i];
        }
        cands->n = kept;
    }
    if (cands->n > 1)
        lp_sort(cands->v, cands->n, sizeof(QReplyCand), cmp_qreply_rank);

    size_t nout = Min(cands->n, (size_t)lim);
    for (size_t i = 0; i < nout; i++) {
        text *t_rep = cstring_to_text_with_len(cands->v[i].reply, cands->v[i].reply_len);
        Datum v[3] = {
            PointerGetDatum(t_rep),
            Float8GetDatum(cands->v[i].eff_mu),
            Int64GetDatum(cands->v[i].witnesses)
        };
        bool nl[3] = { false, false, false };
        set_put(fcinfo, ts, td, v, nl);
        pfree(t_rep);
    }
}

/* Parse governed band array (1..5) into deduplicated predicate IDs; fail loud on unknown band. */
static lp_id *q_parse_bands_and_rel(ArrayType *bands_arr, const char *rel_str, int rel_len,
                                    const char *fn, int *out_n)
{
    lp_vec(lp_id) pids = { 0 };
    lp_text *tx = lp_pg_text_context();
    if (rel_str && rel_len > 0) {
        lp_id rid;
        if (!tx || !lp_text_id(tx, rel_str, (size_t)rel_len, &rid))
            ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                            errmsg("%s: invalid relation_type", fn)));
        lp_push(&pids, rid);
    }
    if (bands_arr) {
        if (ARR_NDIM(bands_arr) > 1)
            ereport(ERROR, (errcode(ERRCODE_ARRAY_SUBSCRIPT_ERROR),
                            errmsg("%s: bands must be 1-D int4[]", fn)));
        Datum *elems = NULL; bool *nulls = NULL; int nb = 0;
        deconstruct_array(bands_arr, INT4OID, sizeof(int32), true, TYPALIGN_INT, &elems, &nulls, &nb);
        int ngov = 0;
        const PgGovernedBandDef *gov = lp_pg_governed_bands(&ngov);
        for (int i = 0; i < nb; i++) {
            if (nulls[i]) continue;
            int32 b = DatumGetInt32(elems[i]);
            const PgGovernedBandDef *found = NULL;
            for (int g = 0; g < ngov; g++) {
                if (gov[g].band == b) { found = &gov[g]; break; }
            }
            if (!found) {
                if (elems) pfree(elems);
                if (nulls) pfree(nulls);
                ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                                errmsg("%s: unknown relation band %d (valid bands are 1..5)", fn, b)));
            }
            for (int k = 0; k < found->npreds; k++) {
                lp_id pid;
                if (tx && lp_text_id(tx, found->preds[k], strlen(found->preds[k]), &pid))
                    lp_push(&pids, pid);
            }
        }
        if (elems) pfree(elems);
        if (nulls) pfree(nulls);
    }
    if (pids.n == 0) {
        *out_n = 0;
        return NULL;
    }
    size_t u = lp_ids_unique(pids.v, pids.n);
    lp_id *res = (lp_id *)palloc(sizeof(lp_id) * u);
    memcpy(res, pids.v, sizeof(lp_id) * u);
    lp_vec_free(&pids);
    *out_n = (int)u;
    return res;
}

typedef struct {
    lp_id from;
    lp_id claim;
    lp_id rel;
    double rating;
    double deviation;
    int64 matches;
    bool forward_edge;
} QPullMeta;

typedef struct {
    double c[4];
    bool has;
} QCoord4;

static void q_coord_visit(int64 ord, const lp_id *id, int16 tier, Datum coord, int64 hilbert, void *ctx)
{
    (void)ord; (void)tier; (void)hilbert;
    lp_idmap *m = (lp_idmap *)ctx;
    if (!coord) return;
    Geo g = geo_of(coord);
    if (g.p.n < 1) return;
    QCoord4 *qc = (QCoord4 *)lp_idmap_get(m, id, NULL);
    memcpy(qc->c, g.p.v, sizeof(double) * 4);
    qc->has = true;
}

/* Reconstruct chain of nodes [seed .. leaf] and claims [c1 .. ck] from lp_frontier + QPullMeta map */
static int q_reconstruct_chain(const lp_frontier *f, lp_idmap *meta_map, const lp_id *leaf,
                               lp_id *chain_out, lp_id *claims_out, int max_hops,
                               bool *all_forward, double *min_rating, double *min_dev, int64 *last_matches)
{
    lp_id rev_nodes[32];
    lp_id rev_claims[32];
    int n_cl = 0;
    lp_id cur = *leaf;
    bool fwd_ok = true;
    double mr = 1500.0, md = 350.0;
    bool has_r = false;
    int64 lm = 1;

    rev_nodes[0] = cur;
    int n_nd = 1;
    while (n_cl < max_hops && n_cl < 30) {
        const lp_reached *r = lp_frontier_find(f, &cur);
        if (!r || r->hops <= 0) break;
        const QPullMeta *pm = (const QPullMeta *)lp_idmap_lookup(meta_map, &cur);
        if (!pm) break;
        if (!pm->forward_edge) fwd_ok = false;
        if (!has_r) {
            mr = pm->rating; md = pm->deviation; lm = pm->matches > 0 ? pm->matches : 1; has_r = true;
        } else if (pm->rating < mr) {
            mr = pm->rating; md = pm->deviation;
        }
        rev_claims[n_cl++] = pm->claim;
        rev_nodes[n_nd++] = pm->from;
        cur = pm->from;
    }
    for (int i = 0; i < n_nd; i++) chain_out[i] = rev_nodes[n_nd - 1 - i];
    for (int i = 0; i < n_cl; i++) claims_out[i] = rev_claims[n_cl - 1 - i];
    if (all_forward) *all_forward = fwd_ok;
    if (min_rating) *min_rating = mr;
    if (min_dev) *min_dev = md;
    if (last_matches) *last_matches = lm;
    return n_nd;
}

static void q_run_frontier_pull(const lp_id *seeds, int nseeds, const lp_id *goals, int ngoals,
                                int max_hops, int64 fan, int64 max_nodes,
                                const lp_id *middles, int nmiddles, bool require_directed,
                                lp_frontier **out_f, lp_idmap **out_meta,
                                lp_id **out_closed, int64 *out_nclosed)
{
    if (max_hops < 1) max_hops = 1;
    if (max_hops > 16) max_hops = 16;
    if (fan < 1) fan = 1;
    if (max_nodes < 1) max_nodes = 64;

    lp_frontier *f = lp_frontier_new();
    for (int i = 0; i < nseeds; i++)
        lp_frontier_reach(f, &seeds[i], NULL, NULL, 0.0, 0, 0);

    lp_idmap *goal_set = NULL;
    size_t goals_left = 0;
    if (goals && ngoals > 0) {
        goal_set = lp_idmap_new();
        for (int i = 0; i < ngoals; i++) lp_idmap_put(goal_set, &goals[i], NULL);
        goals_left = lp_idmap_count(goal_set);
    }

    lp_idmap *meta = lp_idmap_sized(sizeof(QPullMeta));
    lp_id *closed = (lp_id *)palloc(sizeof(lp_id) * (Size)(max_nodes + 4));
    int64 nclosed = 0;
    lp_mask claim_bits = lp_pg_kind_mask("claim");
    lp_id id_member = { { 0 } };
    lp_text_id(lp_pg_text_context(), "member", 6, &id_member);

    while (nclosed < max_nodes && (!goal_set || goals_left > 0)) {
        CHECK_FOR_INTERRUPTS();
        lp_reached batch[64];
        int nb = 0;
        const lp_reached *x;
        while (nb < 64 && nclosed < max_nodes && (!goal_set || goals_left > 0) && (x = lp_frontier_next(f))) {
            batch[nb++] = *x;
            closed[nclosed++] = x->id;
            if (goal_set && lp_idmap_find(goal_set, &x->id) >= 0 && goals_left > 0)
                goals_left--;
        }
        if (nb == 0) break;

        lp_id exp[64];
        int nexp = 0;
        for (int k = 0; k < nb; k++) {
            if ((int)batch[k].hops < max_hops)
                exp[nexp++] = batch[k].id;
        }
        if (nexp == 0) continue;

        QClaimCollect col = { { 0 }, id_member };
        lp_pg_claims_each_direct(exp, nexp, fan, claim_bits,
                                 NULL, 0, require_directed ? 1 : 3,
                                 middles, nmiddles, 3, NULL, 0, q_claim_hit, &col);
        int64 used[64] = { 0 };
        for (size_t i = 0; i < col.rows.n; i++) {
            const QClaimRow *cr = &col.rows.v[i];
            if (cr->src_idx < 0 || cr->src_idx >= nexp) continue;
            if (used[cr->src_idx] >= fan) continue;
            const lp_reached *at = lp_frontier_find(f, &exp[cr->src_idx]);
            if (!at) continue;
            bool is_fwd = lp_id_eq(&cr->subj, &at->id);
            if (require_directed && !is_fwd) continue;
            lp_id target = is_fwd ? cr->obj : cr->subj;
            if (lp_id_eq(&target, &at->id)) continue;

            used[cr->src_idx]++;
            lp_rating gr = { cr->rating, cr->deviation, cr->volatility };
            double step_cost = lp_cost(&gr, 400.0, 0.25);
            if (lp_frontier_reach(f, &target, &at->id, &cr->claim, at->cost + step_cost, 0, at->hops + 1)) {
                QPullMeta *pm = (QPullMeta *)lp_idmap_get(meta, &target, NULL);
                pm->from = at->id;
                pm->claim = cr->claim;
                pm->rel = cr->rel;
                pm->rating = cr->rating;
                pm->deviation = cr->deviation;
                pm->matches = cr->matches;
                pm->forward_edge = is_fwd;
            }
        }
        lp_vec_free(&col.rows);
    }
    if (goal_set) lp_idmap_free(goal_set);

    *out_f = f;
    *out_meta = meta;
    *out_closed = closed;
    *out_nclosed = nclosed;
}

static char *q_format_chain_string(const lp_id *chain, int n_nodes, lp_idmap *lmap, lp_idmap *ili_map,
                                   MemoryContext ctx, int *out_len)
{
    StringInfoData buf;
    MemoryContext old = MemoryContextSwitchTo(ctx);
    initStringInfo(&buf);
    for (int i = 0; i < n_nodes; i++) {
        if (i > 0) appendStringInfoString(&buf, " -> ");
        char hx[33]; int llen = 0;
        const char *lbl = q_best_label(&chain[i], lmap, ili_map, hx, &llen);
        appendBinaryStringInfo(&buf, lbl, llen);
    }
    MemoryContextSwitchTo(old);
    *out_len = buf.len;
    return buf.data;
}

/* ---------------------------------------------------------------- 1. laplace_converse_intent */

PG_FUNCTION_INFO_V1(laplace_converse_intent);
Datum laplace_converse_intent(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_converse_intent", &td);
    if (PG_ARGISNULL(0))
        ereport(ERROR, (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
                        errmsg("laplace_converse_intent: shape is required")));

    text *t_shape = PG_GETARG_TEXT_PP(0);
    int slen = VARSIZE_ANY_EXHDR(t_shape);
    char shape[32];
    if (slen <= 0 || slen >= (int)sizeof(shape))
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_converse_intent: unknown shape")));
    for (int i = 0; i < slen; i++)
        shape[i] = (char)pg_tolower((unsigned char)VARDATA_ANY(t_shape)[i]);
    shape[slen] = '\0';

    bool has_topic = (PG_NARGS() > 1 && !PG_ARGISNULL(1));
    lp_id topic = { { 0 } };
    if (has_topic) {
        bytea *tb = PG_GETARG_BYTEA_PP(1);
        if (VARSIZE_ANY_EXHDR(tb) != sizeof(lp_id))
            ereport(ERROR, (errcode(ERRCODE_INVALID_BINARY_REPRESENTATION),
                            errmsg("laplace_converse_intent: topic must be 16 bytes")));
        memcpy(topic.b, VARDATA_ANY(tb), sizeof(lp_id));
    }

    bool has_topic2 = (PG_NARGS() > 2 && !PG_ARGISNULL(2));
    lp_id topic2 = { { 0 } };
    if (has_topic2) {
        bytea *tb2 = PG_GETARG_BYTEA_PP(2);
        if (VARSIZE_ANY_EXHDR(tb2) != sizeof(lp_id))
            ereport(ERROR, (errcode(ERRCODE_INVALID_BINARY_REPRESENTATION),
                            errmsg("laplace_converse_intent: topic2 must be 16 bytes")));
        memcpy(topic2.b, VARDATA_ANY(tb2), sizeof(lp_id));
    }

    const char *rel_str = NULL; int rel_len = 0;
    if (PG_NARGS() > 3 && !PG_ARGISNULL(3)) {
        text *rt = PG_GETARG_TEXT_PP(3);
        rel_len = VARSIZE_ANY_EXHDR(rt);
        if (rel_len > 0) rel_str = pnstrdup(VARDATA_ANY(rt), (Size)rel_len);
    }

    ArrayType *bands_arr = (PG_NARGS() > 4 && !PG_ARGISNULL(4)) ? PG_GETARG_ARRAYTYPE_P(4) : NULL;

    const char *lang_str = NULL; int lang_len = 0;
    if (PG_NARGS() > 5 && !PG_ARGISNULL(5)) {
        text *lt = PG_GETARG_TEXT_PP(5);
        lang_len = VARSIZE_ANY_EXHDR(lt);
        if (lang_len > 0) lang_str = pnstrdup(VARDATA_ANY(lt), (Size)lang_len);
    }

    int n_ctx = 0;
    lp_id *ctx_ids = (PG_NARGS() > 6 && !PG_ARGISNULL(6))
                   ? q_parse_bytea_ids(PG_GETARG_ARRAYTYPE_P(6), &n_ctx, "laplace_converse_intent")
                   : NULL;

    int32 depth = (PG_NARGS() > 7 && !PG_ARGISNULL(7)) ? PG_GETARG_INT32(7) : 3;
    int32 breadth = (PG_NARGS() > 8 && !PG_ARGISNULL(8)) ? PG_GETARG_INT32(8) : 8;
    int32 lim = (PG_NARGS() > 9 && !PG_ARGISNULL(9)) ? PG_GETARG_INT32(9) : 40;
    bool directed = (PG_NARGS() > 10 && !PG_ARGISNULL(10)) ? PG_GETARG_BOOL(10) : false;
    bool use_geometry = (PG_NARGS() > 11 && !PG_ARGISNULL(11)) ? PG_GETARG_BOOL(11) : false;

    if (!has_topic && PG_NARGS() > 12 && !PG_ARGISNULL(12)) {
        text *pt = PG_GETARG_TEXT_PP(12);
        if (VARSIZE_ANY_EXHDR(pt) > 0 && lp_pg_resolve_ref_id(pt, &topic))
            has_topic = true;
    }

    /* Validate shape and required parameters before opening work context */
    bool is_define = (strcmp(shape, "define") == 0);
    bool is_describe = (strcmp(shape, "describe") == 0);
    bool is_what_is = (strcmp(shape, "what_is") == 0);
    bool is_is_a = (strcmp(shape, "is_a") == 0);
    bool is_related = (strcmp(shape, "related") == 0);
    bool is_reason = (strcmp(shape, "reason") == 0);
    bool is_walk = (strcmp(shape, "walk") == 0);
    bool is_walk_beam = (strcmp(shape, "walk_beam") == 0);
    bool is_band_facts = (strcmp(shape, "band_facts") == 0);
    bool is_astar = (strcmp(shape, "astar") == 0);
    bool is_complete = (strcmp(shape, "complete") == 0);
    bool is_session = (strcmp(shape, "session") == 0);

    if (!(is_define || is_describe || is_what_is || is_is_a || is_related || is_reason ||
          is_walk || is_walk_beam || is_band_facts || is_astar || is_complete || is_session))
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_converse_intent: unknown shape '%s'", shape)));

    if ((is_is_a || is_reason || is_astar) && !has_topic2)
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_converse_intent: shape '%s' requires topic2", shape)));
    if (is_related && (!rel_str || rel_len <= 0))
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_converse_intent: shape 'related' requires rel_type")));

    int n_band_preds = 0;
    lp_id *band_preds = NULL;
    if (bands_arr || ((is_walk || is_walk_beam) && rel_str))
        band_preds = q_parse_bands_and_rel(bands_arr, (is_walk || is_walk_beam) ? rel_str : NULL,
                                           (is_walk || is_walk_beam) ? rel_len : 0,
                                           "laplace_converse_intent", &n_band_preds);

    if (!has_topic || lim <= 0) {
        if (band_preds) pfree(band_preds);
        if (ctx_ids) pfree(ctx_ids);
        PG_RETURN_NULL();
    }

    MemoryContext qctx = AllocSetContextCreate(CurrentMemoryContext, "laplace_converse_intent", ALLOCSET_DEFAULT_SIZES);
    lp_idmap *lang_set = lp_idmap_new();
    lp_idmap *ctx_boost = lp_idmap_sized(sizeof(double));
    lp_idmap *lmap = lp_idmap_sized(sizeof(PgLabelEntry));
    lp_idmap *ili_map = lp_idmap_sized(sizeof(PgLabelEntry));
    QReplyVec replies = { 0 };

    PG_TRY();
    {
        if (lang_str && lang_len > 0)
            q_expand_lang_codes(lang_str, lang_len, lang_set);
        if (ctx_ids && n_ctx > 0)
            q_build_context_boost(ctx_ids, n_ctx, ctx_boost);

        lp_id id_member = { { 0 } };
        lp_text_id(lp_pg_text_context(), "member", 6, &id_member);
        lp_mask claim_bits = lp_pg_kind_mask("claim");

        if (is_session) {
            QClaimCollect col = { { 0 }, id_member };
            lp_pg_claims_each_direct(&topic, 1, 32, claim_bits, NULL, 0, 0, NULL, 0, 0, NULL, 0, q_claim_hit, &col);
            lp_idmap *req = lp_idmap_new();
            for (size_t i = 0; i < col.rows.n; i++) {
                lp_id peer = lp_id_eq(&col.rows.v[i].subj, &topic) ? col.rows.v[i].obj : col.rows.v[i].subj;
                lp_idmap_put(req, &peer, NULL);
            }
            q_resolve_labels_with_ili(lp_idmap_keys(req), lp_idmap_count(req), lang_str, lang_len, 256, qctx, lmap, ili_map);
            lp_idmap_free(req);

            for (size_t i = 0; i < col.rows.n; i++) {
                const QClaimRow *cr = &col.rows.v[i];
                lp_id peer = lp_id_eq(&cr->subj, &topic) ? cr->obj : cr->subj;
                if (lp_id_eq(&peer, &topic)) continue;
                char hx[33]; int llen = 0;
                const char *lbl = q_best_label(&peer, lmap, ili_map, hx, &llen);
                char *cp = MemoryContextAlloc(qctx, (Size)(llen + 1));
                memcpy(cp, lbl, (Size)llen); cp[llen] = '\0';
                QReplyCand rc = { cp, llen, cr->conf, cr->matches, q_ctx_score(ctx_boost, &peer), 0, 0.0 };
                lp_push(&replies, rc);
            }
            lp_vec_free(&col.rows);
            q_emit_dedup_replies(fcinfo, ts, td, &replies, Min(lim, 24));
        } else if (is_define || is_describe || is_related) {
            lp_id pred_ids[16];
            int npreds = 0;
            if (is_related) {
                if (lp_text_id(lp_pg_text_context(), rel_str, (size_t)rel_len, &pred_ids[0]))
                    npreds = 1;
            } else {
                npreds = q_text_ids_from_names(Q_DEF_RELS, lengthof(Q_DEF_RELS), pred_ids);
            }

            lp_idmap *seeds = lp_idmap_new();
            q_expand_lexical_seeds(&topic, (lang_str && lang_len > 0) ? lang_set : NULL, 24, seeds);

            QClaimCollect dcol = { { 0 }, id_member };
            if (npreds > 0 && lp_idmap_count(seeds) > 0) {
                lp_pg_claims_each_direct(lp_idmap_keys(seeds), (int)lp_idmap_count(seeds), 64, claim_bits,
                                         NULL, 0, 1, pred_ids, npreds, 0,
                                         (is_related && has_topic2) ? &topic2 : NULL,
                                         (is_related && has_topic2) ? 1 : 0,
                                         q_claim_hit, &dcol);
            }

            QClaimCollect xcol = { { 0 }, id_member };
            if (is_describe) {
                lp_pg_claims_each_direct(&topic, 1, 40, claim_bits, NULL, 0, 1, NULL, 0, 0, NULL, 0, q_claim_hit, &xcol);
            }

            lp_idmap *req = lp_idmap_new();
            for (size_t i = 0; i < dcol.rows.n; i++) lp_idmap_put(req, &dcol.rows.v[i].obj, NULL);
            for (size_t i = 0; i < xcol.rows.n; i++) {
                lp_idmap_put(req, &xcol.rows.v[i].rel, NULL);
                lp_idmap_put(req, &xcol.rows.v[i].obj, NULL);
            }
            q_resolve_labels_with_ili(lp_idmap_keys(req), lp_idmap_count(req), lang_str, lang_len, 512, qctx, lmap, ili_map);
            lp_idmap_free(req);

            for (size_t i = 0; i < dcol.rows.n; i++) {
                const QClaimRow *cr = &dcol.rows.v[i];
                if (is_related && has_topic2 && !lp_id_eq(&cr->obj, &topic2)) continue;
                char hx[33]; int olen = 0;
                const char *olbl = q_best_label(&cr->obj, lmap, ili_map, hx, &olen);
                if (olen <= 0) continue;
                char *cp = MemoryContextAlloc(qctx, (Size)(olen + 1));
                memcpy(cp, olbl, (Size)olen); cp[olen] = '\0';
                double bst = (is_describe ? 1.0 : 0.0) + q_ctx_score(ctx_boost, &cr->subj) + q_ctx_score(ctx_boost, &cr->obj);
                QReplyCand rc = { cp, olen, cr->conf, cr->matches, bst, 0, 0.0 };
                lp_push(&replies, rc);
            }

            for (size_t i = 0; i < xcol.rows.n; i++) {
                const QClaimRow *cr = &xcol.rows.v[i];
                char rhx[33], ohx[33]; int rlen = 0, olen = 0;
                const char *rlbl = q_best_label(&cr->rel, lmap, NULL, rhx, &rlen);
                const char *olbl = q_best_label(&cr->obj, lmap, ili_map, ohx, &olen);
                if (cr->nparts >= 3 && q_is_meta_rel(rlbl, rlen)) continue;
                if (olen >= 8 && strncmp(olbl, "I hold \"", 8) == 0) continue;
                StringInfoData sb;
                MemoryContext old = MemoryContextSwitchTo(qctx);
                initStringInfo(&sb);
                if (cr->nparts >= 3) {
                    appendBinaryStringInfo(&sb, rlbl, rlen);
                    appendStringInfoString(&sb, ": ");
                }
                appendBinaryStringInfo(&sb, olbl, olen);
                MemoryContextSwitchTo(old);
                QReplyCand rc = { sb.data, sb.len, cr->conf, cr->matches, q_ctx_score(ctx_boost, &cr->obj), 0, 0.0 };
                lp_push(&replies, rc);
            }

            lp_vec_free(&xcol.rows);
            lp_vec_free(&dcol.rows);
            lp_idmap_free(seeds);
            q_emit_dedup_replies(fcinfo, ts, td, &replies, lim);
        } else if (is_what_is) {
            lp_id hyp_ids[8];
            int nhyp = q_text_ids_from_names(Q_HYP_RELS, lengthof(Q_HYP_RELS), hyp_ids);
            lp_idmap *seeds = lp_idmap_new();
            q_expand_lexical_seeds(&topic, (lang_str && lang_len > 0) ? lang_set : NULL, 16, seeds);

            lp_frontier *f = NULL; lp_idmap *meta = NULL; lp_id *closed = NULL; int64 nclosed = 0;
            q_run_frontier_pull(lp_idmap_keys(seeds), (int)lp_idmap_count(seeds), NULL, 0,
                                3, 24, 96, hyp_ids, nhyp, true, &f, &meta, &closed, &nclosed);

            lp_idmap *req = lp_idmap_new();
            for (int64 i = 0; i < nclosed; i++) lp_idmap_put(req, &closed[i], NULL);
            q_resolve_labels_with_ili(lp_idmap_keys(req), lp_idmap_count(req), lang_str, lang_len, 256, qctx, lmap, ili_map);
            lp_idmap_free(req);

            for (int64 i = 0; i < nclosed; i++) {
                const lp_reached *r = lp_frontier_find(f, &closed[i]);
                const QPullMeta *pm = (const QPullMeta *)lp_idmap_lookup(meta, &closed[i]);
                if (!r || r->hops <= 0 || !pm) continue;
                if (lp_idmap_find(seeds, &closed[i]) >= 0) continue;
                char hx[33]; int llen = 0;
                const char *lbl = q_best_label(&closed[i], lmap, ili_map, hx, &llen);
                char *cp = MemoryContextAlloc(qctx, (Size)(llen + 1));
                memcpy(cp, lbl, (Size)llen); cp[llen] = '\0';
                QReplyCand rc = { cp, llen, q_conf(pm->rating, pm->deviation), pm->matches,
                                  q_ctx_score(ctx_boost, &closed[i]), r->hops, r->cost };
                lp_push(&replies, rc);
            }
            pfree(closed); lp_idmap_free(meta); lp_frontier_free(f); lp_idmap_free(seeds);
            q_emit_dedup_replies(fcinfo, ts, td, &replies, lim);
        } else if (is_is_a || is_reason || is_astar) {
            lp_idmap *src_seeds = lp_idmap_new();
            lp_idmap *dst_seeds = lp_idmap_new();
            if (is_astar) {
                lp_idmap_put(src_seeds, &topic, NULL);
                lp_idmap_put(dst_seeds, &topic2, NULL);
            } else {
                q_expand_lexical_seeds(&topic, NULL, 16, src_seeds);
                q_expand_lexical_seeds(&topic2, NULL, 16, dst_seeds);
            }

            lp_id mid_buf[16];
            const lp_id *mids = NULL;
            int nmids = 0;
            if (is_is_a) {
                nmids = q_text_ids_from_names(Q_HYP_RELS, lengthof(Q_HYP_RELS), mid_buf);
                mids = mid_buf;
            } else if (is_reason) {
                if (rel_str && rel_len > 0 && lp_text_id(lp_pg_text_context(), rel_str, (size_t)rel_len, &mid_buf[0])) {
                    nmids = 1; mids = mid_buf;
                } else {
                    nmids = q_text_ids_from_names(Q_REASON_RELS, lengthof(Q_REASON_RELS), mid_buf);
                    mids = mid_buf;
                }
            }

            int max_d = is_is_a ? 5 : (is_reason ? 5 : Max(1, depth));
            bool req_dir = is_is_a ? true : (is_astar ? directed : false);
            int64 fan = is_astar ? 64 : 32;
            int64 cap_nodes = is_astar ? 1024 : 512;

            lp_frontier *f = NULL; lp_idmap *meta = NULL; lp_id *closed = NULL; int64 nclosed = 0;
            q_run_frontier_pull(lp_idmap_keys(src_seeds), (int)lp_idmap_count(src_seeds),
                                lp_idmap_keys(dst_seeds), (int)lp_idmap_count(dst_seeds),
                                max_d, fan, cap_nodes, mids, nmids, req_dir,
                                &f, &meta, &closed, &nclosed);

            /* Also check bidirectional meeting points for reason when direct pull didn't reach dst_seeds */
            lp_frontier *fb = NULL; lp_idmap *metab = NULL; lp_id *closedb = NULL; int64 nclosedb = 0;
            if (is_reason) {
                q_run_frontier_pull(lp_idmap_keys(dst_seeds), (int)lp_idmap_count(dst_seeds),
                                    lp_idmap_keys(src_seeds), (int)lp_idmap_count(src_seeds),
                                    3, 32, 256, mids, nmids, false,
                                    &fb, &metab, &closedb, &nclosedb);
            }

            lp_idmap *req = lp_idmap_new();
            lp_idmap_put(req, &topic, NULL);
            lp_idmap_put(req, &topic2, NULL);
            for (int64 i = 0; i < nclosed; i++) lp_idmap_put(req, &closed[i], NULL);
            for (int64 i = 0; i < nclosedb; i++) lp_idmap_put(req, &closedb[i], NULL);
            q_resolve_labels_with_ili(lp_idmap_keys(req), lp_idmap_count(req), NULL, 0, 256, qctx, lmap, ili_map);

            lp_idmap *cmap = lp_idmap_sized(sizeof(QCoord4));
            if (is_astar && use_geometry)
                lp_pg_lookup_entity_coords(lp_idmap_keys(req), lp_idmap_count(req), q_coord_visit, cmap);
            lp_idmap_free(req);

            const QCoord4 *goal_c = (is_astar && use_geometry) ? (const QCoord4 *)lp_idmap_lookup(cmap, &topic2) : NULL;

            for (int64 i = 0; i < nclosed; i++) {
                if (lp_idmap_find(dst_seeds, &closed[i]) < 0) continue;
                const lp_reached *r = lp_frontier_find(f, &closed[i]);
                if (!r || r->hops <= 0) continue;
                lp_id chain[32], clms[32];
                bool fwd_ok = true; double mr = 1500.0, md = 350.0; int64 lm = 1;
                int nn = q_reconstruct_chain(f, meta, &closed[i], chain, clms, max_d, &fwd_ok, &mr, &md, &lm);
                if (req_dir && !fwd_ok) continue;

                double adj_cost = r->cost;
                if (goal_c && goal_c->has && nn > 1) {
                    double dsum = 0.0; int dcnt = 0;
                    for (int k = 0; k < nn - 1; k++) {
                        const QCoord4 *hc = (const QCoord4 *)lp_idmap_lookup(cmap, &chain[k]);
                        if (hc && hc->has) {
                            double dx = hc->c[0] - goal_c->c[0], dy = hc->c[1] - goal_c->c[1];
                            double dz = hc->c[2] - goal_c->c[2], dm = hc->c[3] - goal_c->c[3];
                            dsum += sqrt(dx * dx + dy * dy + dz * dz + dm * dm);
                            dcnt++;
                        }
                    }
                    if (dcnt > 0) adj_cost += 0.1 * (dsum / (double)dcnt);
                }

                int sl = 0;
                char *s = q_format_chain_string(chain, nn, lmap, ili_map, qctx, &sl);
                QReplyCand rc = { s, sl, q_conf(mr, md), lm, 0.0, 0, adj_cost };
                lp_push(&replies, rc);
            }

            if (is_reason && fb) {
                for (int64 i = 0; i < nclosed; i++) {
                    const lp_reached *r1 = lp_frontier_find(f, &closed[i]);
                    const lp_reached *r2 = lp_frontier_find(fb, &closed[i]);
                    if (!r1 || !r2 || r1->hops <= 0 || r2->hops <= 0) continue;
                    lp_id ch1[32], cl1[32], ch2[32], cl2[32];
                    double mr1 = 1500.0, md1 = 350.0, mr2 = 1500.0, md2 = 350.0;
                    int64 lm1 = 1, lm2 = 1;
                    int n1 = q_reconstruct_chain(f, meta, &closed[i], ch1, cl1, max_d, NULL, &mr1, &md1, &lm1);
                    int n2 = q_reconstruct_chain(fb, metab, &closed[i], ch2, cl2, 3, NULL, &mr2, &md2, &lm2);
                    if (n1 + n2 - 1 > 32) continue;
                    for (int k = n2 - 2; k >= 0; k--) ch1[n1++] = ch2[k];
                    double mr = mr1 <= mr2 ? mr1 : mr2;
                    double md = mr1 <= mr2 ? md1 : md2;
                    int sl = 0;
                    char *s = q_format_chain_string(ch1, n1, lmap, ili_map, qctx, &sl);
                    QReplyCand rc = { s, sl, q_conf(mr, md), Min(lm1, lm2), 0.0, 0, r1->cost + r2->cost };
                    lp_push(&replies, rc);
                }
            }

            lp_idmap_free(cmap);
            if (fb) { pfree(closedb); lp_idmap_free(metab); lp_frontier_free(fb); }
            pfree(closed); lp_idmap_free(meta); lp_frontier_free(f);
            lp_idmap_free(dst_seeds); lp_idmap_free(src_seeds);
            q_emit_dedup_replies(fcinfo, ts, td, &replies, Min(lim, 20));
        } else if (is_walk || is_walk_beam) {
            lp_frontier *f = NULL; lp_idmap *meta = NULL; lp_id *closed = NULL; int64 nclosed = 0;
            q_run_frontier_pull(&topic, 1, NULL, 0, Max(1, depth), Max(1, breadth),
                                is_walk_beam ? 512 : 256, band_preds, n_band_preds, false,
                                &f, &meta, &closed, &nclosed);

            lp_idmap *req = lp_idmap_new();
            for (int64 i = 0; i < nclosed; i++) lp_idmap_put(req, &closed[i], NULL);
            q_resolve_labels_with_ili(lp_idmap_keys(req), lp_idmap_count(req), NULL, 0, 256, qctx, lmap, ili_map);
            lp_idmap_free(req);

            for (int64 i = 0; i < nclosed; i++) {
                const lp_reached *r = lp_frontier_find(f, &closed[i]);
                if (!r || r->hops <= 0) continue;
                lp_id chain[32], clms[32];
                double mr = 1500.0, md = 350.0; int64 lm = 1;
                int nn = q_reconstruct_chain(f, meta, &closed[i], chain, clms, Max(1, depth), NULL, &mr, &md, &lm);
                int sl = 0;
                char *s = q_format_chain_string(chain, nn, lmap, ili_map, qctx, &sl);
                double conf = q_conf(mr, md);
                QReplyCand rc = {
                    .reply = s,
                    .reply_len = sl,
                    .eff_mu = conf,
                    .witnesses = lm,
                    .boost = is_walk_beam ? conf : q_ctx_score(ctx_boost, &closed[i]),
                    .depth = is_walk_beam ? 0 : r->hops,
                    .cost = is_walk_beam ? 0.0 : r->cost
                };
                lp_push(&replies, rc);
            }
            pfree(closed); lp_idmap_free(meta); lp_frontier_free(f);
            q_emit_dedup_replies(fcinfo, ts, td, &replies, lim);
        } else if (is_band_facts) {
            lp_idmap *seeds = lp_idmap_new();
            q_expand_lexical_seeds(&topic, NULL, 12, seeds);

            QClaimCollect col = { { 0 }, id_member };
            lp_pg_claims_each_direct(lp_idmap_keys(seeds), (int)lp_idmap_count(seeds),
                                     Max(8, lim * 2), claim_bits, NULL, 0, 3,
                                     band_preds, n_band_preds, 0, NULL, 0, q_claim_hit, &col);

            lp_idmap *req = lp_idmap_new();
            for (size_t i = 0; i < col.rows.n; i++) {
                lp_idmap_put(req, &col.rows.v[i].subj, NULL);
                lp_idmap_put(req, &col.rows.v[i].rel, NULL);
                lp_idmap_put(req, &col.rows.v[i].obj, NULL);
            }
            q_resolve_labels_with_ili(lp_idmap_keys(req), lp_idmap_count(req), NULL, 0, 256, qctx, lmap, ili_map);
            lp_idmap_free(req);

            for (size_t i = 0; i < col.rows.n; i++) {
                const QClaimRow *cr = &col.rows.v[i];
                char shx[33], rhx[33], ohx[33]; int slen_l = 0, rlen = 0, olen = 0;
                const char *slbl = q_best_label(&cr->subj, lmap, ili_map, shx, &slen_l);
                const char *rlbl = q_best_label(&cr->rel, lmap, NULL, rhx, &rlen);
                const char *olbl = q_best_label(&cr->obj, lmap, ili_map, ohx, &olen);

                StringInfoData sb;
                MemoryContext old = MemoryContextSwitchTo(qctx);
                initStringInfo(&sb);
                if (lp_idmap_find(seeds, &cr->subj) >= 0 && cr->nparts >= 3) {
                    appendBinaryStringInfo(&sb, rlbl, rlen);
                    appendStringInfoString(&sb, ": ");
                    appendBinaryStringInfo(&sb, olbl, olen);
                } else if (cr->nparts >= 3) {
                    appendBinaryStringInfo(&sb, slbl, slen_l);
                    appendStringInfoString(&sb, " [");
                    appendBinaryStringInfo(&sb, rlbl, rlen);
                    appendStringInfoChar(&sb, ']');
                } else {
                    appendBinaryStringInfo(&sb, olbl, olen);
                }
                MemoryContextSwitchTo(old);
                QReplyCand rc = { sb.data, sb.len, cr->conf, cr->matches, 0.0, 0, 0.0 };
                lp_push(&replies, rc);
            }
            lp_vec_free(&col.rows);
            lp_idmap_free(seeds);
            q_emit_dedup_replies(fcinfo, ts, td, &replies, lim);
        } else if (is_complete) {
            QIdVec seq = { 0 };
            for (int i = 0; i < n_ctx; i++) lp_push(&seq, ctx_ids[i]);
            size_t before = seq.n;
            lp_pg_lookup_paths(&topic, 1, false, q_expand_seq_visit, &seq);
            if (seq.n == before) lp_push(&seq, topic);

            lp_idmap *acc = lp_idmap_sized(sizeof(PgCompAcc));
            lp_pg_collect_continuations(seq.v, (int)seq.n, 64, false, qctx, acc);
            lp_vec_free(&seq);

            size_t ncand = lp_idmap_count(acc);
            if (ncand > 0) {
                lp_pg_realize_labels_map(lp_idmap_keys(acc), ncand, 256, false, qctx, lmap);
                for (size_t i = 0; i < ncand; i++) {
                    const PgCompAcc *a = (const PgCompAcc *)lp_idmap_at(acc, i);
                    char hx[33]; int llen = 0;
                    const char *lbl = q_best_label(&a->id, lmap, NULL, hx, &llen);
                    bool blank = true;
                    for (int k = 0; k < llen; k++) if ((unsigned char)lbl[k] > 0x20u) { blank = false; break; }
                    if (blank) continue;
                    char *cp = MemoryContextAlloc(qctx, (Size)(llen + 1));
                    memcpy(cp, lbl, (Size)llen); cp[llen] = '\0';
                    QReplyCand rc = { cp, llen, (double)a->total_times, a->total_paths, (double)a->total_paths, 0, 0.0 };
                    lp_push(&replies, rc);
                }
                q_emit_dedup_replies(fcinfo, ts, td, &replies, lim);
            }
            lp_idmap_free(acc);
        }
    }
    PG_FINALLY();
    {
        lp_vec_free(&replies);
        lp_idmap_free(ili_map);
        lp_idmap_free(lmap);
        lp_idmap_free(ctx_boost);
        lp_idmap_free(lang_set);
        MemoryContextDelete(qctx);
        if (band_preds) pfree(band_preds);
        if (ctx_ids) pfree(ctx_ids);
    }
    PG_END_TRY();
    PG_RETURN_NULL();
}

/* ---------------------------------------------------------------- 2. laplace_walk_trace */

static ArrayType *q_ids_to_hex_text_array(const lp_id *ids, int n)
{
    if (n <= 0) return construct_empty_array(TEXTOID);
    Datum *d = (Datum *)palloc(sizeof(Datum) * (Size)n);
    for (int i = 0; i < n; i++) {
        char hx[33];
        lp_id_hex(&ids[i], hx);
        d[i] = PointerGetDatum(cstring_to_text_with_len(hx, 32));
    }
    ArrayType *arr = construct_array(d, n, TEXTOID, -1, false, TYPALIGN_INT);
    for (int i = 0; i < n; i++) pfree(DatumGetPointer(d[i]));
    pfree(d);
    return arr;
}

typedef struct {
    int hops;
    double cost;
    lp_id id;
} QTraceOrder;

static int cmp_qtrace_order(const void *pa, const void *pb)
{
    const QTraceOrder *a = (const QTraceOrder *)pa, *b = (const QTraceOrder *)pb;
    if (a->hops != b->hops) return a->hops < b->hops ? -1 : 1;
    if (a->cost != b->cost) return a->cost < b->cost ? -1 : 1;
    return memcmp(a->id.b, b->id.b, sizeof(lp_id));
}

PG_FUNCTION_INFO_V1(laplace_walk_trace);
Datum laplace_walk_trace(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_walk_trace", &td);

    lp_id seed = { { 0 } };
    bool has_seed = false;
    if (PG_NARGS() > 1 && !PG_ARGISNULL(1)) {
        text *eh = PG_GETARG_TEXT_PP(1);
        if (q_hex_to_id(VARDATA_ANY(eh), VARSIZE_ANY_EXHDR(eh), &seed))
            has_seed = true;
    }
    if (!has_seed && PG_NARGS() > 0 && !PG_ARGISNULL(0)) {
        text *pt = PG_GETARG_TEXT_PP(0);
        if (VARSIZE_ANY_EXHDR(pt) > 0 && lp_pg_resolve_ref_id(pt, &seed))
            has_seed = true;
    }
    if (!has_seed) PG_RETURN_NULL();

    lp_id mid_id = { { 0 } };
    int nmids = 0;
    if (PG_NARGS() > 2 && !PG_ARGISNULL(2)) {
        text *rt = PG_GETARG_TEXT_PP(2);
        int rlen = VARSIZE_ANY_EXHDR(rt);
        if (rlen > 0) {
            if (!lp_text_id(lp_pg_text_context(), VARDATA_ANY(rt), (size_t)rlen, &mid_id))
                PG_RETURN_NULL();
            nmids = 1;
        }
    }

    int32 depth = (PG_NARGS() > 3 && !PG_ARGISNULL(3)) ? Max(1, PG_GETARG_INT32(3)) : 3;
    int32 breadth = (PG_NARGS() > 4 && !PG_ARGISNULL(4)) ? Max(1, PG_GETARG_INT32(4)) : 8;
    int32 lim = (PG_NARGS() > 5 && !PG_ARGISNULL(5)) ? Max(1, PG_GETARG_INT32(5)) : 100;

    MemoryContext wctx = AllocSetContextCreate(CurrentMemoryContext, "laplace_walk_trace", ALLOCSET_DEFAULT_SIZES);
    lp_idmap *lmap = lp_idmap_sized(sizeof(PgLabelEntry));
    lp_idmap *ili_map = lp_idmap_sized(sizeof(PgLabelEntry));
    lp_frontier *f = NULL; lp_idmap *meta = NULL; lp_id *closed = NULL; int64 nclosed = 0;

    PG_TRY();
    {
        q_run_frontier_pull(&seed, 1, NULL, 0, depth, breadth, 512,
                            nmids > 0 ? &mid_id : NULL, nmids, false,
                            &f, &meta, &closed, &nclosed);
        if (nclosed > 0) {
            lp_idmap *req = lp_idmap_new();
            for (int64 i = 0; i < nclosed; i++) lp_idmap_put(req, &closed[i], NULL);
            q_resolve_labels_with_ili(lp_idmap_keys(req), lp_idmap_count(req), NULL, 0, 256, wctx, lmap, ili_map);
            lp_idmap_free(req);

            lp_vec(QTraceOrder) ord = { 0 };
            for (int64 i = 0; i < nclosed; i++) {
                const lp_reached *r = lp_frontier_find(f, &closed[i]);
                if (!r || r->hops <= 0) continue;
                QTraceOrder qo = { r->hops, r->cost, closed[i] };
                lp_push(&ord, qo);
            }
            if (ord.n > 1)
                lp_sort(ord.v, ord.n, sizeof(QTraceOrder), cmp_qtrace_order);

            size_t nout = Min(ord.n, (size_t)lim);
            for (size_t i = 0; i < nout; i++) {
                lp_id chain[32], clms[32];
                double mr = 1500.0, md = 350.0; int64 lm = 1;
                int nn = q_reconstruct_chain(f, meta, &ord.v[i].id, chain, clms, depth, NULL, &mr, &md, &lm);
                int ncl = nn > 0 ? nn - 1 : 0;

                ArrayType *a_path = q_ids_to_hex_text_array(chain, nn);
                ArrayType *a_clms = q_ids_to_hex_text_array(clms, ncl);
                int clen = 0;
                char *cstr = q_format_chain_string(chain, nn, lmap, ili_map, wctx, &clen);
                text *t_chain = cstring_to_text_with_len(cstr, clen);
                bytea *b_eid = bytes_datum(ord.v[i].id.b, sizeof(lp_id));
                char ehx[33]; int elen = 0;
                const char *elbl = q_best_label(&ord.v[i].id, lmap, ili_map, ehx, &elen);
                text *t_elbl = cstring_to_text_with_len(elbl, elen);

                Datum v[9] = {
                    Int32GetDatum(ord.v[i].hops),
                    PointerGetDatum(a_path),
                    PointerGetDatum(a_clms),
                    PointerGetDatum(t_chain),
                    PointerGetDatum(b_eid),
                    PointerGetDatum(t_elbl),
                    Float8GetDatum(q_conf(mr, md)),
                    Float8GetDatum(ord.v[i].cost),
                    Int64GetDatum(lm)
                };
                bool nl[9] = { false };
                set_put(fcinfo, ts, td, v, nl);
                pfree(a_path); pfree(a_clms); pfree(t_chain); pfree(b_eid); pfree(t_elbl);
            }
            lp_vec_free(&ord);
        }
    }
    PG_FINALLY();
    {
        if (closed) pfree(closed);
        if (meta) lp_idmap_free(meta);
        if (f) lp_frontier_free(f);
        lp_idmap_free(ili_map);
        lp_idmap_free(lmap);
        MemoryContextDelete(wctx);
    }
    PG_END_TRY();
    PG_RETURN_NULL();
}

/* ---------------------------------------------------------------- 3. laplace_forward_trace */

typedef struct {
    lp_id entity;
    int exact_channels;
    int proposal_channels;
    int rel_families;
    int opposed_cnt;
    double best_conf;
    lp_id top_via;
    lp_id top_rel;
    bool has_via;
    bool has_rel;
    double top_rating;
    double top_rd;
    bool outbound;
    int stride_used;
    int64 seq_occ;
    int cov_occ;
} QEmitPool;

static int cmp_qemit_pool(const void *pa, const void *pb)
{
    const QEmitPool *a = (const QEmitPool *)pa, *b = (const QEmitPool *)pb;
    if (a->exact_channels != b->exact_channels) return a->exact_channels > b->exact_channels ? -1 : 1;
    if (a->proposal_channels != b->proposal_channels) return a->proposal_channels > b->proposal_channels ? -1 : 1;
    if (a->best_conf != b->best_conf) return a->best_conf > b->best_conf ? -1 : 1;
    if (a->cov_occ != b->cov_occ) return a->cov_occ > b->cov_occ ? -1 : 1;
    if (a->seq_occ != b->seq_occ) return a->seq_occ > b->seq_occ ? -1 : 1;
    return memcmp(a->entity.b, b->entity.b, sizeof(lp_id));
}

PG_FUNCTION_INFO_V1(laplace_forward_trace);
Datum laplace_forward_trace(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_forward_trace", &td);
    if (PG_ARGISNULL(0)) PG_RETURN_NULL();

    text *t_prompt = PG_GETARG_TEXT_PP(0);
    int plen = VARSIZE_ANY_EXHDR(t_prompt);
    if (plen <= 0) PG_RETURN_NULL();

    int32 steps = (PG_NARGS() > 1 && !PG_ARGISNULL(1)) ? Max(1, PG_GETARG_INT32(1)) : 8;
    int32 max_stride = (PG_NARGS() > 2 && !PG_ARGISNULL(2)) ? PG_GETARG_INT32(2) : 8;
    double spread = (PG_NARGS() > 3 && !PG_ARGISNULL(3)) ? PG_GETARG_FLOAT8(3) : 0.25;
    int32 top_k = (PG_NARGS() > 4 && !PG_ARGISNULL(4)) ? Max(1, PG_GETARG_INT32(4)) : 8;
    int32 hops = (PG_NARGS() > 5 && !PG_ARGISNULL(5)) ? Max(1, PG_GETARG_INT32(5)) : 2;
    int32 fanout = (PG_NARGS() > 6 && !PG_ARGISNULL(6)) ? Max(1, PG_GETARG_INT32(6)) : 16;

    MemoryContext fctx = AllocSetContextCreate(CurrentMemoryContext, "laplace_forward_trace", ALLOCSET_DEFAULT_SIZES);
    lp_idmap *lmap = lp_idmap_sized(sizeof(PgLabelEntry));
    lp_idmap *meta_map = lp_idmap_sized(sizeof(PgEntityMeta));
    lp_frontier *f = NULL; lp_idmap *pmeta = NULL; lp_id *closed = NULL; int64 nclosed = 0;

    PG_TRY();
    {
        lp_id root_id = { { 0 } };
        if (!lp_pg_resolve_ref_id(t_prompt, &root_id))
            (void)lp_text_id(lp_pg_text_context(), VARDATA_ANY(t_prompt), (size_t)plen, &root_id);

        char root_hex[33];
        lp_id_hex(&root_id, root_hex);

        /* Decompose prompt into witnessed UAX #29 word/segment parts */
        QIdVec parts = { 0 };
        size_t nseg = 0;
        trunk_of(t_prompt, NULL, 0, &nseg);
        if (nseg > 0) {
            lp_ref *refs = (lp_ref *)MemoryContextAlloc(fctx, sizeof(lp_ref) * nseg);
            size_t got = 0;
            trunk_of(t_prompt, refs, nseg, &got);
            lp_id *cand_ids = (lp_id *)palloc(sizeof(lp_id) * got);
            for (size_t i = 0; i < got; i++) cand_ids[i] = refs[i].id;
            lp_pg_lookup_entity_meta(cand_ids, got, meta_map);
            const lp_tier0_record *t0 = lp_pg_tier0();
            const lp_layout *fl = lp_pg_flags();
            const lp_field *ws_f = fl ? lp_flags_field(fl, "White_Space") : NULL;
            for (size_t i = 0; i < got; i++) {
                int64_t cp = t0 ? lp_tier0_codepoint(t0, &cand_ids[i]) : -1;
                if (cp >= 0 && ws_f && lp_flags_get(fl, (uint32_t)cp, ws_f)) continue;
                const PgEntityMeta *em = (const PgEntityMeta *)lp_idmap_lookup(meta_map, &cand_ids[i]);
                if ((em && em->present) || cp >= 0)
                    lp_push(&parts, cand_ids[i]);
            }
            pfree(cand_ids);
        }
        if (parts.n == 0)
            lp_pg_lookup_paths(&root_id, 1, false, q_expand_seq_visit, &parts);
        if (parts.n == 0)
            lp_push(&parts, root_id);

        int ordered_ctx_cnt = (int)parts.n;
        int stride_start = (max_stride > 0 && ordered_ctx_cnt > max_stride) ? (ordered_ctx_cnt - max_stride) : 0;
        int stride_cnt = ordered_ctx_cnt - stride_start;

        /* 1. Coupled direct claims */
        lp_id id_member = { { 0 } };
        lp_text_id(lp_pg_text_context(), "member", 6, &id_member);
        QClaimCollect ccol = { { 0 }, id_member };
        lp_id refuse_rels[9];
        const char *const ref_names[] = {
            "pronunciation", "pronunciation of a form", "variety of language", "other form",
            "identifies", "syntactic behaviour", "type", "identifier vocabulary", "CLDR short name of sequence"
        };
        int nrefuse = q_text_ids_from_names(ref_names, lengthof(ref_names), refuse_rels);
        lp_pg_claims_each_direct(parts.v, (int)parts.n, Max(64, fanout), lp_pg_kind_mask("claim"),
                                 refuse_rels, nrefuse, 0, NULL, 0, 0, NULL, 0, q_claim_hit, &ccol);

        /* 2. Multi-hop route pull */
        q_run_frontier_pull(parts.v, (int)parts.n, NULL, 0, hops, fanout, Max(64, top_k * 16),
                            NULL, 0, false, &f, &pmeta, &closed, &nclosed);

        /* 3. Forward trajectory suffix continuations */
        lp_idmap *acc = lp_idmap_sized(sizeof(PgCompAcc));
        lp_pg_collect_continuations(parts.v + stride_start, stride_cnt, Max(64, fanout), false, fctx, acc);

        int64 total_seq_occ = 0;
        int total_cov_occ = 0;
        for (size_t i = 0; i < lp_idmap_count(acc); i++) {
            const PgCompAcc *a = (const PgCompAcc *)lp_idmap_at(acc, i);
            total_seq_occ += a->total_times;
            total_cov_occ += (int)Min(a->total_paths, (int64)1000000);
        }

        /* Build emit pool combining coupled claims + suffix continuations */
        lp_idmap *part_set = lp_idmap_new();
        for (size_t i = 0; i < parts.n; i++) lp_idmap_put(part_set, &parts.v[i], NULL);

        lp_idmap *pool_map = lp_idmap_sized(sizeof(QEmitPool));
        lp_idmap *all_claims = lp_idmap_new();
        lp_idmap *req_labels = lp_idmap_new();

        for (size_t i = 0; i < ccol.rows.n; i++) {
            const QClaimRow *cr = &ccol.rows.v[i];
            bool outb = (lp_idmap_find(part_set, &cr->subj) >= 0);
            lp_id ent = outb ? cr->obj : cr->subj;
            if (lp_idmap_find(part_set, &ent) >= 0 && lp_id_eq(&cr->subj, &cr->obj)) continue;

            bool fr = false;
            QEmitPool *ep = (QEmitPool *)lp_idmap_get(pool_map, &ent, &fr);
            if (fr) {
                memset(ep, 0, sizeof(*ep));
                ep->entity = ent;
                ep->stride_used = stride_cnt;
                ep->proposal_channels = 1;
            }
            ep->exact_channels++;
            ep->rel_families++;
            if (cr->rating < 1450.0) ep->opposed_cnt++;
            if (!ep->has_via || cr->conf > ep->best_conf) {
                ep->best_conf = cr->conf;
                ep->top_via = cr->claim;
                ep->top_rel = cr->rel;
                ep->has_via = true;
                ep->has_rel = true;
                ep->top_rating = cr->rating;
                ep->top_rd = cr->deviation;
                ep->outbound = outb;
            }
            lp_idmap_put(all_claims, &cr->claim, NULL);
            lp_idmap_put(req_labels, &ent, NULL);
            lp_idmap_put(req_labels, &cr->rel, NULL);
        }

        for (size_t i = 0; i < lp_idmap_count(acc); i++) {
            const PgCompAcc *a = (const PgCompAcc *)lp_idmap_at(acc, i);
            bool fr = false;
            QEmitPool *ep = (QEmitPool *)lp_idmap_get(pool_map, &a->id, &fr);
            if (fr) {
                memset(ep, 0, sizeof(*ep));
                ep->entity = a->id;
                ep->outbound = true;
            }
            ep->proposal_channels++;
            ep->stride_used = a->best_span > 0 ? (a->best_span + 1) : stride_cnt;
            ep->seq_occ = a->total_times;
            ep->cov_occ = (int)Min(a->total_paths, (int64)1000000);
            lp_idmap_put(req_labels, &a->id, NULL);
        }

        for (int64 i = 0; i < nclosed; i++) {
            const QPullMeta *pm = (const QPullMeta *)lp_idmap_lookup(pmeta, &closed[i]);
            lp_idmap_put(req_labels, &closed[i], NULL);
            if (pm) {
                lp_idmap_put(all_claims, &pm->claim, NULL);
                lp_idmap_put(req_labels, &pm->from, NULL);
                lp_idmap_put(req_labels, &pm->rel, NULL);
            }
        }

        /* Testimony source counts + standings on referenced claims */
        lp_idmap *src_cnt_map = lp_idmap_sized(sizeof(int32));
        lp_idmap *st_map = lp_idmap_sized(sizeof(PgStandingEntry));
        if (lp_idmap_count(all_claims) > 0) {
            lp_pg_lookup_standings(lp_idmap_keys(all_claims), lp_idmap_count(all_claims), st_map);
            PgAttrRows att = { 0 };
            lp_pg_read_attestation_rows(lp_idmap_keys(all_claims), (int)lp_idmap_count(all_claims),
                                        NULL, &att, NULL);
            for (size_t i = 0; i < att.n; i++)
                (*(int32 *)lp_idmap_get(src_cnt_map, &att.v[i].claim, NULL))++;
            lp_vec_free(&att);
        }

        if (lp_idmap_count(req_labels) > 0)
            lp_pg_realize_labels_map(lp_idmap_keys(req_labels), lp_idmap_count(req_labels), 256, false, fctx, lmap);

        int cand_total = (int)lp_idmap_count(pool_map);

        /* Emit 'route' rows */
        lp_vec(QTraceOrder) rord = { 0 };
        for (int64 i = 0; i < nclosed; i++) {
            const lp_reached *r = lp_frontier_find(f, &closed[i]);
            if (!r || r->hops <= 0) continue;
            QTraceOrder qo = { r->hops, r->cost, closed[i] };
            lp_push(&rord, qo);
        }
        if (rord.n > 1) lp_sort(rord.v, rord.n, sizeof(QTraceOrder), cmp_qtrace_order);

        int rcap = Min((int)rord.n, top_k);
        for (int i = 0; i < rcap; i++) {
            const QPullMeta *pm = (const QPullMeta *)lp_idmap_lookup(pmeta, &rord.v[i].id);
            if (!pm) continue;
            char ehx[33], vhx[33], rhx[33];
            lp_id_hex(&rord.v[i].id, ehx);
            lp_id_hex(&pm->from, vhx);
            lp_id_hex(&pm->rel, rhx);
            int elen = 0, vlen = 0, rlen = 0;
            const char *elbl = q_best_label(&rord.v[i].id, lmap, NULL, ehx, &elen);
            const char *vlbl = q_best_label(&pm->from, lmap, NULL, vhx, &vlen);
            const char *rlbl = q_best_label(&pm->rel, lmap, NULL, rhx, &rlen);

            const PgStandingEntry *se = (const PgStandingEntry *)lp_idmap_lookup(st_map, &pm->claim);
            const int32 *sc = (const int32 *)lp_idmap_lookup(src_cnt_map, &pm->claim);
            int32 nsrc = sc ? *sc : 0;

            Datum v[26];
            bool nl[26] = { false };
            v[0]  = Int32GetDatum(i + 1);
            v[1]  = PointerGetDatum(cstring_to_text_with_len(ehx, 32));
            v[2]  = PointerGetDatum(cstring_to_text_with_len(elbl, elen));
            v[3]  = Int32GetDatum(stride_cnt);
            v[4]  = PointerGetDatum(cstring_to_text_with_len(root_hex, 32));
            v[5]  = Int32GetDatum(cand_total);
            v[6]  = Int32GetDatum(ordered_ctx_cnt);
            v[7]  = Int32GetDatum(0);
            v[8]  = Int32GetDatum(1);
            v[9]  = Int64GetDatum(total_seq_occ);
            v[10] = Int32GetDatum(total_cov_occ);
            v[11] = Int32GetDatum(1);
            v[12] = Int32GetDatum(pm->rating < 1450.0 ? 1 : 0);
            v[13] = PointerGetDatum(cstring_to_text_with_len(vhx, 32));
            v[14] = PointerGetDatum(cstring_to_text_with_len(vlbl, vlen));
            v[15] = PointerGetDatum(cstring_to_text_with_len(rhx, 32));
            v[16] = PointerGetDatum(cstring_to_text_with_len(rlbl, rlen));
            v[17] = BoolGetDatum(pm->forward_edge);
            v[18] = Int64GetDatum((int64)llround(pm->rating));
            v[19] = Int64GetDatum((int64)llround(pm->deviation));
            v[20] = Int64GetDatum(se && se->present ? se->matches : pm->matches);
            v[21] = Int32GetDatum(nsrc);
            v[22] = Int32GetDatum(nsrc);
            v[23] = BoolGetDatum(true);
            v[24] = PointerGetDatum(cstring_to_text("route"));
            v[25] = Int32GetDatum(rord.v[i].hops);
            set_put(fcinfo, ts, td, v, nl);
        }
        lp_vec_free(&rord);

        /* Emit 'emit' rows */
        if (cand_total > 0) {
            QEmitPool *earr = (QEmitPool *)palloc(sizeof(QEmitPool) * (Size)cand_total);
            double top_conf = 0.0;
            for (int i = 0; i < cand_total; i++) {
                earr[i] = *(const QEmitPool *)lp_idmap_at(pool_map, (size_t)i);
                if (earr[i].best_conf > top_conf) top_conf = earr[i].best_conf;
            }
            if (cand_total > 1) lp_sort(earr, (size_t)cand_total, sizeof(QEmitPool), cmp_qemit_pool);

            double clamped_sp = spread < 0.0 ? 0.0 : (spread > 1.0 ? 1.0 : spread);
            int emit_lim = Max(1, Min(steps, top_k));
            int step_no = 0;
            for (int i = 0; i < cand_total && step_no < emit_lim; i++) {
                const QEmitPool *ep = &earr[i];
                if (clamped_sp > 0.0 && top_conf > 0.0 && ep->best_conf < top_conf * (1.0 - clamped_sp))
                    continue;
                step_no++;

                char ehx[33], rhx[33];
                lp_id_hex(&ep->entity, ehx);
                int elen = 0, rlen = 0;
                const char *elbl = q_best_label(&ep->entity, lmap, NULL, ehx, &elen);
                const char *rlbl = NULL;
                if (ep->has_rel) {
                    lp_id_hex(&ep->top_rel, rhx);
                    rlbl = q_best_label(&ep->top_rel, lmap, NULL, rhx, &rlen);
                }
                const PgStandingEntry *se = ep->has_via ? (const PgStandingEntry *)lp_idmap_lookup(st_map, &ep->top_via) : NULL;
                const int32 *sc = ep->has_via ? (const int32 *)lp_idmap_lookup(src_cnt_map, &ep->top_via) : NULL;
                int32 nsrc = sc ? *sc : 0;

                Datum v[26];
                bool nl[26] = { false };
                v[0]  = Int32GetDatum(step_no);
                v[1]  = PointerGetDatum(cstring_to_text_with_len(ehx, 32));
                v[2]  = PointerGetDatum(cstring_to_text_with_len(elbl, elen));
                v[3]  = Int32GetDatum(ep->stride_used);
                v[4]  = PointerGetDatum(cstring_to_text_with_len(root_hex, 32));
                v[5]  = Int32GetDatum(cand_total);
                v[6]  = Int32GetDatum(ordered_ctx_cnt);
                v[7]  = Int32GetDatum(ep->proposal_channels);
                v[8]  = Int32GetDatum(ep->exact_channels);
                v[9]  = Int64GetDatum(ep->seq_occ);
                v[10] = Int32GetDatum(ep->cov_occ);
                v[11] = Int32GetDatum(ep->rel_families);
                v[12] = Int32GetDatum(ep->opposed_cnt);
                v[13] = PointerGetDatum(cstring_to_text_with_len(ehx, 32));
                v[14] = PointerGetDatum(cstring_to_text_with_len(elbl, elen));
                if (ep->has_rel && rlbl) {
                    v[15] = PointerGetDatum(cstring_to_text_with_len(rhx, 32));
                    v[16] = PointerGetDatum(cstring_to_text_with_len(rlbl, rlen));
                } else {
                    v[15] = (Datum)0; nl[15] = true;
                    v[16] = (Datum)0; nl[16] = true;
                }
                v[17] = BoolGetDatum(ep->outbound);
                if (ep->has_via) {
                    v[18] = Int64GetDatum((int64)llround(ep->top_rating));
                    v[19] = Int64GetDatum((int64)llround(ep->top_rd));
                    v[20] = Int64GetDatum(se && se->present ? se->matches : 1);
                } else {
                    v[18] = (Datum)0; nl[18] = true;
                    v[19] = (Datum)0; nl[19] = true;
                    v[20] = (Datum)0; nl[20] = true;
                }
                v[21] = Int32GetDatum(nsrc);
                v[22] = Int32GetDatum(nsrc);
                v[23] = BoolGetDatum(ep->has_via);
                v[24] = PointerGetDatum(cstring_to_text("emit"));
                v[25] = Int32GetDatum(0);
                set_put(fcinfo, ts, td, v, nl);
            }
            pfree(earr);
        }

        lp_idmap_free(st_map);
        lp_idmap_free(src_cnt_map);
        lp_idmap_free(req_labels);
        lp_idmap_free(all_claims);
        lp_idmap_free(pool_map);
        lp_idmap_free(part_set);
        lp_idmap_free(acc);
        lp_vec_free(&ccol.rows);
        lp_vec_free(&parts);
    }
    PG_FINALLY();
    {
        if (closed) pfree(closed);
        if (pmeta) lp_idmap_free(pmeta);
        if (f) lp_frontier_free(f);
        lp_idmap_free(meta_map);
        lp_idmap_free(lmap);
        MemoryContextDelete(fctx);
    }
    PG_END_TRY();
    PG_RETURN_NULL();
}

/* ---------------------------------------------------------------- 4. laplace_source_roster */

PG_FUNCTION_INFO_V1(laplace_source_roster);
Datum laplace_source_roster(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_source_roster", &td);
    if (PG_ARGISNULL(0)) PG_RETURN_NULL();

    bytea *sb = PG_GETARG_BYTEA_PP(0);
    if (VARSIZE_ANY_EXHDR(sb) != sizeof(lp_id))
        ereport(ERROR, (errcode(ERRCODE_INVALID_BINARY_REPRESENTATION),
                        errmsg("laplace_source_roster: source_id must be 16 bytes")));
    lp_id src_id;
    memcpy(src_id.b, VARDATA_ANY(sb), sizeof(lp_id));
    int32 lim = (PG_NARGS() > 1 && !PG_ARGISNULL(1)) ? PG_GETARG_INT32(1) : 25;
    if (lim <= 0) PG_RETURN_NULL();

    MemoryContext rctx = AllocSetContextCreate(CurrentMemoryContext, "laplace_source_roster", ALLOCSET_DEFAULT_SIZES);
    PgContainedSeriesRows series = { 0 };
    lp_idmap *pmap = lp_idmap_sized(sizeof(QPath3));
    lp_idmap *lmap = lp_idmap_sized(sizeof(PgLabelEntry));

    PG_TRY();
    {
        lp_pg_contained_series(&src_id, 1, &series);
        QIdVec cids = { 0 };
        size_t cap = (size_t)lim * 3;
        for (size_t i = 0; i < series.n && cids.n < cap; i++) {
            if (series.v[i].games > 0.0)
                lp_push(&cids, series.v[i].claim);
        }
        if (cids.n > 0) {
            lp_pg_lookup_paths(cids.v, cids.n, false, q_path3_visit, pmap);
            lp_idmap *req = lp_idmap_new();
            lp_id id_member = { { 0 } };
            lp_text_id(lp_pg_text_context(), "member", 6, &id_member);
            for (size_t i = 0; i < lp_idmap_count(pmap); i++) {
                const QPath3 *qp = (const QPath3 *)lp_idmap_at(pmap, i);
                if (qp->nparts >= 2) {
                    lp_idmap_put(req, &qp->p0, NULL);
                    lp_idmap_put(req, qp->nparts >= 3 ? &qp->p1 : &id_member, NULL);
                    lp_idmap_put(req, &qp->p2, NULL);
                }
            }
            if (lp_idmap_count(req) > 0)
                lp_pg_realize_labels_map(lp_idmap_keys(req), lp_idmap_count(req), 256, false, rctx, lmap);
            lp_idmap_free(req);

            int32 emitted = 0;
            for (size_t i = 0; i < series.n && emitted < lim; i++) {
                if (series.v[i].games <= 0.0) continue;
                const QPath3 *qp = (const QPath3 *)lp_idmap_lookup(pmap, &series.v[i].claim);
                if (!qp || qp->nparts < 2) continue;
                lp_id rel = qp->nparts >= 3 ? qp->p1 : id_member;

                const PgLabelEntry *sl = (const PgLabelEntry *)lp_idmap_lookup(lmap, &qp->p0);
                const PgLabelEntry *rl = (const PgLabelEntry *)lp_idmap_lookup(lmap, &rel);
                const PgLabelEntry *ol = (const PgLabelEntry *)lp_idmap_lookup(lmap, &qp->p2);
                char rhx[33]; lp_id_hex(&rel, rhx);

                bytea *b_sb = bytes_datum(qp->p0.b, sizeof(lp_id));
                bytea *b_ob = bytes_datum(qp->p2.b, sizeof(lp_id));
                text *t_sl = (sl && !sl->is_hex && sl->text) ? cstring_to_text_with_len(sl->text, sl->len) : cstring_to_text("");
                text *t_rl = (rl && rl->text && rl->len > 0) ? cstring_to_text_with_len(rl->text, rl->len) : cstring_to_text_with_len(rhx, 32);
                text *t_ol = (ol && !ol->is_hex && ol->text) ? cstring_to_text_with_len(ol->text, ol->len) : cstring_to_text("");
                int64 obs = Max(INT64_C(1), (int64)llround(series.v[i].games));

                Datum v[6] = {
                    PointerGetDatum(b_sb),
                    PointerGetDatum(t_sl),
                    PointerGetDatum(t_rl),
                    PointerGetDatum(b_ob),
                    PointerGetDatum(t_ol),
                    Int64GetDatum(obs)
                };
                bool nl[6] = { false };
                set_put(fcinfo, ts, td, v, nl);
                pfree(b_sb); pfree(b_ob); pfree(t_sl); pfree(t_rl); pfree(t_ol);
                emitted++;
            }
        }
        lp_vec_free(&cids);
    }
    PG_FINALLY();
    {
        lp_idmap_free(lmap);
        lp_idmap_free(pmap);
        lp_vec_free(&series);
        MemoryContextDelete(rctx);
    }
    PG_END_TRY();
    PG_RETURN_NULL();
}

/* ---------------------------------------------------------------- 5. laplace_prompt_languages */

typedef struct {
    lp_idmap *word_set;
    lp_idmap *lang_counts;
} QPromptLangCtx;

static void q_prompt_lang_holder_hit(const PgHolderHit *hit, void *ctx)
{
    QPromptLangCtx *c = (QPromptLangCtx *)ctx;
    if (hit->hub || !hit->path) return;
    Geo g = geo_of(hit->path);
    lp_id pts[4];
    if (lp_path_len(g.p) != 3 || lp_path_expand(g.p, pts, 4) != 3) return;
    if (lp_idmap_find(c->word_set, &pts[0]) < 0) return;
    (*(int32 *)lp_idmap_get(c->lang_counts, &pts[1], NULL))++;
}

static bool q_is_iso_tag(const char *s, int len)
{
    if (!s || len < 2 || len > 12) return false;
    int alpha = 0, i = 0;
    while (i < len && s[i] >= 'a' && s[i] <= 'z') { alpha++; i++; }
    if (alpha < 2 || alpha > 3) return false;
    if (i == len) return true;
    if (s[i] != '-') return false;
    i++;
    int sub = 0;
    while (i < len) {
        char ch = s[i++];
        if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9')))
            return false;
        sub++;
    }
    return sub >= 2 && sub <= 8;
}

typedef struct {
    const char *tag;
    int len;
    int32 score;
} QLangScore;

static int cmp_qlang_score(const void *pa, const void *pb)
{
    const QLangScore *a = (const QLangScore *)pa, *b = (const QLangScore *)pb;
    if (a->score != b->score) return a->score > b->score ? -1 : 1;
    int m = Min(a->len, b->len);
    int c = m > 0 ? memcmp(a->tag, b->tag, (size_t)m) : 0;
    if (c != 0) return c;
    return a->len < b->len ? -1 : (a->len > b->len ? 1 : 0);
}

PG_FUNCTION_INFO_V1(laplace_prompt_languages);
Datum laplace_prompt_languages(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_prompt_languages", &td);
    if (PG_ARGISNULL(0)) PG_RETURN_NULL();

    text *t_prompt = PG_GETARG_TEXT_PP(0);
    int plen = VARSIZE_ANY_EXHDR(t_prompt);
    int32 lim = (PG_NARGS() > 1 && !PG_ARGISNULL(1)) ? PG_GETARG_INT32(1) : 10;
    if (plen <= 0 || lim <= 0) PG_RETURN_NULL();

    MemoryContext pctx = AllocSetContextCreate(CurrentMemoryContext, "laplace_prompt_languages", ALLOCSET_DEFAULT_SIZES);
    lp_idmap *wset = lp_idmap_new();
    lp_idmap *lcounts = lp_idmap_sized(sizeof(int32));
    lp_idmap *lmap = lp_idmap_sized(sizeof(PgLabelEntry));

    PG_TRY();
    {
        /* Universal ICU UAX #29 segmentation via lp_text_parts (trunk_of) */
        size_t nseg = 0;
        trunk_of(t_prompt, NULL, 0, &nseg);
        if (nseg > 0) {
            lp_ref *refs = (lp_ref *)MemoryContextAlloc(pctx, sizeof(lp_ref) * nseg);
            size_t got = 0;
            trunk_of(t_prompt, refs, nseg, &got);
            const lp_tier0_record *t0 = lp_pg_tier0();
            const lp_layout *fl = lp_pg_flags();
            const lp_field *ws_f = fl ? lp_flags_field(fl, "White_Space") : NULL;

            QIdVec raw_segs = { 0 };
            for (size_t i = 0; i < got && lp_idmap_count(wset) < 48; i++) {
                int64_t cp = t0 ? lp_tier0_codepoint(t0, &refs[i].id) : -1;
                if (cp >= 0 && ws_f && lp_flags_get(fl, (uint32_t)cp, ws_f)) continue;
                if (cp >= 0 && cp < 128 && !isalpha((unsigned char)cp)) continue;
                lp_idmap_put(wset, &refs[i].id, NULL);
                lp_push(&raw_segs, refs[i].id);
            }
            /* Also add ASCII lowercase variant for capitalized words */
            if (raw_segs.n > 0) {
                lp_pg_realize_labels_map(raw_segs.v, raw_segs.n, 64, true, pctx, lmap);
                lp_text *tx = lp_pg_text_context();
                for (size_t i = 0; i < raw_segs.n && lp_idmap_count(wset) < 64; i++) {
                    const PgLabelEntry *le = (const PgLabelEntry *)lp_idmap_lookup(lmap, &raw_segs.v[i]);
                    if (!le || le->is_hex || le->len <= 0 || le->len > 63) continue;
                    char low[64];
                    bool changed = false;
                    for (int k = 0; k < le->len; k++) {
                        unsigned char ch = (unsigned char)le->text[k];
                        if (ch >= 'A' && ch <= 'Z') { low[k] = (char)(ch + 32); changed = true; }
                        else low[k] = (char)ch;
                    }
                    if (changed && tx) {
                        lp_id lid;
                        if (lp_text_id(tx, low, (size_t)le->len, &lid))
                            lp_idmap_put(wset, &lid, NULL);
                    }
                }
                lp_idmap_clear(lmap);
            }
            lp_vec_free(&raw_segs);
        }

        if (lp_idmap_count(wset) > 0) {
            QPromptLangCtx qlc = { wset, lcounts };
            lp_pg_holders_direct(lp_idmap_keys(wset), (int)lp_idmap_count(wset),
                                 NULL, 0, true, -1, 512, 3, 0, 0,
                                 q_prompt_lang_holder_hit, &qlc);

            size_t nlc = lp_idmap_count(lcounts);
            if (nlc > 0) {
                lp_pg_realize_labels_map(lp_idmap_keys(lcounts), nlc, 32, true, pctx, lmap);
                lp_vec(QLangScore) scores = { 0 };
                for (size_t i = 0; i < nlc; i++) {
                    const lp_id *lid = lp_idmap_key(lcounts, i);
                    int32 sc = *(const int32 *)lp_idmap_at(lcounts, i);
                    const PgLabelEntry *le = (const PgLabelEntry *)lp_idmap_lookup(lmap, lid);
                    if (!le || le->is_hex || !q_is_iso_tag(le->text, le->len)) continue;
                    /* Merge identical tag strings if any */
                    bool merged = false;
                    for (size_t m = 0; m < scores.n; m++) {
                        if (scores.v[m].len == le->len && memcmp(scores.v[m].tag, le->text, (size_t)le->len) == 0) {
                            scores.v[m].score += sc;
                            merged = true;
                            break;
                        }
                    }
                    if (!merged) {
                        QLangScore qs = { le->text, le->len, sc };
                        lp_push(&scores, qs);
                    }
                }
                if (scores.n > 1)
                    lp_sort(scores.v, scores.n, sizeof(QLangScore), cmp_qlang_score);
                size_t nout = Min(scores.n, (size_t)lim);
                for (size_t i = 0; i < nout; i++) {
                    text *t_lg = cstring_to_text_with_len(scores.v[i].tag, scores.v[i].len);
                    Datum v[2] = { PointerGetDatum(t_lg), Int32GetDatum(scores.v[i].score) };
                    bool nl[2] = { false, false };
                    set_put(fcinfo, ts, td, v, nl);
                    pfree(t_lg);
                }
                lp_vec_free(&scores);
            }
        }
    }
    PG_FINALLY();
    {
        lp_idmap_free(lmap);
        lp_idmap_free(lcounts);
        lp_idmap_free(wset);
        MemoryContextDelete(pctx);
    }
    PG_END_TRY();
    PG_RETURN_NULL();
}

