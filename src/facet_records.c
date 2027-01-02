/* Zero-SPI Native C named entity lookup, trajectory vertex decoding, and entity record summary. */
#include "facet_internal.h"

/* ---------------------------------------------------------------- 2. laplace_named_entities */

typedef struct {
    lp_id id;
    lp_id matched;
    int16 tier;
    lp_mask mask;
    int kind_rank; /* 3=exact, 2=case_variant, 1=constituent, 0=member */
    const char *match_kind;
    double sal_score;
    bool has_standing;
    double rating, deviation, confidence;
    int64 matches;
} NamedCand;

static int cmp_named_cand(const void *a, const void *b)
{
    const NamedCand *x = (const NamedCand *)a, *y = (const NamedCand *)b;
    if (x->kind_rank != y->kind_rank) return x->kind_rank > y->kind_rank ? -1 : 1;
    if (x->sal_score != y->sal_score) return x->sal_score > y->sal_score ? -1 : 1;
    double cx = x->has_standing ? x->confidence : -1e9;
    double cy = y->has_standing ? y->confidence : -1e9;
    if (cx != cy) return cx > cy ? -1 : 1;
    if (x->matches != y->matches) return x->matches > y->matches ? -1 : 1;
    if (x->tier != y->tier) return x->tier < y->tier ? -1 : 1;
    return memcmp(x->id.b, y->id.b, sizeof(lp_id));
}

typedef lp_vec(NamedCand) NamedCandVec;

typedef struct {
    const lp_id *salient_ids;
    int n_salient;
    lp_id fallback_matched;
    double max_sal;
    lp_idmap *exclude;
    lp_idmap *holders_seen;
    NamedCandVec *cands;
} NamedHolderCtx;

static void named_holder_hit(const PgHolderHit *hit, void *ctx)
{
    NamedHolderCtx *c = (NamedHolderCtx *)ctx;
    if (hit->hub) return;
    if (lp_idmap_find(c->exclude, &hit->entity) >= 0) return;
    bool fresh = false;
    lp_idmap_put(c->holders_seen, &hit->entity, &fresh);
    if (!fresh) return;

    int src = (int)hit->ordinal - 1;
    lp_id matched = (src >= 0 && src < c->n_salient) ? c->salient_ids[src] : c->fallback_matched;
    NamedCand nc = { 0 };
    nc.id = hit->entity;
    nc.matched = matched;
    nc.tier = hit->tier >= 0 ? hit->tier : 0;
    nc.kind_rank = 0;
    nc.match_kind = "member";
    nc.sal_score = c->max_sal;
    lp_push(c->cands, nc);
}

