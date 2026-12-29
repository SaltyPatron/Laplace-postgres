#include "lexical_internal.h"

/* ---------------------------------------------------------------- zero-SPI sense ranking & multilingual ILI translations */

typedef struct {
    lp_id claim_id;
    lp_id sense_id;
    lp_id src_lemma;
    lp_id src_lang;
    lp_id ili_id;
    double claim_conf;
    double sense_conf;
    double def_conf;
    int64 claim_matches;
    int64 def_matches;
    int64 uses;
    int32 ord_pos;
    uint32 arity;
    lp_id gloss_id;
    bool has_ili;
    bool has_gloss;
} RawSenseCand;
typedef lp_vec(RawSenseCand) RawSenseVec;

static void raw_sense_claim_hit(const PgClaimHit *hit, void *context)
{
    RawSenseVec *v = context;
    if (!hit->path) return;
    ScopedGeo g = geo_of(hit->path);
    lp_id part[4];
    if (lp_path_len(g.p) != 3 || lp_path_expand(g.p, part, 4) != 3) return;
    RawSenseCand c = {
        .claim_id = hit->entity,
        .sense_id = part[2],
        .claim_conf = lex_confidence(hit->rating, hit->deviation),
        .sense_conf = 0.0,
        .def_conf = 0.0,
        .claim_matches = hit->matches > 0 ? hit->matches : 1,
        .def_matches = 0,
        .uses = 0,
        .ord_pos = PG_INT32_MAX,
        .has_ili = false,
        .has_gloss = false
    };
    lp_push(v, c);
}

typedef struct { lp_id lemma, lang, ili; uint32 arity; bool valid; } SenseTuple3;
static void sense_tuple_visit(const lp_id *id, Datum path, Datum mask, void *context)
{
    (void)mask;
    lp_idmap *m = context;
    SenseTuple3 *st = lp_idmap_lookup(m, id);
    if (!st || !path) return;
    ScopedGeo g = geo_of(path);
    lp_claim_parts claim;
    if (!lp_claim_decode(g.p, &claim) || !claim.has_relation) return;
    st->lemma = claim.subj;
    st->lang = claim.rel;
    st->ili = claim.obj;
    st->arity = claim.arity;
    st->valid = true;
}

typedef struct {
    const lp_id *ilis;
    int nilis;
    lp_id *best_obj;
    double *best_conf;
    int64 *best_matches;
    bool *has_def;
} IliDefCollect;

static void ili_def_hit(const PgClaimHit *hit, void *context)
{
    IliDefCollect *c = context;
    int idx = (int)hit->i - 1;
    if (idx < 0 || idx >= c->nilis || !hit->path) return;
    ScopedGeo g = geo_of(hit->path);
    lp_claim_parts claim;
    if (!lp_claim_decode(g.p, &claim) || !claim.has_relation) return;
    double conf = lex_confidence(hit->rating, hit->deviation);
    if (!c->has_def[idx] || conf > c->best_conf[idx] ||
        (conf == c->best_conf[idx] && hit->matches > c->best_matches[idx])) {
        c->best_obj[idx] = claim.obj;
        c->best_conf[idx] = conf;
        c->best_matches[idx] = hit->matches;
        c->has_def[idx] = true;
    }
}

typedef struct { lp_id unwrapped; bool has_two; } GlossUnwrap;
static void gloss_unwrap_visit(const lp_id *id, Datum path, Datum mask, void *context)
{
    (void)mask;
    lp_idmap *m = context;
    GlossUnwrap *gu = lp_idmap_lookup(m, id);
    if (!gu || !path) return;
    ScopedGeo g = geo_of(path);
    lp_id part[4];
    if (lp_path_len(g.p) == 2 && lp_path_expand(g.p, part, 4) == 2) {
        gu->unwrapped = part[0];
        gu->has_two = true;
    }
}

static int cmp_sense_cand(const void *pa, const void *pb)
{
    const RawSenseCand *a = pa, *b = pb;
    if (a->uses != b->uses) return a->uses > b->uses ? -1 : 1;
    if (a->ord_pos != b->ord_pos) return a->ord_pos < b->ord_pos ? -1 : 1;
    double ea = Max(a->sense_conf, Max(a->claim_conf, a->def_conf));
    double eb = Max(b->sense_conf, Max(b->claim_conf, b->def_conf));
    if (ea != eb) return ea > eb ? -1 : 1;
    int64 wa = Max(a->claim_matches, a->def_matches);
    int64 wb = Max(b->claim_matches, b->def_matches);
    if (wa != wb) return wa > wb ? -1 : 1;
    return memcmp(a->ili_id.b, b->ili_id.b, sizeof(lp_id));
}

