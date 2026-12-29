/* Zero-SPI multi-round balanced per-occurrence coupling field
 * (laplace_response_field). */
#include "read_ops_internal.h"

typedef struct { lp_id id; lp_id *v; int nv; double d; } RfCurve;
typedef lp_vec(RfCurve) RfCurves;

static int cmp_rf_curve(const void *a, const void *b)
{
    double x = ((const RfCurve *)a)->d, y = ((const RfCurve *)b)->d;
    return x < y ? -1 : x > y ? 1 : memcmp(((const RfCurve *)a)->id.b, ((const RfCurve *)b)->id.b, sizeof(lp_id));
}

static void rf_nominate_curve(RfCurves *cv, lp_idmap *seen, const lp_id *id, Datum path, MemoryContext ctx)
{
    bool fresh = false;
    lp_idmap_put(seen, id, &fresh);
    if (!fresh) return;
    ScopedGeo g = geo_of(path);
    size_t n = curve_length(g.p);
    if (n < 2) { geo_free(&g); return; }
    RfCurve *c = lp_vec_add(cv);
    c->id = *id;
    c->v = MemoryContextAlloc(ctx, sizeof(lp_id) * n);
    c->nv = (int)lp_path_expand(g.p, c->v, n);
    c->d = INFINITY;
    geo_free(&g);
}

typedef struct { RfCurves *cv; lp_idmap *seen; MemoryContext ctx; } RfKnnNom;
static void rf_knn_path(const lp_id *id, Datum path, Datum mask, void *context)
{
    (void)mask;
    RfKnnNom *k = context;
    if (path) rf_nominate_curve(k->cv, k->seen, id, path, k->ctx);
}

/* Compact sorted 1-based occurrence origin list (supports arbitrary seed counts). */
typedef struct {
    int32 *v;
    int n;
    int cap;
} RfOrigins;

static void rf_origins_add(RfOrigins *o, int32 occ, MemoryContext ctx)
{
    for (int i = 0; i < o->n; i++) {
        if (o->v[i] == occ) return;
    }
    if (o->n == o->cap) {
        int ncap = o->cap ? o->cap * 2 : 4;
        int32 *nv = MemoryContextAlloc(ctx, sizeof(int32) * (Size)ncap);
        if (o->n > 0) memcpy(nv, o->v, sizeof(int32) * (Size)o->n);
        o->v = nv;
        o->cap = ncap;
    }
    int pos = o->n;
    while (pos > 0 && o->v[pos - 1] > occ) {
        o->v[pos] = o->v[pos - 1];
        pos--;
    }
    o->v[pos] = occ;
    o->n++;
}

static bool rf_origins_has(const RfOrigins *o, int32 occ)
{
    for (int i = 0; i < o->n; i++) {
        if (o->v[i] == occ) return true;
        if (o->v[i] > occ) return false;
    }
    return false;
}

static void rf_origins_merge(RfOrigins *dst, const RfOrigins *src, MemoryContext ctx)
{
    for (int i = 0; i < src->n; i++) rf_origins_add(dst, src->v[i], ctx);
}

typedef struct {
    int32 round;
    int32 occ;
    bool has_source;
    lp_id source;
    lp_id target;
    int16 route;
    bool has_claim;
    lp_id claim;
    bool has_relation;
    lp_id relation;
    double rating;
    double deviation;
    double volatility;
    double confidence;
    int64 matches;
    int64 witnesses;
    int16 tier;
    bool has_distance;
    double distance;
    bool has_outbound;
    bool outbound;
    bool assignment;
    RfOrigins origins;
    lp_id *bindings;
    int nbindings;
    lp_id *vertices;
    int nvertices;
} RfRow;

typedef lp_vec(RfRow) RfRows;

typedef struct {
    RfRows *rows;
    const lp_id *seeds;
    const int *orig_idx;
    int group_n;
    int nearest;
    RfCurves *cv;
    lp_idmap *seen_curves;
    MemoryContext ctx;
} RfContainCollect;

static void rf_contain_hit(const PgHolderHit *hit, void *context)
{
    RfContainCollect *c = context;
    if (hit->hub || !hit->path) return;
    int64 gidx = hit->ordinal - 1;
    if (gidx < 0 || gidx >= c->group_n) return;
    int orig = c->orig_idx[gidx];
    RfRow *r = lp_vec_add(c->rows);
    r->round = 1;
    r->occ = orig + 1;
    r->has_source = true;
    r->source = c->seeds[orig];
    r->target = hit->entity;
    r->route = 1;
    r->tier = hit->tier;
    rf_origins_add(&r->origins, orig + 1, c->ctx);
    if (c->nearest > 0)
        rf_nominate_curve(c->cv, c->seen_curves, &hit->entity, hit->path, c->ctx);
}