PG_FUNCTION_INFO_V1(laplace_named_entities);
Datum laplace_named_entities(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_named_entities", &td);
    if (PG_ARGISNULL(1)) PG_RETURN_NULL();

    bytea *eb = PG_GETARG_BYTEA_PP(1);
    if (VARSIZE_ANY_EXHDR(eb) != sizeof(lp_id))
        ereport(ERROR, (errcode(ERRCODE_INVALID_BINARY_REPRESENTATION),
                        errmsg("laplace_named_entities: exact_id must be 16 bytes")));
    lp_id exact_id;
    memcpy(exact_id.b, VARDATA_ANY(eb), sizeof(lp_id));

    int n_mem = 0, n_var = 0;
    lp_id *mem_ids = PG_ARGISNULL(0) ? NULL : facet_parse_bytea_ids(PG_GETARG_ARRAYTYPE_P(0), &n_mem, "laplace_named_entities");
    lp_id *var_ids = (PG_NARGS() > 2 && !PG_ARGISNULL(2)) ? facet_parse_bytea_ids(PG_GETARG_ARRAYTYPE_P(2), &n_var, "laplace_named_entities") : NULL;
    bool discover = (PG_NARGS() > 3 && !PG_ARGISNULL(3)) ? PG_GETARG_BOOL(3) : true;
    int32 off = (PG_NARGS() > 4 && !PG_ARGISNULL(4)) ? PG_GETARG_INT32(4) : 0;
    int32 lim = (PG_NARGS() > 5 && !PG_ARGISNULL(5)) ? PG_GETARG_INT32(5) : 25;
    int32 cap = (PG_NARGS() > 6 && !PG_ARGISNULL(6)) ? PG_GETARG_INT32(6) : 2048;
    int32 max_text = (PG_NARGS() > 7 && !PG_ARGISNULL(7)) ? PG_GETARG_INT32(7) : 160;
    if (off < 0 || lim < 0 || cap < 1 || max_text < 0)
        ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),errmsg("invalid named entity controls")));

    MemoryContext nctx = AllocSetContextCreate(CurrentMemoryContext, "laplace_named_entities", ALLOCSET_DEFAULT_SIZES);
    NamedCandVec cands = { 0 };
    lp_idmap *exclude = lp_idmap_new();
    lp_idmap *all_lookup = lp_idmap_new();
    lp_idmap *meta_map = lp_idmap_sized(sizeof(PgEntityMeta));
    lp_idmap *st_map = lp_idmap_sized(sizeof(PgStandingEntry));
    lp_idmap *lbl_map = lp_idmap_sized(sizeof(PgLabelEntry));

    PG_TRY();
    {
        for (int i = 0; i < n_mem; i++) lp_idmap_put(all_lookup, &mem_ids[i], NULL);
        if (discover) {
            for (int i = 0; i < n_var; i++) {
                if (!lp_id_eq(&var_ids[i], &exact_id))
                    lp_idmap_put(all_lookup, &var_ids[i], NULL);
            }
        }

        lp_idmap *check_ids = lp_idmap_new();
        lp_idmap_put(check_ids, &exact_id, NULL);
        for (size_t i = 0; i < lp_idmap_count(all_lookup); i++)
            lp_idmap_put(check_ids, lp_idmap_key(all_lookup, i), NULL);
        lp_pg_lookup_entity_meta(lp_idmap_keys(check_ids), lp_idmap_count(check_ids), meta_map);
        lp_idmap_free(check_ids);

        const lp_tier0_record *t0 = lp_pg_tier0();
        const PgEntityMeta *em_exact = (const PgEntityMeta *)lp_idmap_lookup(meta_map, &exact_id);
        bool exact_present = (em_exact && em_exact->present) || (t0 && lp_tier0_codepoint(t0, &exact_id) >= 0);
        if (exact_present) {
            NamedCand nc = { 0 };
            nc.id = exact_id;
            nc.matched = exact_id;
            nc.tier = (em_exact && em_exact->present) ? em_exact->tier : 0;
            nc.mask = (em_exact && em_exact->present) ? (lp_mask)em_exact->mask : 0;
            nc.kind_rank = 3;
            nc.match_kind = "exact";
            nc.sal_score = 1e6;
            lp_push(&cands, nc);
            lp_idmap_put(exclude, &exact_id, NULL);
        }

        if (discover) {
            for (int i = 0; i < n_var; i++) {
                if (lp_idmap_find(exclude, &var_ids[i]) >= 0) continue;
                const PgEntityMeta *em = (const PgEntityMeta *)lp_idmap_lookup(meta_map, &var_ids[i]);
                bool pres = (em && em->present) || (t0 && lp_tier0_codepoint(t0, &var_ids[i]) >= 0);
                if (!pres) continue;
                NamedCand nc = { 0 };
                nc.id = var_ids[i];
                nc.matched = var_ids[i];
                nc.tier = (em && em->present) ? em->tier : 0;
                nc.mask = (em && em->present) ? (lp_mask)em->mask : 0;
                nc.kind_rank = 2;
                nc.match_kind = "case_variant";
                nc.sal_score = 5e5;
                lp_push(&cands, nc);
                lp_idmap_put(exclude, &var_ids[i], NULL);
            }
        }

        size_t nal = lp_idmap_count(all_lookup);
        double max_sal = 0.0;
        lp_vec(lp_id) salient = { 0 };
        if (nal > 0) {
            const lp_id *al_keys = lp_idmap_keys(all_lookup);
            PgSalience *sals = (PgSalience *)palloc0(sizeof(PgSalience) * nal);
            lp_pg_salience_df(al_keys, (int)nal, sals);
            for (size_t i = 0; i < nal; i++) {
                if (sals[i].salience > max_sal) max_sal = sals[i].salience;
            }
            if (nal > 1) {
                for (size_t i = 0; i < nal; i++) {
                    if (lp_idmap_find(exclude, &al_keys[i]) >= 0) continue;
                    const PgEntityMeta *em = (const PgEntityMeta *)lp_idmap_lookup(meta_map, &al_keys[i]);
                    bool pres = (em && em->present) || (t0 && lp_tier0_codepoint(t0, &al_keys[i]) >= 0);
                    if (!pres) continue;
                    NamedCand nc = { 0 };
                    nc.id = al_keys[i];
                    nc.matched = al_keys[i];
                    nc.tier = (em && em->present) ? em->tier : 0;
                    nc.mask = (em && em->present) ? (lp_mask)em->mask : 0;
                    nc.kind_rank = 1;
                    nc.match_kind = "constituent";
                    nc.sal_score = sals[i].salience;
                    lp_push(&cands, nc);
                    lp_idmap_put(exclude, &al_keys[i], NULL);
                }
            }
            /* Every member is an operand of exact containment. Discarding
             * less salient members would broaden the requested intersection. */
            for (size_t i = 0; i < nal; i++) lp_push(&salient, al_keys[i]);
            pfree(sals);
        }

        if (salient.n > 0) {
            lp_idmap *hseen = lp_idmap_new();
            NamedHolderCtx nhc = {
                .salient_ids = salient.v,
                .n_salient = (int)salient.n,
                .fallback_matched = salient.v[0],
                .max_sal = max_sal,
                .exclude = exclude,
                .holders_seen = hseen,
                .cands = &cands
            };
            /* cap reports capacity_hit after counting distinct matches. A
             * bounded holder read instead drops whole overflowing postings. */
            lp_pg_holders_direct(salient.v, (int)salient.n,
                                 discover ? NULL : salient.v, discover ? 0 : (int)salient.n,
                                 true, -1, -1, 2, 0, 0,
                                 named_holder_hit, &nhc);
            lp_idmap_free(hseen);
        }
        lp_vec_free(&salient);

        if (cands.n > 0) {
            lp_id *cids = (lp_id *)palloc(sizeof(lp_id) * cands.n);
            for (size_t i = 0; i < cands.n; i++) cids[i] = cands.v[i].id;
            lp_pg_lookup_standings(cids, cands.n, st_map);
            lp_pg_lookup_entity_meta(cids, cands.n, meta_map);
            pfree(cids);

            for (size_t i = 0; i < cands.n; i++) {
                const PgStandingEntry *se = (const PgStandingEntry *)lp_idmap_lookup(st_map, &cands.v[i].id);
                if (se && se->present) {
                    cands.v[i].has_standing = true;
                    cands.v[i].rating = se->rating;
                    cands.v[i].deviation = se->deviation;
                    lp_rating cr_tmp = { se->rating, se->deviation, se->volatility };
                    cands.v[i].confidence = lp_confidence(&cr_tmp, 2.0);
                    cands.v[i].matches = se->matches;
                }
                const PgEntityMeta *em = (const PgEntityMeta *)lp_idmap_lookup(meta_map, &cands.v[i].id);
                if (em && em->present) {
                    cands.v[i].tier = em->tier;
                    cands.v[i].mask = (lp_mask)em->mask;
                }
            }

            if (cands.n > 1)
                lp_sort(cands.v, cands.n, sizeof(NamedCand), cmp_named_cand);

            size_t total = cands.n;
            size_t from = (size_t)off < total ? (size_t)off : total;
            size_t to = from + (size_t)lim < total ? from + (size_t)lim : total;

            if (to > from) {
                size_t npage = to - from;
                lp_id *pids = (lp_id *)palloc(sizeof(lp_id) * npage);
                for (size_t i = 0; i < npage; i++) pids[i] = cands.v[from + i].id;
                lp_pg_realize_labels_map(pids, npage, max_text, false, nctx, lbl_map);
                pfree(pids);

                for (size_t i = from; i < to; i++) {
                    const NamedCand *nc = &cands.v[i];
                    PgEntityClass cls;
                    lp_pg_classify_entity(&nc->id, nc->mask, NULL, nctx, &cls);

                    const PgLabelEntry *le = (const PgLabelEntry *)lp_idmap_lookup(lbl_map, &nc->id);
                    char hex[33];
                    lp_id_hex(&nc->id, hex);
                    text *t_lbl = (le && le->text && le->len > 0)
                                ? cstring_to_text_with_len(le->text, le->len)
                                : cstring_to_text_with_len(hex, 32);
                    const char *cat_str = cls.category ? cls.category
                                        : (nc->tier == 0 ? "codepoint" : "entity");
                    text *t_cat = cstring_to_text(cat_str);
                    text *t_mk = cstring_to_text(nc->match_kind);
                    bytea *b_id = bytes_datum(nc->id.b, sizeof(lp_id));
                    bytea *b_mat = bytes_datum(nc->matched.b, sizeof(lp_id));

                    Datum v[12];
                    bool nl[12] = { false };
                    v[0]  = PointerGetDatum(b_id);
                    v[1]  = PointerGetDatum(t_lbl);
                    v[2]  = Int16GetDatum(nc->tier);
                    v[3]  = PointerGetDatum(t_cat);
                    v[4]  = PointerGetDatum(b_mat);
                    v[5]  = PointerGetDatum(t_mk);
                    v[6]  = nc->has_standing ? Float8GetDatum(nc->rating) : (Datum)0;     nl[6] = !nc->has_standing;
                    v[7]  = nc->has_standing ? Float8GetDatum(nc->deviation) : (Datum)0;  nl[7] = !nc->has_standing;
                    v[8]  = nc->has_standing ? Float8GetDatum(nc->confidence) : (Datum)0; nl[8] = !nc->has_standing;
                    v[9]  = Int64GetDatum(nc->matches);
                    v[10] = Int64GetDatum((int64)total);
                    v[11] = BoolGetDatum((int64)total >= (int64)cap);

                    set_put(fcinfo, ts, td, v, nl);
                    pfree(b_id); pfree(b_mat); pfree(t_lbl); pfree(t_cat); pfree(t_mk);
                }
            }
        }
    }
    PG_FINALLY();
    {
        lp_idmap_free(lbl_map);
        lp_idmap_free(st_map);
        lp_idmap_free(meta_map);
        lp_idmap_free(all_lookup);
        lp_idmap_free(exclude);
        lp_vec_free(&cands);
        MemoryContextDelete(nctx);
        if (mem_ids) pfree(mem_ids);
        if (var_ids) pfree(var_ids);
    }
    PG_END_TRY();
    PG_RETURN_NULL();
}