PG_FUNCTION_INFO_V1(laplace_lexical_senses);
Datum laplace_lexical_senses(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_lexical_senses", &td);
    if (PG_ARGISNULL(0)) PG_RETURN_NULL();

    const bool handles = PG_NARGS() == 4;
    lp_id term, id_lex_sense;
    lp_id *def_ids = NULL;
    int ndef = 0;
    int32 lim;
    if (handles) {
        term = *(const lp_id *)PG_GETARG_POINTER(0);
        id_lex_sense = *(const lp_id *)PG_GETARG_POINTER(1);
        def_ids = ids_of(PG_GETARG_ARRAYTYPE_P(2), &ndef);
        lim = PG_GETARG_INT32(3);
    } else {
        lp_pg_lex_parse_bytea_id(PG_GETARG_BYTEA_PP(0), "laplace_lexical_senses", "term", &term);
        if (!lp_text_id(lp_pg_text_context(), "lexical sense", 13, &id_lex_sense)) PG_RETURN_NULL();
        if (!PG_ARGISNULL(1))
            def_ids = lp_pg_lex_parse_relation_names(PG_GETARG_ARRAYTYPE_P(1), "laplace_lexical_senses", "def_relations", &ndef);
        lim = !PG_ARGISNULL(2) ? PG_GETARG_INT32(2) : 12;
    }
    if (lim <= 0) {
        if (def_ids) pfree(def_ids);
        PG_RETURN_NULL();
    }

    MemoryContext sctx = AllocSetContextCreate(CurrentMemoryContext, "laplace_lexical_senses", ALLOCSET_DEFAULT_SIZES);
    RawSenseVec raw = { 0 };
    lp_idmap *sense_tuples = lp_idmap_sized(sizeof(SenseTuple3));
    lp_idmap *att_Lookup = lp_idmap_new();
    lp_idmap *sense_standings = lp_idmap_sized(sizeof(PgStandingEntry));
    lp_idmap *ili_map = lp_idmap_new();
    lp_idmap *gloss_wrap = lp_idmap_sized(sizeof(GlossUnwrap));
    lp_idmap *label_map = lp_idmap_sized(sizeof(PgLabelEntry));
    PgAttrRows att_rows = { 0 };

    PG_TRY();
    {
        lp_pg_claims_each_direct(&term, 1, -1, lp_pg_kind_mask(LP_KIND_CLAIM),
                                 NULL, 0, 1, &id_lex_sense, 1, 3, NULL, 0,
                                 raw_sense_claim_hit, &raw);
        if (raw.n > 0) {
            for (size_t i = 0; i < raw.n; i++) {
                lp_idmap_get(sense_tuples, &raw.v[i].sense_id, NULL);
                lp_idmap_put(att_Lookup, &raw.v[i].sense_id, NULL);
                lp_idmap_put(att_Lookup, &raw.v[i].claim_id, NULL);
            }
            lp_pg_lookup_paths(lp_idmap_keys(sense_tuples), lp_idmap_count(sense_tuples),
                               false, sense_tuple_visit, sense_tuples);
            lp_pg_lookup_standings(lp_idmap_keys(sense_tuples), lp_idmap_count(sense_tuples), sense_standings);
            lp_pg_read_attestation_pk(lp_idmap_keys(att_Lookup), (int)lp_idmap_count(att_Lookup),
                                      NULL, &att_rows, NULL);

            lp_idmap *max_games = lp_idmap_sized(sizeof(int64));
            lp_idmap *min_pos = lp_idmap_sized(sizeof(int32));
            for (size_t i = 0; i < att_rows.n; i++) {
                const PgAttrRow *ar = &att_rows.v[i];
                int64 g = (int64)llround(ar->games);
                bool fg = false;
                int64 *mg = lp_idmap_get(max_games, &ar->claim, &fg);
                if (fg || g > *mg) *mg = g;
                if (ar->position > 0) {
                    bool fp = false;
                    int32 *mp = lp_idmap_get(min_pos, &ar->claim, &fp);
                    if (fp || (int32)ar->position < *mp) *mp = (int32)ar->position;
                }
            }

            size_t kept = 0;
            for (size_t i = 0; i < raw.n; i++) {
                const SenseTuple3 *st = lp_idmap_lookup(sense_tuples, &raw.v[i].sense_id);
                if (!st || !st->valid) continue;
                raw.v[i].src_lemma = st->lemma;
                raw.v[i].src_lang = st->lang;
                raw.v[i].ili_id = st->ili;
                raw.v[i].has_ili = true;
                raw.v[i].arity = st->arity;
                const int64 *mg = lp_idmap_lookup(max_games, &raw.v[i].sense_id);
                if (mg) raw.v[i].uses = *mg;
                const int32 *mp = lp_idmap_lookup(min_pos, &raw.v[i].claim_id);
                if (mp) raw.v[i].ord_pos = *mp;
                const PgStandingEntry *se = lp_idmap_lookup(sense_standings, &raw.v[i].sense_id);
                if (se && se->present) raw.v[i].sense_conf = lex_confidence(se->rating, se->deviation);
                lp_idmap_put(ili_map, &st->ili, NULL);
                raw.v[kept++] = raw.v[i];
            }
            raw.n = kept;
            lp_idmap_free(min_pos);
            lp_idmap_free(max_games);

            size_t nili = lp_idmap_count(ili_map);
            if (nili > 0 && ndef > 0) {
                const lp_id *ilis = lp_idmap_keys(ili_map);
                lp_id *bobj = MemoryContextAllocZero(sctx, sizeof(lp_id) * nili);
                double *bconf = MemoryContextAllocZero(sctx, sizeof(double) * nili);
                int64 *bmat = MemoryContextAllocZero(sctx, sizeof(int64) * nili);
                bool *hdef = MemoryContextAllocZero(sctx, sizeof(bool) * nili);
                IliDefCollect dc = { ilis, (int)nili, bobj, bconf, bmat, hdef };
                lp_pg_claims_each_direct(ilis, (int)nili, -1, lp_pg_kind_mask(LP_KIND_CLAIM),
                                         NULL, 0, 1, def_ids, ndef, 0, NULL, 0,
                                         ili_def_hit, &dc);
                for (size_t k = 0; k < nili; k++) {
                    if (hdef[k]) lp_idmap_get(gloss_wrap, &bobj[k], NULL);
                }
                if (lp_idmap_count(gloss_wrap) > 0) {
                    lp_pg_lookup_paths(lp_idmap_keys(gloss_wrap), lp_idmap_count(gloss_wrap),
                                       false, gloss_unwrap_visit, gloss_wrap);
                }
                for (size_t i = 0; i < raw.n; i++) {
                    int64_t idx = lp_idmap_find(ili_map, &raw.v[i].ili_id);
                    if (idx >= 0 && hdef[idx]) {
                        const GlossUnwrap *gu = lp_idmap_lookup(gloss_wrap, &bobj[idx]);
                        raw.v[i].gloss_id = (gu && gu->has_two) ? gu->unwrapped : bobj[idx];
                        raw.v[i].def_conf = bconf[idx];
                        raw.v[i].def_matches = bmat[idx];
                        raw.v[i].has_gloss = true;
                    }
                }
            }

            if (raw.n > 0) {
                lp_sort(raw.v, raw.n, sizeof(RawSenseCand), cmp_sense_cand);
                /* Deduplicate per ILI keeping best-ranked sense, then batch-realize labels */
                lp_idmap *seen_ili = lp_idmap_new();
                lp_idmap *lbl_ids = lp_idmap_new();
                size_t uniq_n = 0;
                for (size_t i = 0; i < raw.n; i++) {
                    bool fresh = false;
                    lp_idmap_put(seen_ili, &raw.v[i].ili_id, &fresh);
                    if (!fresh) continue;
                    raw.v[uniq_n] = raw.v[i];
                    if (!handles) {
                        if (raw.v[uniq_n].has_gloss) lp_idmap_put(lbl_ids, &raw.v[uniq_n].gloss_id, NULL);
                        lp_idmap_put(lbl_ids, &raw.v[uniq_n].ili_id, NULL);
                    }
                    uniq_n++;
                    if ((int32)uniq_n >= lim) break;
                }
                lp_idmap_free(seen_ili);
                if (lp_idmap_count(lbl_ids) > 0) {
                    lp_pg_realize_labels_map(lp_idmap_keys(lbl_ids), lp_idmap_count(lbl_ids),
                                             512, false, sctx, label_map);
                }
                lp_idmap_free(lbl_ids);

                for (size_t i = 0; i < uniq_n; i++) {
                    const RawSenseCand *sc = &raw.v[i];
                    double eff_mu = Max(sc->sense_conf, Max(sc->claim_conf, sc->def_conf));
                    int64 wits = Max(sc->claim_matches, sc->def_matches);
                    if (handles) {
                        Datum fields[] = {
                            PointerGetDatum(&sc->sense_id), PointerGetDatum(&sc->src_lemma),
                            PointerGetDatum(&sc->src_lang), PointerGetDatum(&sc->ili_id),
                            PointerGetDatum(&sc->gloss_id), Float8GetDatum(eff_mu),
                            Int64GetDatum(wits), Int64GetDatum(sc->arity)
                        };
                        bool missing[8] = { [4] = !sc->has_gloss };
                        set_put(fcinfo, ts, td, fields, missing);
                        continue;
                    }
                    const PgLabelEntry *le = sc->has_gloss ? lp_idmap_lookup(label_map, &sc->gloss_id) : NULL;
                    if (!le || le->is_hex || le->len <= 0)
                        le = lp_idmap_lookup(label_map, &sc->ili_id);
                    text *t_lbl = le && le->len > 0
                        ? cstring_to_text_with_len(le->text, le->len)
                        : lp_pg_lex_label_text_or_hex(label_map, &sc->ili_id);
                    Datum v[5] = {
                        lex_id_bytea(&sc->sense_id),
                        lex_id_bytea(&sc->ili_id),
                        PointerGetDatum(t_lbl),
                        Float8GetDatum(eff_mu),
                        Int64GetDatum(wits)
                    };
                    bool nl[5] = { false, false, false, false, false };
                    set_put(fcinfo, ts, td, v, nl);
                    pfree(DatumGetPointer(v[0]));
                    pfree(DatumGetPointer(v[1]));
                    pfree(t_lbl);
                }
            }
        }
    }
    PG_FINALLY();
    {
        lp_vec_free(&att_rows);
        lp_idmap_free(label_map);
        lp_idmap_free(gloss_wrap);
        lp_idmap_free(ili_map);
        lp_idmap_free(sense_standings);
        lp_idmap_free(att_Lookup);
        lp_idmap_free(sense_tuples);
        lp_vec_free(&raw);
        MemoryContextDelete(sctx);
        if (def_ids) pfree(def_ids);
    }
    PG_END_TRY();
    PG_RETURN_NULL();
}

