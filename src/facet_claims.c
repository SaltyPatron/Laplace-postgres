/* Zero-SPI Native C statement claims, labeled testimony, and highway division operators. */
#include "facet_internal.h"

/* ---------------------------------------------------------------- 5. laplace_entity_claims & laplace_claim_testimony_labeled */

typedef struct {
    lp_id id_member;
    PgRoutes *routes;
    const lp_highway *hw;
    bool filter_meta;
    lp_idmap *relations, *excluded_objects;
    lp_vec(ParsedClaimRow) rows;
} ParsedClaimCollect;

static void parsed_claim_hit(const PgClaimHit *hit, void *ctx)
{
    ParsedClaimCollect *c = (ParsedClaimCollect *)ctx;
    if (!hit->path) return;
    ScopedGeo g = geo_of(hit->path);
    lp_claim_parts claim;
    bool decoded = lp_claim_decode(g.p, &claim);
    /* GIN can nominate a qualifier in a longer tuple. Only the decoded
     * predicate can satisfy a relation selector. Never compare labels. */
    if (!decoded ||
        (c->relations && (!claim.has_relation || lp_idmap_find(c->relations, &claim.rel) < 0)) ||
        (c->excluded_objects && lp_idmap_find(c->excluded_objects, &claim.obj) >= 0)) {
        geo_free(&g);
        return;
    }
    if (c->filter_meta) {
        if (lp_pg_is_structural_claim(c->routes, c->hw, &claim, hit->mask, g.p)) {
            geo_free(&g);
            return;
        }
        if (claim.arity >= 3 && claim.has_relation)
            lp_pg_routes_queue_predicate(c->routes, &claim.rel);
    }
    geo_free(&g);
    ParsedClaimRow r = { 0 };
    r.ord = hit->i;
    r.claim = hit->entity;
    r.subj = claim.subj;
    r.rel = claim.has_relation ? claim.rel : c->id_member;
    r.obj = claim.obj;
    r.nparts = claim.arity;
    r.mask = hit->mask;
    r.rating = hit->rating;
    r.deviation = hit->deviation;
    {
        lp_rating pr_tmp = { hit->rating, hit->deviation, hit->volatility };
        r.confidence = lp_confidence(&pr_tmp, 2.0);
        r.priority = r.confidence * (c->filter_meta
            ? lp_pg_claim_priority_weight(c->routes, c->hw, &claim) : 1.0);
    }
    r.matches = hit->matches;
    lp_push(&c->rows, r);
}

static int cmp_parsed_claim_desc(const void *a, const void *b)
{
    const ParsedClaimRow *x = (const ParsedClaimRow *)a, *y = (const ParsedClaimRow *)b;
    if (x->ord != y->ord) return x->ord < y->ord ? -1 : 1;
    if (x->priority != y->priority) return x->priority > y->priority ? -1 : 1;
    if (x->confidence != y->confidence) return x->confidence > y->confidence ? -1 : 1;
    if (x->matches != y->matches) return x->matches > y->matches ? -1 : 1;
    return memcmp(x->claim.b, y->claim.b, sizeof(lp_id));
}

