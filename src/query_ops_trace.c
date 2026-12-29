/* Zero-SPI best-first rated beam walk trace (laplace_walk_trace) and
 * route + emit forward trace inspection (laplace_forward_trace). */
#include "query_ops_internal.h"
#include "graph_proof.h"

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

static int cmp_qtrace_order(const void *pa, const void *pb)
{
    const QTraceOrder *a = (const QTraceOrder *)pa, *b = (const QTraceOrder *)pb;
    if (a->hops != b->hops) return a->hops < b->hops ? -1 : 1;
    if (a->cost != b->cost) return a->cost < b->cost ? -1 : 1;
    return memcmp(a->id.b, b->id.b, sizeof(lp_id));
}

/* ---------------------------------------------------------------- laplace_walk_trace */

static int32 trace_sources(lp_idmap *counts,const lp_id *claim)
{
    const int64 *n=claim ? lp_idmap_lookup(counts,claim) : NULL;
    if (n && *n>PG_INT32_MAX)
        ereport(ERROR,(errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE),errmsg("trace witness count exceeds integer range")));
    return n ? (int32)*n : 0;
}

/* One original trajectory per settled destination. The predecessor order
 * shares prefixes instead of sending an array of every prior hop per row. */
static void walk_proofs(FunctionCallInfo fcinfo,Tuplestorestate *ts,TupleDesc td,
                        lp_idmap *meta,const QTraceOrder *order,size_t n,bool truncated)
{
    PgGraphBatch b={lp_idmap_sized(sizeof(PgGraphProof)),
        AllocSetContextCreate(CurrentMemoryContext,"Laplace walk proofs",ALLOCSET_SMALL_SIZES)};
    lp_idmap *counts=lp_idmap_sized(sizeof(int64));
    size_t window=frontier_window_ids();
    PG_TRY(); {
        for (size_t base=0;base<n;base+=window) {
            CHECK_FOR_INTERRUPTS();
            size_t end=Min(n,base+window);
            lp_idmap_clear(b.claims);
            lp_idmap_clear(counts);
            MemoryContextReset(b.context);
            for (size_t i=base;i<end;i++) {
                const QPullMeta *m=lp_idmap_lookup(meta,&order[i].id);
                if (!m) elog(ERROR,"Missing walk predecessor");
                *(PgGraphProof *)lp_idmap_get(b.claims,&m->claim,NULL)=(PgGraphProof){0};
            }
            lp_pg_claim_witness_counts(b.claims,counts,NULL);
            lp_pg_lookup_paths(lp_idmap_keys(b.claims),lp_idmap_count(b.claims),true,graph_proof_path,&b);
            for (size_t i=base;i<end;i++) {
                CHECK_FOR_INTERRUPTS();
                const QPullMeta *m=lp_idmap_lookup(meta,&order[i].id);
                const PgGraphProof *p=lp_idmap_lookup(b.claims,&m->claim);
                const int64 *w=lp_idmap_lookup(counts,&m->claim);
                if (!p || !p->path || !w) elog(ERROR,"Missing settled walk proof");
                Datum v[]={Int32GetDatum(order[i].hops),PointerGetDatum(&order[i].id),
                    PointerGetDatum(&m->from),PointerGetDatum(&m->claim),PointerGetDatum(&m->rel),
                    BoolGetDatum(m->forward_edge),Float8GetDatum(m->chain_confidence),Float8GetDatum(order[i].cost),
                    Int64GetDatum(*w),Float8GetDatum(m->rating),Float8GetDatum(m->deviation),
                    Float8GetDatum(m->volatility),Int64GetDatum(m->matches),p->path,
                    PointerGetDatum(&p->mask),BoolGetDatum(truncated)};
                bool missing[lengthof(v)]={0};
                missing[4]=!m->has_relation;
                set_put(fcinfo,ts,td,v,missing);
            }
        }
    } PG_FINALLY(); {
        lp_idmap_free(counts);
        lp_idmap_free(b.claims);
        MemoryContextDelete(b.context);
    } PG_END_TRY();
}

