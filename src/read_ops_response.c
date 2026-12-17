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
    Geo g = geo_of(path);
    size_t n = lp_path_len(g.p);
    if (n < 2 || n > 1024) return;
    RfCurve *c = lp_vec_add(cv);
    c->id = *id;
    c->v = MemoryContextAlloc(ctx, sizeof(lp_id) * n);
    c->nv = (int)lp_path_expand(g.p, c->v, n);
    c->d = INFINITY;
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
    int *occ_counts;
    int keep;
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
    if (c->occ_counts[orig] < c->keep) {
        c->occ_counts[orig]++;
        RfRow *r = lp_vec_add(c->rows);
        r->round = 1;
        r->occ = orig + 1;
        r->has_source = true;
        r->source = c->seeds[orig];
        r->target = hit->entity;
        r->route = 1;
        r->tier = hit->tier;
        rf_origins_add(&r->origins, orig + 1, c->ctx);
    }
    if (c->nearest > 0)
        rf_nominate_curve(c->cv, c->seen_curves, &hit->entity, hit->path, c->ctx);
}

typedef struct {
    lp_id id;
    double best_conf;
    int64 best_matches;
    double salience;
    double weighted;
} RfSeedCand;

static inline bool rf_is_mega_hub(const PgSalience *sal)
{
    if (!sal) return false;
    if (sal->df > 8192) return true;
    if (sal->total > 4096 && sal->df > 32 && sal->info_bits < 10.0) return true;
    return false;
}

static int cmp_rf_seed_cand(const void *a, const void *b)
{
    const RfSeedCand *x = a, *y = b;
    if (x->weighted != y->weighted) return x->weighted > y->weighted ? -1 : 1;
    if (x->best_conf != y->best_conf) return x->best_conf > y->best_conf ? -1 : 1;
    if (x->best_matches != y->best_matches) return x->best_matches > y->best_matches ? -1 : 1;
    return memcmp(x->id.b, y->id.b, sizeof(lp_id));
}

typedef struct {
    lp_id id;
    int32 primary_occ;
    RfOrigins origins;
    lp_vec(lp_id) bindings;
} RfRoundSeed;

