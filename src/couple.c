#include "couple_internal.h"
#include "frontier_gin_internal.h"

/* ---------------------------------------------------------------- COUPLE, one coarse native operator
 * laplace_couple: the coupling field of an admitted observation
 * (Sequence 20.2), in one call: bounded direct-AM indexed set access, zero SQL/SPI.
 *   strand       the claim's other end and its ordered vertices, refusals out before the fan (15.5)
 *   containment  every in-scope observation holding an occurrence (19.3)
 *   shape        the observed curves nearest the observation's own (19.6, 19.7): nominated by the GIN (what holds the
 *                occurrences) and the GiST (what lies nearest its centroid), each realized from its children's real
 *                coordinates and measured natively under the firmware's shape; the keep nearest, with their vertices
 * One row a response, its route kept apart (the field is typed state, not one scalar): route 0 strand, 1 containment,
 * 2 shape. occ: the occurrence it answers (1-based), 0 for shape. */
enum { ROUTE_STRAND = 0, ROUTE_CONTAIN = 1, ROUTE_SHAPE = 2 };
typedef struct { FunctionCallInfo fcinfo; Tuplestorestate *ts; TupleDesc td; Oid el; } Field;
static void emit(Field *f, const lp_id *id, int occ, int route, const lp_rating *r, const lp_id *via, const lp_id *rel, int tier, double distance, const lp_id *vert, int nvert){
    Datum o[11]; bool nl[11] = { 0 };
    o[0] = id_datum(id); o[1] = Int32GetDatum(occ); o[2] = Int16GetDatum(route);
    if (route == ROUTE_STRAND) { o[3] = Float8GetDatum(r->rating); o[4] = Float8GetDatum(r->deviation); o[5] = Float8GetDatum(r->volatility); o[6] = id_datum(via); o[7] = id_datum(rel); }
    else for (int k = 3; k <= 7; k++) { nl[k] = true; o[k] = 0; }
    o[8] = Int16GetDatum(tier);
    if (route == ROUTE_SHAPE) o[9] = Float8GetDatum(distance); else { nl[9] = true; o[9] = 0; }
    if (vert) o[10] = PointerGetDatum(id_array_of(f->el, vert, nvert)); else { nl[10] = true; o[10] = 0; }
    set_put(f->fcinfo, f->ts, f->td, o, nl);
    pfree(DatumGetPointer(o[0]));
    if (route==ROUTE_STRAND) { pfree(DatumGetPointer(o[6])); pfree(DatumGetPointer(o[7])); }
    if (vert) pfree(DatumGetPointer(o[10]));
}
/* An observed curve: the entity, its constituents, and its distance from the observation's own. */
typedef struct { lp_id id; lp_id *v; int nv; double d; } Curve;
static int by_distance(const void *a, const void *b){
    const Curve *x=a, *y=b;
    if (isfinite(x->d)!=isfinite(y->d)) return isfinite(x->d) ? -1 : 1;
    if (isfinite(x->d) && x->d!=y->d) return x->d < y->d ? -1 : 1;
    return memcmp(x->id.b,y->id.b,sizeof(lp_id));
}
typedef lp_vec(Curve) Curves;
/* Preserve the full trajectory. A PostgreSQL allocation failure must not
 * masquerade as an absent curve. */
static double *curve_scratch(const Curves *curves){
    size_t longest=1;
    for (size_t i=0;i<curves->n;i++) longest=Max(longest,(size_t)curves->v[i].nv);
    return palloc(sizeof(double)*4*longest);
}
static void nominate(Curves *cv, lp_idmap *seen, const lp_id *id, Datum path){
    bool fresh; lp_idmap_put(seen, id, &fresh); if (!fresh) return;
    ScopedGeo g = geo_of(path); size_t n=curve_length(g.p); if (n<2) { geo_free(&g); return; }
    Curve *c = lp_vec_add(cv); c->id = *id; c->v = palloc(sizeof(lp_id) * n); c->nv = (int)lp_path_expand(g.p, c->v, n);
    geo_free(&g);
}
static double measure(int shape, double shape_n, const double *a, size_t na, const double *b, size_t nb){
    switch (shape) {
        case 1: return lp_frechet4_outliers(a, na, b, nb, (unsigned)shape_n);
        case 2: { size_t s; double d = lp_dtw4(a, na, b, nb, &s); return s ? d / (double)s : d; }
        case 3: return (double)lp_edr4(a, na, b, nb, shape_n);
        case 4: return lp_frechet4_sub(a, na, b, nb, NULL, NULL);
        case 5: return lp_hausdorff4(a, na, b, nb);
        default: return nb > na ? lp_frechet4_sub(a, na, b, nb, NULL, NULL) : lp_frechet4(a, na, b, nb);
    }
}
/* A discarded curve already has keep distinct predecessors under the
 * total (distance, ID) order. It cannot enter the final prefix. Duplicates
 * arriving after a flush are rechecked against the retained IDs. */
