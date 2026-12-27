/* Zero-SPI governed conversational recall operator (laplace_converse_intent:
 * define, describe, what_is, is_a, related, reason, walk, walk_beam,
 * band_facts, astar, complete, session). */
#include "query_ops_internal.h"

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

/* Only the final tie-break in cmp_qreply_rank needs a label. At a
 * requested boundary, resolve the complete tie before ordering by UTF-8.
 * Duplicate and opaque labels each require advancing to the next group. */
static int cmp_completion_support(const void *pa,const void *pb){
    const PgCompAcc *a=*(const PgCompAcc *const *)pa,*b=*(const PgCompAcc *const *)pb;
    if (a->total_paths!=b->total_paths) return a->total_paths>b->total_paths ? -1 : 1;
    if (a->total_times!=b->total_times) return a->total_times>b->total_times ? -1 : 1;
    return 0;
}

static void completion_replies(lp_idmap *acc,lp_idmap *labels,int32 lim,
                               MemoryContext ctx,QReplyVec *replies){
    size_t n=lp_idmap_count(acc);
    if (!n) return;
    const PgCompAcc **rank=MemoryContextAlloc(ctx,n*sizeof *rank);
    for (size_t i=0;i<n;i++) rank[i]=lp_idmap_at(acc,i);
    lp_sort(rank,n,sizeof *rank,cmp_completion_support);
    lp_strmap *seen=lp_strmap_sized(sizeof(bool));
    PG_TRY(); {
        for (size_t start=0;start<n && replies->n<(size_t)lim;) {
            size_t end=start+Min(n-start,(size_t)lim-replies->n);
            while (end<n && !cmp_completion_support(rank+end-1,rank+end)) end++;
            lp_id *ids=MemoryContextAlloc(ctx,(end-start)*sizeof *ids);
            for (size_t i=start;i<end;i++) ids[i-start]=rank[i]->id;
            lp_pg_realize_labels_map(ids,end-start,0,false,ctx,labels);
            pfree(ids);
            for (size_t i=start;i<end;i++) {
                const PgCompAcc *a=rank[i];
                const PgLabelEntry *le=lp_idmap_lookup(labels,&a->id);
                if (!lp_pg_continuation_label(le)) continue;
                bool fresh;
                lp_strmap_get(seen,(const uint8_t *)le->text,(size_t)le->len,&fresh);
                if (!fresh) continue;
                QReplyCand rc={le->text,le->len,(double)a->total_times,a->total_paths,(double)a->total_paths,0,0.0};
                lp_push(replies,rc);
            }
            start=end;
        }
    } PG_FINALLY(); {
        lp_strmap_free(seen);
    } PG_END_TRY();
}

/* Expand from both sets of readings. Breadth belongs to the beam of
 * connected paths at each reading, never the unrelated claims of a hub.
 * Keep the two half paths in handle space until that beam is selected. */
typedef struct {
    lp_id *path;
    int n;
    double cost, confidence;
    int64 matches;
} QConnection;

static int compare_connections(const void *a, const void *b)
{
    const QConnection *x = a, *y = b;
    int root = memcmp(x->path, y->path, sizeof(lp_id));
    if (root) return root;
    if (x->cost != y->cost) return x->cost < y->cost ? -1 : 1;
    if (x->confidence != y->confidence) return x->confidence > y->confidence ? -1 : 1;
    if (x->matches != y->matches) return x->matches > y->matches ? -1 : 1;
    if (x->n != y->n) return x->n < y->n ? -1 : 1;
    return memcmp(x->path, y->path, x->n * sizeof(lp_id));
}