/* Holder heap scan order varies with storage. Select the closest structural
 * tiers first and break ties by identity, after reading the full posting. */
static int cmp_rf_container(const void *a, const void *b)
{
    const RfRow *x = a, *y = b;
    if (x->occ != y->occ) return x->occ < y->occ ? -1 : 1;
    if (x->tier != y->tier) return x->tier < y->tier ? -1 : 1;
    return memcmp(x->target.b, y->target.b, sizeof(lp_id));
}

typedef struct {
    lp_id id;
    int32 primary_occ;
    RfOrigins origins;
    lp_vec(lp_id) bindings;
} RfRoundSeed;

static Datum response_field(FunctionCallInfo fcinfo, bool shared)
{
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, shared ? "laplace_shared_targets" : "laplace_response_field", &td);
    if (PG_ARGISNULL(0)) PG_RETURN_NULL();

    /* Unspecified breadth must not discard a binding before the next
     * requested round. A positive keep is an explicit bounded traversal,
     * per origin and route. No allocation uses the unbounded sentinel. */
    bool bounded = PG_NARGS() > 1 && !PG_ARGISNULL(1);
    int32 requested = bounded ? PG_GETARG_INT32(1) : 0;
    size_t keep = bounded ? (size_t)requested : SIZE_MAX;
    int32 max_rounds = shared ? 1 : (PG_NARGS() > 2 && !PG_ARGISNULL(2)) ? PG_GETARG_INT32(2) : 2;
    int32 nearest = (PG_NARGS() > 3 && !PG_ARGISNULL(3)) ? PG_GETARG_INT32(3) : 0;
    const bool handles = td->natts == 18;
    const int lang_arg = shared ? 2 : handles ? 4 : 5;
    int32 max_text = (!handles && PG_NARGS() > 4 && !PG_ARGISNULL(4)) ? PG_GETARG_INT32(4) : 160;
    char *pref_lang_str = NULL;
    int pref_lang_len = 0;
    if (PG_NARGS() > lang_arg && !PG_ARGISNULL(lang_arg)) {
        text *pt = PG_GETARG_TEXT_PP(lang_arg);
        pref_lang_len = VARSIZE_ANY_EXHDR(pt);
        if (pref_lang_len > 0)
            pref_lang_str = pnstrdup(VARDATA_ANY(pt), (Size)pref_lang_len);
    }

    if (bounded && requested < 1) {
        if (pref_lang_str) pfree(pref_lang_str);
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_response_field: keep must be >= 1 (got %d)", requested)));
    }
    if (max_rounds < 1) {
        if (pref_lang_str) pfree(pref_lang_str);
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_response_field: max_rounds must be positive (got %d)", max_rounds)));
    }
    if (nearest < 0) {
        if (pref_lang_str) pfree(pref_lang_str);
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_response_field: nearest must be >= 0 (got %d)", nearest)));
    }
    if (max_text < 0) {
        if (pref_lang_str) pfree(pref_lang_str);
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_response_field: max_text must be >= 0 (got %d)", max_text)));
    }

    int nocc = 0;
    ArrayType *input = PG_GETARG_ARRAYTYPE_P(0);
    lp_id *seeds = handles ? ids_of(input, &nocc) : lp_pg_ro_bytea_array_to_ids(input, "laplace_response_field", &nocc);
    if (nocc <= 0) {
        pfree(seeds);
        if (pref_lang_str) pfree(pref_lang_str);
        PG_RETURN_NULL();
    }

    MemoryContext caller = CurrentMemoryContext;
    MemoryContext rfctx = AllocSetContextCreate(caller, "laplace_response_field", ALLOCSET_DEFAULT_SIZES);
    RfRows rows = { 0 };
    RfCurves cv = { 0 };
    RfPrefLang pref_lang = { 0 };
    lp_idmap *desc_rels = lp_idmap_new();
    PgRoutes *properties = lp_pg_routes();
    lp_idmap *lex_rels = lp_idmap_new();
    lp_idmap *seen_curves = lp_idmap_new();
    lp_idmap *seen_claims = lp_idmap_new();
    lp_idmap *expanded_anchors = lp_idmap_new();
    lp_idmap *entity_origins = lp_idmap_sized(sizeof(RfOrigins));
    lp_idmap *witness_counts = lp_idmap_sized(sizeof(int64));
    lp_idmap *label_map = handles ? NULL : lp_idmap_sized(sizeof(PgLabelEntry));

    PG_TRY();
    {
        lp_id id_language=lp_pg_locale_predicate();
        if (pref_lang_str) {
            lp_pg_ro_pref_lang_init(&pref_lang, pref_lang_str, pref_lang_len, rfctx);
            if (pref_lang.active) {
                lp_pg_ro_build_desc_rels(desc_rels);
                lp_pg_ro_build_lex_rels(lex_rels);
            }
        }

        for (int i = 0; i < nocc; i++)
            lp_idmap_put(expanded_anchors, &seeds[i], NULL);

        /* ---- Round 1: strands (route 0) ---- */
        /* Language eligibility, opposite endpoint, ties and prior visits are
         * resolved after the index probe. No finite overfetch factor suffices. */
        RfStrandCollect sc1 = { .anchors = seeds, .nanchors = nocc, .properties = properties };
        lp_pg_claims_each_direct(seeds, nocc, -1, UINT64_C(1),
                                 NULL, 0, 3, NULL, 0, 0, NULL, 0,
                                 lp_pg_ro_strand_hit, &sc1);
        if (sc1.hits.n > 0) {
            lp_pg_routes_resolve(properties);
            if (pref_lang.active)
                lp_pg_ro_score_strand_langs(sc1.hits.v, sc1.hits.n, &pref_lang, desc_rels, lex_rels,
                                            &id_language, true, NULL);
            typedef lp_vec(RfRawStrand) StrandBucket;
            StrandBucket *buckets = palloc0(sizeof(StrandBucket) * (Size)nocc);
            for (size_t i = 0; i < sc1.hits.n; i++) {
                if (pref_lang.active && sc1.hits.v[i].lang_tier == 0) continue;
                int idx = sc1.hits.v[i].seed_idx;
                if (idx >= 0 && idx < nocc) lp_push(&buckets[idx], sc1.hits.v[i]);
            }
            lp_idmap *dedup = lp_idmap_new();
            for (int o = 0; o < nocc; o++) {
                if (buckets[o].n == 0) continue;
                if (buckets[o].n > 1)
                    lp_sort(buckets[o].v, buckets[o].n, sizeof(RfRawStrand), lp_pg_ro_cmp_raw_strand);
                lp_idmap_clear(dedup);
                size_t kept = 0;
                for (size_t i = 0; i < buckets[o].n && kept < keep; i++) {
                    const RfRawStrand *s = &buckets[o].v[i];
                    bool fresh = false;
                    lp_idmap_put(dedup, &s->claim, &fresh);
                    if (!fresh) continue;
                    lp_idmap_put(seen_claims, &s->claim, NULL);
                    RfRow *r = lp_vec_add(&rows);
                    r->round = 1;
                    r->occ = o + 1;
                    r->has_source = true;
                    r->source = seeds[o];
                    r->target = s->target;
                    r->route = 0;
                    r->has_claim = true;
                    r->claim = s->claim;
                    r->has_relation = true;
                    r->relation = s->relation;
                    r->rating = s->rating;
                    r->deviation = s->deviation;
                    r->volatility = s->volatility;
                    r->confidence = s->confidence;
                    r->matches = s->matches;
                    r->witnesses = s->matches;
                    r->tier = 0;
                    r->has_outbound = true;
                    r->outbound = s->outbound;
                    r->assignment = s->assignment || lp_pg_internal_head(properties,&s->relation);
                    rf_origins_add(&r->origins, o + 1, rfctx);
                    r->bindings = MemoryContextAlloc(rfctx, sizeof(lp_id));
                    r->bindings[0] = s->claim;
                    r->nbindings = 1;
                    kept++;
                }
                lp_vec_free(&buckets[o]);
            }
            lp_idmap_free(dedup);
            pfree(buckets);
        }
        lp_vec_free(&sc1.hits);

        /* Direct common targets can only come from seeded strands.
         * Containment has no claim, shape has no source, and later
         * rounds never expand an already expanded source. */
        if (shared) {
            lp_idmap *origins=lp_idmap_sized(sizeof(RfOrigins));
            for (size_t i=0;i<rows.n;i++){
                RfRow *r=rows.v+i;
                bool fresh;
                RfOrigins *seen=lp_idmap_get(origins,&r->target,&fresh);
                if(fresh)*seen=(RfOrigins){0};
                rf_origins_add(seen,r->occ,rfctx);
            }
            size_t kept=0;
            for(size_t i=0;i<rows.n;i++){
                const RfOrigins *seen=lp_idmap_lookup(origins,&rows.v[i].target);
                if(seen->n>1)rows.v[kept++]=rows.v[i];
            }
            rows.n=kept;
            lp_idmap_free(origins);
        } else {
            int16 *occ_tier = palloc(sizeof(int16) * (Size)nocc);
            lp_pg_lookup_entity_tiers(seeds, (size_t)nocc, occ_tier);
            bool *done = palloc0(sizeof(bool) * (Size)nocc);
            lp_id *g_ids = palloc(sizeof(lp_id) * (Size)nocc);
            int *g_orig = palloc(sizeof(int) * (Size)nocc);
            size_t start = rows.n;
            for (int i = 0; i < nocc; i++) {
                if (done[i] || occ_tier[i] < 0) continue;
                int16 t = occ_tier[i];
                int gn = 0;
                for (int j = i; j < nocc; j++) {
                    if (!done[j] && occ_tier[j] == t) {
                        done[j] = true;
                        g_ids[gn] = seeds[j];
                        g_orig[gn] = j;
                        gn++;
                    }
                }
                RfContainCollect cc = { &rows, seeds, g_orig, gn, nearest, &cv, seen_curves, rfctx };
                lp_pg_holders_direct(g_ids, gn, NULL, 0, true, t, -1, 2, 0, 0, rf_contain_hit, &cc);
            }
            if (rows.n > start) {
                lp_sort(rows.v + start, rows.n - start, sizeof(RfRow), cmp_rf_container);
                int occ = 0;
                size_t written = start, kept = 0;
                for (size_t i = start; i < rows.n; i++) {
                    if (rows.v[i].occ != occ) { occ = rows.v[i].occ; kept = 0; }
                    if (kept++ < keep) rows.v[written++] = rows.v[i];
                }
                rows.n = written;
            }
            pfree(g_orig); pfree(g_ids); pfree(done); pfree(occ_tier);
        }

        /* ---- Round 1: shape curves (route 2, when nearest > 0) ---- */
        if (nearest > 0 && nocc >= 2) {
            PgSalience *sal = palloc(sizeof(PgSalience) * (Size)nocc);
            lp_pg_salience(seeds, nocc, NULL, 0, sal);
            lp_idmap *oc = lp_idmap_sized(sizeof(PgCoord4));
            for (int i = 0; i < nocc; i++) lp_idmap_put(oc, &seeds[i], NULL);
            lp_pg_coords_load(oc);
            double *pa = palloc(sizeof(double) * 4 * (Size)nocc);
            double cen[4] = { 0 }, wsum = 0.0;
            int npa = 0;
            for (int i = 0; i < nocc; i++) {
                const PgCoord4 *c = lp_idmap_lookup(oc, &seeds[i]);
                if (c && c->has) {
                    memcpy(pa + 4 * npa++, c->x, 32);
                    double w = sal[i].salience;
                    if (w > 0.0) {
                        for (int k = 0; k < 4; k++) cen[k] += w * c->x[k];
                        wsum += w;
                    }
                }
            }
            lp_idmap_free(oc);
            pfree(sal);
            if (npa >= 2) {
                if (wsum > 0.0) {
                    for (int k = 0; k < 4; k++) cen[k] /= wsum;
                } else {
                    for (int i = 0; i < npa; i++)
                        for (int k = 0; k < 4; k++) cen[k] += pa[4 * i + k] / (double)npa;
                }
                /* nearest is the requested centroid nomination width. All
                 * containment curves also enter the subsequent DTW ranking. */
                int knn_k = nearest;
                PgKnnHit *khits = palloc(sizeof(PgKnnHit) * (Size)knn_k);
                int nk = lp_pg_knn4d(cen, knn_k, false, 3, false, 0, NULL, khits, CurrentMemoryContext);
                if (nk > 0) {
                    lp_id *kids = palloc(sizeof(lp_id) * (Size)nk);
                    for (int i = 0; i < nk; i++) kids[i] = khits[i].id;
                    RfKnnNom kn = { &cv, seen_curves, rfctx };
                    lp_pg_lookup_paths(kids, (size_t)nk, false, rf_knn_path, &kn);
                    pfree(kids);
                }
                pfree(khits);

                if (cv.n > 0) {
                    lp_idmap *kc = lp_idmap_sized(sizeof(PgCoord4));
                    for (size_t i = 0; i < cv.n; i++)
                        for (int k = 0; k < cv.v[i].nv; k++) lp_idmap_put(kc, &cv.v[i].v[k], NULL);
                    lp_pg_coords_load(kc);
                    size_t longest = 0;
                    for (size_t i = 0; i < cv.n; i++) longest = Max(longest, (size_t)cv.v[i].nv);
                    double *b = palloc(sizeof(double) * 4 * longest);
                    for (size_t i = 0; i < cv.n; i++) {
                        int nb = (int)lp_pg_curve_points(kc, cv.v[i].v, (size_t)cv.v[i].nv, b);
                        if (nb >= 2) {
                            size_t steps = 0;
                            double d = lp_dtw4(pa, (size_t)npa, b, (size_t)nb, &steps);
                            cv.v[i].d = steps ? d / (double)steps : d;
                        }
                    }
                    pfree(b);
                    lp_idmap_free(kc);
                    if (cv.n > 1) lp_sort(cv.v, cv.n, sizeof(RfCurve), cmp_rf_curve);
                    int emitted_shape = 0;
                    for (size_t i = 0; i < cv.n && emitted_shape < nearest; i++) {
                        if (!isfinite(cv.v[i].d)) continue;
                        RfRow *r = lp_vec_add(&rows);
                        r->round = 1;
                        r->occ = 0;
                        r->has_source = false;
                        r->target = cv.v[i].id;
                        r->route = 2;
                        r->tier = 0;
                        r->has_distance = true;
                        r->distance = cv.v[i].d;
                        r->vertices = cv.v[i].v;
                        r->nvertices = cv.v[i].nv;
                        emitted_shape++;
                    }
                }
            }
            pfree(pa);
        }

        /* ---- Rounds 2..max_rounds: strictly balanced per occurrence ---- */
        size_t begin = 0;
        for (int64 rnd = 2; rnd <= max_rounds; rnd++) {
            CHECK_FOR_INTERRUPTS();
            /* An intrinsic assignment answers a property of its subject.
             * Its inverse names other bearers of that property, not a
             * continuation of the subject. Retain the direct evidence and
             * skip only that route before merging origins. An independent
             * relationship to this handle still opens the next round. */
            lp_vec(RfRoundSeed) rseeds = { 0 };
            lp_idmap *rseed_idx = lp_idmap_new();
            for (size_t i = begin; i < rows.n; i++) {
                const RfRow *r = &rows.v[i];
                if (r->route != 0 || r->assignment || lp_idmap_find(expanded_anchors, &r->target) >= 0) continue;
                bool fresh;
                size_t slot = lp_idmap_put(rseed_idx, &r->target, &fresh);
                if (fresh) {
                    RfRoundSeed *rs = lp_vec_add(&rseeds);
                    rs->id = r->target;
                }
                RfRoundSeed *rs = &rseeds.v[slot];
                rf_origins_merge(&rs->origins, &r->origins, rfctx);
                rs->primary_occ = rs->origins.v[0];
                for (int b = 0; b < r->nbindings; b++) lp_push(&rs->bindings, r->bindings[b]);
            }
            begin = rows.n;
            lp_idmap_free(rseed_idx);
            if (rseeds.n > PG_INT32_MAX)
                ereport(ERROR, (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED), errmsg("response field exceeds indexed ordinal range")));
            for (size_t i = 0; i < rseeds.n; i++) {
                RfRoundSeed *rs = &rseeds.v[i];
                lp_idmap_put(expanded_anchors, &rs->id, NULL);
                rs->bindings.n = lp_ids_unique(rs->bindings.v, rs->bindings.n);
            }
            if (rseeds.n == 0) {
                lp_vec_free(&rseeds);
                break;
            }

            lp_id *rseed_ids = palloc(sizeof(lp_id) * rseeds.n);
            for (size_t i = 0; i < rseeds.n; i++) rseed_ids[i] = rseeds.v[i].id;

            RfStrandCollect scr = { .anchors = rseed_ids, .nanchors = (int)rseeds.n, .properties = properties };
            lp_pg_claims_each_direct(rseed_ids, (int)rseeds.n, -1, UINT64_C(1),
                                     NULL, 0, 3, NULL, 0, 0, NULL, 0,
                                     lp_pg_ro_strand_hit, &scr);

            if (scr.hits.n > 0) {
                lp_pg_routes_resolve(properties);
                if (pref_lang.active)
                    lp_pg_ro_score_strand_langs(scr.hits.v, scr.hits.n, &pref_lang, desc_rels, lex_rels,
                                                &id_language, true, NULL);
                typedef lp_vec(RfRawStrand) StrandBucket;
                StrandBucket *occ_hits = palloc0(sizeof(StrandBucket) * (Size)nocc);
                for (size_t i = 0; i < scr.hits.n; i++) {
                    if (pref_lang.active && scr.hits.v[i].lang_tier == 0) continue;
                    int sidx = scr.hits.v[i].seed_idx;
                    if (sidx < 0 || (size_t)sidx >= rseeds.n) continue;
                    int po = rseeds.v[sidx].primary_occ - 1;
                    if (po >= 0 && po < nocc) lp_push(&occ_hits[po], scr.hits.v[i]);
                }
                lp_idmap *dedup = lp_idmap_new();
                for (int o = 0; o < nocc; o++) {
                    if (occ_hits[o].n == 0) continue;
                    if (occ_hits[o].n > 1)
                        lp_sort(occ_hits[o].v, occ_hits[o].n, sizeof(RfRawStrand), lp_pg_ro_cmp_raw_strand);
                    lp_idmap_clear(dedup);
                    size_t kept = 0;
                    for (size_t i = 0; i < occ_hits[o].n && kept < keep; i++) {
                        const RfRawStrand *s = &occ_hits[o].v[i];
                        const RfRoundSeed *rs = &rseeds.v[s->seed_idx];
                        /* Suppress feedback echoes: never re-emit a claim already
                         * traversed in an earlier round or bounce back to the same origin root. */
                        if (lp_idmap_find(seen_claims, &s->claim) >= 0) continue;
                        bool same_origin_echo = false;
                        for (int oi = 0; oi < rs->origins.n; oi++) {
                            int orig_idx = rs->origins.v[oi] - 1;
                            if (orig_idx >= 0 && orig_idx < nocc && lp_id_eq(&s->target, &seeds[orig_idx])) {
                                same_origin_echo = true;
                                break;
                            }
                        }
                        if (same_origin_echo) continue;
                        bool fresh = false;
                        lp_idmap_put(dedup, &s->claim, &fresh);
                        if (!fresh) continue;
                        lp_idmap_put(seen_claims, &s->claim, NULL);
                        RfRow *r = lp_vec_add(&rows);
                        r->round = (int32)rnd;
                        r->occ = rs->primary_occ;
                        r->has_source = true;
                        r->source = rs->id;
                        r->target = s->target;
                        r->route = 0;
                        r->has_claim = true;
                        r->claim = s->claim;
                        r->has_relation = true;
                        r->relation = s->relation;
                        r->rating = s->rating;
                        r->deviation = s->deviation;
                        r->volatility = s->volatility;
                        r->confidence = s->confidence;
                        r->matches = s->matches;
                        r->witnesses = s->matches;
                        r->tier = 0;
                        r->has_outbound = true;
                        r->outbound = s->outbound;
                        r->assignment = s->assignment || lp_pg_internal_head(properties,&s->relation);
                        rf_origins_merge(&r->origins, &rs->origins, rfctx);
                        size_t nb = rs->bindings.n;
                        bool has_self = false;
                        for (size_t b = 0; b < nb; b++)
                            if (lp_id_eq(&rs->bindings.v[b], &s->claim)) { has_self = true; break; }
                        size_t tot_b = nb + (has_self ? 0 : 1);
                        r->bindings = MemoryContextAlloc(rfctx, sizeof(lp_id) * tot_b);
                        if (nb > 0) memcpy(r->bindings, rs->bindings.v, sizeof(lp_id) * nb);
                        if (!has_self) r->bindings[nb] = s->claim;
                        r->nbindings = (int)tot_b;
                        kept++;
                    }
                    lp_vec_free(&occ_hits[o]);
                }
                lp_idmap_free(dedup);
                pfree(occ_hits);
            }

            lp_vec_free(&scr.hits);
            pfree(rseed_ids);
            for (size_t i = 0; i < rseeds.n; i++) lp_vec_free(&rseeds.v[i].bindings);
            lp_vec_free(&rseeds);
        }

        /* ---- Batch witness counts from attestation PK ---- */
        if (rows.n > 0) {
            lp_idmap *claim_set = lp_idmap_new();
            for (size_t i = 0; i < rows.n; i++) {
                if (rows.v[i].has_claim) lp_idmap_put(claim_set, &rows.v[i].claim, NULL);
            }
            size_t nc = lp_idmap_count(claim_set);
            if (nc > 0) {
                PgAttrRows att = { 0 };
                lp_pg_read_attestation_pk(lp_idmap_keys(claim_set), (int)nc, NULL, &att, NULL);
                if (att.n > 0) {
                    RfAttPair *pairs = palloc(sizeof(RfAttPair) * att.n);
                    for (size_t i = 0; i < att.n; i++)
                        pairs[i] = (RfAttPair){ att.v[i].claim, att.v[i].trunk };
                    if (att.n > 1) lp_sort(pairs, att.n, sizeof(RfAttPair), lp_pg_ro_cmp_att_pair);
                    size_t i = 0;
                    while (i < att.n) {
                        int64 wcnt = 1;
                        size_t j = i + 1;
                        while (j < att.n && lp_id_eq(&pairs[j].claim, &pairs[i].claim)) {
                            if (!lp_id_eq(&pairs[j].trunk, &pairs[j - 1].trunk)) wcnt++;
                            j++;
                        }
                        *(int64 *)lp_idmap_get(witness_counts, &pairs[i].claim, NULL) = wcnt;
                        i = j;
                    }
                    pfree(pairs);
                }
                lp_vec_free(&att);
            }
            lp_idmap_free(claim_set);
        }

        /* ---- Build entity -> all origins map and collect all label IDs ---- */
        lp_idmap *label_ids = handles ? NULL : lp_idmap_new();
        for (size_t i = 0; i < rows.n; i++) {
            const RfRow *r = &rows.v[i];
            if (!handles) {
                if (r->has_source) lp_idmap_put(label_ids, &r->source, NULL);
                lp_idmap_put(label_ids, &r->target, NULL);
                if (r->has_relation) lp_idmap_put(label_ids, &r->relation, NULL);
            }

            /* The mask can coincide on two unrelated subjects. Its two
             * attestations remain visible, but that equality is not an edge. */
            if (!r->assignment && r->origins.n > 0) {
                bool fresh = false;
                RfOrigins *eo = lp_idmap_get(entity_origins, &r->target, &fresh);
                if (fresh) memset(eo, 0, sizeof(*eo));
                rf_origins_merge(eo, &r->origins, rfctx);
            }
        }
        if (!handles && lp_idmap_count(label_ids) > 0) {
            lp_pg_realize_labels_map(lp_idmap_keys(label_ids), lp_idmap_count(label_ids),
                                     max_text, false, rfctx, label_map);
        }
        if (label_ids) lp_idmap_free(label_ids);

        /* ---- Emit final typed rows ---- */
        for (size_t i = 0; i < rows.n; i++) {
            CHECK_FOR_INTERRUPTS();
            const RfRow *r = &rows.v[i];

            int64 wits = r->witnesses;
            if (r->has_claim) {
                const int64 *wc = lp_idmap_lookup(witness_counts, &r->claim);
                if (wc && *wc > 0) wits = *wc;
            }

            /* Compute bridged target occurrence indices. */
            RfOrigins tgt_occs = { 0 };
            for (int o = 0; o < nocc; o++) {
                int32 occ_num = o + 1;
                if (rf_origins_has(&r->origins, occ_num)) continue;
                if (lp_id_eq(&seeds[o], &r->target)) {
                    rf_origins_add(&tgt_occs, occ_num, rfctx);
                    continue;
                }
                if (r->vertices) {
                    for (int k = 0; k < r->nvertices; k++) {
                        if (lp_id_eq(&seeds[o], &r->vertices[k])) {
                            rf_origins_add(&tgt_occs, occ_num, rfctx);
                            break;
                        }
                    }
                }
            }
            const RfOrigins *eo = r->assignment ? NULL : lp_idmap_lookup(entity_origins, &r->target);
            if (eo) {
                for (int k = 0; k < eo->n; k++) {
                    if (!rf_origins_has(&r->origins, eo->v[k]))
                        rf_origins_add(&tgt_occs, eo->v[k], rfctx);
                }
            }

            ArrayType *a_orig = lp_pg_ro_int32_vec_to_array(r->origins.v, (size_t)r->origins.n);
            ArrayType *a_tgts = lp_pg_ro_int32_vec_to_array(tgt_occs.v, (size_t)tgt_occs.n);
            if (handles) {
                ArrayType *bindings = id_array_of(ARR_ELEMTYPE(input), r->bindings, r->nbindings);
                bool unrated = r->route != 0;
                Datum v[] = {
                    Int32GetDatum(r->round), Int32GetDatum(r->occ),
                    PointerGetDatum(&r->source), PointerGetDatum(&r->target),
                    Int16GetDatum(r->route), PointerGetDatum(&r->claim), PointerGetDatum(&r->relation),
                    Float8GetDatum(r->rating), Float8GetDatum(r->deviation), Float8GetDatum(r->volatility),
                    Int64GetDatum(r->matches), Int64GetDatum(wits), Int16GetDatum(r->tier),
                    Float8GetDatum(r->distance), BoolGetDatum(r->outbound),
                    PointerGetDatum(a_orig), PointerGetDatum(a_tgts), PointerGetDatum(bindings)
                };
                bool nl[] = {false, false, !r->has_source, false, false, !r->has_claim, !r->has_relation,
                             unrated, unrated, unrated, unrated, unrated, false,
                             !r->has_distance, !r->has_outbound, false, false, false};
                set_put(fcinfo, ts, td, v, nl);
                pfree(a_orig); pfree(a_tgts); pfree(bindings);
                continue;
            }

            /* Only the historical bytea[] signatures have display columns. */
            const PgLabelEntry *src_lbl = r->has_source ? lp_idmap_lookup(label_map, &r->source) : NULL;
            const PgLabelEntry *tgt_lbl = lp_idmap_lookup(label_map, &r->target);
            const PgLabelEntry *rel_lbl = r->has_relation ? lp_idmap_lookup(label_map, &r->relation) : NULL;
            char fallback_hex[33];
            text *t_src = src_lbl ? cstring_to_text_with_len(src_lbl->text, src_lbl->len) : NULL;
            text *t_tgt = NULL;
            if (tgt_lbl) {
                t_tgt = cstring_to_text_with_len(tgt_lbl->text, tgt_lbl->len);
            } else {
                lp_id_hex(&r->target, fallback_hex);
                t_tgt = cstring_to_text_with_len(fallback_hex, 32);
            }
            text *t_rel = NULL;
            if (r->has_relation) {
                if (rel_lbl) t_rel = cstring_to_text_with_len(rel_lbl->text, rel_lbl->len);
                else { lp_id_hex(&r->relation, fallback_hex); t_rel = cstring_to_text_with_len(fallback_hex, 32); }
            }

            ArrayType *a_bind = lp_pg_ro_id_vec_to_bytea_array(r->bindings, (size_t)r->nbindings);

            Datum v[21];
            bool nl[21] = { false };
            v[0]  = Int32GetDatum(r->round);
            v[1]  = Int32GetDatum(r->occ);
            v[2]  = r->has_source ? lp_pg_ro_id_bytea_datum(&r->source) : (Datum)0;   nl[2]  = !r->has_source;
            v[3]  = t_src ? PointerGetDatum(t_src) : (Datum)0;                        nl[3]  = (t_src == NULL);
            v[4]  = lp_pg_ro_id_bytea_datum(&r->target);
            v[5]  = PointerGetDatum(t_tgt);
            v[6]  = Int16GetDatum(r->route);
            v[7]  = r->has_claim ? lp_pg_ro_id_bytea_datum(&r->claim) : (Datum)0;     nl[7]  = !r->has_claim;
            v[8]  = r->has_relation ? lp_pg_ro_id_bytea_datum(&r->relation) : (Datum)0; nl[8] = !r->has_relation;
            v[9]  = t_rel ? PointerGetDatum(t_rel) : (Datum)0;                        nl[9]  = (t_rel == NULL);
            v[10] = r->route == 0 ? Float8GetDatum(r->rating) : (Datum)0;             nl[10] = (r->route != 0);
            v[11] = r->route == 0 ? Float8GetDatum(r->deviation) : (Datum)0;          nl[11] = (r->route != 0);
            v[12] = r->route == 0 ? Float8GetDatum(r->volatility) : (Datum)0;         nl[12] = (r->route != 0);
            v[13] = r->route == 0 ? Int64GetDatum(r->matches) : (Datum)0;             nl[13] = (r->route != 0);
            v[14] = r->route == 0 ? Int64GetDatum(wits) : (Datum)0;                   nl[14] = (r->route != 0);
            v[15] = Int16GetDatum(r->tier);
            v[16] = r->has_distance ? Float8GetDatum(r->distance) : (Datum)0;         nl[16] = !r->has_distance;
            v[17] = r->has_outbound ? BoolGetDatum(r->outbound) : (Datum)0;           nl[17] = !r->has_outbound;
            v[18] = PointerGetDatum(a_orig);
            v[19] = PointerGetDatum(a_tgts);
            v[20] = PointerGetDatum(a_bind);

            set_put(fcinfo, ts, td, v, nl);

            if (!nl[2]) pfree(DatumGetPointer(v[2]));
            if (t_src) pfree(t_src);
            pfree(DatumGetPointer(v[4]));
            pfree(t_tgt);
            if (!nl[7]) pfree(DatumGetPointer(v[7]));
            if (!nl[8]) pfree(DatumGetPointer(v[8]));
            if (t_rel) pfree(t_rel);
            pfree(a_orig); pfree(a_tgts); pfree(a_bind);
        }
    }
    PG_FINALLY();
    {
        lp_pg_ro_pref_lang_free(&pref_lang);
        lp_idmap_free(lex_rels);
        lp_idmap_free(desc_rels);
        lp_pg_routes_free(properties);
        if (label_map) lp_idmap_free(label_map);
        lp_idmap_free(witness_counts);
        lp_idmap_free(entity_origins);
        lp_idmap_free(expanded_anchors);
        lp_idmap_free(seen_claims);
        lp_idmap_free(seen_curves);
        lp_vec_free(&cv);
        lp_vec_free(&rows);
        MemoryContextDelete(rfctx);
        pfree(seeds);
        if (pref_lang_str) pfree(pref_lang_str);
    }
    PG_END_TRY();
    PG_RETURN_NULL();
}

PG_FUNCTION_INFO_V1(laplace_response_field);
Datum laplace_response_field(PG_FUNCTION_ARGS){ return response_field(fcinfo,false); }
PG_FUNCTION_INFO_V1(laplace_shared_targets);
Datum laplace_shared_targets(PG_FUNCTION_ARGS){ return response_field(fcinfo,true); }