PG_FUNCTION_INFO_V1(laplace_response_field);
Datum laplace_response_field(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_response_field", &td);
    if (PG_ARGISNULL(0)) PG_RETURN_NULL();

    int32 keep = (PG_NARGS() > 1 && !PG_ARGISNULL(1)) ? PG_GETARG_INT32(1) : 32;
    int32 max_rounds = (PG_NARGS() > 2 && !PG_ARGISNULL(2)) ? PG_GETARG_INT32(2) : 2;
    int32 nearest = (PG_NARGS() > 3 && !PG_ARGISNULL(3)) ? PG_GETARG_INT32(3) : 0;
    int32 max_text = (PG_NARGS() > 4 && !PG_ARGISNULL(4)) ? PG_GETARG_INT32(4) : 160;
    char *pref_lang_str = NULL;
    int pref_lang_len = 0;
    if (PG_NARGS() > 5 && !PG_ARGISNULL(5)) {
        text *pt = PG_GETARG_TEXT_PP(5);
        pref_lang_len = VARSIZE_ANY_EXHDR(pt);
        if (pref_lang_len > 0)
            pref_lang_str = pnstrdup(VARDATA_ANY(pt), (Size)pref_lang_len);
    }

    if (keep < 1) {
        if (pref_lang_str) pfree(pref_lang_str);
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_response_field: keep must be >= 1 (got %d)", keep)));
    }
    if (max_rounds < 1 || max_rounds > 8) {
        if (pref_lang_str) pfree(pref_lang_str);
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_response_field: max_rounds must be between 1 and 8 (got %d)", max_rounds)));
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
    lp_id *seeds = lp_pg_ro_bytea_array_to_ids(PG_GETARG_ARRAYTYPE_P(0), "laplace_response_field", &nocc);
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
    lp_idmap *lex_rels = lp_idmap_new();
    lp_idmap *seen_curves = lp_idmap_new();
    lp_idmap *seen_claims = lp_idmap_new();
    lp_idmap *expanded_anchors = lp_idmap_new();
    lp_idmap *entity_origins = lp_idmap_sized(sizeof(RfOrigins));
    lp_idmap *witness_counts = lp_idmap_sized(sizeof(int64));
    lp_idmap *label_map = lp_idmap_sized(sizeof(PgLabelEntry));

    PG_TRY();
    {
        lp_id id_language = { { 0 } };
        bool has_id_language = lp_text_id(lp_pg_text_context(), "language", 8, &id_language);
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
        int64 r1_fan = pref_lang.active
            ? Max((int64)keep * 2, (int64)256)
            : Max((int64)keep * 2, (int64)128);
        RfStrandCollect sc1 = { .anchors = seeds, .nanchors = nocc };
        lp_pg_claims_each_direct(seeds, nocc, r1_fan, UINT64_C(1),
                                 NULL, 0, 0, NULL, 0, 0, NULL, 0,
                                 lp_pg_ro_strand_hit, &sc1);
        if (sc1.hits.n > 0) {
            if (pref_lang.active)
                lp_pg_ro_score_strand_langs(sc1.hits.v, sc1.hits.n, &pref_lang, desc_rels, lex_rels,
                                            &id_language, has_id_language, rfctx);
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
                int kept = 0;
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

        /* ---- Round 1: containment (route 1) ---- */
        {
            int16 *occ_tier = palloc(sizeof(int16) * (Size)nocc);
            lp_pg_lookup_entity_tiers(seeds, (size_t)nocc, occ_tier);
            bool *done = palloc0(sizeof(bool) * (Size)nocc);
            lp_id *g_ids = palloc(sizeof(lp_id) * (Size)nocc);
            int *g_orig = palloc(sizeof(int) * (Size)nocc);
            int *occ_counts = palloc0(sizeof(int) * (Size)nocc);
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
                RfContainCollect cc = { &rows, seeds, g_orig, gn, occ_counts, keep, nearest, &cv, seen_curves, rfctx };
                lp_pg_holders_direct(g_ids, gn, NULL, 0, true, t, keep, 2, 0, 0, rf_contain_hit, &cc);
            }
            pfree(occ_counts); pfree(g_orig); pfree(g_ids); pfree(done); pfree(occ_tier);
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
                int knn_k = Max(nearest * 4, 32);
                if (knn_k > 128) knn_k = 128;
                if (knn_k < nearest) knn_k = nearest;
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
                    double *b = palloc(sizeof(double) * 4 * 1024);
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
        int base_seed = (keep + nocc - 1) / nocc;
        int per_occ_seed_cap = (keep <= 24) ? Max(4, Min(base_seed, 12)) : Max(12, base_seed);
        if (per_occ_seed_cap > keep) per_occ_seed_cap = keep;
        int per_occ_row_cap = Max(keep, 64);

        for (int32 rnd = 2; rnd <= max_rounds; rnd++) {
            CHECK_FOR_INTERRUPTS();
            /* Collect candidate seeds per input occurrence from round (rnd - 1). */
            lp_idmap **occ_cands = palloc(sizeof(lp_idmap *) * (Size)nocc);
            for (int o = 0; o < nocc; o++) occ_cands[o] = lp_idmap_sized(sizeof(RfSeedCand));

            /* Track full origins & binding claims for every entity reached in rnd - 1. */
            lp_idmap *prev_origins = lp_idmap_sized(sizeof(RfOrigins));
            typedef lp_vec(lp_id) BindVec;
            lp_idmap *prev_binds = lp_idmap_sized(sizeof(BindVec));

            for (size_t i = 0; i < rows.n; i++) {
                const RfRow *r = &rows.v[i];
                if (r->round != rnd - 1 || r->route != 0) continue;
                if (lp_idmap_find(expanded_anchors, &r->target) >= 0) continue;

                bool fo = false;
                RfOrigins *po = lp_idmap_get(prev_origins, &r->target, &fo);
                if (fo) memset(po, 0, sizeof(*po));
                rf_origins_merge(po, &r->origins, rfctx);

                if (r->nbindings > 0) {
                    bool fb = false;
                    BindVec *bv = lp_idmap_get(prev_binds, &r->target, &fb);
                    if (fb) memset(bv, 0, sizeof(*bv));
                    for (int b = 0; b < r->nbindings && bv->n < 16; b++) {
                        bool dup = false;
                        for (size_t k = 0; k < bv->n; k++)
                            if (lp_id_eq(&bv->v[k], &r->bindings[b])) { dup = true; break; }
                        if (!dup) lp_push(bv, r->bindings[b]);
                    }
                }

                for (int oi = 0; oi < r->origins.n; oi++) {
                    int o = r->origins.v[oi] - 1;
                    if (o < 0 || o >= nocc) continue;
                    bool fresh = false;
                    RfSeedCand *cand = lp_idmap_get(occ_cands[o], &r->target, &fresh);
                    if (fresh || r->confidence > cand->best_conf ||
                        (r->confidence == cand->best_conf && r->matches > cand->best_matches)) {
                        cand->id = r->target;
                        cand->best_conf = r->confidence;
                        cand->best_matches = r->matches;
                    }
                }
            }

            /* Compute substrate salience for all unique Round-(rnd-1) candidates to suppress mega-hubs
             * (e.g. NOUN, VERB, ADJ, Concept, eng) and prioritize specific concepts over generic tags. */
            lp_idmap *cand_sal_map = lp_idmap_sized(sizeof(PgSalience));
            {
                lp_idmap *all_cand_set = lp_idmap_new();
                for (int o = 0; o < nocc; o++) {
                    size_t nc = lp_idmap_count(occ_cands[o]);
                    for (size_t k = 0; k < nc; k++)
                        lp_idmap_put(all_cand_set, lp_idmap_key(occ_cands[o], k), NULL);
                }
                size_t n_all = lp_idmap_count(all_cand_set);
                if (n_all > 0) {
                    const lp_id *all_ids = lp_idmap_keys(all_cand_set);
                    PgSalience *sal_arr = palloc0(sizeof(PgSalience) * n_all);
                    lp_pg_salience_df(all_ids, (int)n_all, sal_arr);
                    for (size_t i = 0; i < n_all; i++)
                        *(PgSalience *)lp_idmap_get(cand_sal_map, &all_ids[i], NULL) = sal_arr[i];
                    pfree(sal_arr);
                }
                lp_idmap_free(all_cand_set);
            }

            /* Balanced selection: each occurrence o picks up to per_occ_seed_cap non-hub seeds,
             * ordered by salience-weighted standing. */
            lp_vec(RfRoundSeed) rseeds = { 0 };
            lp_idmap *rseed_idx = lp_idmap_sized(sizeof(size_t));
            for (int o = 0; o < nocc; o++) {
                size_t nc = lp_idmap_count(occ_cands[o]);
                if (nc == 0) continue;
                RfSeedCand *arr = palloc(sizeof(RfSeedCand) * nc);
                size_t nkeep_cands = 0;
                for (size_t k = 0; k < nc; k++) {
                    RfSeedCand sc = *(RfSeedCand *)lp_idmap_at(occ_cands[o], k);
                    const PgSalience *sal = lp_idmap_lookup(cand_sal_map, &sc.id);
                    if (rf_is_mega_hub(sal)) continue;
                    /* Weight Round-(rnd-1) seed candidates by continuous Shannon self-information I(e)
                     * (info_bits = -log2((df+1)/(total+1))) rather than 1/sqrt(df+1), so genuine
                     * multi-edge bridges and synsets are not penalized 2-3x against df=1 dead ends
                     * while high-df generic hubs remain strongly downweighted and mega-hub filtered. */
                    double sal_w = (sal && isfinite(sal->info_bits) && sal->info_bits > 0.0)
                        ? sal->info_bits
                        : ((sal && isfinite(sal->salience) && sal->salience > 0.0) ? sal->salience : 1e-6);
                    sc.salience = sal_w;
                    sc.weighted = Max(sc.best_conf, 1e-6) * sal_w;
                    arr[nkeep_cands++] = sc;
                }
                if (nkeep_cands > 1) lp_sort(arr, nkeep_cands, sizeof(RfSeedCand), cmp_rf_seed_cand);
                size_t take = Min(nkeep_cands, (size_t)per_occ_seed_cap);
                for (size_t k = 0; k < take; k++) {
                    bool fresh = false;
                    size_t *slot = lp_idmap_get(rseed_idx, &arr[k].id, &fresh);
                    if (fresh) {
                        *slot = rseeds.n;
                        RfRoundSeed *rs = lp_vec_add(&rseeds);
                        rs->id = arr[k].id;
                        rs->primary_occ = o + 1;
                        const RfOrigins *po = lp_idmap_lookup(prev_origins, &rs->id);
                        if (po) rf_origins_merge(&rs->origins, po, rfctx);
                        else rf_origins_add(&rs->origins, o + 1, rfctx);
                        const BindVec *bv = lp_idmap_lookup(prev_binds, &rs->id);
                        if (bv) {
                            for (size_t b = 0; b < bv->n; b++) lp_push(&rs->bindings, bv->v[b]);
                        }
                        lp_idmap_put(expanded_anchors, &rs->id, NULL);
                    }
                }
                pfree(arr);
            }
            lp_idmap_free(cand_sal_map);

            for (int o = 0; o < nocc; o++) lp_idmap_free(occ_cands[o]);
            pfree(occ_cands);
            for (size_t i = 0; i < lp_idmap_count(prev_binds); i++)
                lp_vec_free((BindVec *)lp_idmap_at(prev_binds, i));
            lp_idmap_free(prev_binds);
            lp_idmap_free(prev_origins);
            lp_idmap_free(rseed_idx);

            if (rseeds.n == 0) {
                lp_vec_free(&rseeds);
                break;
            }

            lp_id *rseed_ids = palloc(sizeof(lp_id) * rseeds.n);
            for (size_t i = 0; i < rseeds.n; i++) rseed_ids[i] = rseeds.v[i].id;

            int64 r_fan = Max((int64)keep, (int64)48);
            RfStrandCollect scr = { .anchors = rseed_ids, .nanchors = (int)rseeds.n };
            lp_pg_claims_each_direct(rseed_ids, (int)rseeds.n, r_fan, UINT64_C(1),
                                     NULL, 0, 0, NULL, 0, 0, NULL, 0,
                                     lp_pg_ro_strand_hit, &scr);

            if (scr.hits.n > 0) {
                if (pref_lang.active)
                    lp_pg_ro_score_strand_langs(scr.hits.v, scr.hits.n, &pref_lang, desc_rels, lex_rels,
                                                &id_language, has_id_language, rfctx);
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
                    int kept = 0;
                    for (size_t i = 0; i < occ_hits[o].n && kept < per_occ_row_cap; i++) {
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
                        r->round = rnd;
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
        lp_idmap *label_ids = lp_idmap_new();
        for (size_t i = 0; i < rows.n; i++) {
            const RfRow *r = &rows.v[i];
            if (r->has_source) lp_idmap_put(label_ids, &r->source, NULL);
            lp_idmap_put(label_ids, &r->target, NULL);
            if (r->has_relation) lp_idmap_put(label_ids, &r->relation, NULL);

            if (r->origins.n > 0) {
                bool fresh = false;
                RfOrigins *eo = lp_idmap_get(entity_origins, &r->target, &fresh);
                if (fresh) memset(eo, 0, sizeof(*eo));
                rf_origins_merge(eo, &r->origins, rfctx);
            }
        }
        if (lp_idmap_count(label_ids) > 0) {
            lp_pg_realize_labels_map(lp_idmap_keys(label_ids), lp_idmap_count(label_ids),
                                     max_text, false, rfctx, label_map);
        }
        lp_idmap_free(label_ids);

        /* ---- Emit final typed rows ---- */
        for (size_t i = 0; i < rows.n; i++) {
            CHECK_FOR_INTERRUPTS();
            const RfRow *r = &rows.v[i];

            const PgLabelEntry *src_lbl = r->has_source ? lp_idmap_lookup(label_map, &r->source) : NULL;
            const PgLabelEntry *tgt_lbl = lp_idmap_lookup(label_map, &r->target);
            const PgLabelEntry *rel_lbl = r->has_relation ? lp_idmap_lookup(label_map, &r->relation) : NULL;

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
            const RfOrigins *eo = lp_idmap_lookup(entity_origins, &r->target);
            if (eo) {
                for (int k = 0; k < eo->n; k++) {
                    if (!rf_origins_has(&r->origins, eo->v[k]))
                        rf_origins_add(&tgt_occs, eo->v[k], rfctx);
                }
            }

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

            ArrayType *a_orig = lp_pg_ro_int32_vec_to_array(r->origins.v, (size_t)r->origins.n);
            ArrayType *a_tgts = lp_pg_ro_int32_vec_to_array(tgt_occs.v, (size_t)tgt_occs.n);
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
        lp_idmap_free(label_map);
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