/* ---------------------------------------------------------------- zero-SPI multilingual ILI translations */
typedef struct {
    const lp_id *src_langs;
    int nsrc;
    lp_idmap *all_langs;
} IsoEquivCollect;

static void iso_equiv_hit(const PgClaimHit *hit, void *context)
{
    IsoEquivCollect *c = context;
    int idx = (int)hit->i - 1;
    if (idx < 0 || idx >= c->nsrc || !hit->path) return;
    ScopedGeo g = geo_of(hit->path);
    lp_claim_parts claim;
    if (!lp_claim_decode(g.p, &claim) || !claim.has_relation) return;
    const lp_id *other = lp_id_eq(&claim.subj, &c->src_langs[idx]) ? &claim.obj : &claim.subj;
    lp_idmap_put(c->all_langs, other, NULL);
}

typedef struct {
    lp_id sense_id;
    lp_id lemma;
    lp_id lang;
    lp_id ili;
    int32 sense_rank;
    double conf;
    int64 matches;
} TgtSenseHolder;
typedef lp_vec(TgtSenseHolder) TgtHolderVec;

typedef struct {
    const lp_id *ilis;
    int nilis;
    lp_idmap *src_langs;
    TgtHolderVec *out;
} IliHolderCollect;

static void ili_trans_holder_hit(const PgHolderHit *hit, void *context)
{
    IliHolderCollect *c = context;
    if (hit->hub || !hit->path) return;
    int idx = (int)hit->ordinal - 1;
    if (idx < 0 || idx >= c->nilis) return;
    ScopedGeo g = geo_of(hit->path);
    lp_id part[4];
    if (lp_path_len(g.p) != 3 || lp_path_expand(g.p, part, 4) != 3) return;
    if (!lp_id_eq(&part[2], &c->ilis[idx])) return;
    if (lp_idmap_find(c->src_langs, &part[1]) >= 0) return;
    TgtSenseHolder h = {
        .sense_id = hit->entity,
        .lemma = part[0],
        .lang = part[1],
        .ili = c->ilis[idx],
        .sense_rank = idx + 1,
        .conf = 0.0,
        .matches = 0
    };
    lp_push(c->out, h);
}

