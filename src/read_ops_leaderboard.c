/* Zero-SPI consensus_standing and governed relation-band leaderboard operator
 * plus CILI ILI label resolution (laplace_leaderboard). */
#include "read_ops_internal.h"
#include "frontier_gin_internal.h"
#include "access/visibilitymap.h"
#include "catalog/partition.h"
#include "port/pg_bitutils.h"
#include "storage/bufmgr.h"
#include "storage/predicate.h"
#include "utils/lsyscache.h"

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

/* The same logical position as the assertion reader, including runs that
 * span the predicate or the object. Never expand the trajectory to an array. */
PG_FUNCTION_INFO_V1(laplace_claim_predicate);
Datum laplace_claim_predicate(PG_FUNCTION_ARGS)
{
    Geo g = geo_of(PG_GETARG_DATUM(0));
    uint64 arity = 0;
    for (size_t i=0; i<g.p.n && arity<3; i++) arity += lp_path_run(g.p,i);
    if (arity<3) {
        geo_free(&g);
        PG_RETURN_NULL();
    }
    lp_id *id = palloc(sizeof(*id));
    *id = lp_path_id(g.p,lp_path_run(g.p,0)>=2 ? 0 : 1);
    geo_free(&g);
    PG_RETURN_POINTER(id);
}

typedef struct {
    lp_idmap *predicates, *claims;
    int tier;
    uint32 populated;
    size_t members[lengthof(governed_bands)];
} LbQualified;

/* Probe exactly the requested predicate keys. The partial index restricts
 * kind and arity. A visibility map miss still requires the heap check. */
static void lb_collect_partition(LbQualified *q,Relation table,Oid parent_index)
{
    Oid oid = index_get_partition(table,parent_index);
    if (!OidIsValid(oid))
        ereport(ERROR,(errmsg("missing physicality_predicates partition for %s",RelationGetRelationName(table))));
    Relation index = index_open(oid,AccessShareLock);
    if (!index->rd_index->indisvalid || !index->rd_index->indisready ||
        index->rd_index->indnkeyatts!=3 || index->rd_index->indkey.values[0]!=0 ||
        index->rd_index->indkey.values[1]!=get_attnum(RelationGetRelid(table),"entity") ||
        index->rd_index->indkey.values[2]!=get_attnum(RelationGetRelid(table),"tier"))
        ereport(ERROR,(errmsg("invalid physicality_predicates on %s",RelationGetRelationName(table))));
    Oid type = index->rd_opcintype[0];
    Oid equal = get_opfamily_member(index->rd_opfamily[0],type,type,BTEqualStrategyNumber);
    if (!OidIsValid(equal)) ereport(ERROR,(errmsg("predicate key has no B-tree equality operator")));
    Snapshot snap = GetActiveSnapshot();
    IndexScanDesc scan = index_beginscan(table,index,snap,NULL,1,0);
    scan->xs_want_itup = true;
    TupleTableSlot *slot = table_slot_create(table,NULL);
    Buffer vm = InvalidBuffer;
    for (size_t i=0;i<lp_idmap_count(q->predicates);i++) {
        ScanKeyData key;
        const lp_id *pred = lp_idmap_key(q->predicates,i);
        const uint32 bits = *(const uint32 *)lp_idmap_at(q->predicates,i);
        ScanKeyInit(&key,1,BTEqualStrategyNumber,get_opcode(equal),PointerGetDatum(pred));
        index_rescan(scan,&key,1,NULL,0);
        ItemPointer tid;
        while ((tid=index_getnext_tid(scan,ForwardScanDirection))!=NULL) {
            CHECK_FOR_INTERRUPTS();
            if (scan->xs_recheck || !scan->xs_itup)
                ereport(ERROR,(errmsg("predicate index did not supply an exact index tuple")));
            bool missing;
            if (q->tier>=0) {
                Datum tier=index_getattr(scan->xs_itup,3,scan->xs_itupdesc,&missing);
                if (missing || DatumGetInt16(tier)!=q->tier) continue;
            }
            BlockNumber block=ItemPointerGetBlockNumber(tid);
            if (VM_ALL_VISIBLE(table,block,&vm)) {
                PredicateLockPage(table,block,snap);
            } else {
                if (!index_fetch_heap(scan,slot)) continue;
                ExecClearTuple(slot);
            }
            Datum id=index_getattr(scan->xs_itup,2,scan->xs_itupdesc,&missing);
            if (missing) ereport(ERROR,(errmsg("null predicate index entity")));
            bool fresh;
            uint32 *member=lp_idmap_get(q->claims,(const lp_id *)DatumGetPointer(id),&fresh);
            uint32 added=fresh ? bits : bits & ~*member;
            *member=fresh ? bits : *member | bits;
            for (uint32 pending=added; pending; pending&=pending-1)
                q->members[pg_rightmost_one_pos32(pending)]++;
            q->populated |= bits;
        }
    }
    if (BufferIsValid(vm)) ReleaseBuffer(vm);
    ExecDropSingleTupleTableSlot(slot);
    index_endscan(scan);
    index_close(index,AccessShareLock);
}