void lp_pg_facet_select(const lp_id *ids, int n_ids, int16 direction, int32 lim,
                        bool filter_meta, const lp_id *rel, int nrel,
                        const lp_id *excl, int nexcl, const lp_id *member, ParsedClaimVec *kept)
{
    PgRoutes *routes = filter_meta ? lp_pg_routes_optional() : NULL;
    ParsedClaimCollect col = {
        .id_member = { { 0 } },
        .routes = routes,
        .hw = lp_pg_highway(),
        .filter_meta = filter_meta,
        .rows = { 0 }
    };
    if (member) col.id_member = *member;
    PG_TRY();
    {
        if (nrel) {
            col.relations = lp_idmap_new();
            for (int i = 0; i < nrel; i++) lp_idmap_put(col.relations, rel+i, NULL);
        }
        if (nexcl) {
            col.excluded_objects = lp_idmap_new();
            for (int i = 0; i < nexcl; i++) lp_idmap_put(col.excluded_objects, excl+i, NULL);
        }
        lp_id *refuse_ids = NULL;
        int nrefuse = (filter_meta && routes) ? lp_pg_route_refusals(routes, &refuse_ids) : 0;
        lp_pg_claims_each_direct(ids, n_ids, -1, lp_pg_kind_mask(LP_KIND_CLAIM),
                                 refuse_ids, nrefuse, direction, rel, nrel, 0, NULL, 0,
                                 parsed_claim_hit, &col);
        if (refuse_ids) pfree(refuse_ids);

        if (col.rows.n > 0) {
            if (filter_meta && routes)
                lp_pg_routes_resolve(routes);
            if (col.rows.n > 1)
                lp_sort(col.rows.v, col.rows.n, sizeof(ParsedClaimRow), cmp_parsed_claim_desc);

            lp_idmap *packaging = filter_meta ? lp_idmap_new() : NULL;
            lp_idmap *feat_tuples = filter_meta ? lp_idmap_new() : NULL;
            if (filter_meta) {
                lp_idmap *tchk = lp_idmap_new();
                for (size_t i = 0; i < col.rows.n; i++) {
                    const ParsedClaimRow *r = &col.rows.v[i];
                    if (r->nparts >= 3 && lp_pg_internal_head(routes, &r->rel)) continue;
                    lp_idmap_put(tchk, &r->subj, NULL);
                    lp_idmap_put(tchk, &r->obj, NULL);
                }
                lp_pg_classify_claim_targets(col.hw, lp_idmap_keys(tchk), lp_idmap_count(tchk),
                                             packaging, feat_tuples);
                lp_idmap_free(tchk);
            }

            /* Role/bank filter & per-ordinal limit BEFORE label realization. */
            int32 *per_ord = (int32 *)palloc0(sizeof(int32) * (Size)(n_ids + 1));
            for (size_t i = 0; i < col.rows.n; i++) {
                const ParsedClaimRow *r = &col.rows.v[i];
                if (r->ord < 1 || r->ord > n_ids) continue;
                if (lim >= 0 && per_ord[r->ord] >= lim) continue;
                if (filter_meta) {
                    if (r->nparts >= 3 && lp_pg_internal_head(routes, &r->rel)) continue;
                    if (lp_idmap_find(packaging, &r->subj) >= 0 || lp_idmap_find(packaging, &r->obj) >= 0) continue;
                    if (r->nparts == 2 && lp_idmap_find(feat_tuples, &r->obj) >= 0) continue;
                }
                per_ord[r->ord]++;
                lp_push(kept, *r);
            }
            pfree(per_ord);
            if (packaging) lp_idmap_free(packaging);
            if (feat_tuples) lp_idmap_free(feat_tuples);
        }
    }
    PG_FINALLY();
    {
        if (col.relations) lp_idmap_free(col.relations);
        if (col.excluded_objects) lp_idmap_free(col.excluded_objects);
        if (routes) lp_pg_routes_free(routes);
        lp_vec_free(&col.rows);
    }
    PG_END_TRY();
}