typedef struct {
    const lp_id *sense_ids;
    int nsenses;
    double *best_conf;
    int64 *sum_matches;
    bool *verified;
} TgtSenseVerify;

static void tgt_sense_verify_hit(const PgClaimHit *hit, void *context)
{
    TgtSenseVerify *c = context;
    int idx = (int)hit->i - 1;
    if (idx < 0 || idx >= c->nsenses) return;
    double conf = lex_confidence(hit->rating, hit->deviation);
    if (!c->verified[idx] || conf > c->best_conf[idx]) c->best_conf[idx] = conf;
    c->sum_matches[idx] += (hit->matches > 0 ? hit->matches : 1);
    c->verified[idx] = true;
}

static bool is_iso_lang_code(const char *s, int len)
{
    if (len < 2 || len > 12) return false;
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
    const char *translation;
    int trans_len;
    const char *language;
    int lang_len;
    double conf;
    int64 witnesses;
    int32 sense_rank;
    int32 lang_slot;
} TransRow;

static int cmp_trans_dedup(const void *pa, const void *pb)
{
    const TransRow *a = pa, *b = pb;
    int lm = Min(a->trans_len, b->trans_len);
    int c1 = lm > 0 ? memcmp(a->translation, b->translation, (size_t)lm) : 0;
    if (c1 != 0) return c1;
    if (a->trans_len != b->trans_len) return a->trans_len < b->trans_len ? -1 : 1;
    int ll = Min(a->lang_len, b->lang_len);
    int c2 = ll > 0 ? memcmp(a->language, b->language, (size_t)ll) : 0;
    if (c2 != 0) return c2;
    if (a->lang_len != b->lang_len) return a->lang_len < b->lang_len ? -1 : 1;
    if (a->sense_rank != b->sense_rank) return a->sense_rank < b->sense_rank ? -1 : 1;
    if (a->conf != b->conf) return a->conf > b->conf ? -1 : 1;
    if (a->witnesses != b->witnesses) return a->witnesses > b->witnesses ? -1 : 1;
    return 0;
}