/* ---------------------------------------------------------------- 3. laplace_trajectory_vertices */

typedef struct {
    lp_id child;
    int32 run_len;
    int64 flags;
    double cx, cy, cz, cm;
} TrajVertRaw;

typedef struct {
    lp_vec(TrajVertRaw) verts;
} TrajVertCollect;

static void traj_vert_path_visit(const lp_id *id, Datum path, Datum mask, void *ctx)
{
    (void)id;
    TrajVertCollect *c = (TrajVertCollect *)ctx;
    if (!path) return;
    ScopedGeo g = geo_of(path);
    bool is_tuple = (lp_pg_phys_mask_w0(mask) & lp_pg_kind_mask(LP_KIND_TUPLE)) != 0;
    for (size_t i = 0; i < g.p.n; i++) {
        TrajVertRaw tv = { 0 };
        tv.child = lp_path_id(g.p, i);
        tv.run_len = (int32)lp_path_run(g.p, i);
        double xyzm[4] = { 0 };
        memcpy(xyzm, g.p.v + i * 4 * sizeof(double), sizeof(xyzm));
        tv.cx = xyzm[0]; tv.cy = xyzm[1]; tv.cz = xyzm[2]; tv.cm = xyzm[3];
        uint64 bits = lp_m_bits(xyzm[3]);
        if (is_tuple && !lp_m_said(xyzm[3])) bits |= (uint64)LP_SAID_TUPLE << LP_M_RUN_BITS;
        tv.flags = (int64)bits;
        lp_push(&c->verts, tv);
    }
}