PG_FUNCTION_INFO_V1(laplace_entity_claims);
Datum laplace_entity_claims(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_entity_claims", &td);
    if (PG_ARGISNULL(0)) PG_RETURN_NULL();

    int n_ids = 0;
    lp_id *ids = facet_parse_bytea_ids(PG_GETARG_ARRAYTYPE_P(0), &n_ids, "laplace_entity_claims");
    if (n_ids <= 0) {
        pfree(ids);
        PG_RETURN_NULL();
    }
    int16 direction = (PG_NARGS() > 1 && !PG_ARGISNULL(1)) ? PG_GETARG_INT16(1) : 0; /* 0=any, 1=out, 2=in */
    int32 lim = (PG_NARGS() > 2 && !PG_ARGISNULL(2)) ? PG_GETARG_INT32(2) : 64;
    bool filter_meta = (PG_NARGS() > 3 && !PG_ARGISNULL(3)) ? PG_GETARG_BOOL(3) : false;
    bool with_sources = (PG_NARGS() > 4 && !PG_ARGISNULL(4)) ? PG_GETARG_BOOL(4) : false;
    int32 max_text = (PG_NARGS() > 5 && !PG_ARGISNULL(5)) ? PG_GETARG_INT32(5) : 160;
    if (lim == 0) { pfree(ids); PG_RETURN_NULL(); }

    int nrel = 0, nexcl = 0;
    lp_id *rel = NULL, *excl = NULL;
    if (PG_NARGS() > 6 && !PG_ARGISNULL(6)) {
        rel = lp_pg_parse_bytea_ids(PG_GETARG_ARRAYTYPE_P(6), &nrel, "claim relations", true, false);
        if (!nrel) { if (rel) pfree(rel); pfree(ids); PG_RETURN_NULL(); }
    }
    if (PG_NARGS() > 7 && !PG_ARGISNULL(7))
        excl = lp_pg_parse_bytea_ids(PG_GETARG_ARRAYTYPE_P(7), &nexcl, "excluded objects", true, false);
    MemoryContext cctx = AllocSetContextCreate(CurrentMemoryContext, "laplace_entity_claims", ALLOCSET_DEFAULT_SIZES);
    lp_id member;
    lp_text_id(lp_pg_text_context(), "member", 6, &member);
    ParsedClaimVec kept = { 0 };
    lp_idmap *lmap = lp_idmap_sized(sizeof(PgLabelEntry));
    lp_idmap *wmap = lp_idmap_sized(sizeof(PgWitnessNameEntry));
    PG_TRY();
    {
        lp_pg_facet_select(ids, n_ids, direction, lim, filter_meta, rel, nrel, excl, nexcl, &member, &kept);
        if (kept.n) {
            {
                lp_idmap *req = lp_idmap_new();
                for (size_t i = 0; i < kept.n; i++) {
                    lp_idmap_put(req, &kept.v[i].subj, NULL);
                    lp_idmap_put(req, &kept.v[i].rel, NULL);
                    lp_idmap_put(req, &kept.v[i].obj, NULL);
                }
                lp_pg_realize_labels_map(lp_idmap_keys(req), lp_idmap_count(req), max_text, false, cctx, lmap);
                lp_idmap_free(req);
            }

            lp_idmap *src_csv_map = lp_idmap_sized(sizeof(char *));
            lp_idmap *wit_cnt_map = lp_idmap_sized(sizeof(int64));
            if (with_sources && kept.n > 0) {
                lp_idmap *cset = lp_idmap_new();
                for (size_t i = 0; i < kept.n; i++) lp_idmap_put(cset, &kept.v[i].claim, NULL);
                PgAttrRows att = { 0 };
                lp_pg_read_attestation_pk(lp_idmap_keys(cset), (int)lp_idmap_count(cset), NULL, &att, NULL);
                lp_idmap_free(cset);

                if (att.n > 0) {
                    FacetAttPair *pairs = palloc_array(FacetAttPair, att.n);
                    lp_idmap *sources = lp_idmap_new();
                    for (size_t i = 0; i < att.n; i++) {
                        pairs[i] = (FacetAttPair){ att.v[i].claim, att.v[i].trunk };
                        lp_idmap_put(sources, &att.v[i].trunk, NULL);
                    }
                    lp_pg_witness_entries(sources, wmap, NULL);
                    lp_pg_witness_labels(cctx, sources, wmap);
                    lp_idmap_free(sources);
                    if (att.n > 1) lp_sort(pairs, att.n, sizeof(FacetAttPair), cmp_facet_att_pair);
                    size_t i = 0;
                    while (i < att.n) {
                        StringInfoData csv;
                        initStringInfo(&csv);
                        int64 wcnt = 0;
                        size_t j = i;
                        while (j < att.n && lp_id_eq(&pairs[j].claim, &pairs[i].claim)) {
                            if (j == i || !lp_id_eq(&pairs[j].trunk, &pairs[j - 1].trunk)) {
                                if (wcnt > 0) appendStringInfoString(&csv, ", ");
                                const PgWitnessNameEntry *wn = (const PgWitnessNameEntry *)lp_idmap_lookup(wmap, &pairs[j].trunk);
                                if (wn && wn->name) appendBinaryStringInfo(&csv, wn->name, wn->name_len);
                                else {
                                    char whx[33]; lp_id_hex(&pairs[j].trunk, whx);
                                    appendBinaryStringInfo(&csv, whx, 32);
                                }
                                wcnt++;
                            }
                            j++;
                        }
                        char *copy = (char *)MemoryContextAlloc(cctx, (Size)csv.len + 1);
                        memcpy(copy, csv.data, (Size)csv.len);
                        copy[csv.len] = '\0';
                        pfree(csv.data);
                        *(char **)lp_idmap_get(src_csv_map, &pairs[i].claim, NULL) = copy;
                        *(int64 *)lp_idmap_get(wit_cnt_map, &pairs[i].claim, NULL) = wcnt;
                        i = j;
                    }
                    pfree(pairs);
                }
                lp_vec_free(&att);
            }

            for (size_t i = 0; i < kept.n; i++) {
                const ParsedClaimRow *r = &kept.v[i];
                char shx[33], rhx[33], ohx[33];
                lp_id_hex(&r->subj, shx); lp_id_hex(&r->rel, rhx); lp_id_hex(&r->obj, ohx);
                const PgLabelEntry *sl = (const PgLabelEntry *)lp_idmap_lookup(lmap, &r->subj);
                const PgLabelEntry *rl = (const PgLabelEntry *)lp_idmap_lookup(lmap, &r->rel);
                const PgLabelEntry *ol = (const PgLabelEntry *)lp_idmap_lookup(lmap, &r->obj);

                text *t_sl = (sl && sl->text && sl->len > 0) ? cstring_to_text_with_len(sl->text, sl->len) : cstring_to_text_with_len(shx, 32);
                text *t_rl = (rl && rl->text && rl->len > 0) ? cstring_to_text_with_len(rl->text, rl->len) : cstring_to_text_with_len(rhx, 32);
                text *t_ol = (ol && ol->text && ol->len > 0) ? cstring_to_text_with_len(ol->text, ol->len) : cstring_to_text_with_len(ohx, 32);

                int64 wits = r->matches;
                const int64 *wc = (const int64 *)lp_idmap_lookup(wit_cnt_map, &r->claim);
                if (wc && *wc > 0) wits = *wc;
                char * const *scsv = (char * const *)lp_idmap_lookup(src_csv_map, &r->claim);
                text *t_csv = (scsv && *scsv) ? cstring_to_text(*scsv) : NULL;

                bytea *b_cl = bytes_datum(r->claim.b, sizeof(lp_id));
                bytea *b_sb = bytes_datum(r->subj.b, sizeof(lp_id));
                bytea *b_rl = bytes_datum(r->rel.b, sizeof(lp_id));
                bytea *b_ob = bytes_datum(r->obj.b, sizeof(lp_id));

                Datum v[14];
                bool nl[14] = { false };
                v[0]  = Int64GetDatum(r->ord);
                v[1]  = PointerGetDatum(b_cl);
                v[2]  = PointerGetDatum(b_sb);
                v[3]  = PointerGetDatum(t_sl);
                v[4]  = PointerGetDatum(b_rl);
                v[5]  = PointerGetDatum(t_rl);
                v[6]  = PointerGetDatum(b_ob);
                v[7]  = PointerGetDatum(t_ol);
                v[8]  = Float8GetDatum(r->confidence);
                v[9]  = Float8GetDatum(r->rating);
                v[10] = Float8GetDatum(r->deviation);
                v[11] = Int64GetDatum(r->matches);
                v[12] = Int64GetDatum(wits);
                v[13] = t_csv ? PointerGetDatum(t_csv) : (Datum)0; nl[13] = (t_csv == NULL);

                set_put(fcinfo, ts, td, v, nl);
                pfree(b_cl); pfree(b_sb); pfree(b_rl); pfree(b_ob);
                pfree(t_sl); pfree(t_rl); pfree(t_ol);
                if (t_csv) pfree(t_csv);
            }
            lp_idmap_free(wit_cnt_map);
            lp_idmap_free(src_csv_map);
        }
    }
    PG_FINALLY();
    {
        if (rel) pfree(rel);
        if (excl) pfree(excl);
        lp_idmap_free(wmap);
        lp_idmap_free(lmap);
        lp_vec_free(&kept);
        MemoryContextDelete(cctx);
        pfree(ids);
    }
    PG_END_TRY();
    PG_RETURN_NULL();
}