static int cmp_trans_lang_group(const void *pa, const void *pb)
{
    const TransRow *a = pa, *b = pb;
    if (a->sense_rank != b->sense_rank) return a->sense_rank < b->sense_rank ? -1 : 1;
    int ll = Min(a->lang_len, b->lang_len);
    int c2 = ll > 0 ? memcmp(a->language, b->language, (size_t)ll) : 0;
    if (c2 != 0) return c2;
    if (a->lang_len != b->lang_len) return a->lang_len < b->lang_len ? -1 : 1;
    if (a->conf != b->conf) return a->conf > b->conf ? -1 : 1;
    if (a->witnesses != b->witnesses) return a->witnesses > b->witnesses ? -1 : 1;
    int lm = Min(a->trans_len, b->trans_len);
    int c1 = lm > 0 ? memcmp(a->translation, b->translation, (size_t)lm) : 0;
    if (c1 != 0) return c1;
    return a->trans_len < b->trans_len ? -1 : (a->trans_len > b->trans_len ? 1 : 0);
}

static int cmp_trans_final(const void *pa, const void *pb)
{
    const TransRow *a = pa, *b = pb;
    if (a->sense_rank != b->sense_rank) return a->sense_rank < b->sense_rank ? -1 : 1;
    int top_a = a->lang_slot <= 2 ? 1 : 0;
    int top_b = b->lang_slot <= 2 ? 1 : 0;
    if (top_a != top_b) return top_a > top_b ? -1 : 1;
    if (a->conf != b->conf) return a->conf > b->conf ? -1 : 1;
    if (a->witnesses != b->witnesses) return a->witnesses > b->witnesses ? -1 : 1;
    int ll = Min(a->lang_len, b->lang_len);
    int c2 = ll > 0 ? memcmp(a->language, b->language, (size_t)ll) : 0;
    if (c2 != 0) return c2;
    if (a->lang_len != b->lang_len) return a->lang_len < b->lang_len ? -1 : 1;
    int lm = Min(a->trans_len, b->trans_len);
    int c1 = lm > 0 ? memcmp(a->translation, b->translation, (size_t)lm) : 0;
    if (c1 != 0) return c1;
    return a->trans_len < b->trans_len ? -1 : (a->trans_len > b->trans_len ? 1 : 0);
}

