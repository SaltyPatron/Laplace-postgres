/* Zero-SPI consensus_standing and governed relation-band leaderboard operator
 * plus CILI ILI label resolution (laplace_leaderboard). */
#include "read_ops_internal.h"

typedef struct {
    int32 band;
    const char *name;
    const char *const *preds;
    int npreds;
} GovernedBandDef;

static const char *const band1_preds[] = {
    "definition", "definition of the synset",
    "standard definition of the synset in the ILI",
    "English definition", "example", "example usage"
};
static const char *const band2_preds[] = {
    "hypernym", "instance_hypernym", "hyponym", "instance_hyponym",
    "subclass of", "instance of", "IS_A"
};
static const char *const band3_preds[] = {
    "lexical sense", "reference", "other form", "synonym",
    "similar", "antonym", "also", "derivation", "pertainym"
};
static const char *const band4_preds[] = {
    "meronym", "holonym", "mero_part", "holo_part",
    "mero_member", "holo_member", "mero_substance", "holo_substance",
    "PART_OF", "HAS_A"
};
static const char *const band5_preds[] = {
    "Part1", "Part2b", "Part2t", "variety of language",
    "pronunciation", "pronunciation of a form",
    "emoji name", "CLDR short name of sequence"
};

static const GovernedBandDef governed_bands[5] = {
    { 1, "definition",    band1_preds, (int)lengthof(band1_preds) },
    { 2, "taxonomy",      band2_preds, (int)lengthof(band2_preds) },
    { 3, "lexical",       band3_preds, (int)lengthof(band3_preds) },
    { 4, "part_whole",    band4_preds, (int)lengthof(band4_preds) },
    { 5, "language_code", band5_preds, (int)lengthof(band5_preds) }
};

typedef struct {
    lp_id id;
    uint32 run;
} LbPart;

typedef struct {
    LbPart *parts;
    int nparts;
} LbPartsEntry;

typedef struct {
    lp_idmap *paths_map; /* lp_id -> LbPartsEntry */
    MemoryContext ctx;
} LbPathCollect;

static void lb_path_visit(const lp_id *id, Datum path, Datum mask, void *context)
{
    (void)mask;
    LbPathCollect *c = context;
    bool fresh = false;
    LbPartsEntry *pe = lp_idmap_get(c->paths_map, id, &fresh);
    if (!fresh) return;
    Geo g = geo_of(path);
    size_t n = g.p.n;
    if (n > 64) n = 64;
    pe->nparts = (int)n;
    if (n == 0) { pe->parts = NULL; return; }
    pe->parts = MemoryContextAlloc(c->ctx, sizeof(LbPart) * n);
    for (size_t i = 0; i < n; i++) {
        pe->parts[i].id = lp_path_id(g.p, i);
        pe->parts[i].run = lp_path_run(g.p, i);
    }
}

static bool lb_path_middle_id(const LbPartsEntry *pe, lp_id *out_mid)
{
    if (!pe || pe->nparts == 0) return false;
    uint64 arity = 0;
    for (int i = 0; i < pe->nparts; i++) arity += pe->parts[i].run ? pe->parts[i].run : 1;
    if (arity < 3) return false;
    if (pe->parts[0].run >= 2) {
        *out_mid = pe->parts[0].id;
        return true;
    }
    if (pe->nparts >= 2) {
        *out_mid = pe->parts[1].id;
        return true;
    }
    return false;
}

typedef struct {
    lp_idmap *pred_set;
    int64 min_matches;
    lp_idmap *seen_claims;
    StandingRowVec *dst;
    lp_idmap *paths_map;
    MemoryContext ctx;
} LbBandGinCollect;

static void lb_band_gin_hit(const PgClaimHit *hit, void *context)
{
    LbBandGinCollect *c = context;
    if (hit->matches < c->min_matches || !hit->path) return;
    Geo g = geo_of(hit->path);
    if (g.p.n == 0) return;
    uint64 arity = 0;
    for (size_t i = 0; i < g.p.n && arity < 3; i++) arity += lp_path_run(g.p, i);
    if (arity < 3) return;
    lp_id mid = (lp_path_run(g.p, 0) >= 2) ? lp_path_id(g.p, 0)
              : (g.p.n >= 2 ? lp_path_id(g.p, 1) : lp_path_id(g.p, 0));
    if (lp_idmap_find(c->pred_set, &mid) < 0) return;

    bool fresh = false;
    lp_idmap_put(c->seen_claims, &hit->entity, &fresh);
    if (!fresh) return;

    StandingRow sr = {
        .claim = hit->entity,
        .rating = hit->rating,
        .deviation = hit->deviation,
        .volatility = hit->volatility,
        .confidence = lp_pg_ro_standing_confidence(hit->rating, hit->deviation),
        .matches = hit->matches
    };
    lp_push(c->dst, sr);

    LbPathCollect pc = { c->paths_map, c->ctx };
    lb_path_visit(&hit->entity, hit->path, (Datum)0, &pc);
}

typedef struct {
    int32 band;
    const char *band_name;
    StandingRow st;
} LbFinalRow;

typedef struct {
    bool has_lemma;
    lp_id lemma_id;
    int16 lemma_tier;
    double lemma_conf;
    int64 lemma_matches;
    bool has_gloss;
    lp_id gloss_id;
    int16 gloss_tier;
    double gloss_conf;
    int64 gloss_matches;
} LbIliBest;