static void reason_replies(lp_idmap *src, lp_idmap *dst, const lp_id *mids, int nmids,
                           int depth, int breadth, lp_idmap *lmap, lp_idmap *ili_map,
                           MemoryContext ctx, QReplyVec *replies)
{
    if (depth < 1 || breadth < 1 || nmids < 1)
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("reason requires a positive depth, breadth and resolved relations")));
    QHalfPath left, right;
    lp_pg_q_half_paths(src, depth - depth / 2, mids, nmids, &left);
    lp_pg_q_half_paths(dst, depth / 2, mids, nmids, &right);
    lp_vec(QConnection) paths = {0};
    for (int64 i = 0; i < left.count; i++) {
        CHECK_FOR_INTERRUPTS();
        const lp_id *meet = left.ids + i;
        const lp_reached *r = lp_frontier_find(right.frontier, meet);
        if (!r) continue;
        const lp_reached *l = lp_frontier_find(left.frontier, meet);
        if (!(l->hops + r->hops)) continue;
        lp_id *a, *b;
        double lr, ld, rr, rd;
        int64 lm, rm;
        int na = lp_pg_q_reconstruct_chain(left.frontier, left.meta, meet, &a, NULL, NULL, &lr, &ld, &lm);
        int nb = lp_pg_q_reconstruct_chain(right.frontier, right.meta, meet, &b, NULL, NULL, &rr, &rd, &rm);
        /* Shared prefixes in the two predecessor trees can meet more than
         * once. Do not turn the return through an earlier join into evidence. */
        bool cycle = false;
        for (int j = 0; j < na-1 && !cycle; j++)
            for (int k = 0; k < nb-1; k++)
                if (lp_id_eq(a+j,b+k)) { cycle = true; break; }
        if (cycle) { pfree(a); pfree(b); continue; }
        a = repalloc_array(a, lp_id, na + nb - 1);
        for (int k = nb-2; k >= 0; k--) a[na++] = b[k];
        pfree(b);
        double lc = l->hops ? lp_pg_q_conf(lr, ld) : 1.0;
        double rc = r->hops ? lp_pg_q_conf(rr, rd) : 1.0;
        QConnection c = {a, na, l->cost + r->cost, Min(lc,rc),
                         !l->hops ? rm : !r->hops ? lm : Min(lm,rm)};
        lp_push(&paths, c);
    }
    lp_pg_q_free_half(&left);
    lp_pg_q_free_half(&right);

    if (paths.n > 1) lp_sort(paths.v, paths.n, sizeof(QConnection), compare_connections);
    lp_idmap *req = lp_idmap_new();
    int width = 0;
    size_t kept = 0;
    for (size_t i = 0; i < paths.n; i++) {
        QConnection *p = paths.v+i, *prev = kept ? paths.v+kept-1 : NULL;
        if (!prev || !lp_id_eq(p->path, prev->path)) width = 0;
        if (width == breadth || (prev && p->n == prev->n &&
                !memcmp(p->path, prev->path, p->n * sizeof(lp_id)))) {
            pfree(p->path);
            continue;
        }
        for (int j=0; j<p->n; j++) lp_idmap_put(req, p->path+j, NULL);
        paths.v[kept++] = *p;
        width++;
    }
    if (kept)
        lp_pg_q_resolve_labels_with_ili(lp_idmap_keys(req), lp_idmap_count(req), NULL, 0, 0, ctx, lmap, ili_map);
    lp_idmap_free(req);
    for (size_t i = 0; i < kept; i++) {
        QConnection *p = paths.v+i;
        int len = 0;
        char *s = lp_pg_q_format_chain_string(p->path, p->n, lmap, ili_map, ctx, &len);
        QReplyCand answer = {s, len, p->confidence, p->matches, 0.0, 0, p->cost};
        lp_push(replies, answer);
        pfree(p->path);
    }
    lp_vec_free(&paths);
}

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
                   ? lp_pg_q_parse_bytea_ids(PG_GETARG_ARRAYTYPE_P(6), &n_ctx, "laplace_converse_intent")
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
        band_preds = lp_pg_q_parse_bands_and_rel(bands_arr, (is_walk || is_walk_beam) ? rel_str : NULL,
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
            lp_pg_q_expand_lang_codes(lang_str, lang_len, lang_set);
        if (ctx_ids && n_ctx > 0)
            lp_pg_q_build_context_boost(ctx_ids, n_ctx, ctx_boost);

        lp_id id_member = { { 0 } };
        lp_text_id(lp_pg_text_context(), "member", 6, &id_member);
        lp_mask claim_bits = lp_pg_kind_mask(LP_KIND_CLAIM);

        if (is_session) {
            QClaimCollect col = { .id_member=id_member };
            lp_pg_claims_each_direct(&topic, 1, -1, claim_bits, NULL, 0, 0, NULL, 0, 0, NULL, 0, lp_pg_q_claim_hit, &col);
            lp_idmap *req = lp_idmap_new();
            for (size_t i = 0; i < col.rows.n; i++) {
                lp_id peer = lp_id_eq(&col.rows.v[i].subj, &topic) ? col.rows.v[i].obj : col.rows.v[i].subj;
                lp_idmap_put(req, &peer, NULL);
            }
            lp_pg_q_resolve_labels_with_ili(lp_idmap_keys(req), lp_idmap_count(req), lang_str, lang_len, 0, qctx, lmap, ili_map);
            lp_idmap_free(req);

            for (size_t i = 0; i < col.rows.n; i++) {
                const QClaimRow *cr = &col.rows.v[i];
                lp_id peer = lp_id_eq(&cr->subj, &topic) ? cr->obj : cr->subj;
                if (lp_id_eq(&peer, &topic)) continue;
                char hx[33]; int llen = 0;
                const char *lbl = lp_pg_q_best_label(&peer, lmap, ili_map, hx, &llen);
                char *cp = MemoryContextAlloc(qctx, (Size)(llen + 1));
                memcpy(cp, lbl, (Size)llen); cp[llen] = '\0';
                QReplyCand rc = { cp, llen, cr->conf, cr->matches, lp_pg_q_ctx_score(ctx_boost, &peer), 0, 0.0 };
                lp_push(&replies, rc);
            }
            lp_vec_free(&col.rows);
            q_emit_dedup_replies(fcinfo, ts, td, &replies, lim);
        } else if (is_define || is_describe || is_related) {
            lp_id pred_ids[16];
            int npreds = 0;
            if (is_related) {
                if (lp_text_id(lp_pg_text_context(), rel_str, (size_t)rel_len, &pred_ids[0]))
                    npreds = 1;
            } else {
                npreds = lp_pg_q_text_ids_from_names(Q_DEF_RELS, lengthof(Q_DEF_RELS), pred_ids);
            }

            lp_idmap *seeds = lp_idmap_new();
            lp_pg_q_expand_lexical_seeds(&topic, (lang_str && lang_len > 0) ? lang_set : NULL, seeds);

            QClaimCollect dcol = { .id_member=id_member };
            if (npreds > 0 && lp_idmap_count(seeds) > 0) {
                lp_pg_claims_each_direct(lp_idmap_keys(seeds), (int)lp_idmap_count(seeds), -1, claim_bits,
                                         NULL, 0, 1, pred_ids, npreds, 0,
                                         (is_related && has_topic2) ? &topic2 : NULL,
                                         (is_related && has_topic2) ? 1 : 0,
                                         lp_pg_q_claim_hit, &dcol);
            }

            PgRoutes *xroutes = is_describe ? lp_pg_routes_optional() : NULL;
            QClaimCollect xcol = {
                .id_member = id_member,
                .routes = xroutes,
                .hw = lp_pg_highway(),
                .anchors = &topic,
                .filter_structural = true
            };
            lp_idmap *xpack = is_describe ? lp_idmap_new() : NULL;
            lp_idmap *xfeat = is_describe ? lp_idmap_new() : NULL;
            if (is_describe) {
                lp_id *xrefuse = NULL;
                int nxrefuse = xroutes ? lp_pg_route_refusals(xroutes, &xrefuse) : 0;
                lp_pg_claims_each_direct(&topic, 1, -1, claim_bits, xrefuse, nxrefuse, 1, NULL, 0, 0, NULL, 0, lp_pg_q_claim_hit, &xcol);
                if (xrefuse) pfree(xrefuse);
                if (xroutes) lp_pg_routes_resolve(xroutes);
                if (xcol.rows.n > 0) {
                    lp_idmap *tchk = lp_idmap_new();
                    for (size_t i = 0; i < xcol.rows.n; i++) {
                        if (xcol.rows.v[i].nparts >= 3 && lp_pg_internal_head(xroutes, &xcol.rows.v[i].rel)) continue;
                        lp_idmap_put(tchk, &xcol.rows.v[i].obj, NULL);
                    }
                    lp_pg_classify_claim_targets(xcol.hw, lp_idmap_keys(tchk), lp_idmap_count(tchk), xpack, xfeat);
                    lp_idmap_free(tchk);
                }
            }

            lp_idmap *req = lp_idmap_new();
            for (size_t i = 0; i < dcol.rows.n; i++) lp_idmap_put(req, &dcol.rows.v[i].obj, NULL);
            for (size_t i = 0; i < xcol.rows.n; i++) {
                const QClaimRow *cr = &xcol.rows.v[i];
                if (cr->nparts >= 3 && lp_pg_internal_head(xroutes, &cr->rel)) continue;
                if (xpack && lp_idmap_find(xpack, &cr->obj) >= 0) continue;
                if (cr->nparts == 2 && xfeat && lp_idmap_find(xfeat, &cr->obj) >= 0) continue;
                lp_idmap_put(req, &cr->rel, NULL);
                lp_idmap_put(req, &cr->obj, NULL);
            }
            lp_pg_q_resolve_labels_with_ili(lp_idmap_keys(req), lp_idmap_count(req), lang_str, lang_len, 0, qctx, lmap, ili_map);
            lp_idmap_free(req);

            for (size_t i = 0; i < dcol.rows.n; i++) {
                const QClaimRow *cr = &dcol.rows.v[i];
                if (is_related && has_topic2 && !lp_id_eq(&cr->obj, &topic2)) continue;
                char hx[33]; int olen = 0;
                const char *olbl = lp_pg_q_best_label(&cr->obj, lmap, ili_map, hx, &olen);
                if (olen <= 0) continue;
                char *cp = MemoryContextAlloc(qctx, (Size)(olen + 1));
                memcpy(cp, olbl, (Size)olen); cp[olen] = '\0';
                double bst = (is_describe ? 1.0 : 0.0) + lp_pg_q_ctx_score(ctx_boost, &cr->subj) + lp_pg_q_ctx_score(ctx_boost, &cr->obj);
                QReplyCand rc = { cp, olen, cr->conf, cr->matches, bst, 0, 0.0 };
                lp_push(&replies, rc);
            }

            for (size_t i = 0; i < xcol.rows.n; i++) {
                const QClaimRow *cr = &xcol.rows.v[i];
                if (cr->nparts >= 3 && lp_pg_internal_head(xroutes, &cr->rel)) continue;
                if (xpack && lp_idmap_find(xpack, &cr->obj) >= 0) continue;
                if (cr->nparts == 2 && xfeat && lp_idmap_find(xfeat, &cr->obj) >= 0) continue;
                char rhx[33], ohx[33]; int rlen = 0, olen = 0;
                const char *rlbl = lp_pg_q_best_label(&cr->rel, lmap, NULL, rhx, &rlen);
                const char *olbl = lp_pg_q_best_label(&cr->obj, lmap, ili_map, ohx, &olen);
                StringInfoData sb;
                MemoryContext old = MemoryContextSwitchTo(qctx);
                initStringInfo(&sb);
                if (cr->nparts >= 3) {
                    appendBinaryStringInfo(&sb, rlbl, rlen);
                    appendStringInfoString(&sb, ": ");
                }
                appendBinaryStringInfo(&sb, olbl, olen);
                MemoryContextSwitchTo(old);
                QReplyCand rc = { sb.data, sb.len, cr->conf, cr->matches, lp_pg_q_ctx_score(ctx_boost, &cr->obj), 0, 0.0 };
                lp_push(&replies, rc);
            }
            if (xpack) lp_idmap_free(xpack);
            if (xfeat) lp_idmap_free(xfeat);
            if (xroutes) lp_pg_routes_free(xroutes);

            lp_vec_free(&xcol.rows);
            lp_vec_free(&dcol.rows);
            lp_idmap_free(seeds);
            q_emit_dedup_replies(fcinfo, ts, td, &replies, lim);
        } else if (is_what_is) {
            lp_id hyp_ids[8];
            int nhyp = lp_pg_q_text_ids_from_names(Q_HYP_RELS, lengthof(Q_HYP_RELS), hyp_ids);
            lp_idmap *seeds = lp_idmap_new();
            lp_pg_q_expand_lexical_seeds(&topic, (lang_str && lang_len > 0) ? lang_set : NULL, seeds);

            lp_frontier *f = NULL; lp_idmap *meta = NULL; lp_id *closed = NULL; int64 nclosed = 0;
            lp_pg_q_run_frontier_pull(lp_idmap_keys(seeds), (int)lp_idmap_count(seeds), NULL, 0,
                                      depth, breadth, hyp_ids, nhyp, true, &f, &meta, &closed, &nclosed);

            lp_idmap *req = lp_idmap_new();
            for (int64 i = 0; i < nclosed; i++) lp_idmap_put(req, &closed[i], NULL);
            lp_pg_q_resolve_labels_with_ili(lp_idmap_keys(req), lp_idmap_count(req), lang_str, lang_len, 0, qctx, lmap, ili_map);
            lp_idmap_free(req);

            for (int64 i = 0; i < nclosed; i++) {
                const lp_reached *r = lp_frontier_find(f, &closed[i]);
                const QPullMeta *pm = (const QPullMeta *)lp_idmap_lookup(meta, &closed[i]);
                if (!r || r->hops <= 0 || !pm) continue;
                if (lp_idmap_find(seeds, &closed[i]) >= 0) continue;
                char hx[33]; int llen = 0;
                const char *lbl = lp_pg_q_best_label(&closed[i], lmap, ili_map, hx, &llen);
                char *cp = MemoryContextAlloc(qctx, (Size)(llen + 1));
                memcpy(cp, lbl, (Size)llen); cp[llen] = '\0';
                QReplyCand rc = { cp, llen, lp_pg_q_conf(pm->rating, pm->deviation), pm->matches,
                                  lp_pg_q_ctx_score(ctx_boost, &closed[i]), r->hops, r->cost };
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
                lp_pg_q_expand_lexical_seeds(&topic, NULL, src_seeds);
                lp_pg_q_expand_lexical_seeds(&topic2, NULL, dst_seeds);
            }

            lp_id mid_buf[16];
            const lp_id *mids = NULL;
            int nmids = 0;
            if (is_is_a) {
                nmids = lp_pg_q_text_ids_from_names(Q_HYP_RELS, lengthof(Q_HYP_RELS), mid_buf);
                mids = mid_buf;
            } else if (is_reason) {
                if (rel_str && rel_len > 0) {
                    if (!lp_text_id(lp_pg_text_context(), rel_str, (size_t)rel_len, &mid_buf[0]))
                        ereport(ERROR, (errmsg("reason: failed to resolve requested relation")));
                    nmids = 1; mids = mid_buf;
                } else {
                    nmids = lp_pg_q_text_ids_from_names(Q_REASON_RELS, lengthof(Q_REASON_RELS), mid_buf);
                    mids = mid_buf;
                }
            }

            if (is_reason) {
                reason_replies(src_seeds, dst_seeds, mids, nmids, depth, breadth, lmap, ili_map, qctx, &replies);
            } else {
                bool req_dir = is_is_a || directed;

                lp_frontier *f = NULL; lp_idmap *meta = NULL; lp_id *closed = NULL; int64 nclosed = 0;
                lp_pg_q_run_frontier_pull(lp_idmap_keys(src_seeds), (int)lp_idmap_count(src_seeds),
                                          lp_idmap_keys(dst_seeds), (int)lp_idmap_count(dst_seeds),
                                          depth, breadth, mids, nmids, req_dir,
                                          &f, &meta, &closed, &nclosed);

                lp_idmap *req = lp_idmap_new();
                lp_idmap_put(req, &topic, NULL);
                lp_idmap_put(req, &topic2, NULL);
                for (int64 i = 0; i < nclosed; i++) lp_idmap_put(req, &closed[i], NULL);
                lp_pg_q_resolve_labels_with_ili(lp_idmap_keys(req), lp_idmap_count(req), NULL, 0, 0, qctx, lmap, ili_map);

                lp_idmap *cmap = lp_idmap_sized(sizeof(PgCoord4));
                if (is_astar && use_geometry) {
                    for (size_t ri = 0; ri < lp_idmap_count(req); ri++)
                        lp_idmap_put(cmap, lp_idmap_key(req, ri), NULL);
                    lp_pg_coords_load(cmap);
                }
                lp_idmap_free(req);

                const PgCoord4 *goal_c = (is_astar && use_geometry) ? (const PgCoord4 *)lp_idmap_lookup(cmap, &topic2) : NULL;

                for (int64 i = 0; i < nclosed; i++) {
                    if (lp_idmap_find(dst_seeds, &closed[i]) < 0) continue;
                    const lp_reached *r = lp_frontier_find(f, &closed[i]);
                    if (!r || r->hops <= 0) continue;
                    lp_id *chain;
                    bool fwd_ok = true; double mr = 1500.0, md = 350.0; int64 lm = 1;
                    int nn = lp_pg_q_reconstruct_chain(f, meta, &closed[i], &chain, NULL, &fwd_ok, &mr, &md, &lm);
                    if (req_dir && !fwd_ok) { pfree(chain); continue; }

                    double adj_cost = r->cost;
                    if (goal_c && goal_c->has && nn > 1) {
                        double dsum = 0.0; int dcnt = 0;
                        for (int k = 0; k < nn - 1; k++) {
                            const PgCoord4 *hc = (const PgCoord4 *)lp_idmap_lookup(cmap, &chain[k]);
                            if (hc && hc->has) {
                                dsum += lp_distance4(hc->x, goal_c->x);
                                dcnt++;
                            }
                        }
                        if (dcnt > 0) adj_cost += 0.1 * (dsum / (double)dcnt);
                    }

                    int sl = 0;
                    char *s = lp_pg_q_format_chain_string(chain, nn, lmap, ili_map, qctx, &sl);
                    pfree(chain);
                    QReplyCand rc = { s, sl, lp_pg_q_conf(mr, md), lm, 0.0, 0, adj_cost };
                    lp_push(&replies, rc);
                }

                lp_idmap_free(cmap);
                pfree(closed); lp_idmap_free(meta); lp_frontier_free(f);
            }
            lp_idmap_free(dst_seeds); lp_idmap_free(src_seeds);
            q_emit_dedup_replies(fcinfo, ts, td, &replies, lim);
        } else if (is_walk || is_walk_beam) {
            lp_frontier *f = NULL; lp_idmap *meta = NULL; lp_id *closed = NULL; int64 nclosed = 0;
            lp_pg_q_run_frontier_pull(&topic, 1, NULL, 0, depth, breadth,
                                      band_preds, n_band_preds, false,
                                      &f, &meta, &closed, &nclosed);

            lp_idmap *req = lp_idmap_new();
            for (int64 i = 0; i < nclosed; i++) lp_idmap_put(req, &closed[i], NULL);
            lp_pg_q_resolve_labels_with_ili(lp_idmap_keys(req), lp_idmap_count(req), NULL, 0, 0, qctx, lmap, ili_map);
            lp_idmap_free(req);

            for (int64 i = 0; i < nclosed; i++) {
                const lp_reached *r = lp_frontier_find(f, &closed[i]);
                if (!r || r->hops <= 0) continue;
                lp_id *chain;
                double mr = 1500.0, md = 350.0; int64 lm = 1;
                int nn = lp_pg_q_reconstruct_chain(f, meta, &closed[i], &chain, NULL, NULL, &mr, &md, &lm);
                int sl = 0;
                char *s = lp_pg_q_format_chain_string(chain, nn, lmap, ili_map, qctx, &sl);
                pfree(chain);
                double conf = lp_pg_q_conf(mr, md);
                QReplyCand rc = {
                    .reply = s,
                    .reply_len = sl,
                    .eff_mu = conf,
                    .witnesses = lm,
                    .boost = is_walk_beam ? conf : lp_pg_q_ctx_score(ctx_boost, &closed[i]),
                    .depth = is_walk_beam ? 0 : r->hops,
                    .cost = is_walk_beam ? 0.0 : r->cost
                };
                lp_push(&replies, rc);
            }
            pfree(closed); lp_idmap_free(meta); lp_frontier_free(f);
            q_emit_dedup_replies(fcinfo, ts, td, &replies, lim);
        } else if (is_band_facts) {
            lp_idmap *seeds = lp_idmap_new();
            lp_pg_q_expand_lexical_seeds(&topic, NULL, seeds);

            QClaimCollect col = { .id_member=id_member };
            lp_pg_claims_each_direct(lp_idmap_keys(seeds), (int)lp_idmap_count(seeds),
                                     -1, claim_bits, NULL, 0, 3,
                                     band_preds, n_band_preds, 0, NULL, 0, lp_pg_q_claim_hit, &col);

            lp_idmap *req = lp_idmap_new();
            for (size_t i = 0; i < col.rows.n; i++) {
                lp_idmap_put(req, &col.rows.v[i].subj, NULL);
                lp_idmap_put(req, &col.rows.v[i].rel, NULL);
                lp_idmap_put(req, &col.rows.v[i].obj, NULL);
            }
            lp_pg_q_resolve_labels_with_ili(lp_idmap_keys(req), lp_idmap_count(req), NULL, 0, 0, qctx, lmap, ili_map);
            lp_idmap_free(req);

            for (size_t i = 0; i < col.rows.n; i++) {
                const QClaimRow *cr = &col.rows.v[i];
                char shx[33], rhx[33], ohx[33]; int slen_l = 0, rlen = 0, olen = 0;
                const char *slbl = lp_pg_q_best_label(&cr->subj, lmap, ili_map, shx, &slen_l);
                const char *rlbl = lp_pg_q_best_label(&cr->rel, lmap, NULL, rhx, &rlen);
                const char *olbl = lp_pg_q_best_label(&cr->obj, lmap, ili_map, ohx, &olen);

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
            PgSegments seq = { 0 };
            for (int i = 0; i < n_ctx; i++) lp_push(&seq, ctx_ids[i]);
            lp_pg_continuation_topic(&topic, &seq);

            lp_idmap *acc = lp_idmap_sized(sizeof(PgCompAcc));
            lp_pg_collect_continuations(seq.v, (int)seq.n, acc);
            lp_vec_free(&seq);

            completion_replies(acc,lmap,lim,qctx,&replies);
            q_emit_dedup_replies(fcinfo,ts,td,&replies,lim);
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