typedef struct {
    size_t idx, origin;
    int64 ord;
    double confidence;
    int64 matches;
    double games;
    double score;
    lp_id claim;
    lp_id trunk;
} TestimonySortItem;

static int cmp_testimony_sort_item(const void *a, const void *b)
{
    const TestimonySortItem *x = (const TestimonySortItem *)a;
    const TestimonySortItem *y = (const TestimonySortItem *)b;
    if (x->ord != y->ord) return x->ord < y->ord ? -1 : 1;
    if (x->confidence != y->confidence) return x->confidence > y->confidence ? -1 : 1;
    if (x->matches != y->matches) return x->matches > y->matches ? -1 : 1;
    if (x->games != y->games) return x->games > y->games ? -1 : 1;
    if (x->score != y->score) return x->score > y->score ? -1 : 1;
    int c = memcmp(x->claim.b, y->claim.b, sizeof(lp_id));
    if (c) return c;
    return memcmp(x->trunk.b, y->trunk.b, sizeof(lp_id));
}

typedef struct { lp_idmap *inputs,*claims; } TestimonyCount;

static void count_claim_hit(const PgClaimHit *hit,void *context)
{
    TestimonyCount *c=context;
    if (!hit->path) return;
    ScopedGeo g=geo_of(hit->path);
    lp_claim_parts claim;
    bool decoded=lp_claim_decode(g.p,&claim);
    geo_free(&g);
    if (!decoded) return;
    if (hit->i<1 || (size_t)hit->i>lp_idmap_count(c->inputs))
        elog(ERROR,"invalid testimony count ordinal");
    int64 *uses=lp_idmap_get(c->claims,&hit->entity,NULL);
    int64 occurrences=*(int64 *)lp_idmap_at(c->inputs,(size_t)hit->i-1);
    if (*uses>PG_INT64_MAX-occurrences) ereport(ERROR,(errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE),
                                                       errmsg("testimony multiplicity overflow")));
    *uses+=occurrences;
}

/* Same unordered input multiset and decoded claim join as the unlimited
 * labeled reader. Count visible index keys before any label or sort work. */
PG_FUNCTION_INFO_V1(laplace_claim_testimony_count);
Datum laplace_claim_testimony_count(PG_FUNCTION_ARGS)
{
    int n=0;
    lp_id *ids=facet_parse_bytea_ids(PG_GETARG_ARRAYTYPE_P(0),&n,"laplace_claim_testimony_count");
    if (!n) PG_RETURN_INT64(0);
    TestimonyCount c={lp_idmap_sized(sizeof(int64)),lp_idmap_sized(sizeof(int64))};
    int64 total=0;
    PG_TRY(); {
        for (int i=0;i<n;i++) ++*(int64 *)lp_idmap_get(c.inputs,ids+i,NULL);
        lp_pg_claims_each_direct(lp_idmap_keys(c.inputs),(int)lp_idmap_count(c.inputs),-1,
                                 lp_pg_kind_mask(LP_KIND_CLAIM),NULL,0,0,NULL,0,0,NULL,0,
                                 count_claim_hit,&c);
        size_t count=lp_idmap_count(c.claims);
        if (count) {
            int64 *rows=palloc_extended(count*sizeof *rows,MCXT_ALLOC_HUGE|MCXT_ALLOC_ZERO);
            lp_pg_claim_lineage_counts(c.claims,rows);
            for (size_t i=0;i<count;i++) {
                int64 uses=*(int64 *)lp_idmap_at(c.claims,i);
                if (rows[i] && uses>(PG_INT64_MAX-total)/rows[i])
                    ereport(ERROR,(errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE),
                                   errmsg("testimony count overflow")));
                total+=uses*rows[i];
            }
            pfree(rows);
        }
    } PG_FINALLY(); {
        lp_idmap_free(c.claims); lp_idmap_free(c.inputs);
    } PG_END_TRY();
    pfree(ids);
    PG_RETURN_INT64(total);
}