typedef struct {
    Curves candidates;
    lp_idmap *seen;
    lp_idmap *coord_cache;
    size_t measured, bytes, keep;
    int shape, npa;
    double shape_n, *pa;
    MemoryContext owner;
} ShapeSelection;

static void rank_shapes(ShapeSelection *s){
    Curves *cv=&s->candidates;
    if (cv->n<=s->measured) return;
    MemoryContext old=MemoryContextSwitchTo(s->owner);
    if (!s->coord_cache) s->coord_cache=lp_idmap_sized(sizeof(PgCoord4));
    /* Keep the persistent coordinate cache bounded so repeated flushes never
     * refetch common constituents while staying within fixed memory. */
    if (lp_idmap_count(s->coord_cache)>524288u) {
        lp_idmap_free(s->coord_cache);
        s->coord_cache=lp_idmap_sized(sizeof(PgCoord4));
    }
    lp_idmap *missing=lp_idmap_sized(sizeof(PgCoord4));
    for (size_t i=s->measured;i<cv->n;i++) {
        for (int j=0;j<cv->v[i].nv;j++) {
            const lp_id *vid=cv->v[i].v+j;
            if (lp_idmap_find(s->coord_cache,vid)<0)
                lp_idmap_put(missing,vid,NULL);
        }
    }
    if (lp_idmap_count(missing)>0) {
        lp_pg_coords_load(missing);
        size_t nm=lp_idmap_count(missing);
        for (size_t i=0;i<nm;i++) {
            const lp_id *vid=lp_idmap_key(missing,i);
            const PgCoord4 *mc=lp_idmap_at(missing,i);
            PgCoord4 *dst=lp_idmap_get(s->coord_cache,vid,NULL);
            *dst=*mc;
        }
    }
    lp_idmap_free(missing);
    double *b=curve_scratch(cv);
    for (size_t i=s->measured;i<cv->n;i++) {
        CHECK_FOR_INTERRUPTS();
        Curve *c=cv->v+i;
        size_t nb=lp_pg_curve_points(s->coord_cache,c->v,(size_t)c->nv,b);
        c->d=nb<2 ? INFINITY : measure(s->shape,s->shape_n,s->pa,(size_t)s->npa,b,nb);
    }
    pfree(b);
    lp_sort(cv->v,cv->n,sizeof(Curve),by_distance);
    lp_idmap_free(s->seen);
    s->seen=lp_idmap_new();
    size_t n=0;
    while (n<cv->n && n<s->keep && isfinite(cv->v[n].d)) {
        lp_idmap_put(s->seen,&cv->v[n].id,NULL);
        n++;
    }
    for (size_t i=n;i<cv->n;i++) pfree(cv->v[i].v);
    cv->n=s->measured=n;
    s->bytes=0;
    MemoryContextSwitchTo(old);
}

static void consider_shape(ShapeSelection *s,const lp_id *id,Datum path){
    if (s->npa<2) return;
    MemoryContext old=MemoryContextSwitchTo(s->owner);
    size_t before=s->candidates.n;
    nominate(&s->candidates,s->seen,id,path);
    if (s->candidates.n>before) {
        s->bytes+=sizeof(Curve)+(sizeof(lp_id)+sizeof(PgCoord4))*(size_t)s->candidates.v[before].nv;
        if (s->bytes>=(size_t)work_mem*1024) rank_shapes(s);
    }
    MemoryContextSwitchTo(old);
}