PG_FUNCTION_INFO_V1(laplace_walk_trace);
Datum laplace_walk_trace(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_walk_trace", &td);

    bool binary=PG_NARGS()==7, directed=false;
    lp_id seed={{0}},mid_id={{0}},*mids=NULL;
    int nmids=0;
    int32 depth,breadth,lim;
    double tax=LP_LEGACY_PULL_TAX;
    if (binary) {
        for (int i=0;i<7;i++) if (i!=1 && PG_ARGISNULL(i))
            ereport(ERROR,(errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),errmsg("missing binary walk argument %d",i+1)));
        seed=*(const lp_id *)PG_GETARG_POINTER(0);
        depth=PG_GETARG_INT32(2);
        breadth=PG_GETARG_INT32(3);
        lim=PG_GETARG_INT32(4);
        directed=PG_GETARG_BOOL(5);
        tax=PG_GETARG_FLOAT8(6);
        if (!PG_ARGISNULL(1)) mids=ids_of(PG_GETARG_ARRAYTYPE_P(1),&nmids);
    } else {
        bool has_seed = false;
        if (PG_NARGS() > 1 && !PG_ARGISNULL(1)) {
            text *eh = PG_GETARG_TEXT_PP(1);
            if (lp_pg_q_hex_to_id(VARDATA_ANY(eh), VARSIZE_ANY_EXHDR(eh), &seed))
                has_seed = true;
        }
        if (!has_seed && PG_NARGS() > 0 && !PG_ARGISNULL(0)) {
            text *pt = PG_GETARG_TEXT_PP(0);
            if (VARSIZE_ANY_EXHDR(pt) > 0 && lp_pg_resolve_ref_id(pt, &seed))
                has_seed = true;
        }
        if (!has_seed) PG_RETURN_NULL();

        if (PG_NARGS() > 2 && !PG_ARGISNULL(2)) {
            text *rt = PG_GETARG_TEXT_PP(2);
            int rlen = VARSIZE_ANY_EXHDR(rt);
            if (rlen > 0) {
                if (!lp_text_id(lp_pg_text_context(), VARDATA_ANY(rt), (size_t)rlen, &mid_id))
                    PG_RETURN_NULL();
                nmids = 1;
            }
        }

        depth = (PG_NARGS() > 3 && !PG_ARGISNULL(3)) ? PG_GETARG_INT32(3) : 3;
        breadth = (PG_NARGS() > 4 && !PG_ARGISNULL(4)) ? PG_GETARG_INT32(4) : 8;
        lim = (PG_NARGS() > 5 && !PG_ARGISNULL(5)) ? PG_GETARG_INT32(5) : 100;
        if (nmids) mids=&mid_id;
    }
    if (depth<1 || breadth<1 || lim<1 || !isfinite(tax) || tax<0)
        ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),errmsg("invalid walk budget or hop tax")));
    if (binary && !PG_ARGISNULL(1) && !nmids) PG_RETURN_NULL();
    MemoryContext wctx = AllocSetContextCreate(CurrentMemoryContext, "laplace_walk_trace", ALLOCSET_DEFAULT_SIZES);
    lp_idmap *lmap = lp_idmap_sized(sizeof(PgLabelEntry));
    lp_idmap *ili_map = lp_idmap_sized(sizeof(PgLabelEntry));
    lp_frontier *f = NULL; lp_idmap *meta = NULL; lp_id *closed = NULL; int64 nclosed = 0;

    PG_TRY();
    {
        lp_pg_q_run_frontier_pull(&seed, 1, NULL, 0, depth, breadth, false,
                                  mids, nmids, directed, tax,
                                  &f, &meta, &closed, &nclosed);
        if (nclosed > 0) {
            /* Rank using handles before reading any text or proof carriers. */

            lp_vec(QTraceOrder) ord = { 0 };
            for (int64 i = 0; i < nclosed; i++) {
                const lp_reached *r = lp_frontier_find(f, &closed[i]);
                if (!r || r->hops <= 0) continue;
                QTraceOrder qo = { r->hops, r->cost, closed[i] };
                lp_push(&ord, qo);
            }
            if (ord.n > 1)
                lp_sort(ord.v, ord.n, sizeof(QTraceOrder), cmp_qtrace_order);

            size_t nout=Min(ord.n,(size_t)lim);
            if (binary) {
                while (nout<ord.n && ord.v[nout].hops==ord.v[nout-1].hops &&
                       ord.v[nout].cost==ord.v[nout-1].cost) nout++;
                walk_proofs(fcinfo,ts,td,meta,ord.v,nout,nout<ord.n);
            } else {
                /* The order is by depth before cost. Every predecessor
                 * of a selected node is the seed or another selected node. */
                lp_idmap *req=lp_idmap_new();
                lp_idmap_put(req,&seed,NULL);
                for (size_t i=0;i<nout;i++) lp_idmap_put(req,&ord.v[i].id,NULL);
                lp_pg_q_resolve_labels_with_ili(lp_idmap_keys(req),lp_idmap_count(req),NULL,0,256,wctx,lmap,ili_map);
                lp_idmap_free(req);
                for (size_t i = 0; i < nout; i++) {
                    lp_id *chain, *clms;
                    double mr = 1500.0, md = 350.0; int64 lm = 1;
                    int nn = lp_pg_q_reconstruct_chain(f, meta, &ord.v[i].id, &chain, &clms, NULL, &mr, &md, &lm);
                    int ncl = nn > 0 ? nn - 1 : 0;

                    ArrayType *a_path = q_ids_to_hex_text_array(chain, nn);
                    ArrayType *a_clms = q_ids_to_hex_text_array(clms, ncl);
                    int clen = 0;
                    char *cstr = lp_pg_q_format_chain_string(chain, nn, lmap, ili_map, wctx, &clen);
                    text *t_chain = cstring_to_text_with_len(cstr, clen);
                    bytea *b_eid = bytes_datum(ord.v[i].id.b, sizeof(lp_id));
                    char ehx[33]; int elen = 0;
                    const char *elbl = lp_pg_q_best_label(&ord.v[i].id, lmap, ili_map, ehx, &elen);
                    text *t_elbl = cstring_to_text_with_len(elbl, elen);

                    Datum v[9] = {
                        Int32GetDatum(ord.v[i].hops),
                        PointerGetDatum(a_path),
                        PointerGetDatum(a_clms),
                        PointerGetDatum(t_chain),
                        PointerGetDatum(b_eid),
                        PointerGetDatum(t_elbl),
                        Float8GetDatum(lp_pg_q_conf(mr, md)),
                        Float8GetDatum(ord.v[i].cost),
                        Int64GetDatum(lm)
                    };
                    bool nl[9] = { false };
                    set_put(fcinfo, ts, td, v, nl);
                    pfree(chain); pfree(clms);
                    pfree(a_path); pfree(a_clms); pfree(t_chain); pfree(b_eid); pfree(t_elbl);
                }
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

/* ---------------------------------------------------------------- laplace_forward_trace */

typedef struct {
    lp_id entity;
    int exact_channels;
    int proposal_channels;
    int rel_families;
    int opposed_cnt;
    double best_conf;
    lp_id top_via,anchor;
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

    int32 steps = (PG_NARGS() > 1 && !PG_ARGISNULL(1)) ? PG_GETARG_INT32(1) : 8;
    int32 max_stride = (PG_NARGS() > 2 && !PG_ARGISNULL(2)) ? PG_GETARG_INT32(2) : 8;
    double spread = (PG_NARGS() > 3 && !PG_ARGISNULL(3)) ? PG_GETARG_FLOAT8(3) : 0.25;
    int32 top_k = (PG_NARGS() > 4 && !PG_ARGISNULL(4)) ? PG_GETARG_INT32(4) : 8;
    int32 hops = (PG_NARGS() > 5 && !PG_ARGISNULL(5)) ? PG_GETARG_INT32(5) : 2;
    int32 fanout = (PG_NARGS() > 6 && !PG_ARGISNULL(6)) ? PG_GETARG_INT32(6) : 16;

    if (steps < 1 || top_k < 1 || hops < 1 || fanout < 1 || max_stride < 0 || !(spread >= 0 && spread <= 1))
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE), errmsg("invalid forward trace controls")));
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
        PgSegments ordered = { 0 };
        if (plen==32 && pg_strncasecmp(root_hex,VARDATA_ANY(t_prompt),32)==0)
            lp_pg_continuation_topic(&root_id,&ordered);
        else lp_pg_continuation_text(t_prompt,&ordered);
        if (!ordered.n) lp_push(&ordered, root_id);
        /* Claim and route probes use witnessed keys. Ordered suffixes also
         * retain separators, repeated positions and unknown obligations. */
        QIdVec parts = { 0 };
        lp_pg_lookup_entity_meta(ordered.v, ordered.n, meta_map);
        const lp_tier0_record *t0 = lp_pg_tier0();
        const lp_layout *fl = lp_pg_flags();
        const lp_field *ws_f = fl ? lp_flags_field(fl, "White_Space") : NULL;
        bool has_content=false;
        for (size_t i=0;i<ordered.n && !has_content;i++)
            has_content=!lp_pg_layout_id(t0,fl,ordered.v+i);
        for (size_t i=0; i<ordered.n; i++) {
            const lp_id *key=ordered.v+i;
            if (has_content && lp_pg_layout_id(t0,fl,key)) continue;
            int64_t cp=t0 ? lp_tier0_codepoint(t0,key) : -1;
            if (cp>=0 && ws_f && lp_flags_get(fl,(uint32_t)cp,ws_f)) continue;
            const PgEntityMeta *em=lp_idmap_lookup(meta_map,key);
            if ((em && em->present) || cp>=0) lp_push(&parts,*key);
        }
        if (!parts.n) lp_push(&parts,root_id);
        int ordered_ctx_cnt = (int)ordered.n;
        int stride_start = (max_stride > 0 && ordered_ctx_cnt > max_stride) ? (ordered_ctx_cnt - max_stride) : 0;
        int stride_cnt = ordered_ctx_cnt - stride_start;

        /* 1. Coupled direct claims */
        lp_id id_member = { { 0 } };
        lp_text_id(lp_pg_text_context(), "member", 6, &id_member);
        PgRoutes *routes=lp_pg_routes();
        QClaimCollect ccol = { .id_member=id_member };
        lp_id *refuse_rels;
        int nrefuse=lp_pg_route_refusals(routes,&refuse_rels);
        PgEdgeQuery direct={.strand=true,.k=LP_QUERY_CONFIDENCE_K,.emit_routes=routes,
                            .refuse=refuse_rels,.nrefuse=nrefuse};
        lp_pg_ranked_edges(parts.v,(int)parts.n,fanout,&direct,lp_pg_q_claim_hit,&ccol);
        if (refuse_rels) pfree(refuse_rels);
        lp_pg_routes_free(routes);

        /* 2. Multi-hop route pull */
        lp_pg_q_run_frontier_pull(parts.v, (int)parts.n, NULL, 0, hops, fanout, false,
                                  NULL, 0, false, LP_LEGACY_PULL_TAX, &f, &pmeta, &closed, &nclosed);

        /* 3. Forward trajectory suffix continuations */
        lp_idmap *acc = lp_idmap_sized(sizeof(PgCompAcc));
        lp_pg_collect_continuations(ordered.v + stride_start, stride_cnt, acc);
        lp_vec_free(&ordered);

        int64 total_seq_occ = 0;
        int total_cov_occ = 0;
        for (size_t i = 0; i < lp_idmap_count(acc); i++) {
            const PgCompAcc *a = (const PgCompAcc *)lp_idmap_at(acc, i);
            /* SQL exposes int8 occurrence and int4 coverage totals. Saturation
             * would alter both the receipt and the coverage comparator. */
            if (a->total_paths > PG_INT32_MAX - total_cov_occ || a->total_times > PG_INT64_MAX - total_seq_occ)
                ereport(ERROR,(errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE),errmsg("forward trace counts exceed SQL column range")));
            total_seq_occ += a->total_times;
            total_cov_occ += (int)a->total_paths;
        }

        /* Build emit pool combining coupled claims + suffix continuations */
        lp_idmap *pool_map = lp_idmap_sized(sizeof(QEmitPool));
        lp_idmap *all_claims = lp_idmap_new();
        lp_idmap *req_labels = lp_idmap_new();

        for (size_t i = 0; i < ccol.rows.n; i++) {
            const QClaimRow *cr = &ccol.rows.v[i];
            const lp_id *anchor=parts.v+cr->src_idx;
            bool outb = lp_id_eq(anchor,&cr->subj);
            lp_id ent = outb ? cr->obj : cr->subj;
            if (lp_id_eq(anchor,&ent)) continue;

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
            if (lp_claim_verdict(cr->rating, cr->deviation, (uint64_t)Max(cr->matches, (int64)1)) == LP_VERDICT_REFUTED) ep->opposed_cnt++;
            if (!ep->has_via || cr->conf > ep->best_conf) {
                ep->best_conf = cr->conf;
                ep->top_via = cr->claim;
                ep->anchor = *anchor;
                ep->top_rel = cr->rel;
                ep->has_via = true;
                ep->has_rel = true;
                ep->top_rating = cr->rating;
                ep->top_rd = cr->deviation;
                ep->outbound = outb;
            }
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
            ep->cov_occ = (int)a->total_paths;
        }

        /* Select on handles. Only selected routes and emissions need
         * labels and witness counts. Totals still cover every candidate. */
        lp_vec(QTraceOrder) rord = { 0 };
        for (int64 i = 0; i < nclosed; i++) {
            const lp_reached *r = lp_frontier_find(f, &closed[i]);
            if (!r || r->hops <= 0) continue;
            QTraceOrder qo = { r->hops, r->cost, closed[i] };
            lp_push(&rord, qo);
        }
        if (rord.n > 1) lp_sort(rord.v, rord.n, sizeof(QTraceOrder), cmp_qtrace_order);
        int rcap = Min((int)rord.n, top_k);
        for (int i=0;i<rcap;i++) {
            const QPullMeta *pm = lp_idmap_lookup(pmeta, &rord.v[i].id);
            lp_idmap_put(req_labels, &rord.v[i].id, NULL);
            if (pm) {
                lp_idmap_put(all_claims, &pm->claim, NULL);
                lp_idmap_put(req_labels, &pm->from, NULL);
                lp_idmap_put(req_labels, &pm->rel, NULL);
            }
        }

        int cand_total = (int)lp_idmap_count(pool_map);
        QEmitPool *earr = cand_total ? palloc_array(QEmitPool,cand_total) : NULL;
        double top_conf = 0.0;
        for (int i=0;i<cand_total;i++) {
            earr[i]=*(const QEmitPool *)lp_idmap_at(pool_map,(size_t)i);
            top_conf=Max(top_conf,earr[i].best_conf);
        }
        if (cand_total>1) lp_sort(earr,cand_total,sizeof(QEmitPool),cmp_qemit_pool);
        double clamped_sp=Min(1.0,Max(0.0,spread));
        int emit_lim=Max(1,Min(steps,top_k)),emitted=0;
        for (int i=0;i<cand_total && emitted<emit_lim;i++) {
            if (clamped_sp>0.0 && top_conf>0.0 && earr[i].best_conf<top_conf*(1.0-clamped_sp)) continue;
            const QEmitPool *ep=&earr[i];
            lp_idmap_put(req_labels,&ep->entity,NULL);
            if (ep->has_via) {
                lp_idmap_put(all_claims,&ep->top_via,NULL);
                lp_idmap_put(req_labels,&ep->anchor,NULL);
            }
            if (ep->has_rel) lp_idmap_put(req_labels,&ep->top_rel,NULL);
            earr[emitted++]=*ep;
        }
        /* Testimony source counts + standings on referenced claims */
        lp_idmap *src_cnt_map = lp_idmap_sized(sizeof(int64));
        lp_idmap *st_map = lp_idmap_sized(sizeof(PgStandingEntry));
        if (lp_idmap_count(all_claims) > 0) {
            lp_pg_lookup_standings(lp_idmap_keys(all_claims), lp_idmap_count(all_claims), st_map);
            lp_pg_claim_witness_counts(all_claims,src_cnt_map,NULL);
        }

        if (lp_idmap_count(req_labels) > 0)
            lp_pg_realize_labels_map(lp_idmap_keys(req_labels), lp_idmap_count(req_labels), 0, false, fctx, lmap);

        /* Emit 'route' rows */
        for (int i = 0; i < rcap; i++) {
            const QPullMeta *pm = (const QPullMeta *)lp_idmap_lookup(pmeta, &rord.v[i].id);
            if (!pm) continue;
            char ehx[33], vhx[33], rhx[33];
            lp_id_hex(&rord.v[i].id, ehx);
            lp_id_hex(&pm->from, vhx);
            lp_id_hex(&pm->rel, rhx);
            int elen = 0, vlen = 0, rlen = 0;
            const char *elbl = lp_pg_q_best_label(&rord.v[i].id, lmap, NULL, ehx, &elen);
            const char *vlbl = lp_pg_q_best_label(&pm->from, lmap, NULL, vhx, &vlen);
            const char *rlbl = lp_pg_q_best_label(&pm->rel, lmap, NULL, rhx, &rlen);

            const PgStandingEntry *se = (const PgStandingEntry *)lp_idmap_lookup(st_map, &pm->claim);
            int32 nsrc=trace_sources(src_cnt_map,&pm->claim);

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
            v[12] = Int32GetDatum(lp_claim_verdict(pm->rating, pm->deviation, (uint64_t)Max(pm->matches, (int64)1)) == LP_VERDICT_REFUTED ? 1 : 0);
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
            int step_no = 0;
            for (int i = 0; i < emitted; i++) {
                const QEmitPool *ep = &earr[i];
                step_no++;

                char ehx[33], rhx[33];
                lp_id_hex(&ep->entity, ehx);
                int elen = 0, rlen = 0;
                const char *elbl = lp_pg_q_best_label(&ep->entity, lmap, NULL, ehx, &elen);
                const char *rlbl = NULL;
                if (ep->has_rel) {
                    lp_id_hex(&ep->top_rel, rhx);
                    rlbl = lp_pg_q_best_label(&ep->top_rel, lmap, NULL, rhx, &rlen);
                }
                const PgStandingEntry *se = ep->has_via ? (const PgStandingEntry *)lp_idmap_lookup(st_map, &ep->top_via) : NULL;
                int32 nsrc=trace_sources(src_cnt_map,ep->has_via ? &ep->top_via : NULL);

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
                if (ep->has_via) {
                    char ahx[33]; int alen=0;
                    lp_id_hex(&ep->anchor,ahx);
                    const char *albl=lp_pg_q_best_label(&ep->anchor,lmap,NULL,ahx,&alen);
                    v[13]=PointerGetDatum(cstring_to_text_with_len(ahx,32));
                    v[14]=PointerGetDatum(cstring_to_text_with_len(albl,alen));
                } else {
                    v[13]=PointerGetDatum(cstring_to_text_with_len(root_hex,32));
                    v[14]=PointerGetDatum(cstring_to_text_with_len(VARDATA_ANY(t_prompt),plen));
                }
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
