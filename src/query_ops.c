/* Shared zero-SPI Native C query kernels, witness trunk contained claim roster
 * (laplace_source_roster), and UAX #29 prompt language tally (laplace_prompt_languages). */
#include "query_ops_internal.h"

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

bool lp_pg_q_is_meta_rel(const char *s, int len)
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

lp_id *lp_pg_q_parse_bytea_ids(ArrayType *arr, int *out_n, const char *fn)
{
    lp_id *ids = lp_pg_parse_bytea_ids(arr, out_n, fn, true, true);
    if (*out_n <= 0) {
        pfree(ids);
        return NULL;
    }
    return ids;
}

int lp_pg_q_text_ids_from_names(const char *const *names, size_t count, lp_id *out)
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

bool lp_pg_q_hex_to_id(const char *hex, int len, lp_id *out)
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

void lp_pg_q_path3_visit(const lp_id *id, Datum path, Datum mask, void *ctx)
{
    (void)mask;
    lp_idmap *m = (lp_idmap *)ctx;
    if (!path) return;
    Geo g = geo_of(path);
    if (!g.p.n) return;
    QPath3 *e = lp_idmap_get(m, id, NULL);
    e->nparts = lp_path_len(g.p);
    lp_path_endpoints(g.p, &e->p0, &e->p2);
    /* The second occurrence can be in the first run. */
    e->p1 = g.p.n > 1 && lp_path_run(g.p, 0) == 1 ? lp_path_id(g.p, 1) : e->p0;
}

void lp_pg_q_claim_hit(const PgClaimHit *hit, void *ctx)
{
    QClaimCollect *c = (QClaimCollect *)ctx;
    if (!hit->path) return;
    Geo g = geo_of(hit->path);
    lp_claim_parts claim;
    if (!lp_claim_decode(g.p, &claim)) { geo_free(&g); return; }
    QClaimRow r = {
        .claim = hit->entity,
        .subj = claim.subj,
        .rel = claim.has_relation ? claim.rel : c->id_member,
        .obj = claim.obj,
        .nparts = claim.arity,
        .rating = hit->rating,
        .deviation = hit->deviation,
        .volatility = hit->volatility,
        .conf = lp_pg_q_conf(hit->rating, hit->deviation),
        .matches = hit->matches > 0 ? hit->matches : 1,
        .src_idx = (int)hit->i - 1
    };
    if (c->routes)
        r.local=lp_pg_local_step(c->routes,&claim,hit->mask,g.p,lp_id_eq(&claim.subj,c->anchors+r.src_idx));
    geo_free(&g);
    lp_push(&c->rows, r);
}

/* Expand ISO 639 equivalents for a language code into out_set */
void lp_pg_q_expand_lang_codes(const char *lang, int lang_len, lp_idmap *out_set)
{
    lp_text *tx = lp_pg_text_context();
    lp_id lid;
    if (!tx || lang_len <= 0 || !lp_text_id(tx, lang, (size_t)lang_len, &lid)) return;
    lp_idmap_put(out_set, &lid, NULL);

    const char *const iso_names[] = { "Part1", "Part2b", "Part2t", "Equivalent 639-1 identifier" };
    lp_id iso_rels[4];
    int niso = lp_pg_q_text_ids_from_names(iso_names, lengthof(iso_names), iso_rels);
    if (niso <= 0) return;

    QClaimCollect col = { 0 };
    lp_text_id(tx, "member", 6, &col.id_member);
    lp_pg_claims_each_direct(&lid, 1, -1, lp_pg_kind_mask(LP_KIND_CLAIM),
                             NULL, 0, 3, iso_rels, niso, 3, NULL, 0, lp_pg_q_claim_hit, &col);
    for (size_t i = 0; i < col.rows.n; i++) {
        lp_id other = lp_id_eq(&col.rows.v[i].subj, &lid) ? col.rows.v[i].obj : col.rows.v[i].subj;
        lp_idmap_put(out_set, &other, NULL);
    }
    lp_vec_free(&col.rows);
}