typedef struct { Field *f; const lp_id *occ; int nocc; bool peers; double k; } StrandCollect;
static void couple_strand_hit(const PgClaimHit *hit, void *context){
    StrandCollect *c=context;
    int idx=(int)hit->i-1;
    if (idx<0 || idx>=c->nocc || !hit->path)
        elog(ERROR,"laplace_couple: missing ranked strand");
    ScopedGeo g=geo_of(hit->path);
    lp_claim_parts claim;
    if (!lp_claim_decode(g.p,&claim)) elog(ERROR,"laplace_couple: invalid ranked strand");
    lp_id ends[]={claim.subj,claim.obj};
    int other=lp_tuple_other(ends,lengthof(ends),&c->occ[idx]);
    if (other<0) elog(ERROR,"laplace_couple: ranked strand has no other endpoint");
    lp_rating rt={hit->rating,hit->deviation,hit->volatility};
    if (c->peers) {
        Datum row[]={id_datum(&ends[other]),Int32GetDatum(idx+1),
                     Float8GetDatum(lp_confidence(&rt,c->k)),id_datum(&hit->entity)};
        bool nulls[lengthof(row)]={false};
        set_put(c->f->fcinfo,c->f->ts,c->f->td,row,nulls);
        pfree(DatumGetPointer(row[0]));
        pfree(DatumGetPointer(row[3]));
        geo_free(&g);
        return;
    }
    /* The queried end can be either the subject or the object. Returning
     * only the opposite end and first predicate loses direction, repeated
     * operands and qualifiers needed to recover the attested claim ID. */
    size_t n=curve_length(g.p);
    lp_id *vertices=palloc_array(lp_id,n);
    if (lp_path_expand(g.p,vertices,n)!=n)
        elog(ERROR,"laplace_couple: incomplete strand path");
    emit(c->f,&ends[other],idx+1,ROUTE_STRAND,&rt,&c->occ[idx],
         claim.has_relation ? &claim.rel : &c->occ[idx],0,0.0,vertices,(int)n);
    pfree(vertices);
    geo_free(&g);
}

typedef struct {
    Field *f;
    const int *orig_idx;
    int group_n;
    ShapeSelection *selection;
    const lp_id *exclude;
    PgWitnessBatch *proofs;
    Helds pending;
    lp_vec(int) ord;
    MemoryContext owner, batch;
    size_t bytes;
    const lp_id *occ;
    int nocc;
    const bool *layout;
    lp_idmap *projected;
} ContainCollect;

static void admit_container(ContainCollect *c, const Held *h, int ord){
    emit(c->f,&h->entity,ord,ROUTE_CONTAIN,NULL,NULL,NULL,h->tier,0.0,NULL,0);
    if (c->selection) consider_shape(c->selection,&h->entity,h->path);
    if (c->projected) {
        bool first=false;
        lp_idmap_put(c->projected,&h->entity,&first);
        if (!first) return;
        ScopedGeo g=geo_of(h->path);
        for (int i=0;i<c->nocc;i++) {
            if (c->layout[i] && lp_path_holds(g.p,c->occ+i,1,true))
                emit(c->f,&h->entity,i+1,ROUTE_CONTAIN,NULL,NULL,NULL,h->tier,0.0,NULL,0);
        }
        geo_free(&g);
    }
}

static void flush_containers(ContainCollect *c,bool more){
    size_t n=c->pending.n;
    if (!n) return;
    MemoryContext old=MemoryContextSwitchTo(c->batch);
    lp_id *ids=palloc_array(lp_id,n);
    bool *allowed=palloc_array(bool,n);
    for (size_t i=0;i<n;i++) ids[i]=c->pending.v[i].entity;
    lp_pg_filter_witness_batch(c->proofs,ids,n,allowed,more);
    MemoryContextSwitchTo(c->owner);
    for (size_t i=0;i<n;i++) if (allowed[i]) admit_container(c,c->pending.v+i,c->ord.v[i]);
    c->pending.n=c->ord.n=c->bytes=0;
    MemoryContextSwitchTo(old);
    MemoryContextReset(c->batch);
}