PG_FUNCTION_INFO_V1(laplace_claim_testimony_labeled);
Datum laplace_claim_testimony_labeled(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_claim_testimony_labeled", &td);
    if (PG_ARGISNULL(0)) PG_RETURN_NULL();

    int n_ids = 0;
    lp_id *ids = facet_parse_bytea_ids(PG_GETARG_ARRAYTYPE_P(0), &n_ids, "laplace_claim_testimony_labeled");
    if (n_ids <= 0) { pfree(ids); PG_RETURN_NULL(); }

    int16 direction = (PG_NARGS() > 1 && !PG_ARGISNULL(1)) ? PG_GETARG_INT16(1) : 1; /* 0=any, 1=out, 2=in */
    int32 lim = (PG_NARGS() > 2 && !PG_ARGISNULL(2)) ? PG_GETARG_INT32(2) : 64;
    bool by_claim = (PG_NARGS() > 3 && !PG_ARGISNULL(3)) ? PG_GETARG_BOOL(3) : false;
    int32 max_text = (PG_NARGS() > 4 && !PG_ARGISNULL(4)) ? PG_GETARG_INT32(4) : 160;
    bool unbounded = (lim < 0);
    if (lim == 0) { pfree(ids); PG_RETURN_NULL(); }

    MemoryContext tctx = AllocSetContextCreate(CurrentMemoryContext, "laplace_claim_testimony_labeled", ALLOCSET_DEFAULT_SIZES);
    ParsedClaimCollect col;
    memset(&col, 0, sizeof col);
    lp_text_id(lp_pg_text_context(), "member", 6, &col.id_member);
    lp_idmap *claim_meta = lp_idmap_sized(sizeof(size_t));
    lp_idmap *inputs=lp_idmap_new();
    lp_vec(TestimonySortItem) ranked={0};
    lp_idmap *lmap = lp_idmap_sized(sizeof(PgLabelEntry));
    lp_idmap *wmap = lp_idmap_sized(sizeof(PgWitnessNameEntry));
    PgAttrRows att = { 0 };

    PG_TRY();
    {
        size_t *slots=palloc_extended((Size)n_ids*sizeof *slots,MCXT_ALLOC_HUGE);
        for (int i=0;i<n_ids;i++) slots[i]=lp_idmap_put(inputs,ids+i,NULL);
        int ninputs=(int)lp_idmap_count(inputs);
        const lp_id *distinct=lp_idmap_keys(inputs);
        if (by_claim) {
            lp_idmap *pmap = lp_idmap_sized(sizeof(FacetPathEntry));
            lp_idmap *smap = lp_idmap_sized(sizeof(PgStandingEntry));
            FacetPathCtx fpc = { pmap, NULL };
            lp_pg_lookup_paths(distinct, (size_t)ninputs, true, facet_path_visit, &fpc);
            lp_pg_lookup_standings(distinct, (size_t)ninputs, smap);
            for (int i = 0; i < ninputs; i++) {
                ParsedClaimRow r = { 0 };
                r.ord = i + 1;
                r.claim = distinct[i];
                const FacetPathEntry *pe = (const FacetPathEntry *)lp_idmap_lookup(pmap, &distinct[i]);
                if (pe && pe->has_claim) {
                    r.subj = pe->claim.subj;
                    r.rel = pe->claim.has_relation ? pe->claim.rel : col.id_member;
                    r.obj = pe->claim.obj;
                    r.nparts = pe->claim.arity;
                } else {
                    r.subj = distinct[i]; r.rel = col.id_member; r.obj = distinct[i]; r.nparts = 1;
                }
                const PgStandingEntry *se = (const PgStandingEntry *)lp_idmap_lookup(smap, &distinct[i]);
                if (se && se->present) {
                    r.rating = se->rating; r.deviation = se->deviation;
                    lp_rating tr_tmp = { se->rating, se->deviation, se->volatility };
                    r.confidence = lp_confidence(&tr_tmp, 2.0);
                    r.matches = se->matches;
                } else {
                    r.confidence = 0.5;
                }
                lp_push(&col.rows,r);
            }
            lp_idmap_free(smap);
            lp_idmap_free(pmap);
        } else {
            /* The caller limits testimony rows, not claims before the witness join. */
            lp_pg_claims_each_direct(distinct, ninputs, -1, lp_pg_kind_mask(LP_KIND_CLAIM),
                                     NULL, 0, direction, NULL, 0, 0, NULL, 0,
                                     parsed_claim_hit, &col);
        }

        /* Store one list of originating input slots per claim. Opposite
         * endpoints can request the very same claim. Read its testimony
         * once and join all qualifying origins before ranking. Links are
         * one-based so the map's zero-initialized head is the empty list. */
        size_t *links=palloc_extended(col.rows.n*sizeof *links,MCXT_ALLOC_HUGE);
        for (size_t i=0;i<col.rows.n;i++) {
            ParsedClaimRow *cr=col.rows.v+i;
            if (cr->ord<1 || cr->ord>ninputs) elog(ERROR,"invalid testimony input ordinal");
            size_t *head=lp_idmap_get(claim_meta,&cr->claim,NULL);
            links[i]=*head;
            *head=i+1;
        }
        if (lp_idmap_count(claim_meta)>0) {
            if (lp_idmap_count(claim_meta)>INT_MAX) elog(ERROR,"testimony claim count exceeds native ordinal range");
            lp_pg_read_attestation_rows(lp_idmap_keys(claim_meta),(int)lp_idmap_count(claim_meta),
                                        NULL,&att,NULL);
            for (size_t i=0;i<att.n;i++) {
                const PgAttrRow *ar=att.v+i;
                const size_t *head=lp_idmap_lookup(claim_meta,&ar->claim);
                for (size_t at=head ? *head : 0;at;at=links[at-1]) {
                    const ParsedClaimRow *cr=col.rows.v+at-1;
                    lp_push(&ranked,((TestimonySortItem){
                        .idx=i,.origin=at-1,.ord=cr->ord,
                        .confidence=cr->confidence,.matches=cr->matches,.games=ar->games,
                        .score=ar->score,.claim=ar->claim,.trunk=ar->trunk
                    }));
                }
            }
            TestimonySortItem *order=ranked.v;
            size_t n_order=ranked.n;
            if (n_order>1) lp_sort(order,n_order,sizeof *order,cmp_testimony_sort_item);

            /* 'lim' specifies returned witness rows per original input.
             * Rank once per distinct key, then replay its complete selected
             * interval for every occurrence, in the caller's input order. */
            typedef struct { size_t start, count; } Interval;
            Interval *groups=palloc_extended((Size)ninputs*sizeof *groups,MCXT_ALLOC_HUGE|MCXT_ALLOC_ZERO);
            lp_idmap *req = lp_idmap_new();
            lp_idmap *sources = lp_idmap_new();
            for (size_t i=0;i<n_order;i++){
                Interval *g=groups+order[i].ord-1;
                if (!g->count) g->start=i;
                if (!unbounded && g->count>=(size_t)lim) continue;
                g->count++;
                const PgAttrRow *ar=att.v+order[i].idx;
                if (max_text > 0) {
                    const ParsedClaimRow *cr=col.rows.v+order[i].origin;
                    lp_idmap_put(req, &cr->subj, NULL);
                    lp_idmap_put(req, &cr->rel, NULL);
                    lp_idmap_put(req, &cr->obj, NULL);
                }
                lp_idmap_put(sources, &ar->trunk, NULL);
            }
            lp_pg_witness_entries(sources, wmap, NULL);
            lp_pg_witness_labels(tctx, sources, wmap);
            /* Unregistered testimony retains its previous handle-label fallback. */
            if (max_text > 0) {
                for (size_t i = 0; i < lp_idmap_count(sources); i++) {
                    const lp_id *id = lp_idmap_key(sources, i);
                    if (lp_idmap_find(wmap, id) < 0) lp_idmap_put(req, id, NULL);
                }
            }
            lp_idmap_free(sources);
            if (max_text > 0 && lp_idmap_count(req) > 0)
                lp_pg_realize_labels_map(lp_idmap_keys(req), lp_idmap_count(req), max_text, false, tctx, lmap);
            lp_idmap_free(req);

            for (int input=0;input<n_ids;input++) {
              const Interval *range=groups+slots[input];
              for (size_t j=0;j<range->count;j++) {
                CHECK_FOR_INTERRUPTS();
                const TestimonySortItem *item=order+range->start+j;
                const PgAttrRow *ar=att.v+item->idx;
                const ParsedClaimRow *cr=col.rows.v+item->origin;
                lp_id peer = (direction == 2) ? cr->subj : cr->obj;
                if (direction == 0 && lp_id_eq(&cr->obj, &ids[input]) && !lp_id_eq(&cr->subj, &ids[input]))
                    peer = cr->subj;
                char rhx[33], phx[33], shx[33];
                lp_id_hex(&cr->rel, rhx); lp_id_hex(&peer, phx); lp_id_hex(&ar->trunk, shx);

                const PgLabelEntry *rl = (const PgLabelEntry *)lp_idmap_lookup(lmap, &cr->rel);
                const PgLabelEntry *pl = (const PgLabelEntry *)lp_idmap_lookup(lmap, &peer);
                const PgWitnessNameEntry *wn = (const PgWitnessNameEntry *)lp_idmap_lookup(wmap, &ar->trunk);
                const PgLabelEntry *sl = (const PgLabelEntry *)lp_idmap_lookup(lmap, &ar->trunk);

                text *t_rl = (rl && rl->text && rl->len > 0) ? cstring_to_text_with_len(rl->text, rl->len) : cstring_to_text_with_len(rhx, 32);
                text *t_pl = (pl && pl->text && pl->len > 0) ? cstring_to_text_with_len(pl->text, pl->len) : cstring_to_text_with_len(phx, 32);
                text *t_sl = (wn && wn->name && wn->name_len > 0)
                           ? cstring_to_text_with_len(wn->name, wn->name_len)
                           : ((sl && !sl->is_hex && sl->text && sl->len > 0)
                              ? cstring_to_text_with_len(sl->text, sl->len)
                              : cstring_to_text_with_len(shx, 32));

                bytea *b_cl = bytes_datum(ar->claim.b, sizeof(lp_id));
                bytea *b_rl = bytes_datum(cr->rel.b, sizeof(lp_id));
                bytea *b_pr = bytes_datum(peer.b, sizeof(lp_id));
                bytea *b_sr = bytes_datum(ar->trunk.b, sizeof(lp_id));
                bytea *b_dp = ar->has_dependence ? bytes_datum(ar->dependence.b, sizeof(lp_id)) : NULL;

                int16 outcome = (ar->score > 0.66) ? 0 : ((ar->score < 0.34) ? 2 : 1);
                bool has_pos = (ar->position != UINT32_MAX);

                Datum v[16];
                bool nl[16] = { false };
                v[0]  = Int64GetDatum((int64)input+1);
                v[1]  = PointerGetDatum(b_cl);
                v[2]  = PointerGetDatum(b_rl);
                v[3]  = PointerGetDatum(t_rl);
                v[4]  = PointerGetDatum(b_pr);
                v[5]  = PointerGetDatum(t_pl);
                v[6]  = Float8GetDatum(cr->confidence);
                v[7]  = PointerGetDatum(b_sr);
                v[8]  = PointerGetDatum(t_sl);
                v[9]  = Int16GetDatum(outcome);
                v[10] = Float8GetDatum(ar->games);
                v[11] = Float8GetDatum(ar->tokens);
                v[12] = Float8GetDatum(ar->score);
                v[13] = Float8GetDatum(ar->trust);
                v[14] = b_dp ? PointerGetDatum(b_dp) : (Datum)0; nl[14] = (b_dp == NULL);
                v[15] = has_pos ? Int32GetDatum((int32)ar->position) : (Datum)0; nl[15] = !has_pos;

                set_put(fcinfo, ts, td, v, nl);
                pfree(b_cl); pfree(b_rl); pfree(b_pr); pfree(b_sr);
                if (b_dp) pfree(b_dp);
                pfree(t_rl); pfree(t_pl); pfree(t_sl);
              }
            }
            pfree(groups);
        }
        pfree(links);
        pfree(slots);
    }
    PG_FINALLY();
    {
        lp_vec_free(&att);
        lp_idmap_free(wmap);
        lp_idmap_free(lmap);
        lp_idmap_free(claim_meta);
        lp_idmap_free(inputs);
        lp_vec_free(&ranked);
        lp_vec_free(&col.rows);
        MemoryContextDelete(tctx);
        pfree(ids);
    }
    PG_END_TRY();
    PG_RETURN_NULL();
}