static void lb_resolve_ili_labels(const lp_id *ili_ids, size_t n_ili,
                                  lp_idmap *part_text_map,
                                  const RfPrefLang *caller_pl,
                                  int32 max_text,
                                  MemoryContext ctx,
                                  lp_idmap *out_ili_labels)
{
    if (!ili_ids || n_ili == 0) return;

    lp_text *tx = lp_pg_text_context();
    lp_mask claim_mask = lp_pg_kind_mask(LP_KIND_CLAIM);

    RfPrefLang fallback_pl = { 0 };
    const RfPrefLang *pl = caller_pl;
    if (!pl || !pl->active) {
        lp_pg_ro_pref_lang_init(&fallback_pl, "eng", 3, ctx);
        pl = &fallback_pl;
    }

    static const char *const ili_rel_names[] = {
        "words in the synset", "synset containing lemma",
        "definition", "English definition",
        "standard definition of the synset in the ILI",
        "skos:definition", "definition of the synset"
    };
    lp_id ili_rels[7];
    int n_ili_rels = 0;
    for (int i = 0; i < (int)lengthof(ili_rel_names); i++) {
        if (lp_text_id(tx, ili_rel_names[i], strlen(ili_rel_names[i]), &ili_rels[n_ili_rels]))
            n_ili_rels++;
    }

    lp_id id_words_in_syn = { { 0 } }, id_syn_lemma = { { 0 } }, id_language = { { 0 } };
    bool has_words_in_syn = lp_text_id(tx, "words in the synset", 19, &id_words_in_syn);
    bool has_syn_lemma = lp_text_id(tx, "synset containing lemma", 23, &id_syn_lemma);
    bool has_id_language = lp_text_id(tx, "language", 8, &id_language);

    lp_idmap *desc_rels = lp_idmap_new();
    lp_idmap *lex_rels = lp_idmap_new();
    lp_pg_ro_build_desc_rels(desc_rels);
    lp_pg_ro_build_lex_rels(lex_rels);

    if (n_ili_rels > 0) {
        lp_mask tuple_mask = lp_pg_kind_mask(LP_KIND_TUPLE);
        RfStrandCollect sc = { .anchors = ili_ids, .nanchors = (int)n_ili };
        lp_pg_claims_each_direct(ili_ids, (int)n_ili, 48, claim_mask,
                                 NULL, 0, 0, ili_rels, n_ili_rels, 3, NULL, 0,
                                 lp_pg_ro_strand_hit, &sc);
        if (sc.hits.n > 0) {
            if (pl->active)
                lp_pg_ro_score_strand_langs(sc.hits.v, sc.hits.n, pl, desc_rels, lex_rels,
                                            &id_language, has_id_language, ctx);

            /* Batch-fetch physicality of targets so we can unpack [lemma, lang, ili] and [gloss, lang]. */
            lp_idmap *tset = lp_idmap_new();
            for (size_t i = 0; i < sc.hits.n; i++) lp_idmap_put(tset, &sc.hits.v[i].target, NULL);
            lp_idmap *tpaths = lp_idmap_sized(sizeof(RfTargetPath));
            RfTargetPathCollect tpc = { .map = tpaths, .ctx = ctx };
            lp_pg_lookup_paths(lp_idmap_keys(tset), lp_idmap_count(tset), true, lp_pg_ro_target_path_visit, &tpc);
            lp_idmap_free(tset);

            lp_idmap *best_map = lp_idmap_sized(sizeof(LbIliBest));
            for (size_t i = 0; i < sc.hits.n; i++) {
                const RfRawStrand *s = &sc.hits.v[i];
                if (s->seed_idx < 0 || (size_t)s->seed_idx >= n_ili) continue;
                const lp_id *ili = &ili_ids[s->seed_idx];
                bool fresh = false;
                LbIliBest *b = lp_idmap_get(best_map, ili, &fresh);
                if (fresh) memset(b, 0, sizeof(*b));

                bool is_lemma_rel = (has_words_in_syn && lp_id_eq(&s->relation, &id_words_in_syn)) ||
                                    (has_syn_lemma && lp_id_eq(&s->relation, &id_syn_lemma));
                if (is_lemma_rel) {
                    lp_id lem_id = s->target;
                    const RfTargetPath *tp = lp_idmap_lookup(tpaths, &s->target);
                    if (tp && tp->nv == 3 &&
                        (lp_id_eq(&tp->v[2], ili) || ((tp->mask & tuple_mask) != 0) || !(tp->mask & claim_mask)))
                        lem_id = tp->v[0];
                    if (!b->has_lemma ||
                        s->lang_tier > b->lemma_tier ||
                        (s->lang_tier == b->lemma_tier && s->confidence > b->lemma_conf) ||
                        (s->lang_tier == b->lemma_tier && s->confidence == b->lemma_conf && s->matches > b->lemma_matches)) {
                        b->has_lemma = true;
                        b->lemma_id = lem_id;
                        b->lemma_tier = s->lang_tier;
                        b->lemma_conf = s->confidence;
                        b->lemma_matches = s->matches;
                    }
                } else if (lp_idmap_find(desc_rels, &s->relation) >= 0) {
                    lp_id gloss_id = s->target;
                    const RfTargetPath *tp = lp_idmap_lookup(tpaths, &s->target);
                    if (tp && tp->nv == 2 && (((tp->mask & tuple_mask) != 0) || !(tp->mask & claim_mask)))
                        gloss_id = tp->v[0];
                    if (!b->has_gloss ||
                        s->lang_tier > b->gloss_tier ||
                        (s->lang_tier == b->gloss_tier && s->confidence > b->gloss_conf) ||
                        (s->lang_tier == b->gloss_tier && s->confidence == b->gloss_conf && s->matches > b->gloss_matches)) {
                        b->has_gloss = true;
                        b->gloss_id = gloss_id;
                        b->gloss_tier = s->lang_tier;
                        b->gloss_conf = s->confidence;
                        b->gloss_matches = s->matches;
                    }
                }
            }
            lp_idmap_free(tpaths);

            /* Realize winning lemma & gloss texts in one batch. */
            lp_idmap *real_set = lp_idmap_new();
            for (size_t i = 0; i < lp_idmap_count(best_map); i++) {
                const LbIliBest *b = lp_idmap_at(best_map, i);
                if (b->has_lemma) lp_idmap_put(real_set, &b->lemma_id, NULL);
                if (b->has_gloss) lp_idmap_put(real_set, &b->gloss_id, NULL);
            }
            if (lp_idmap_count(real_set) > 0) {
                lp_idmap *rtxt = lp_idmap_sized(sizeof(PgLabelEntry));
                lp_pg_realize_text_map(lp_idmap_keys(real_set), lp_idmap_count(real_set), 160, ctx, rtxt);

                for (size_t i = 0; i < lp_idmap_count(best_map); i++) {
                    const lp_id *ili = lp_idmap_key(best_map, i);
                    const LbIliBest *b = lp_idmap_at(best_map, i);
                    const PgLabelEntry *lem = b->has_lemma ? lp_idmap_lookup(rtxt, &b->lemma_id) : NULL;
                    const PgLabelEntry *glo = b->has_gloss ? lp_idmap_lookup(rtxt, &b->gloss_id) : NULL;
                    const PgLabelEntry *raw_code = lp_idmap_lookup(part_text_map, ili);
                    bool have_lem = (lem && !lem->is_hex && lem->text && lem->len > 0);
                    bool have_glo = (glo && !glo->is_hex && glo->text && glo->len > 0);
                    if (!have_lem && !have_glo) continue;

                    StringInfoData sb;
                    initStringInfo(&sb);
                    if (have_lem && have_glo) {
                        appendBinaryStringInfo(&sb, lem->text, lem->len);
                        appendStringInfoString(&sb, " \xE2\x80\x94 "); /* em-dash */
                        int glen = lp_pg_ro_utf8_trunc(glo->text, glo->len, 64);
                        appendBinaryStringInfo(&sb, glo->text, glen);
                        if (glen < glo->len) appendStringInfoString(&sb, "...");
                    } else if (have_lem) {
                        appendBinaryStringInfo(&sb, lem->text, lem->len);
                        if (raw_code && !raw_code->is_hex && raw_code->text && raw_code->len > 0) {
                            appendStringInfoString(&sb, " (");
                            appendBinaryStringInfo(&sb, raw_code->text, raw_code->len);
                            appendStringInfoChar(&sb, ')');
                        }
                    } else {
                        int glen = lp_pg_ro_utf8_trunc(glo->text, glo->len, 64);
                        appendBinaryStringInfo(&sb, glo->text, glen);
                        if (glen < glo->len) appendStringInfoString(&sb, "...");
                        if (raw_code && !raw_code->is_hex && raw_code->text && raw_code->len > 0) {
                            appendStringInfoString(&sb, " (");
                            appendBinaryStringInfo(&sb, raw_code->text, raw_code->len);
                            appendStringInfoChar(&sb, ')');
                        }
                    }

                    int cut = lp_pg_ro_utf8_trunc(sb.data, sb.len, max_text);
                    char *copy = MemoryContextAlloc(ctx, (Size)cut + 1);
                    if (cut > 0) memcpy(copy, sb.data, (size_t)cut);
                    copy[cut] = '\0';
                    PgLabelEntry *dst = lp_idmap_get(out_ili_labels, ili, NULL);
                    dst->text = copy;
                    dst->len = cut;
                    dst->is_hex = false;
                    pfree(sb.data);
                }
                lp_idmap_free(rtxt);
            }
            lp_idmap_free(real_set);
            lp_idmap_free(best_map);
        }
        lp_vec_free(&sc.hits);
    }

    lp_idmap_free(lex_rels);
    lp_idmap_free(desc_rels);
    lp_pg_ro_pref_lang_free(&fallback_pl);
}