static void couple_contain_hit(const PgHolderHit *hit, void *context){
    ContainCollect *c=context;
    int64 idx=hit->ordinal-1;
    if (hit->hub || !hit->path || idx<0 || idx>=c->group_n)
        elog(ERROR,"laplace_couple: incomplete observation scan");
    if (c->exclude && lp_id_eq(&hit->entity,c->exclude)) return;
    int ord=c->orig_idx[idx]+1;
    Held h={hit->entity,hit->path,hit->tier};
    MemoryContext old=MemoryContextSwitchTo(c->owner);
    if (!c->proofs) admit_container(c,&h,ord);
    else {
        /* The window bounds retained proof inputs only. Every batch and the
         * final partial batch pass through exactly the same scope check. */
        if (c->selection || c->projected) {
            MemoryContextSwitchTo(c->batch);
            struct varlena *copy=PG_DETOAST_DATUM_COPY(hit->path);
            h.path=PointerGetDatum(copy);
            c->bytes+=VARSIZE(copy);
            MemoryContextSwitchTo(c->owner);
        } else h.path=0;
        lp_push(&c->pending,h);
        lp_push(&c->ord,ord);
        if (c->pending.n>=frontier_window_ids() || c->bytes>=(size_t)work_mem*1024)
            flush_containers(c,true);
    }
    MemoryContextSwitchTo(old);
}
static void couple_knn_path(const lp_id *id, Datum path, Datum mask, void *context){
    (void)mask;
    if (path) consider_shape(context,id,path);
}
static Datum read_coupling(FunctionCallInfo fcinfo, bool peers);
PG_FUNCTION_INFO_V1(laplace_couple);
Datum laplace_couple(PG_FUNCTION_ARGS){ return read_coupling(fcinfo,false); }
PG_FUNCTION_INFO_V1(laplace_strand_peers);
Datum laplace_strand_peers(PG_FUNCTION_ARGS){ return read_coupling(fcinfo,true); }