/* ---------------------------------------------------------------- 6. laplace_highway_divisions */

PG_FUNCTION_INFO_V1(laplace_highway_divisions);
Datum laplace_highway_divisions(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_highway_divisions", &td);
    const lp_highway *hw = lp_pg_highway();
    if (!hw) PG_RETURN_NULL();

    char *list_filter = NULL;
    if (PG_NARGS() > 0 && !PG_ARGISNULL(0)) {
        text *lt = PG_GETARG_TEXT_PP(0);
        int len = VARSIZE_ANY_EXHDR(lt);
        if (len > 0) list_filter = pnstrdup(VARDATA_ANY(lt), (Size)len);
    }
    int32 lim = (PG_NARGS() > 1 && !PG_ARGISNULL(1)) ? PG_GETARG_INT32(1) : 50;
    int32 off = (PG_NARGS() > 2 && !PG_ARGISNULL(2)) ? PG_GETARG_INT32(2) : 0;
    int32 max_text = (PG_NARGS() > 3 && !PG_ARGISNULL(3)) ? PG_GETARG_INT32(3) : 160;
    if (lim < 0 || off < 0)
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_highway_divisions: lim and off must be non-negative")));

    MemoryContext hctx = AllocSetContextCreate(CurrentMemoryContext, "laplace_highway_divisions", ALLOCSET_DEFAULT_SIZES);

    PG_TRY();
    {
        if (!list_filter) {
            /* Summary mode: one row per highway list with ROM slot count & bank flag */
            for (size_t li = 0; li < hw->nlists; li++) {
                const lp_list *lst = &hw->list[li];
                const char *bank_name = NULL;
                for (size_t bi = 0; bi < hw->nbanks; bi++) {
                    if (hw->bank[bi].list == lst) { bank_name = hw->bank[bi].name; break; }
                }
                text *t_name = cstring_to_text(lst->name);
                text *t_say = cstring_to_text(lst->say);
                text *t_bnk = bank_name ? cstring_to_text(bank_name) : NULL;
                Datum v[8];
                bool nl[8] = { false };
                v[0] = PointerGetDatum(t_name);
                v[1] = PointerGetDatum(t_say);
                v[2] = t_bnk ? PointerGetDatum(t_bnk) : (Datum)0; nl[2] = (t_bnk == NULL);
                v[3] = Int64GetDatum((int64)lst->count);
                v[4] = (Datum)0; nl[4] = true;
                v[5] = (Datum)0; nl[5] = true;
                v[6] = BoolGetDatum(false);
                v[7] = Int64GetDatum(0);
                set_put(fcinfo, ts, td, v, nl);
                pfree(t_name); pfree(t_say);
                if (t_bnk) pfree(t_bnk);
            }
        } else {
            const lp_list *lst = lp_highway_list(hw, list_filter);
            if (!lst)
                ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                                errmsg("laplace_highway_divisions: unknown highway list '%s'", list_filter)));
            uint32 total = lst->count;
            uint32 from = (uint32)off < total ? (uint32)off : total;
            uint32 to = from + (uint32)lim < total ? from + (uint32)lim : total;
            uint32 n = to - from;
            if (n > 0) {
                lp_id *sids = (lp_id *)palloc(sizeof(lp_id) * n);
                for (uint32 i = 0; i < n; i++) {
                    const lp_tier0_record *rec = lp_highway_at(hw, lst, from + i);
                    sids[i] = rec->id;
                }
                bool *present = (bool *)palloc0(sizeof(bool) * n);
                lp_pg_present(sids, n, present);

                lp_idmap *ili_map = lp_idmap_sized(sizeof(PgLabelEntry));
                lp_idmap *base_map = lp_idmap_sized(sizeof(PgLabelEntry));
                if (strcmp(lst->name, "ili") == 0) {
                    for (uint32 i = 0; i < n; i++) {
                        const char *ident = lp_highway_identifier(hw, lst, from + i);
                        if (ident) {
                            PgLabelEntry *be = (PgLabelEntry *)lp_idmap_get(base_map, &sids[i], NULL);
                            be->text = (char *)ident;
                            be->len = (int)strlen(ident);
                            be->is_hex = false;
                        }
                    }
                    lp_pg_resolve_ili_labels_default(sids, n, base_map, NULL, 0, max_text, hctx, ili_map);
                }

                int64 *hclaims = palloc(sizeof(int64) * n);
                lp_pg_claim_holder_counts(sids, (int)n, hclaims);
                text *t_name = cstring_to_text(lst->name);
                text *t_say = cstring_to_text(lst->say);
                for (uint32 i = 0; i < n; i++) {
                    const char *ident = lp_highway_identifier(hw, lst, from + i);
                    const PgLabelEntry *il = (const PgLabelEntry *)lp_idmap_lookup(ili_map, &sids[i]);
                    StringInfoData lbl;
                    initStringInfo(&lbl);
                    if (ident) appendStringInfoString(&lbl, ident);
                    if (il && !il->is_hex && il->text && il->len > 0) {
                        appendStringInfoString(&lbl, " \xE2\x80\x94 ");
                        appendBinaryStringInfo(&lbl, il->text, il->len);
                    }
                    text *t_lbl = cstring_to_text_with_len(lbl.data, lbl.len);
                    pfree(lbl.data);
                    bytea *b_id = bytes_datum(sids[i].b, sizeof(lp_id));

                    Datum v[8];
                    bool nl[8] = { false };
                    v[0] = PointerGetDatum(t_name);
                    v[1] = PointerGetDatum(t_say);
                    v[2] = (Datum)0; nl[2] = true;
                    v[3] = Int64GetDatum((int64)total);
                    v[4] = PointerGetDatum(b_id);
                    v[5] = PointerGetDatum(t_lbl);
                    v[6] = BoolGetDatum(present[i]);
                    v[7] = Int64GetDatum(hclaims[i]);
                    set_put(fcinfo, ts, td, v, nl);
                    pfree(b_id); pfree(t_lbl);
                }
                pfree(t_name); pfree(t_say);
                pfree(hclaims);
                lp_idmap_free(base_map);
                lp_idmap_free(ili_map);
                pfree(present); pfree(sids);
            }
        }
    }
    PG_FINALLY();
    {
        MemoryContextDelete(hctx);
        if (list_filter) pfree(list_filter);
    }
    PG_END_TRY();
    PG_RETURN_NULL();
}