const PgGovernedBandDef *lp_pg_governed_bands(int *out_count)
{
    if (out_count) *out_count = 5;
    return (const PgGovernedBandDef *)governed_bands;
}

bool lp_pg_is_cili_code(const char *s, int len)
{
    return lp_pg_ro_is_cili_ili_code(s, len);
}

void lp_pg_resolve_ili_labels_default(const lp_id *ili_ids, size_t n_ili,
                                      lp_idmap *part_text_map,
                                      const char *lang_code, int lang_len,
                                      int32 max_text, MemoryContext ctx,
                                      lp_idmap *out_ili_labels)
{
    RfPrefLang pl = { 0 };
    if (lang_code && lang_len > 0)
        lp_pg_ro_pref_lang_init(&pl, lang_code, lang_len, ctx);
    lb_resolve_ili_labels(ili_ids, n_ili, part_text_map, pl.active ? &pl : NULL, max_text, ctx, out_ili_labels);
    lp_pg_ro_pref_lang_free(&pl);
}

static int cmp_standing_row_matches_desc(const void *a, const void *b)
{
    const StandingRow *x = a, *y = b;
    if (x->matches != y->matches) return x->matches > y->matches ? -1 : 1;
    if (x->confidence != y->confidence) return x->confidence > y->confidence ? -1 : 1;
    return memcmp(x->claim.b, y->claim.b, sizeof(lp_id));
}