static Datum read_coupling(FunctionCallInfo fcinfo, bool peers){
    const char *name = peers ? "laplace_strand_peers" : "laplace_couple";
    Field f = { fcinfo, NULL, NULL, InvalidOid }; f.ts = set_begin(fcinfo, name, &f.td);
    /* Both projections share the same eligibility and scoring arguments.
     * Only full coupling accepts the three geometry arguments. */
    int scope = peers ? 3 : 6;
    if (PG_NARGS() != scope+7)
        ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                       errmsg("%s: invalid operator signature, reconcile the extension",name)));
    for (int a = 0; a < scope; a++) if (PG_ARGISNULL(a)) PG_RETURN_NULL();
    bool has_scope = !PG_ARGISNULL(scope);
    lp_id *witnesses = NULL; int nwitnesses = 0;
    if (has_scope) {
        witnesses = ids_of(PG_GETARG_ARRAYTYPE_P(scope), &nwitnesses);
        if (!nwitnesses) { pfree(witnesses); PG_RETURN_NULL(); }
    }
    Oid idarr = get_fn_expr_argtype(fcinfo->flinfo, 0); f.el = get_element_type(idarr);
    int nocc; lp_id *occ = ids_of(PG_GETARG_ARRAYTYPE_P(0), &nocc);
    int64 fan = PG_GETARG_INT64(1);
    int nrefuse; lp_id *refuse = ids_of(PG_GETARG_ARRAYTYPE_P(2), &nrefuse);
    int16 shape = peers ? -1 : PG_GETARG_INT16(3);
    double shape_n = peers ? 0 : PG_GETARG_FLOAT8(4);
    int32 keep = peers ? 0 : PG_GETARG_INT32(5);
    /* -1 is the explicit unrestricted peer read. Shape nomination needs
     * an actual width and must never allocate using the sentinel. */
    bool all_peers = fan==-1 && keep==0;
    if ((fan<0 && !all_peers) || keep<0 || shape < -1 || shape > 5)
        ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),errmsg("%s: invalid fan, keep or shape",name)));
    if (PG_ARGISNULL(scope+1))
        ereport(ERROR,(errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),errmsg("%s: k is required",name)));
    double k=PG_GETARG_FLOAT8(scope+1);
    if (!isfinite(k)) ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),errmsg("%s: nonfinite k",name)));
    const lp_id *exclude=!PG_ARGISNULL(scope+2) ? (const lp_id *)PG_GETARG_POINTER(scope+2) : NULL;
    bool has_min_tier = (!PG_ARGISNULL(scope+3));
    int16 req_min_tier = has_min_tier ? PG_GETARG_INT16(scope+3) : 0;
    bool has_max_tier = (!PG_ARGISNULL(scope+4));
    int16 req_max_tier = has_max_tier ? PG_GETARG_INT16(scope+4) : 0;
    if ((has_min_tier && req_min_tier < 0) || (has_max_tier && req_max_tier < 0) ||
        (has_min_tier && has_max_tier && req_min_tier > req_max_tier))
        ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),errmsg("%s: invalid tier range",name)));
    lp_mask256 req_mask, forbid_mask;
    lp_mask256_zero(&req_mask);
    lp_mask256_zero(&forbid_mask);
    bool has_req_mask = (!PG_ARGISNULL(scope+5)) ? lp_pg_gin_read_mask_bits(PG_GETARG_ARRAYTYPE_P(scope+5), &req_mask) : false;
    bool has_forbid_mask = (!PG_ARGISNULL(scope+6)) ? lp_pg_gin_read_mask_bits(PG_GETARG_ARRAYTYPE_P(scope+6), &forbid_mask) : false;
    bool has_mask_filter = has_req_mask || has_forbid_mask;
    if (!fan) PG_RETURN_NULL();
    /* Web 15.5: shared endpoint rank across directions. A higher degree
     * cannot invalidate already qualified strands. The legacy overloads
     * use the same confidence as claims_each. Engine provides firmware k. */
    if (nocc>0) {
        StrandCollect sc={&f,occ,nocc,peers,k};
        PgEdgeQuery q={.strand=true,.distinct_peers=peers,.k=k,.exclude_target=exclude,.refuse=refuse,.nrefuse=nrefuse,
            .has_req_mask=has_req_mask,.req_mask=req_mask,
            .has_forbid_mask=has_forbid_mask,.forbid_mask=forbid_mask,
            .has_min_tier=has_min_tier,.min_tier=req_min_tier,
            .has_max_tier=has_max_tier,.max_tier=req_max_tier,
            .scoped=has_scope,.witnesses=witnesses,.nwitnesses=nwitnesses,.idarr=idarr};
        lp_pg_ranked_edges(occ,nocc,fan,&q,couple_strand_hit,&sc);
    }
    pfree(refuse);
    /* With no shape search a required claim bit rules out every
     * containment candidate. Avoid a second scan of the same claims. */
    if (peers || (keep==0 && (req_mask.w[0]&lp_pg_kind_mask(LP_KIND_CLAIM)))) {
        if (witnesses) pfree(witnesses);
        pfree(occ);
        PG_RETURN_NULL();
    }
    /* containment: what holds each occurrence, the paths kept as the shape's GIN nominations */
    ShapeSelection selection={.shape=shape,.shape_n=shape_n,.keep=(size_t)keep,.owner=CurrentMemoryContext};
    double cen[4]={0};
    bool *layout=NULL;
    if (shape >= 0 && keep > 0 && nocc > 0) {
        /* the observation's own curve, and its salience-weighted centroid for the GiST */
        PgSalience *sal = palloc(sizeof(PgSalience) * (size_t)nocc);
        lp_pg_salience(occ, nocc, has_scope ? witnesses : NULL, has_scope ? nwitnesses : 0, sal);
        lp_idmap *oc = lp_idmap_sized(sizeof(PgCoord4)); for (int i = 0; i < nocc; i++) lp_idmap_put(oc, &occ[i], NULL); lp_pg_coords_load(oc);
        double *pa = palloc(sizeof(double) * 4 * (size_t)nocc), wsum = 0.0; int npa = 0;
        for (int i = 0; i < nocc; i++) {
            const PgCoord4 *c = lp_idmap_lookup(oc, &occ[i]);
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
        /* Pull 19.11: in a weighted query a separator has exactly zero
         * topical weight. It remains in the curve and is projected at
         * every matching ordinal of each nominated observation. A holder
         * sharing only layout cannot ground a content match. An all-layout
         * query or a raw containment read has no such restriction. */
        if (wsum>0.0) {
            for (int i=0;i<nocc;i++) if (sal[i].layout) {
                if (!layout) layout=palloc0_array(bool,nocc);
                layout[i]=true;
            }
        }
        pfree(sal);
        if (wsum > 0.0) {
            for (int k = 0; k < 4; k++) cen[k] /= wsum;
        } else {
            for (int i = 0; i < npa; i++) for (int k = 0; k < 4; k++) cen[k] += pa[4 * i + k] / npa;
        }
        selection.pa=pa;
        selection.npa=npa;
        selection.seen=lp_idmap_new();
    }
    int16 max_occ_tier = 0;
    if (nocc > 0) {
        int16 *occ_tier = palloc(sizeof(int16) * (size_t)nocc);
        lp_pg_lookup_entity_tiers(occ, (size_t)nocc, occ_tier);
        for (int i = 0; i < nocc; i++) if (occ_tier[i] > max_occ_tier) max_occ_tier = occ_tier[i];
        lp_idmap *projected=layout?lp_idmap_new():NULL;
        bool *done = palloc0(sizeof(bool) * (size_t)nocc);
        if (layout) memcpy(done,layout,(size_t)nocc*sizeof(bool));
        lp_id *g_ids = palloc(sizeof(lp_id) * (size_t)nocc);
        int *g_orig = palloc(sizeof(int) * (size_t)nocc);
        PgWitnessBatch *proofs=lp_pg_witness_batch(CurrentMemoryContext,witnesses,nwitnesses);
        MemoryContext cctx = has_scope ? AllocSetContextCreate(CurrentMemoryContext, "couple contain scope", ALLOCSET_DEFAULT_SIZES) : NULL;
        for (int i = 0; i < nocc; i++) {
            if (done[i] || occ_tier[i] < 0) continue;
            int16 t = occ_tier[i];
            int gn = 0;
            for (int j = i; j < nocc; j++) {
                if (!done[j] && occ_tier[j] == t) {
                    done[j] = true;
                    g_ids[gn] = occ[j];
                    g_orig[gn] = j;
                    gn++;
                }
            }
            ContainCollect cc={.f=&f,.orig_idx=g_orig,.group_n=gn,.selection=selection.npa>=2?&selection:NULL,
                .proofs=proofs,.exclude=exclude,
                .owner=CurrentMemoryContext,.batch=cctx,.occ=occ,.nocc=nocc,.layout=layout,.projected=projected};
            int16 c_floor = has_min_tier ? Max(t, (int16)(req_min_tier - 1)) : t;
            int16 c_ceil = has_max_tier ? req_max_tier : -1;
            /* A physicality predicate only changes eligibility. fan ranks
             * strands, never the order that GIN happened to visit holders. */
            if (!has_max_tier || c_floor < c_ceil) {
                lp_pg_holders_masked_direct(g_ids,gn,NULL,0,true,c_floor,c_ceil,-1,2,
                                            has_req_mask ? &req_mask : NULL,
                                            has_forbid_mask ? &forbid_mask : NULL,
                                            0,couple_contain_hit,&cc);
                flush_containers(&cc,i+1<nocc);
            }
            lp_vec_free(&cc.pending); lp_vec_free(&cc.ord);
        }
        lp_pg_witness_batch_end(proofs);
        if (cctx) MemoryContextDelete(cctx);
        lp_idmap_free(projected);
        if (layout) pfree(layout);
        pfree(g_orig); pfree(g_ids); pfree(done); pfree(occ_tier);
    }
    if (selection.npa>=2) {
        /* the GiST's nominations: what lies nearest the centroid, at a tier that composes */
        if (fan>PG_INT32_MAX)
            ereport(ERROR,(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),errmsg("laplace_couple: GiST nomination count exceeds int32")));
        PgKnnHit *hits=palloc_array(PgKnnHit,(int)fan);
        int16 knn_min = has_min_tier ? req_min_tier : Max(max_occ_tier, 3);
        bool has_knn_max = has_max_tier || max_occ_tier >= 3;
        int16 knn_max = has_max_tier ? req_max_tier : (max_occ_tier == PG_INT16_MAX ? PG_INT16_MAX : max_occ_tier + 1);
        int nk = (!has_knn_max || knn_min <= knn_max)
            ? lp_pg_knn4d_scoped_masked(cen, (int)fan, knn_min, has_knn_max, knn_max,
                                        has_mask_filter, &req_mask, &forbid_mask,
                                        exclude, witnesses, nwitnesses, hits)
            : 0;
        if (nk>0) {
            lp_id *knn_ids=palloc_array(lp_id,nk);
            for (int i=0;i<nk;i++) {
                knn_ids[i]=hits[i].id;
                pfree(DatumGetPointer(hits[i].coord));
            }
            lp_pg_lookup_paths(knn_ids,(size_t)nk,false,couple_knn_path,&selection);
            pfree(knn_ids);
        }
        pfree(hits);
        rank_shapes(&selection);
        for (size_t i=0;i<selection.candidates.n;i++) {
            Curve *c=selection.candidates.v+i;
            emit(&f,&c->id,0,ROUTE_SHAPE,NULL,NULL,NULL,0,c->d,c->v,c->nv);
            pfree(c->v);
        }
    }
    if (selection.pa) pfree(selection.pa);
    lp_idmap_free(selection.coord_cache);
    lp_idmap_free(selection.seen);
    lp_vec_free(&selection.candidates);
    if (witnesses) pfree(witnesses);
    pfree(occ);
    PG_RETURN_NULL();
}