/* Expand topic into [topic, senses..., ili_synsets...], optionally filtered by lang_set */
void lp_pg_q_expand_lexical_seeds(const lp_id *topic, const lp_idmap *lang_set,
                                  lp_idmap *out_seeds)
{
    lp_idmap_put(out_seeds, topic, NULL);
    lp_id sense_rels[3];
    int nsense = lp_pg_q_text_ids_from_names(Q_SENSE_RELS, lengthof(Q_SENSE_RELS), sense_rels);
    if (nsense <= 0) return;

    QClaimCollect col = { 0 };
    lp_text_id(lp_pg_text_context(), "member", 6, &col.id_member);
    lp_pg_claims_each_direct(topic, 1, -1, lp_pg_kind_mask(LP_KIND_CLAIM),
                             NULL, 0, 1, sense_rels, nsense, 3, NULL, 0, lp_pg_q_claim_hit, &col);
    if (col.rows.n == 0) return;

    lp_idmap *pmap = lp_idmap_sized(sizeof(QPath3));
    lp_vec(lp_id) sids = { 0 };
    for (size_t i = 0; i < col.rows.n; i++) lp_push(&sids, col.rows.v[i].obj);
    lp_pg_lookup_paths(sids.v, sids.n, false, lp_pg_q_path3_visit, pmap);

    lp_vec(lp_id) kept_senses = { 0 };
    for (size_t i = 0; i < sids.n; i++) {
        const QPath3 *sp = (const QPath3 *)lp_idmap_lookup(pmap, &sids.v[i]);
        if (lang_set && lp_idmap_count(lang_set) > 0) {
            if (!sp || sp->nparts < 2 || lp_idmap_find((lp_idmap *)lang_set, &sp->p1) < 0)
                continue;
        }
        lp_idmap_put(out_seeds, &sids.v[i], NULL);
        lp_push(&kept_senses, sids.v[i]);
        if (sp && sp->nparts >= 3)
            lp_idmap_put(out_seeds, &sp->p2, NULL);
    }

    if (kept_senses.n > 0) {
        lp_id id_ref;
        if (lp_text_id(lp_pg_text_context(), "reference", 9, &id_ref)) {
            QClaimCollect rcol = { .id_member=col.id_member };
            lp_pg_claims_each_direct(kept_senses.v, (int)kept_senses.n, -1, lp_pg_kind_mask(LP_KIND_CLAIM),
                                     NULL, 0, 1, &id_ref, 1, 3, NULL, 0, lp_pg_q_claim_hit, &rcol);
            for (size_t i = 0; i < rcol.rows.n; i++)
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
void lp_pg_q_build_context_boost(const lp_id *ctx_ids, int n_ctx, lp_idmap *boost_map)
{
    if (!ctx_ids || n_ctx <= 0) return;
    QClaimCollect col = { 0 };
    lp_text_id(lp_pg_text_context(), "member", 6, &col.id_member);
    lp_pg_claims_each_direct(ctx_ids, n_ctx, -1, lp_pg_kind_mask(LP_KIND_CLAIM),
                             NULL, 0, 0, NULL, 0, 0, NULL, 0, lp_pg_q_claim_hit, &col);
    for (int i = 0; i < n_ctx; i++)
        (*(double *)lp_idmap_get(boost_map, &ctx_ids[i], NULL)) += 1.0;
    for (size_t i = 0; i < col.rows.n; i++) {
        (*(double *)lp_idmap_get(boost_map, &col.rows.v[i].subj, NULL)) += 1.0;
        (*(double *)lp_idmap_get(boost_map, &col.rows.v[i].obj, NULL)) += 1.0;
    }
    lp_vec_free(&col.rows);
}

double lp_pg_q_ctx_score(lp_idmap *boost_map, const lp_id *id)
{
    if (!boost_map || lp_idmap_count(boost_map) == 0) return 0.0;
    const double *v = (const double *)lp_idmap_lookup(boost_map, id);
    return v ? *v : 0.0;
}

/* Format label with automatic CILI lemma resolution for i[0-9]+ IDs */
void lp_pg_q_resolve_labels_with_ili(const lp_id *ids, size_t n, const char *lang, int lang_len,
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

const char *lp_pg_q_best_label(const lp_id *id, lp_idmap *lmap, lp_idmap *ili_map,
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

/* Parse governed band array (1..5) into deduplicated predicate IDs; fail loud on unknown band. */
lp_id *lp_pg_q_parse_bands_and_rel(ArrayType *bands_arr, const char *rel_str, int rel_len,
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

void lp_pg_q_coord_visit(int64 ord, const lp_id *id, int16 tier, Datum coord, int64 hilbert, void *ctx)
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
int lp_pg_q_reconstruct_chain(const lp_frontier *f, lp_idmap *meta_map, const lp_id *leaf,
                              lp_id **chain_out, lp_id **claims_out,
                              bool *all_forward, double *min_rating, double *min_dev, int64 *last_matches)
{
    const lp_reached *end = lp_frontier_find(f, leaf);
    if (!end || end->hops >= MaxAllocSize / sizeof(lp_id))
        ereport(ERROR, (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED), errmsg("invalid or oversized frontier path")));
    int n_nd = (int)end->hops + 1;
    *chain_out = palloc_array(lp_id, n_nd);
    if (claims_out) *claims_out = palloc_array(lp_id, n_nd - 1);
    lp_id cur = *leaf;
    bool fwd_ok = true;
    double mr = 1500.0, md = 350.0;
    bool has_r = false;
    int64 lm = 1;

    (*chain_out)[n_nd - 1] = cur;
    for (int pos = n_nd - 2; pos >= 0; pos--) {
        const QPullMeta *pm = lp_idmap_lookup(meta_map, &cur);
        if (!pm) ereport(ERROR, (errmsg("incomplete frontier predecessor chain")));
        if (!pm->forward_edge) fwd_ok = false;
        if (!has_r) {
            mr = pm->rating; md = pm->deviation; lm = pm->matches > 0 ? pm->matches : 1; has_r = true;
        } else if (pm->rating < mr) {
            mr = pm->rating; md = pm->deviation;
        }
        if (claims_out) (*claims_out)[pos] = pm->claim;
        (*chain_out)[pos] = cur = pm->from;
    }
    if (all_forward) *all_forward = fwd_ok;
    if (min_rating) *min_rating = mr;
    if (min_dev) *min_dev = md;
    if (last_matches) *last_matches = lm;
    return n_nd;
}

/* Cost determines settlement, not the set of keys in a database read.
 * Read all pending open endpoints together. Scatter each ranked list
 * once and consume it only when the original frontier settles its key. */
static void pull_pending(lp_idmap *pending,lp_idmap *edges,PgRoutes *routes,lp_idmap *meta,
                         const lp_frontier *f,int max_hops,
                         const lp_id *member,int64 fan,lp_mask bits,
                         const lp_id *middles,int nmiddles,bool directed)
{
    size_t n=lp_idmap_count(pending),count=0;
    if (!n) return;
    if (n>MaxAllocSize/sizeof(lp_id)) ereport(ERROR,(errmsg("pull frontier exceeds ordinal range")));
    lp_id *ids=palloc_array(lp_id,n);
    for (size_t i=0;i<n;i++) {
        const lp_id *id=lp_idmap_key(pending,i);
        const QPullMeta *arrival=lp_idmap_lookup(meta,id);
        const lp_reached *state=lp_frontier_find(f,id);
        if (state && state->hops<(uint32)max_hops && (!arrival || !arrival->terminal))
            ids[count++]=*id;
    }
    QClaimCollect col={.id_member=*member,.routes=routes,.anchors=ids};
    lp_id *refused=NULL;
    int nrefused=routes ? lp_pg_route_refusals(routes,&refused) : 0;
    lp_pg_claims_each_direct(ids,(int)count,fan,bits,refused,nrefused,directed ? 1 : 3,
                             middles,nmiddles,3,NULL,0,lp_pg_q_claim_hit,&col);
    if (refused) pfree(refused);
    if (routes) lp_pg_routes_resolve(routes);
    for (size_t i=0;i<count;i++)
        *(QClaimVec *)lp_idmap_get(edges,ids+i,NULL)=(QClaimVec){0};
    for (size_t i=0;i<col.rows.n;i++) {
        QClaimRow row=col.rows.v[i];
        if (routes && lp_pg_internal_head(routes,&row.rel)) continue;
        QClaimVec *v=lp_idmap_lookup(edges,ids+row.src_idx);
        lp_push(v,row);
    }
    lp_vec_free(&col.rows);
    pfree(ids);
    lp_idmap_clear(pending);
}

void lp_pg_q_run_frontier_pull(const lp_id *seeds, int nseeds, const lp_id *goals, int ngoals,
                               int max_hops, int64 fan,
                               const lp_id *middles, int nmiddles, bool require_directed,
                               lp_frontier **out_f, lp_idmap **out_meta,
                               lp_id **out_closed, int64 *out_nclosed)
{
    if (max_hops < 1 || fan < 1)
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE), errmsg("depth and breadth must be positive")));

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
    /* A named relation is an explicit traversal instruction. */
    PgRoutes *routes=nmiddles ? NULL : lp_pg_routes();
    lp_idmap *pending=lp_idmap_new(),*edges=lp_idmap_sized(sizeof(QClaimVec));
    for (int i=0;i<nseeds;i++) lp_idmap_put(pending,seeds+i,NULL);
    /* A result count cannot bound the number of intermediate vertices. */
    Size capacity = Max(nseeds, 1);
    lp_id *closed = palloc_array(lp_id, capacity);
    int64 nclosed = 0;
    lp_mask claim_bits = lp_pg_kind_mask(LP_KIND_CLAIM);
    lp_id id_member = { { 0 } };
    lp_text_id(lp_pg_text_context(), "member", 6, &id_member);

    while ((!goal_set || goals_left > 0)) {
        CHECK_FOR_INTERRUPTS();
        lp_reached batch[64];
        int nb = 0;
        const lp_reached *x;
        /* Only settle equal-cost entries together. A cheaper pending vertex
         * can otherwise relax a more expensive entry in the same batch. */
        double least = lp_frontier_least(f);
        while (nb < (int)lengthof(batch) && lp_frontier_least(f) == least && (!goal_set || goals_left > 0) && (x = lp_frontier_next(f))) {
            batch[nb++] = *x;
            if ((Size)nclosed == capacity) {
                capacity = Min(capacity * 2, MaxAllocSize / sizeof(lp_id));
                if ((Size)nclosed == capacity)
                    ereport(ERROR, (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED), errmsg("frontier exceeds PostgreSQL allocation size")));
                closed = repalloc_array(closed, lp_id, capacity);
            }
            closed[nclosed++] = x->id;
            if (goal_set && lp_idmap_find(goal_set, &x->id) >= 0 && goals_left > 0)
                goals_left--;
        }
        if (nb == 0) break;

        lp_id exp[lengthof(batch)];
        int nexp = 0;
        for (int k = 0; k < nb; k++) {
            const QPullMeta *prior=lp_idmap_lookup(meta,&batch[k].id);
            if ((int)batch[k].hops < max_hops && (!prior || !prior->terminal))
                exp[nexp++] = batch[k].id;
        }
        if (nexp == 0) continue;

        for (int k=0;k<nexp;k++) {
            if (lp_idmap_find(edges,exp+k)<0) {
                pull_pending(pending,edges,routes,meta,f,max_hops,&id_member,fan,claim_bits,middles,nmiddles,require_directed);
                break;
            }
        }
        for (int k=0;k<nexp;k++) {
          QClaimVec *list=lp_idmap_lookup(edges,exp+k);
          if (!list) ereport(ERROR,(errmsg("missing settled pull frontier")));
          int64 used=0;
          for (size_t i=0;i<list->n && used<fan;i++) {
            const QClaimRow *cr=&list->v[i];
            const lp_reached *at = lp_frontier_find(f, &exp[k]);
            if (!at) continue;
            bool is_fwd = lp_id_eq(&cr->subj, &at->id);
            if (require_directed && !is_fwd) continue;
            lp_id target = is_fwd ? cr->obj : cr->subj;
            if (lp_id_eq(&target, &at->id)) continue;
            const lp_reached *prev = lp_frontier_find(f, &target);
            if (prev && prev->closed && prev->cost <= at->cost) continue;

            used++;
            lp_rating gr = { cr->rating, cr->deviation, cr->volatility };
            double step_cost = lp_cost(&gr, 400.0, 0.25);
            /* Insertion may relocate the frontier storage. */
            lp_id from = at->id;
            if (lp_frontier_reach(f, &target, &from, &cr->claim, at->cost + step_cost, 0, at->hops + 1)) {
                QPullMeta *pm = (QPullMeta *)lp_idmap_get(meta, &target, NULL);
                pm->from = from;
                pm->claim = cr->claim;
                pm->rel = cr->rel;
                pm->rating = cr->rating;
                pm->deviation = cr->deviation;
                pm->matches = cr->matches;
                pm->forward_edge = is_fwd;
                pm->terminal = cr->local;
                if (!cr->local && (int)lp_frontier_find(f,&target)->hops<max_hops &&
                    lp_idmap_find(edges,&target)<0)
                    lp_idmap_put(pending,&target,NULL);
            }
          }
          lp_vec_free(list);
        }
    }
    for (size_t i=0;i<lp_idmap_count(edges);i++) {
        QClaimVec *list=lp_idmap_at(edges,i);
        lp_vec_free(list);
    }
    lp_idmap_free(edges);
    lp_idmap_free(pending);
    lp_pg_routes_free(routes);
    if (goal_set) lp_idmap_free(goal_set);

    *out_f = f;
    *out_meta = meta;
    *out_closed = closed;
    *out_nclosed = nclosed;
}

char *lp_pg_q_format_chain_string(const lp_id *chain, int n_nodes, lp_idmap *lmap, lp_idmap *ili_map,
                                  MemoryContext ctx, int *out_len)
{
    StringInfoData buf;
    MemoryContext old = MemoryContextSwitchTo(ctx);
    initStringInfo(&buf);
    for (int i = 0; i < n_nodes; i++) {
        if (i > 0) appendStringInfoString(&buf, " -> ");
        char hx[33]; int llen = 0;
        const char *lbl = lp_pg_q_best_label(&chain[i], lmap, ili_map, hx, &llen);
        appendBinaryStringInfo(&buf, lbl, llen);
    }
    MemoryContextSwitchTo(old);
    *out_len = buf.len;
    return buf.data;
}

/* ---------------------------------------------------------------- laplace_source_roster */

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
        /* A series may lack a renderable claim. Qualify before counting output rows. */
        for (size_t i = 0; i < series.n; i++) {
            if (series.v[i].games > 0.0)
                lp_push(&cids, series.v[i].claim);
        }
        if (cids.n > 0) {
            lp_pg_lookup_paths(cids.v, cids.n, false, lp_pg_q_path3_visit, pmap);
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

/* ---------------------------------------------------------------- laplace_prompt_languages */

typedef struct {
    const uint8_t *text;
    const lp_layout *layout;
    const lp_field *alphabetic;
    uint32_t yes;
    lp_idmap *words;
} PromptSegments;

static void prompt_word(void *sink, size_t offset, size_t length, const lp_ref *ref)
{
    PromptSegments *segments = sink;
    size_t pos = 0;
    uint32_t cp;
    while (pos < length && lp_utf8_next(segments->text + offset, length, &pos, &cp)) {
        if (lp_flags_get(segments->layout, cp, segments->alphabetic) == segments->yes) {
            (*(int32 *)lp_idmap_get(segments->words, &ref->id, NULL))++;
            break;
        }
    }
}

/* A language slot alone is insufficient: an ISO identifier can also be a
 * dependency relation (for example obl). Follow the typed, standing-bearing
 * claim first. For a sense, the lexicalization must belong to this lemma. */
static void prompt_language_evidence(lp_idmap *words, lp_idmap *counts)
{
    static const char *const predicates[] = { "lexical sense", "sense", "language" };
    lp_id relations[lengthof(predicates)], language;
    int n = lp_pg_q_text_ids_from_names(predicates, lengthof(predicates), relations);
    if (n != lengthof(predicates) ||
        !lp_text_id(lp_pg_text_context(), "language", 8, &language))
        ereport(ERROR, (errmsg("Cannot resolve prompt language predicates")));
    const lp_highway *hw = lp_pg_highway();
    const lp_list *languages = lp_highway_list(hw, "language");
    if (!languages) ereport(ERROR, (errmsg("The active highway lacks the language list")));

    QClaimCollect claims = { 0 };
    lp_idmap *senses = lp_idmap_sized(sizeof(QPath3));
    lp_idmap *seen = lp_idmap_new();
    PG_TRY();
    {
        lp_pg_claims_each_direct(lp_idmap_keys(words), (int)lp_idmap_count(words), -1,
                                 lp_pg_kind_mask(LP_KIND_CLAIM), NULL, 0, 1, relations, n, 3, NULL, 0,
                                 lp_pg_q_claim_hit, &claims);
        for (size_t i = 0; i < claims.rows.n; i++) {
            const QClaimRow *row = &claims.rows.v[i];
            if (!lp_id_eq(&row->rel, &language)) lp_idmap_put(senses, &row->obj, NULL);
        }
        if (lp_idmap_count(senses))
            lp_pg_lookup_paths(lp_idmap_keys(senses), lp_idmap_count(senses), false, lp_pg_q_path3_visit, senses);
        for (size_t i = 0; i < claims.rows.n; i++) {
            const QClaimRow *row = &claims.rows.v[i];
            lp_id lang = row->obj;
            if (!lp_id_eq(&row->rel, &language)) {
                const QPath3 *sense = lp_idmap_lookup(senses, &row->obj);
                if (!sense || sense->nparts != 3 || !lp_id_eq(&sense->p0, &row->subj)) continue;
                lang = sense->p1;
            }
            if (lp_highway_slot(hw, languages, &lang) < 0) continue;
            /* One vote per supported occurrence in each language, irrespective
             * of how many dictionary senses or aliases support the binding. */
            lp_id pair[2] = { row->subj, lang }, key;
            lp_id_compose(pair, 2, &key);
            bool fresh;
            lp_idmap_put(seen, &key, &fresh);
            if (fresh)
                *(int32 *)lp_idmap_get(counts, &lang, NULL) += *(int32 *)lp_idmap_lookup(words, &row->subj);
        }
    }
    PG_FINALLY();
    {
        lp_vec_free(&claims.rows);
        lp_idmap_free(seen);
        lp_idmap_free(senses);
    }
    PG_END_TRY();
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
    lp_idmap *wset = lp_idmap_sized(sizeof(int32));
    lp_idmap *lcounts = lp_idmap_sized(sizeof(int32));
    lp_idmap *lmap = lp_idmap_sized(sizeof(PgLabelEntry));

    PG_TRY();
    {
        /* The children of a one-word prompt are its graphemes. Ask the
         * decomposer for word occurrences at every structural height. */
        const lp_layout *fl = lp_pg_flags();
        const lp_field *alpha = lp_flags_field(fl, "Alphabetic");
        int32 yes = alpha ? lp_flags_value(fl, alpha, "Yes") : -1;
        if (yes < 0) ereport(ERROR, (errmsg("Missing Unicode Alphabetic property")));
        PromptSegments segments = { (const uint8_t *)VARDATA_ANY(t_prompt), fl, alpha, (uint32_t)yes, wset };
        lp_text_segments(lp_pg_text_context(), segments.text, (size_t)plen, prompt_word, &segments);

        if (lp_idmap_count(wset) > 0) {
            prompt_language_evidence(wset, lcounts);

            size_t nlc = lp_idmap_count(lcounts);
            if (nlc > 0) {
                lp_pg_realize_labels_map(lp_idmap_keys(lcounts), nlc, 32, true, pctx, lmap);
                lp_vec(QLangScore) scores = { 0 };
                for (size_t i = 0; i < nlc; i++) {
                    const lp_id *lid = lp_idmap_key(lcounts, i);
                    int32 sc = *(const int32 *)lp_idmap_at(lcounts, i);
                    const PgLabelEntry *le = (const PgLabelEntry *)lp_idmap_lookup(lmap, lid);
                    if (!le || le->is_hex || !le->text || le->len <= 0) continue;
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