PG_FUNCTION_INFO_V1(laplace_leaderboard);
Datum laplace_leaderboard(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_leaderboard", &td);

    int32 lim = (PG_NARGS() > 1 && !PG_ARGISNULL(1)) ? PG_GETARG_INT32(1) : 50;
    int32 off = (PG_NARGS() > 2 && !PG_ARGISNULL(2)) ? PG_GETARG_INT32(2) : 0;
    int64 min_matches = (PG_NARGS() > 3 && !PG_ARGISNULL(3)) ? PG_GETARG_INT64(3) : 1;
    int32 max_text = (PG_NARGS() > 4 && !PG_ARGISNULL(4)) ? PG_GETARG_INT32(4) : 160;
    char *pref_lang_str = NULL;
    int pref_lang_len = 0;
    if (PG_NARGS() > 5 && !PG_ARGISNULL(5)) {
        text *pt = PG_GETARG_TEXT_PP(5);
        pref_lang_len = VARSIZE_ANY_EXHDR(pt);
        if (pref_lang_len > 0)
            pref_lang_str = pnstrdup(VARDATA_ANY(pt), (Size)pref_lang_len);
    }
    bool has_target_tier = (PG_NARGS() > 6 && !PG_ARGISNULL(6));
    int16 target_tier = has_target_tier ? PG_GETARG_INT16(6) : 0;
    bool sort_by_matches = (PG_NARGS() > 7 && !PG_ARGISNULL(7)) ? PG_GETARG_BOOL(7) : false;

    if (lim < 0) {
        if (pref_lang_str) pfree(pref_lang_str);
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_leaderboard: lim must be >= 0 (got %d)", lim)));
    }
    if (off < 0) {
        if (pref_lang_str) pfree(pref_lang_str);
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_leaderboard: off must be >= 0 (got %d)", off)));
    }
    if (min_matches < 0) {
        if (pref_lang_str) pfree(pref_lang_str);
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_leaderboard: min_matches must be >= 0 (got " INT64_FORMAT ")", min_matches)));
    }
    if (max_text < 0) {
        if (pref_lang_str) pfree(pref_lang_str);
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_leaderboard: max_text must be >= 0 (got %d)", max_text)));
    }
    if (has_target_tier && target_tier < 0) {
        if (pref_lang_str) pfree(pref_lang_str);
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_leaderboard: target_tier must be >= 0 or NULL (got %d)", (int)target_tier)));
    }

    int want_bands[5];
    int n_bands = 0;
    bool has_band_filter = false;
    bool want_band0 = false;
    if (!PG_ARGISNULL(0)) {
        ArrayType *ba = PG_GETARG_ARRAYTYPE_P(0);
        if (ARR_NDIM(ba) > 1) {
            if (pref_lang_str) pfree(pref_lang_str);
            ereport(ERROR, (errcode(ERRCODE_ARRAY_SUBSCRIPT_ERROR),
                            errmsg("laplace_leaderboard: bands must be 1-D int4[]")));
        }
        Datum *elems = NULL; bool *nulls = NULL; int nb = 0;
        deconstruct_array(ba, INT4OID, sizeof(int32), true, TYPALIGN_INT, &elems, &nulls, &nb);
        bool seen_b[6] = { false };
        for (int i = 0; i < nb; i++) {
            if (nulls[i]) {
                pfree(elems); pfree(nulls);
                if (pref_lang_str) pfree(pref_lang_str);
                ereport(ERROR, (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
                                errmsg("laplace_leaderboard: bands array cannot contain NULL")));
            }
            int32 b = DatumGetInt32(elems[i]);
            if (b < 0 || b > 5) {
                pfree(elems); pfree(nulls);
                if (pref_lang_str) pfree(pref_lang_str);
                ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                                errmsg("laplace_leaderboard: unknown relation band %d (valid bands are 0..5)", b)));
            }
            if (b == 0) {
                want_band0 = true;
            } else if (!seen_b[b]) {
                seen_b[b] = true;
                want_bands[n_bands++] = b;
            }
        }
        if (elems) pfree(elems);
        if (nulls) pfree(nulls);
        if (n_bands > 0 || want_band0) {
            has_band_filter = (n_bands > 0);
            for (int a = 1; a < n_bands; a++) {
                int k = want_bands[a], j = a - 1;
                while (j >= 0 && want_bands[j] > k) { want_bands[j + 1] = want_bands[j]; j--; }
                want_bands[j + 1] = k;
            }
        }
    }

    if (lim == 0) {
        if (pref_lang_str) pfree(pref_lang_str);
        PG_RETURN_NULL();
    }

    MemoryContext lbctx = AllocSetContextCreate(CurrentMemoryContext, "laplace_leaderboard", ALLOCSET_DEFAULT_SIZES);
    StandingMerge merge = { 0 };
    lp_vec(LbFinalRow) final_rows = { 0 };
    RfPrefLang pref_lang = { 0 };
    lp_idmap *paths_map = lp_idmap_sized(sizeof(LbPartsEntry));
    lp_idmap *meta_map = lp_idmap_sized(sizeof(PgEntityMeta));
    lp_idmap *label_map = lp_idmap_sized(sizeof(PgLabelEntry));
    lp_idmap *part_text_map = lp_idmap_sized(sizeof(PgLabelEntry));
    lp_idmap *ili_label_map = lp_idmap_sized(sizeof(PgLabelEntry));
    lp_idmap *witness_counts = lp_idmap_sized(sizeof(int64));

    PG_TRY();
    {
        if (pref_lang_str)
            lp_pg_ro_pref_lang_init(&pref_lang, pref_lang_str, pref_lang_len, lbctx);

        lp_pg_ro_standing_merge_open(&merge, min_matches);
        size_t need = (size_t)off + (size_t)lim;

        if (!has_band_filter) {
            if (!has_target_tier && !sort_by_matches) {
                StandingRow sr;
                size_t skipped = 0;
                while (final_rows.n < (size_t)lim && lp_pg_ro_standing_merge_next(&merge, &sr)) {
                    CHECK_FOR_INTERRUPTS();
                    if (skipped < (size_t)off) { skipped++; continue; }
                    LbFinalRow fr = { 0, "consensus", sr };
                    lp_push(&final_rows, fr);
                }
                lp_pg_ro_standing_merge_close(&merge);
            } else {
                size_t pool_cap = Max((size_t)1024, need * 16);
                StandingRowVec pool = { 0 };
                StandingRow sr;
                while (pool.n < pool_cap && lp_pg_ro_standing_merge_next(&merge, &sr)) {
                    CHECK_FOR_INTERRUPTS();
                    lp_push(&pool, sr);
                }
                lp_pg_ro_standing_merge_close(&merge);
                if (pool.n > 0) {
                    if (has_target_tier) {
                        lp_id *pids = palloc(sizeof(lp_id) * pool.n);
                        for (size_t i = 0; i < pool.n; i++) pids[i] = pool.v[i].claim;
                        lp_pg_lookup_entity_meta(pids, pool.n, meta_map);
                        pfree(pids);
                        size_t w = 0;
                        for (size_t i = 0; i < pool.n; i++) {
                            const PgEntityMeta *em = lp_idmap_lookup(meta_map, &pool.v[i].claim);
                            int16 et = (em && em->present) ? em->tier : 0;
                            if (et == target_tier) pool.v[w++] = pool.v[i];
                        }
                        pool.n = w;
                    }
                    if (sort_by_matches && pool.n > 1)
                        lp_sort(pool.v, pool.n, sizeof(StandingRow), cmp_standing_row_matches_desc);
                    for (size_t i = (size_t)off; i < pool.n && final_rows.n < (size_t)lim; i++) {
                        LbFinalRow fr = { 0, "consensus", pool.v[i] };
                        lp_push(&final_rows, fr);
                    }
                }
                lp_vec_free(&pool);
            }
        } else {
            if (want_band0) {
                if (!has_target_tier && !sort_by_matches) {
                    StandingRow sr;
                    size_t skipped = 0;
                    while (final_rows.n < (size_t)lim && lp_pg_ro_standing_merge_next(&merge, &sr)) {
                        CHECK_FOR_INTERRUPTS();
                        if (skipped < (size_t)off) { skipped++; continue; }
                        LbFinalRow fr = { 0, "consensus", sr };
                        lp_push(&final_rows, fr);
                    }
                } else {
                    size_t pool_cap = Max((size_t)1024, need * 16);
                    StandingRowVec pool = { 0 };
                    StandingRow sr;
                    while (pool.n < pool_cap && lp_pg_ro_standing_merge_next(&merge, &sr)) {
                        CHECK_FOR_INTERRUPTS();
                        lp_push(&pool, sr);
                    }
                    if (pool.n > 0) {
                        if (has_target_tier) {
                            lp_id *pids = palloc(sizeof(lp_id) * pool.n);
                            for (size_t i = 0; i < pool.n; i++) pids[i] = pool.v[i].claim;
                            lp_pg_lookup_entity_meta(pids, pool.n, meta_map);
                            pfree(pids);
                            size_t w = 0;
                            for (size_t i = 0; i < pool.n; i++) {
                                const PgEntityMeta *em = lp_idmap_lookup(meta_map, &pool.v[i].claim);
                                int16 et = (em && em->present) ? em->tier : 0;
                                if (et == target_tier) pool.v[w++] = pool.v[i];
                            }
                            pool.n = w;
                        }
                        if (sort_by_matches && pool.n > 1)
                            lp_sort(pool.v, pool.n, sizeof(StandingRow), cmp_standing_row_matches_desc);
                        for (size_t i = (size_t)off; i < pool.n && final_rows.n < (size_t)lim; i++) {
                            LbFinalRow fr = { 0, "consensus", pool.v[i] };
                            lp_push(&final_rows, fr);
                        }
                    }
                    lp_vec_free(&pool);
                }
                lp_pg_ro_standing_merge_close(&merge);
                lp_pg_ro_standing_merge_open(&merge, min_matches);
            }
            /* Resolve governed predicate IDs for each requested band. */
            lp_text *tx = lp_pg_text_context();
            lp_idmap *pred_to_mask = lp_idmap_sized(sizeof(uint32));
            lp_idmap *band_pred_sets[5] = { NULL };
            lp_vec(lp_id) band_pred_ids[5] = { { 0 } };
            StandingRowVec band_rows[5] = { { 0 } };
            lp_idmap *band_seen[5] = { NULL };

            for (int bi = 0; bi < n_bands; bi++) {
                const GovernedBandDef *def = &governed_bands[want_bands[bi] - 1];
                band_pred_sets[bi] = lp_idmap_new();
                band_seen[bi] = lp_idmap_new();
                for (int k = 0; k < def->npreds; k++) {
                    lp_id pid;
                    if (!lp_text_id(tx, def->preds[k], strlen(def->preds[k]), &pid)) continue;
                    lp_idmap_put(band_pred_sets[bi], &pid, NULL);
                    lp_push(&band_pred_ids[bi], pid);
                    bool fresh = false;
                    uint32 *bm = lp_idmap_get(pred_to_mask, &pid, &fresh);
                    if (fresh) *bm = 0;
                    *bm |= (1u << bi);
                }
            }

            /* Phase 1: stream consensus_standing in batches until every requested band is full
             * or the bounded streaming scan budget is reached. */
            size_t scan_budget = Max((size_t)32768, need * 128);
            size_t scanned = 0;
            const size_t BATCH = 256;
            StandingRow *batch = palloc(sizeof(StandingRow) * BATCH);
            lp_id *batch_ids = palloc(sizeof(lp_id) * BATCH);

            while (scanned < scan_budget) {
                CHECK_FOR_INTERRUPTS();
                bool all_full = true;
                for (int bi = 0; bi < n_bands; bi++) {
                    if (band_rows[bi].n < need) { all_full = false; break; }
                }
                if (all_full) break;

                size_t nb = 0;
                while (nb < BATCH && scanned < scan_budget && lp_pg_ro_standing_merge_next(&merge, &batch[nb])) {
                    batch_ids[nb] = batch[nb].claim;
                    nb++;
                    scanned++;
                }
                if (nb == 0) break;

                LbPathCollect pc = { paths_map, lbctx };
                lp_pg_lookup_paths(batch_ids, nb, false, lb_path_visit, &pc);

                for (size_t i = 0; i < nb; i++) {
                    const LbPartsEntry *pe = lp_idmap_lookup(paths_map, &batch[i].claim);
                    lp_id mid;
                    if (!lb_path_middle_id(pe, &mid)) continue;
                    const uint32 *bm = lp_idmap_lookup(pred_to_mask, &mid);
                    if (!bm) continue;
                    for (int bi = 0; bi < n_bands; bi++) {
                        if (!((*bm) & (1u << bi))) continue;
                        if (band_rows[bi].n >= need) continue;
                        bool fresh = false;
                        lp_idmap_put(band_seen[bi], &batch[i].claim, &fresh);
                        if (fresh) lp_push(&band_rows[bi], batch[i]);
                    }
                }
            }
            pfree(batch_ids);
            pfree(batch);
            lp_pg_ro_standing_merge_close(&merge);

            /* Phase 2: targeted GIN fallback for any sparse band still short of off + lim. */
            for (int bi = 0; bi < n_bands; bi++) {
                if (band_rows[bi].n >= need || band_pred_ids[bi].n == 0) continue;
                int64 gin_fan = Max((int64)need * 4, (int64)64);
                LbBandGinCollect gc = {
                    .pred_set = band_pred_sets[bi],
                    .min_matches = min_matches,
                    .seen_claims = band_seen[bi],
                    .dst = &band_rows[bi],
                    .paths_map = paths_map,
                    .ctx = lbctx
                };
                lp_pg_claims_each_direct(band_pred_ids[bi].v, (int)band_pred_ids[bi].n,
                                         gin_fan, UINT64_C(1),
                                         NULL, 0, 0, NULL, 0, 0, NULL, 0,
                                         lb_band_gin_hit, &gc);
                if (has_target_tier && band_rows[bi].n > 0) {
                    lp_id *pids = palloc(sizeof(lp_id) * band_rows[bi].n);
                    for (size_t i = 0; i < band_rows[bi].n; i++) pids[i] = band_rows[bi].v[i].claim;
                    lp_pg_lookup_entity_meta(pids, band_rows[bi].n, meta_map);
                    pfree(pids);
                    size_t w = 0;
                    for (size_t i = 0; i < band_rows[bi].n; i++) {
                        const PgEntityMeta *em = lp_idmap_lookup(meta_map, &band_rows[bi].v[i].claim);
                        int16 et = (em && em->present) ? em->tier : 0;
                        if (et == target_tier) band_rows[bi].v[w++] = band_rows[bi].v[i];
                    }
                    band_rows[bi].n = w;
                }
                if (band_rows[bi].n > 1)
                    lp_sort(band_rows[bi].v, band_rows[bi].n, sizeof(StandingRow),
                            sort_by_matches ? cmp_standing_row_matches_desc : lp_pg_ro_cmp_standing_row_desc);
            }

            /* Collect [off, off + lim) per requested band. */
            for (int bi = 0; bi < n_bands; bi++) {
                const GovernedBandDef *def = &governed_bands[want_bands[bi] - 1];
                for (size_t i = (size_t)off; i < band_rows[bi].n && i < need; i++) {
                    LbFinalRow fr = { def->band, def->name, band_rows[bi].v[i] };
                    lp_push(&final_rows, fr);
                }
                lp_vec_free(&band_rows[bi]);
                lp_vec_free(&band_pred_ids[bi]);
                lp_idmap_free(band_pred_sets[bi]);
                lp_idmap_free(band_seen[bi]);
            }
            lp_idmap_free(pred_to_mask);
        }

        if (final_rows.n > 0) {
            lp_mask claim_mask = lp_pg_kind_mask(LP_KIND_CLAIM);
            lp_mask tuple_mask = lp_pg_kind_mask(LP_KIND_TUPLE);
            const lp_tier0_record *t0 = lp_pg_tier0();

            /* Batch-fetch entity(tier, mask), missing physicality paths, and distinct witness counts. */
            lp_id *ids = palloc(sizeof(lp_id) * final_rows.n);
            lp_vec(lp_id) missing_paths = { 0 };
            lp_idmap *claim_set = lp_idmap_new();
            for (size_t i = 0; i < final_rows.n; i++) {
                ids[i] = final_rows.v[i].st.claim;
                lp_idmap_put(claim_set, &ids[i], NULL);
                if (lp_idmap_find(paths_map, &ids[i]) < 0) lp_push(&missing_paths, ids[i]);
            }
            lp_pg_lookup_entity_meta(ids, final_rows.n, meta_map);
            if (missing_paths.n > 0) {
                LbPathCollect pc = { paths_map, lbctx };
                lp_pg_lookup_paths(missing_paths.v, missing_paths.n, false, lb_path_visit, &pc);
            }
            lp_vec_free(&missing_paths);
            pfree(ids);

            /* Compute true distinct witness counts (COUNT(DISTINCT trunk)) from attestation PK. */
            size_t nc_w = lp_idmap_count(claim_set);
            if (nc_w > 0) {
                PgAttrRows att = { 0 };
                lp_pg_read_attestation_pk(lp_idmap_keys(claim_set), (int)nc_w, NULL, &att, NULL);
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

            /* Collect all constituent part IDs and classify structured claims/tuples vs plain text/numeric entities
             * so numeric/scalar entities like "112" render as exact text ("112"), never RLE "[1 × 2 · 2]". */
            lp_idmap *all_part_ids = lp_idmap_new();
            for (size_t i = 0; i < final_rows.n; i++) {
                const LbPartsEntry *pe = lp_idmap_lookup(paths_map, &final_rows.v[i].st.claim);
                if (pe) {
                    for (int k = 0; k < pe->nparts; k++)
                        lp_idmap_put(all_part_ids, &pe->parts[k].id, NULL);
                }
            }

            lp_idmap *part_paths = lp_idmap_sized(sizeof(RfTargetPath));
            if (lp_idmap_count(all_part_ids) > 0) {
                RfTargetPathCollect tpc = { .map = part_paths, .ctx = lbctx };
                lp_pg_lookup_paths(lp_idmap_keys(all_part_ids), lp_idmap_count(all_part_ids), true,
                                   lp_pg_ro_target_path_visit, &tpc);
            }

            lp_idmap *structured_lbl_ids = lp_idmap_new();
            lp_idmap *plain_text_ids = lp_idmap_new();
            for (size_t i = 0; i < final_rows.n; i++)
                lp_idmap_put(structured_lbl_ids, &final_rows.v[i].st.claim, NULL);

            for (size_t i = 0; i < lp_idmap_count(all_part_ids); i++) {
                const lp_id *pid = lp_idmap_key(all_part_ids, i);
                const RfTargetPath *tp = lp_idmap_lookup(part_paths, pid);
                bool is_structured = false;
                if (tp) {
                    if ((tp->mask & claim_mask) != 0) {
                        is_structured = true;
                    } else if ((tp->mask & tuple_mask) != 0 && tp->nv > 0) {
                        for (int k = 0; k < tp->nv; k++) {
                            if (lp_tier0_codepoint(t0, &tp->v[k]) < 0) {
                                is_structured = true;
                                break;
                            }
                        }
                    }
                }
                if (is_structured) lp_idmap_put(structured_lbl_ids, pid, NULL);
                else lp_idmap_put(plain_text_ids, pid, NULL);
            }
            lp_idmap_free(part_paths);
            lp_idmap_free(all_part_ids);

            if (lp_idmap_count(plain_text_ids) > 0) {
                lp_pg_realize_text_map(lp_idmap_keys(plain_text_ids), lp_idmap_count(plain_text_ids),
                                       max_text, lbctx, part_text_map);
            }
            if (lp_idmap_count(structured_lbl_ids) > 0) {
                lp_pg_realize_labels_map(lp_idmap_keys(structured_lbl_ids), lp_idmap_count(structured_lbl_ids),
                                         max_text, false, lbctx, label_map);
            }

            /* Resolve bare CILI ILI IDs (i\d+) in parts_json to human-readable "lemma — short gloss". */
            lp_vec(lp_id) ili_ids = { 0 };
            for (size_t i = 0; i < lp_idmap_count(plain_text_ids); i++) {
                const lp_id *pid = lp_idmap_key(plain_text_ids, i);
                const PgLabelEntry *pe = lp_idmap_lookup(part_text_map, pid);
                if (pe && !pe->is_hex && pe->text && lp_pg_ro_is_cili_ili_code(pe->text, pe->len))
                    lp_push(&ili_ids, *pid);
            }
            if (ili_ids.n > 0) {
                lb_resolve_ili_labels(ili_ids.v, ili_ids.n, part_text_map, &pref_lang,
                                      max_text, lbctx, ili_label_map);
            }
            lp_vec_free(&ili_ids);
            lp_idmap_free(plain_text_ids);
            lp_idmap_free(structured_lbl_ids);

            /* Emit final rows. */
            bool emit_witnesses = (td->natts >= 12);
            for (size_t i = 0; i < final_rows.n; i++) {
                CHECK_FOR_INTERRUPTS();
                const LbFinalRow *fr = &final_rows.v[i];
                const PgEntityMeta *meta = lp_idmap_lookup(meta_map, &fr->st.claim);
                int16 tier = (meta && meta->present) ? meta->tier : 0;
                int64 mask = (meta && meta->present) ? meta->mask : 0;

                int64 wits = fr->st.matches;
                const int64 *wc = lp_idmap_lookup(witness_counts, &fr->st.claim);
                if (wc && *wc > 0) wits = *wc;

                const LbPartsEntry *pe = lp_idmap_lookup(paths_map, &fr->st.claim);
                char hex[33];

                StringInfoData pj;
                initStringInfo(&pj);
                appendStringInfoChar(&pj, '[');

                StringInfoData clean_lbl;
                initStringInfo(&clean_lbl);
                bool build_clean_lbl = (pe && pe->nparts > 0 &&
                                        ((((lp_mask)mask) & (claim_mask | tuple_mask)) != 0 || fr->band > 0));
                if (build_clean_lbl) appendStringInfoChar(&clean_lbl, '[');

                if (pe) {
                    for (int k = 0; k < pe->nparts; k++) {
                        if (k > 0) appendStringInfoChar(&pj, ',');
                        lp_id_hex(&pe->parts[k].id, hex);
                        const PgLabelEntry *ili_l = lp_idmap_lookup(ili_label_map, &pe->parts[k].id);
                        const PgLabelEntry *pt = lp_idmap_lookup(part_text_map, &pe->parts[k].id);
                        const PgLabelEntry *pl = lp_idmap_lookup(label_map, &pe->parts[k].id);

                        const PgLabelEntry *base_l = (pt && !pt->is_hex && pt->text) ? pt
                                                   : ((pl && !pl->is_hex && pl->text) ? pl : NULL);
                        const PgLabelEntry *disp_l = (ili_l && !ili_l->is_hex && ili_l->text) ? ili_l : base_l;

                        appendStringInfo(&pj, "{\"id\":\"%s\",\"label\":", hex);
                        if (disp_l) lp_pg_ro_json_append_escaped(&pj, disp_l->text, disp_l->len);
                        else lp_pg_ro_json_append_escaped(&pj, hex, 32);
                        appendStringInfo(&pj, ",\"run\":%u}", pe->parts[k].run ? pe->parts[k].run : 1u);

                        if (build_clean_lbl) {
                            if (k > 0) appendStringInfoString(&clean_lbl, " \xC2\xB7 ");
                            if (base_l) appendBinaryStringInfo(&clean_lbl, base_l->text, base_l->len);
                            else appendBinaryStringInfo(&clean_lbl, hex, 32);
                            if (pe->parts[k].run > 1)
                                appendStringInfo(&clean_lbl, " \xC3\x97 %u", pe->parts[k].run);
                        }
                    }
                }
                appendStringInfoChar(&pj, ']');
                if (build_clean_lbl) appendStringInfoChar(&clean_lbl, ']');

                text *t_lbl = NULL;
                if (build_clean_lbl && clean_lbl.len > 2) {
                    int cut = lp_pg_ro_utf8_trunc(clean_lbl.data, clean_lbl.len, max_text);
                    t_lbl = cstring_to_text_with_len(clean_lbl.data, cut);
                } else {
                    const PgLabelEntry *lbl = lp_idmap_lookup(label_map, &fr->st.claim);
                    if (lbl) {
                        t_lbl = cstring_to_text_with_len(lbl->text, lbl->len);
                    } else {
                        lp_id_hex(&fr->st.claim, hex);
                        t_lbl = cstring_to_text_with_len(hex, 32);
                    }
                }
                pfree(clean_lbl.data);

                text *t_band_name = cstring_to_text(fr->band_name);
                text *t_parts = cstring_to_text_with_len(pj.data, pj.len);

                Datum v[12] = {
                    lp_pg_ro_id_bytea_datum(&fr->st.claim),
                    Int16GetDatum(tier),
                    Int64GetDatum(mask),
                    Float8GetDatum(fr->st.rating),
                    Float8GetDatum(fr->st.deviation),
                    Int64GetDatum(fr->st.matches),
                    PointerGetDatum(t_lbl),
                    Int32GetDatum(fr->band),
                    PointerGetDatum(t_band_name),
                    Float8GetDatum(fr->st.confidence),
                    PointerGetDatum(t_parts),
                    emit_witnesses ? Int64GetDatum(wits) : (Datum)0
                };
                bool nl[12] = { false };
                set_put(fcinfo, ts, td, v, nl);

                pfree(DatumGetPointer(v[0]));
                pfree(t_lbl);
                pfree(t_band_name);
                pfree(t_parts);
                pfree(pj.data);
            }
        }
    }
    PG_FINALLY();
    {
        lp_pg_ro_standing_merge_close(&merge);
        lp_pg_ro_pref_lang_free(&pref_lang);
        lp_idmap_free(witness_counts);
        lp_idmap_free(ili_label_map);
        lp_idmap_free(part_text_map);
        lp_idmap_free(label_map);
        lp_idmap_free(meta_map);
        lp_idmap_free(paths_map);
        lp_vec_free(&final_rows);
        MemoryContextDelete(lbctx);
        if (pref_lang_str) pfree(pref_lang_str);
    }
    PG_END_TRY();
    PG_RETURN_NULL();
}