/* ---------------------------------------------------------------- CURVES, the shape a trajectory realizes
 * laplace_curves(ids): each entity's realized curve, the LINESTRING ZM through its constituents' real coordinates in
 * path order, every repetition kept, as COUPLE realizes the curves it measures (at least two constituents, a missing
 * coordinate invalidates the curve). The curve is what the shape measures (laplace_frechet4d, laplace_hausdorff4d,
 * laplace_dtw4d, laplace_edr4d) are given; the packed path's carrier doubles are identity, never shape. One row an
 * input occurrence, in input order; curve_ewkb is null for an atom, an absent entity, or fewer than two realized
 * vertices. */
typedef struct { lp_id *v; int nv; } CurveSlot;
typedef struct { lp_idmap *slots; MemoryContext keep; } CurveRead;
static void curve_path(const lp_id *id, Datum path, Datum mask, void *context){
    (void)mask; CurveRead *r = context; CurveSlot *s = lp_idmap_lookup(r->slots, id); if (!s || s->v) return;
    ScopedGeo g = geo_of(path); size_t n=curve_length(g.p); if (n<2) { geo_free(&g); return; }
    MemoryContext previous = MemoryContextSwitchTo(r->keep);
    s->v = palloc(sizeof(lp_id) * n); s->nv = (int)lp_path_expand(g.p, s->v, n);
    geo_free(&g);
    MemoryContextSwitchTo(previous);
}
PG_FUNCTION_INFO_V1(laplace_curves);
Datum laplace_curves(PG_FUNCTION_ARGS){
    TupleDesc td; Tuplestorestate *ts = set_begin(fcinfo, "laplace_curves", &td);
    int n; lp_id *ids = ids_of(PG_GETARG_ARRAYTYPE_P(0), &n);
    CurveRead r = { lp_idmap_sized(sizeof(CurveSlot)), CurrentMemoryContext };
    for (int i = 0; i < n; i++) lp_idmap_put(r.slots, &ids[i], NULL);
    lp_pg_lookup_paths(lp_idmap_keys(r.slots), lp_idmap_count(r.slots), false, curve_path, &r);
    lp_idmap *kc = lp_idmap_sized(sizeof(PgCoord4)); size_t most = 0;
    for (size_t s = 0; s < lp_idmap_count(r.slots); s++) { CurveSlot *c = lp_idmap_at(r.slots, s);
        for (int k = 0; k < c->nv; k++) lp_idmap_put(kc, &c->v[k], NULL); if ((size_t)c->nv > most) most = (size_t)c->nv; }
    lp_pg_coords_load(kc);
    double *b = palloc(sizeof(double) * 4 * (most ? most : 1));
    for (int i = 0; i < n; i++) {
        const CurveSlot *c = lp_idmap_lookup(r.slots, &ids[i]); int nb = 0;
        if (c) nb = (int)lp_pg_curve_points(kc, c->v, (size_t)c->nv, b);
        Datum o[3]; bool nl[3] = { false, false, nb < 2 };
        o[0] = Int64GetDatum((int64)i + 1); o[1] = id_datum(&ids[i]); o[2] = (Datum)0;
        if (nb >= 2) { size_t need = lp_ewkb_line_zm(b, (size_t)nb, NULL, NULL, 0); bytea *e = palloc(VARHDRSZ + need); SET_VARSIZE(e, VARHDRSZ + need);
            if (lp_ewkb_line_zm(b, (size_t)nb, NULL, (uint8 *)VARDATA(e), need) != need) ereport(ERROR, (errmsg("laplace_curves: curve encoding failed")));
            o[2] = PointerGetDatum(e); }
        set_put(fcinfo, ts, td, o, nl);
    }
    pfree(b); lp_idmap_free(kc); lp_idmap_free(r.slots); pfree(ids);
    PG_RETURN_NULL();
}