PG_FUNCTION_INFO_V1(laplace_trajectory_vertices);
Datum laplace_trajectory_vertices(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_trajectory_vertices", &td);
    if (PG_ARGISNULL(0)) PG_RETURN_NULL();

    bytea *ib = PG_GETARG_BYTEA_PP(0);
    if (VARSIZE_ANY_EXHDR(ib) != sizeof(lp_id))
        ereport(ERROR, (errcode(ERRCODE_INVALID_BINARY_REPRESENTATION),
                        errmsg("laplace_trajectory_vertices: id must be 16 bytes")));
    lp_id id;
    memcpy(id.b, VARDATA_ANY(ib), sizeof(lp_id));
    int32 max_text = (PG_NARGS() > 1 && !PG_ARGISNULL(1)) ? PG_GETARG_INT32(1) : 160;

    MemoryContext vctx = AllocSetContextCreate(CurrentMemoryContext, "laplace_trajectory_vertices", ALLOCSET_DEFAULT_SIZES);
    TrajVertCollect tvc = { { 0 } };
    lp_idmap *cmap = lp_idmap_sized(sizeof(FacetCoordEntry));
    lp_idmap *lmap = lp_idmap_sized(sizeof(PgLabelEntry));

    PG_TRY();
    {
        lp_pg_lookup_paths(&id, 1, true, traj_vert_path_visit, &tvc);
        if (tvc.verts.n > 0) {
            lp_idmap *uniq = lp_idmap_new();
            for (size_t i = 0; i < tvc.verts.n; i++) lp_idmap_put(uniq, &tvc.verts.v[i].child, NULL);
            lp_pg_lookup_entity_coords(lp_idmap_keys(uniq), lp_idmap_count(uniq), facet_coord_visit, cmap);
            lp_pg_realize_labels_map(lp_idmap_keys(uniq), lp_idmap_count(uniq), max_text, false, vctx, lmap);
            lp_idmap_free(uniq);

            const lp_tier0_record *t0 = lp_pg_tier0();
            for (size_t i = 0; i < tvc.verts.n; i++) {
                CHECK_FOR_INTERRUPTS();
                const TrajVertRaw *tv = &tvc.verts.v[i];
                const FacetCoordEntry *ce = (const FacetCoordEntry *)lp_idmap_lookup(cmap, &tv->child);
                double ex = 0, ey = 0, ez = 0, em = 0;
                if (ce && ce->has_coord) {
                    ex = ce->x; ey = ce->y; ez = ce->z; em = ce->m;
                } else if (t0) {
                    double point[4];
                    if (lp_pg_atom_point(t0, &tv->child, point)) {
                        ex = point[0]; ey = point[1]; ez = point[2]; em = point[3];
                    }
                }
                double rad = sqrt(ex * ex + ey * ey + ez * ez + em * em);
                char hex[33];
                lp_id_hex(&tv->child, hex);
                const PgLabelEntry *le = (const PgLabelEntry *)lp_idmap_lookup(lmap, &tv->child);
                text *t_lbl = (le && le->text && le->len > 0)
                            ? cstring_to_text_with_len(le->text, le->len)
                            : cstring_to_text_with_len(hex, 32);
                bytea *b_child = bytes_datum(tv->child.b, sizeof(lp_id));

                Datum v[14] = {
                    Int32GetDatum((int32)(i + 1)),
                    PointerGetDatum(b_child),
                    PointerGetDatum(t_lbl),
                    Int32GetDatum(tv->run_len),
                    Int64GetDatum(tv->flags),
                    Float8GetDatum(tv->cx),
                    Float8GetDatum(tv->cy),
                    Float8GetDatum(tv->cz),
                    Float8GetDatum(tv->cm),
                    Float8GetDatum(ex),
                    Float8GetDatum(ey),
                    Float8GetDatum(ez),
                    Float8GetDatum(em),
                    Float8GetDatum(rad)
                };
                bool nl[14] = { false };
                set_put(fcinfo, ts, td, v, nl);
                pfree(b_child);
                pfree(t_lbl);
            }
        }
    }
    PG_FINALLY();
    {
        lp_idmap_free(lmap);
        lp_idmap_free(cmap);
        lp_vec_free(&tvc.verts);
        MemoryContextDelete(vctx);
    }
    PG_END_TRY();
    PG_RETURN_NULL();
}