PG_FUNCTION_INFO_V1(laplace_lexical_translations);
Datum laplace_lexical_translations(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_lexical_translations", &td);
    if (PG_ARGISNULL(0)) PG_RETURN_NULL();
    text *term_txt = PG_GETARG_TEXT_PP(0);
    int32 lim = (PG_NARGS() > 1 && !PG_ARGISNULL(1)) ? PG_GETARG_INT32(1) : 24;
    if (lim <= 0 || VARSIZE_ANY_EXHDR(term_txt) <= 0) PG_RETURN_NULL();

    lp_text *tx = lp_pg_text_context();
    lp_id tid = { { 0 } };
    if (!lp_pg_resolve_ref_id(term_txt, &tid)) {
        if (!lp_text_id(tx, VARDATA_ANY(term_txt), (size_t)VARSIZE_ANY_EXHDR(term_txt), &tid))
            PG_RETURN_NULL();
    }

    lp_id id_lex_sense = { { 0 } };
    if (!lp_text_id(tx, "lexical sense", 13, &id_lex_sense))
        PG_RETURN_NULL();

    MemoryContext xctx = AllocSetContextCreate(CurrentMemoryContext, "laplace_lexical_translations", ALLOCSET_DEFAULT_SIZES);
    RawSenseVec raw = { 0 };
    lp_idmap *sense_tuples = lp_idmap_sized(sizeof(SenseTuple3));
    lp_idmap *att_lookup = lp_idmap_new();
    lp_idmap *src_langs = lp_idmap_new();
    lp_idmap *label_map = lp_idmap_sized(sizeof(PgLabelEntry));
    PgAttrRows att_rows = { 0 };
    TgtHolderVec holders = { 0 };

    PG_TRY();
    {
        lp_pg_claims_each_direct(&tid, 1, -1, lp_pg_kind_mask(LP_KIND_CLAIM),
                                 NULL, 0, 1, &id_lex_sense, 1, 3, NULL, 0,
                                 raw_sense_claim_hit, &raw);
        if (raw.n > 0) {
            for (size_t i = 0; i < raw.n; i++) {
                lp_idmap_get(sense_tuples, &raw.v[i].sense_id, NULL);
                lp_idmap_put(att_lookup, &raw.v[i].sense_id, NULL);
                lp_idmap_put(att_lookup, &raw.v[i].claim_id, NULL);
            }
            lp_pg_lookup_paths(lp_idmap_keys(sense_tuples), lp_idmap_count(sense_tuples),
                               false, sense_tuple_visit, sense_tuples);
            lp_pg_read_attestation_pk(lp_idmap_keys(att_lookup), (int)lp_idmap_count(att_lookup),
                                      NULL, &att_rows, NULL);

            lp_idmap *max_games = lp_idmap_sized(sizeof(int64));
            lp_idmap *min_pos = lp_idmap_sized(sizeof(int32));
            for (size_t i = 0; i < att_rows.n; i++) {
                const PgAttrRow *ar = &att_rows.v[i];
                int64 g = (int64)llround(ar->games);
                bool fg = false;
                int64 *mg = lp_idmap_get(max_games, &ar->claim, &fg);
                if (fg || g > *mg) *mg = g;
                if (ar->position > 0) {
                    bool fp = false;
                    int32 *mp = lp_idmap_get(min_pos, &ar->claim, &fp);
                    if (fp || (int32)ar->position < *mp) *mp = (int32)ar->position;
                }
            }

            size_t kept = 0;
            for (size_t i = 0; i < raw.n; i++) {
                const SenseTuple3 *st = lp_idmap_lookup(sense_tuples, &raw.v[i].sense_id);
                if (!st || !st->valid) continue;
                raw.v[i].src_lemma = st->lemma;
                raw.v[i].src_lang = st->lang;
                raw.v[i].ili_id = st->ili;
                const int64 *mg = lp_idmap_lookup(max_games, &raw.v[i].sense_id);
                if (mg) raw.v[i].uses = *mg;
                const int32 *mp = lp_idmap_lookup(min_pos, &raw.v[i].claim_id);
                if (mp) raw.v[i].ord_pos = *mp;
                lp_idmap_put(src_langs, &st->lang, NULL);
                raw.v[kept++] = raw.v[i];
            }
            raw.n = kept;
            lp_idmap_free(min_pos);
            lp_idmap_free(max_games);

            /* Expand ISO 639 equivalents of source language codes */
            size_t nsl = lp_idmap_count(src_langs);
            if (nsl > 0) {
                lp_id *base_langs = MemoryContextAlloc(xctx, sizeof(lp_id) * nsl);
                memcpy(base_langs, lp_idmap_keys(src_langs), sizeof(lp_id) * nsl);
                lp_id iso_rels[4];
                int niso = 0;
                if (lp_text_id(tx, "Equivalent 639-1 identifier", 27, &iso_rels[niso])) niso++;
                if (lp_text_id(tx, "Part1", 5, &iso_rels[niso])) niso++;
                if (lp_text_id(tx, "Part2b", 6, &iso_rels[niso])) niso++;
                if (lp_text_id(tx, "Part2t", 6, &iso_rels[niso])) niso++;
                if (niso > 0) {
                    IsoEquivCollect ic = { base_langs, (int)nsl, src_langs };
                    lp_pg_claims_each_direct(base_langs, (int)nsl, -1, lp_pg_kind_mask(LP_KIND_CLAIM),
                                             NULL, 0, 0, iso_rels, niso, 0, NULL, 0,
                                             iso_equiv_hit, &ic);
                }
            }

            if (raw.n > 0) {
                lp_sort(raw.v, raw.n, sizeof(RawSenseCand), cmp_sense_cand);
                /* A later sense can be the only one with a target-language witness.
                 * Deduplicate the full set before the indexed reverse lookup. */
                lp_idmap *ilis = lp_idmap_new();
                for (size_t i = 0; i < raw.n; i++) lp_idmap_put(ilis, &raw.v[i].ili_id, NULL);
                IliHolderCollect hc = { lp_idmap_keys(ilis), (int)lp_idmap_count(ilis), src_langs, &holders };
                lp_pg_holders_direct(lp_idmap_keys(ilis), (int)lp_idmap_count(ilis), NULL, 0, true, -1, -1, 3, 0, 0,
                                     ili_trans_holder_hit, &hc);
                lp_idmap_free(ilis);

                if (holders.n > 0) {
                    lp_idmap *uniq_senses = lp_idmap_new();
                    for (size_t i = 0; i < holders.n; i++)
                        lp_idmap_put(uniq_senses, &holders.v[i].sense_id, NULL);
                    size_t nus = lp_idmap_count(uniq_senses);
                    const lp_id *us_ids = lp_idmap_keys(uniq_senses);
                    double *vconf = MemoryContextAllocZero(xctx, sizeof(double) * nus);
                    int64 *vmat = MemoryContextAllocZero(xctx, sizeof(int64) * nus);
                    bool *vok = MemoryContextAllocZero(xctx, sizeof(bool) * nus);
                    TgtSenseVerify tv = { us_ids, (int)nus, vconf, vmat, vok };
                    lp_pg_claims_each_direct(us_ids, (int)nus, -1, lp_pg_kind_mask(LP_KIND_CLAIM),
                                             NULL, 0, 2, &id_lex_sense, 1, 3, NULL, 0,
                                             tgt_sense_verify_hit, &tv);

                    lp_idmap *lbl_ids = lp_idmap_new();
                    size_t vkept = 0;
                    for (size_t i = 0; i < holders.n; i++) {
                        int64_t idx = lp_idmap_find(uniq_senses, &holders.v[i].sense_id);
                        if (idx < 0 || !vok[idx]) continue;
                        holders.v[vkept] = holders.v[i];
                        holders.v[vkept].conf = vconf[idx];
                        holders.v[vkept].matches = vmat[idx];
                        lp_idmap_put(lbl_ids, &holders.v[vkept].lemma, NULL);
                        lp_idmap_put(lbl_ids, &holders.v[vkept].lang, NULL);
                        vkept++;
                    }
                    holders.n = vkept;
                    lp_idmap_free(uniq_senses);

                    if (holders.n > 0 && lp_idmap_count(lbl_ids) > 0) {
                        lp_pg_realize_labels_map(lp_idmap_keys(lbl_ids), lp_idmap_count(lbl_ids),
                                                 256, false, xctx, label_map);
                        TransRow *trows = MemoryContextAlloc(xctx, sizeof(TransRow) * holders.n);
                        size_t ntr = 0;
                        for (size_t i = 0; i < holders.n; i++) {
                            const PgLabelEntry *lt = lp_idmap_lookup(label_map, &holders.v[i].lemma);
                            const PgLabelEntry *ll = lp_idmap_lookup(label_map, &holders.v[i].lang);
                            if (!lt || lt->is_hex || lt->len <= 0) continue;
                            if (!ll || ll->is_hex || !is_iso_lang_code(ll->text, ll->len)) continue;
                            trows[ntr++] = (TransRow){
                                .translation = lt->text,
                                .trans_len = lt->len,
                                .language = ll->text,
                                .lang_len = ll->len,
                                .conf = holders.v[i].conf,
                                .witnesses = holders.v[i].matches,
                                .sense_rank = holders.v[i].sense_rank,
                                .lang_slot = 1
                            };
                        }
                        if (ntr > 0) {
                            lp_sort(trows, ntr, sizeof(TransRow), cmp_trans_dedup);
                            size_t dedup_n = 0;
                            for (size_t i = 0; i < ntr; i++) {
                                if (dedup_n > 0 &&
                                    trows[i].trans_len == trows[dedup_n - 1].trans_len &&
                                    trows[i].lang_len == trows[dedup_n - 1].lang_len &&
                                    memcmp(trows[i].translation, trows[dedup_n - 1].translation, (size_t)trows[i].trans_len) == 0 &&
                                    memcmp(trows[i].language, trows[dedup_n - 1].language, (size_t)trows[i].lang_len) == 0)
                                    continue;
                                trows[dedup_n++] = trows[i];
                            }
                            lp_sort(trows, dedup_n, sizeof(TransRow), cmp_trans_lang_group);
                            for (size_t i = 0; i < dedup_n; i++) {
                                if (i > 0 &&
                                    trows[i].sense_rank == trows[i - 1].sense_rank &&
                                    trows[i].lang_len == trows[i - 1].lang_len &&
                                    memcmp(trows[i].language, trows[i - 1].language, (size_t)trows[i].lang_len) == 0) {
                                    trows[i].lang_slot = trows[i - 1].lang_slot + 1;
                                } else {
                                    trows[i].lang_slot = 1;
                                }
                            }
                            lp_sort(trows, dedup_n, sizeof(TransRow), cmp_trans_final);
                            size_t emit_n = Min(dedup_n, (size_t)lim);
                            for (size_t i = 0; i < emit_n; i++) {
                                text *t_tr = cstring_to_text_with_len(trows[i].translation, trows[i].trans_len);
                                text *t_lg = cstring_to_text_with_len(trows[i].language, trows[i].lang_len);
                                Datum v[4] = {
                                    PointerGetDatum(t_tr),
                                    PointerGetDatum(t_lg),
                                    Float8GetDatum(trows[i].conf),
                                    Int64GetDatum(trows[i].witnesses)
                                };
                                bool nl[4] = { false, false, false, false };
                                set_put(fcinfo, ts, td, v, nl);
                                pfree(t_tr);
                                pfree(t_lg);
                            }
                        }
                    }
                    lp_idmap_free(lbl_ids);
                }
            }
        }
    }
    PG_FINALLY();
    {
        lp_vec_free(&holders);
        lp_vec_free(&att_rows);
        lp_idmap_free(label_map);
        lp_idmap_free(src_langs);
        lp_idmap_free(att_lookup);
        lp_idmap_free(sense_tuples);
        lp_vec_free(&raw);
        MemoryContextDelete(xctx);
    }
    PG_END_TRY();
    PG_RETURN_NULL();
}