static void lb_collect_bands(LbQualified *q,PgBandFrontier *frontier)
{
    const char *columns[]={"entity","path","tier","mask"}, *key;
    Relation paths=lp_pg_read_parent(lp_pg_relation("physicality"),&key,columns,lengthof(columns));
    if (!lp_pg_band_restore(frontier,q->claims)) {
        Oid idx=get_relname_relid("physicality_predicates",lp_pg_schema());
        if (!OidIsValid(idx)) ereport(ERROR,(errmsg("missing physicality_predicates, reconcile the extension")));
        const Oid *parts=NULL;
        int n=lp_pg_canonical_partitions("physicality",&parts,NULL,NULL,NULL);
        for (int p=0; p<n; p++) {
            Relation table=table_open(parts[p],AccessShareLock);
            lb_collect_partition(q,table,idx);
            table_close(table,NoLock);
        }
    }
    table_close(paths,NoLock);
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

    /* When no caller language preference is provided, leave language neutral
     * so all attested languages compete solely on Glicko-2 standing and match count. */
    const RfPrefLang *pl = (caller_pl && caller_pl->active) ? caller_pl : NULL;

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
        RfStrandCollect sc = { .anchors = ili_ids, .nanchors = (int)n_ili };
        lp_pg_claims_each_direct(ili_ids, (int)n_ili, 48, claim_mask,
                                 NULL, 0, 0, ili_rels, n_ili_rels, 3, NULL, 0,
                                 lp_pg_ro_strand_hit, &sc);
        if (sc.hits.n > 0) {
            lp_idmap *tpaths = lp_idmap_sized(sizeof(lp_claim_parts));
            lp_pg_ro_score_strand_langs(sc.hits.v, sc.hits.n, pl, desc_rels, lex_rels,
                                        &id_language, has_id_language, tpaths);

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
                    const lp_claim_parts *tp = lp_idmap_lookup(tpaths, &s->target);
                    if (tp && tp->arity == 3 && lp_id_eq(&tp->obj, ili))
                        lem_id = tp->subj;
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
                    const lp_claim_parts *tp = lp_idmap_lookup(tpaths, &s->target);
                    if (tp && tp->arity == 2) gloss_id = tp->subj;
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

        size_t need = (size_t)off + (size_t)lim;
        if (!has_band_filter || want_band0) {
            if (sort_by_matches) lp_pg_ro_matches_merge_open(&merge,min_matches);
            else lp_pg_ro_standing_merge_open(&merge, min_matches);
            StandingRowVec ranked = {0};
            /* Match count is index ordered. Resolve ties across every
             * partition before closing a page, even across tier windows. */
            size_t window = Min(frontier_window_ids(), Max(need, BLCKSZ / sizeof(StandingRow)));
            while (sort_by_matches || ranked.n < need) {
                size_t first = ranked.n;
                StandingRow sr;
                size_t take = !sort_by_matches && !has_target_tier ? Min(need-first, window) : window;
                while (ranked.n-first < take && lp_pg_ro_standing_merge_next(&merge,&sr)) {
                    CHECK_FOR_INTERRUPTS();
                    if (sort_by_matches && first>=need && sr.matches<ranked.v[need-1].matches)
                        break;
                    lp_push(&ranked,sr);
                }
                size_t count = ranked.n-first;
                if (!count) break;
                if (has_target_tier) {
                    lp_id *ids = palloc(count*sizeof(*ids));
                    int16 *tiers = palloc(count*sizeof(*tiers));
                    for (size_t j=0; j<count; j++) ids[j]=ranked.v[first+j].claim;
                    lp_pg_lookup_entity_tiers(ids,count,tiers);
                    size_t w=first;
                    for (size_t j=0; j<count; j++)
                        if (Max(tiers[j],0)==target_tier) ranked.v[w++]=ranked.v[first+j];
                    ranked.n=w;
                    pfree(tiers);pfree(ids);
                }
                if (sort_by_matches && ranked.n>1)
                    lp_sort(ranked.v,ranked.n,sizeof(StandingRow),cmp_standing_row_matches_desc);
                ranked.n=Min(need,ranked.n);
                if (count<take) break;
                window=Min(frontier_window_ids(),window*2);
            }
            lp_pg_ro_standing_merge_close(&merge);
            for (size_t i=(size_t)off;i<ranked.n;i++) {
                LbFinalRow fr = {0,"consensus",ranked.v[i]};
                lp_push(&final_rows,fr);
            }
            lp_vec_free(&ranked);
        }
        if (n_bands > 0) {
            /* Resolve governed predicate IDs for each requested band. */
            lp_text *tx = lp_pg_text_context();
            lp_idmap *pred_to_mask = lp_idmap_sized(sizeof(uint32));
            StandingRowVec band_rows[5] = { { 0 } };

            for (int bi = 0; bi < n_bands; bi++) {
                const GovernedBandDef *def = &governed_bands[want_bands[bi] - 1];
                for (int k = 0; k < def->npreds; k++) {
                    lp_id pid;
                    if (!lp_text_id(tx, def->preds[k], strlen(def->preds[k]), &pid)) continue;
                    bool fresh = false;
                    uint32 *bm = lp_idmap_get(pred_to_mask, &pid, &fresh);
                    if (fresh) *bm = 0;
                    *bm |= (1u << bi);
                }
            }

            /* Qualify tier and position before reading standings. Every
             * qualified ID competes, even for sparse bands. Page size only
             * bounds the retained sort prefix, never the matching claims. */
            LbQualified q = {.predicates=pred_to_mask,.claims=lp_idmap_sized(sizeof(uint32)),
                             .tier=has_target_tier ? target_tier : -1};
            PgBandFrontier *frontier=lp_pg_band_frontier(fcinfo->flinfo->fn_oid,want_bands,
                n_bands,pred_to_mask,q.tier,min_matches,sort_by_matches,need);
            lb_collect_bands(&q,frontier);
            size_t total = lp_idmap_count(q.claims), window = frontier_window_ids();
            /* Within a standing-ordered scan the first complete page for
             * each band is final. A small set, a different sort order or
             * nonpositive matches still uses the complete PK intersection. */
            if (q.populated && !sort_by_matches && min_matches>=1 && total>window && need<total) {
                /* A sparse band must never hold the ranked cursor open
                 * after every other page is full. Intersect all its IDs
                 * with the primary key, including absent/low-match rows. */
                uint32 direct=0;
                for (int bi=0;bi<n_bands;bi++)
                    if (q.members[bi]<=Max(need,BLCKSZ/sizeof(StandingRow)))
                        direct |= q.populated & (1u<<bi);
                uint32 remaining=q.populated & ~direct;
                if (remaining) lp_pg_ro_band_merge_open(&merge,min_matches,q.claims,&remaining);
                StandingRow sr;
                while (remaining && lp_pg_ro_standing_merge_next(&merge,&sr)) {
                    const uint32 *mask=lp_idmap_lookup(q.claims,&sr.claim);
                    for (int bi=0;bi<n_bands;bi++) {
                        uint32 bit=1u<<bi;
                        if (!(remaining & *mask & bit)) continue;
                        lp_push(&band_rows[bi],sr);
                        if (band_rows[bi].n==need) remaining &= ~bit;
                    }
                }
                lp_pg_ro_standing_merge_close(&merge);
                if (!direct) total=0;
                else if (direct!=q.populated) {
                    lp_idmap *subset=lp_idmap_sized(sizeof(uint32));
                    for (size_t j=0;j<total;j++) {
                        CHECK_FOR_INTERRUPTS();
                        uint32 mask=direct & *(const uint32 *)lp_idmap_at(q.claims,j);
                        if (mask) *(uint32 *)lp_idmap_get(subset,lp_idmap_key(q.claims,j),NULL)=mask;
                    }
                    lp_idmap_free(q.claims);
                    q.claims=subset;
                    total=lp_idmap_count(subset);
                }
            }
            for (size_t begin = 0; begin < total; begin += window) {
                size_t count = Min(total - begin, window);
                const lp_id *ids = lp_idmap_keys(q.claims) + begin;
                lp_idmap *ratings = lp_idmap_sized(sizeof(PgStandingEntry));
                lp_pg_lookup_standings(ids, count, ratings);
                for (size_t j = 0; j < count; j++) {
                    const PgStandingEntry *entry = lp_idmap_lookup(ratings, ids + j);
                    if (!entry || !entry->present || entry->matches < min_matches) continue;
                    uint32 bands = *(const uint32 *)lp_idmap_at(q.claims, begin+j);
                    StandingRow sr = {
                        .claim=ids[j], .rating=entry->rating, .deviation=entry->deviation,
                        .volatility=entry->volatility, .matches=entry->matches,
                        .confidence=lp_pg_ro_standing_confidence(entry->rating,entry->deviation)
                    };
                    for (int bi = 0; bi < n_bands; bi++)
                        if (bands & (1u << bi)) lp_push(&band_rows[bi], sr);
                }
                lp_idmap_free(ratings);
                for (int bi = 0; bi < n_bands; bi++) {
                    if (band_rows[bi].n > need) {
                        lp_sort(band_rows[bi].v, band_rows[bi].n, sizeof(StandingRow),
                                sort_by_matches ? cmp_standing_row_matches_desc : lp_pg_ro_cmp_standing_row_desc);
                        band_rows[bi].n = need;
                    }
                }
            }
            lp_idmap_free(q.claims);
            for (int bi = 0; bi < n_bands; bi++) {
                if (band_rows[bi].n > 1)
                    lp_sort(band_rows[bi].v, band_rows[bi].n, sizeof(StandingRow),
                            sort_by_matches ? cmp_standing_row_matches_desc : lp_pg_ro_cmp_standing_row_desc);
            }

            /* Collect [off, off + lim) per requested band. */
            lp_pg_band_publish(frontier,band_rows,n_bands);
            for (int bi = 0; bi < n_bands; bi++) {
                const GovernedBandDef *def = &governed_bands[want_bands[bi] - 1];
                for (size_t i = (size_t)off; i < band_rows[bi].n && i < need; i++) {
                    LbFinalRow fr = { def->band, def->name, band_rows[bi].v[i] };
                    lp_push(&final_rows, fr);
                }
                lp_vec_free(&band_rows[bi]);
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
             * so numeric/scalar entities like "112" render as exact text ("112"), never RLE "[1 Ã— 2 Â· 2]". */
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

            /* Resolve bare CILI ILI IDs (i\d+) in parts_json to human-readable "lemma â€” short gloss". */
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