/* ---------------------------------------------------------------- 4. laplace_entity_record */

typedef struct {
    int64 confirmed, contested, refuted, thin;
} EntRecAcc;

static void ent_rec_claim_hit(const PgClaimHit *hit, void *ctx)
{
    EntRecAcc *a = (EntRecAcc *)ctx;
    if (hit->matches < 2) {
        a->thin++;
    } else {
        lp_verdict v = lp_claim_verdict(hit->rating, hit->deviation, (uint64_t)hit->matches);
        if (v == LP_VERDICT_REFUTED) a->refuted++;
        else if (v == LP_VERDICT_CONFIRMED) a->confirmed++;
        else a->contested++;
    }
}

PG_FUNCTION_INFO_V1(laplace_entity_record);
Datum laplace_entity_record(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    if (get_call_result_type(fcinfo, NULL, &td) != TYPEFUNC_COMPOSITE)
        ereport(ERROR, (errmsg("laplace_entity_record: composite result expected")));
    td = BlessTupleDesc(td);

    EntRecAcc acc = { 0, 0, 0, 0 };
    if (!PG_ARGISNULL(0)) {
        bytea *ib = PG_GETARG_BYTEA_PP(0);
        if (VARSIZE_ANY_EXHDR(ib) != sizeof(lp_id))
            ereport(ERROR, (errcode(ERRCODE_INVALID_BINARY_REPRESENTATION),
                            errmsg("laplace_entity_record: id must be 16 bytes")));
        lp_id id;
        memcpy(id.b, VARDATA_ANY(ib), sizeof(lp_id));
        /* Verdict totals include every scored claim. Sampling is invalid for counts. */
        lp_pg_claims_each_direct(&id, 1, -1, lp_pg_kind_mask(LP_KIND_CLAIM),
                                 NULL, 0, 0, NULL, 0, 0, NULL, 0,
                                 ent_rec_claim_hit, &acc);
    }

    Datum v[4] = {
        Int64GetDatum(acc.confirmed),
        Int64GetDatum(acc.contested),
        Int64GetDatum(acc.refuted),
        Int64GetDatum(acc.thin)
    };
    bool nl[4] = { false, false, false, false };
    PG_RETURN_DATUM(HeapTupleGetDatum(heap_form_tuple(td, v, nl)));
}

