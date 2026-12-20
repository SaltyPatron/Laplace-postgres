/* Trajectory salience over physicality_paths GIN + LineStringZM
 * (lp_pg_salience, laplace_salience). */
#include "frontier_gin_internal.h"

/* Form and posting statistics feed salience. Outcome evidence uses
 * the same snapshot as the GIN membership counts. */
static bool sal_is_glue(const lp_tier0_record *t0, const lp_layout *flags,
                        const lp_field *gc, const lp_field *ws, int32 ws_yes,
                        bool has_crlf, const lp_id *crlf, const lp_id *id)
{
    (void)gc; (void)ws; (void)ws_yes;
    if (has_crlf && lp_id_eq(id, crlf)) return true;
    int64_t cp = lp_tier0_codepoint(t0, id);
    if (cp < 0) return false;
    return lp_is_separator_cp(flags, (uint32_t)cp);
}

static uint32 sal_simple_lower(uint32 cp)
{
    if (cp >= 'A' && cp <= 'Z') return cp + 32;
    if ((cp >= 0x00C0 && cp <= 0x00D6) || (cp >= 0x00D8 && cp <= 0x00DE)) return cp + 32;
    if (cp >= 0x0100 && cp <= 0x017E) {
        if (cp == 0x0130 || cp == 0x0149 || cp == 0x0178) return cp == 0x0178 ? 0x00FF : cp;
        if (cp <= 0x0137) return (cp & 1) == 0 ? cp + 1 : cp;
        if (cp >= 0x0139 && cp <= 0x0148) return (cp & 1) == 1 ? cp + 1 : cp;
        if (cp >= 0x014A && cp <= 0x0177) return (cp & 1) == 0 ? cp + 1 : cp;
        if (cp >= 0x0179 && cp <= 0x017E) return (cp & 1) == 1 ? cp + 1 : cp;
    }
    if ((cp >= 0x0391 && cp <= 0x03A1) || (cp >= 0x03A3 && cp <= 0x03AB)) return cp + 32;
    if (cp >= 0x0410 && cp <= 0x042F) return cp + 32;
    if (cp == 0x0401) return 0x0451;
    return cp;
}

typedef struct {
    const lp_tier0_record *t0;
    lp_idmap *umap;
    const lp_id *u_ids;
    int *u_to_l;
    lp_idmap *lmap;
    lp_id *l_ids;
    int nl;
} SalLowerCtx;

static void sal_t1_path_visit(const lp_id *id, Datum path, Datum mask, void *context)
{
    (void)mask;
    SalLowerCtx *ctx = context;
    int64 u_at = lp_idmap_find(ctx->umap, id);
    if (u_at < 0) return;
    int u = *(int *)lp_idmap_at(ctx->umap, (size_t)u_at);
    if (ctx->u_to_l[u] >= 0) return;

    bytea *det = (bytea *)PG_DETOAST_DATUM(path);
    Geo g = geo_of(PointerGetDatum(det));
    lp_vertex stack_v[64];
    lp_vertex *verts = g.p.n <= 64 ? stack_v : palloc(sizeof(lp_vertex) * g.p.n);
    size_t nv = lp_path_decode(g.p, verts, g.p.n);

    size_t tot_cp = 0;
    for (size_t i = 0; i < nv; i++) tot_cp += verts[i].run ? (size_t)verts[i].run : 1;
    if (tot_cp > 0) {
        /* UTF-8 needs at most four bytes per scalar. An overlong
         * allocation must fail explicitly, never erase a candidate. */
        uint8_t *utf8_buf=palloc(mul_size(tot_cp,4));
        size_t utf8_len = 0;
        bool all_t0 = true, changed = false;
        for (size_t i = 0; i < nv && all_t0; i++) {
            int64_t cp = lp_tier0_codepoint(ctx->t0, &verts[i].id);
            if (cp < 0) { all_t0 = false; break; }
            uint32 lcp = sal_simple_lower((uint32)cp);
            if (lcp != (uint32)cp) changed = true;
            if (!lp_tier0_at(ctx->t0, lcp)) { all_t0 = false; break; }
            size_t run = verts[i].run ? (size_t)verts[i].run : 1;
            for (size_t r = 0; r < run; r++)
                utf8_len += lp_utf8_put(lcp, utf8_buf + utf8_len);
        }
        if (all_t0 && changed && utf8_len > 0) {
            lp_ref lref = lp_text_decompose(lp_pg_text_context(), utf8_buf, utf8_len, NULL, NULL);
            lp_id lid = lref.id;
            if (!lp_id_eq(&lid, &ctx->u_ids[u])) {
                bool fresh = false;
                size_t l_at = lp_idmap_put(ctx->lmap, &lid, &fresh);
                int *lslot = lp_idmap_at(ctx->lmap, l_at);
                if (fresh) {
                    *lslot = ctx->nl;
                    ctx->l_ids[ctx->nl++] = lid;
                }
                ctx->u_to_l[u] = *lslot;
            }
        }
        pfree(utf8_buf);
    }

    if (verts != stack_v) pfree(verts);
    if ((Pointer)det != DatumGetPointer(path)) pfree(det);
}

void lp_pg_salience(const lp_id *occ, int nocc, const lp_id *scope, int nscope, PgSalience *out)
{
    if (nocc <= 0 || !out) return;
    memset(out, 0, sizeof(PgSalience) * (size_t)nocc);

    const lp_tier0_record *t0 = lp_pg_tier0();
    const lp_layout *flags = lp_pg_flags();
    const lp_field *gc = flags ? lp_flags_field(flags, "gc") : NULL;
    const lp_field *ws = flags ? lp_flags_field(flags, "White_Space") : NULL;
    int32 ws_yes = (flags && ws) ? lp_flags_value(flags, ws, "Yes") : -1;
    if (flags && ws && ws_yes < 0) ws_yes = lp_flags_value(flags, ws, "Y");
    lp_id crlf = { { 0 } };
    bool has_crlf = false;
    const lp_tier0_record *cr_rec = lp_tier0_at(t0, 13);
    const lp_tier0_record *lf_rec = lp_tier0_at(t0, 10);
    if (cr_rec && lf_rec) {
        lp_id cr_lf[2] = { cr_rec->id, lf_rec->id };
        lp_id_compose(cr_lf, 2, &crlf);
        has_crlf = true;
    }

    int16 *occ_tiers = palloc(sizeof(int16) * (size_t)nocc);
    lp_pg_lookup_entity_tiers(occ, (size_t)nocc, occ_tiers);
    bool *is_glue = palloc0(sizeof(bool) * (size_t)nocc);
    int *occ_to_u = palloc(sizeof(int) * (size_t)nocc);
    lp_idmap *umap = lp_idmap_sized(sizeof(int));
    int nu = 0, ng = 0;

    for (int i = 0; i < nocc; i++) {
        if (occ_tiers[i] < 0 && lp_tier0_codepoint(t0, &occ[i]) >= 0) occ_tiers[i] = 0;
        out[i].tier = occ_tiers[i];
        out[i].layout = is_glue[i] = sal_is_glue(t0, flags, gc, ws, ws_yes, has_crlf, &crlf, &occ[i]);
        if (!is_glue[i]) ng++;
        bool fresh = false;
        size_t at = lp_idmap_put(umap, &occ[i], &fresh);
        int *slot = lp_idmap_at(umap, at);
        if (fresh) *slot = nu++;
        occ_to_u[i] = *slot;
    }

    const lp_id *u_ids = lp_idmap_keys(umap);
    int16 *u_tiers = palloc(sizeof(int16) * (size_t)nu);
    bool *u_glue = palloc0(sizeof(bool) * (size_t)nu);
    for (int i = 0; i < nocc; i++) {
        u_tiers[occ_to_u[i]] = occ_tiers[i];
        if (is_glue[i]) u_glue[occ_to_u[i]] = true;
    }

    int *ng_pos = palloc(sizeof(int) * (size_t)(ng ? ng : 1));
    int ng_k = 0;
    for (int i = 0; i < nocc; i++) if (!is_glue[i]) ng_pos[ng_k++] = i;

    int npairs = 0;
    SalPair *pairs = palloc(sizeof(SalPair) * (size_t)(ng > 1 ? ng - 1 : 1));
    int *step_pair = palloc(sizeof(int) * (size_t)(ng > 1 ? ng - 1 : 1));
    for (int k = 0; k < ng - 1; k++) {
        int ua = occ_to_u[ng_pos[k]], ub = occ_to_u[ng_pos[k + 1]];
        if (ua == ub) { step_pair[k] = -1; continue; }
        int lo = ua < ub ? ua : ub, hi = ua < ub ? ub : ua;
        int found = -1;
        for (int j = 0; j < npairs; j++)
            if (pairs[j].ua == lo && pairs[j].ub == hi) { found = j; break; }
        if (found < 0) {
            found = npairs++;
            pairs[found] = (SalPair){ lo, hi, 0, false };
        }
        step_pair[k] = found;
    }
    if (ng > 1) {
        lp_id *cand_ids = palloc(sizeof(lp_id) * (size_t)(2 * (ng - 1)));
        int16 *cand_tiers = palloc(sizeof(int16) * (size_t)(2 * (ng - 1)));
        int *cand_step = palloc(sizeof(int) * (size_t)(2 * (ng - 1)));
        int ncand = 0;
        for (int k = 0; k < ng - 1; k++) {
            if (step_pair[k] < 0) continue;
            int pa = ng_pos[k], pb = ng_pos[k + 1];
            lp_id full_id;
            lp_id_compose(&occ[pa], (size_t)(pb - pa + 1), &full_id);
            cand_ids[ncand] = full_id;
            cand_step[ncand] = step_pair[k];
            ncand++;
            if (pb - pa > 1) {
                lp_id pair_id;
                lp_id two[2] = { occ[pa], occ[pb] };
                lp_id_compose(two, 2, &pair_id);
                cand_ids[ncand] = pair_id;
                cand_step[ncand] = step_pair[k];
                ncand++;
            }
        }
        if (ncand > 0) {
            lp_pg_lookup_entity_tiers(cand_ids, (size_t)ncand, cand_tiers);
            for (int c = 0; c < ncand; c++)
                if (cand_tiers[c] >= 0) pairs[cand_step[c]].stored = true;
        }
        pfree(cand_step); pfree(cand_tiers); pfree(cand_ids);
    }

    int64 *df = palloc0(sizeof(int64) * (size_t)nu);
    int64 *l_df = palloc0(sizeof(int64) * (size_t)nu);
    int *u_to_l = palloc(sizeof(int) * (size_t)nu);
    for (int u = 0; u < nu; u++) u_to_l[u] = -1;
    lp_id *l_ids = palloc(sizeof(lp_id) * (size_t)nu);
    lp_idmap *lmap = lp_idmap_sized(sizeof(int));
    int nl = 0;
    {
        lp_id *t1_ids = palloc(sizeof(lp_id) * (size_t)nu);
        int nt1 = 0;
        for (int u = 0; u < nu; u++) {
            if (!u_glue[u] && u_tiers[u] == 1) t1_ids[nt1++] = u_ids[u];
        }
        if (nt1 > 0) {
            SalLowerCtx lctx = { t0, umap, u_ids, u_to_l, lmap, l_ids, 0 };
            lp_pg_lookup_paths(t1_ids, (size_t)nt1, false, sal_t1_path_visit, &lctx);
            nl = lctx.nl;
        }
        pfree(t1_ids);
    }
    int64 total = 0;
    double *info_bits = palloc0(sizeof(double) * (size_t)nu);
    double *loss_c = palloc0(sizeof(double) * (size_t)nu);

    Oid phys_oid = lp_pg_relation("physicality");
    Relation phys_parent = table_open(phys_oid, AccessShareLock);
    total=lp_pg_member_counts(phys_oid,u_ids,nu,df,l_ids,nl,l_df,pairs,npairs);

    int64 *eff_df = palloc(sizeof(int64) * (size_t)nu);
    double *eff_info = palloc(sizeof(double) * (size_t)nu);
    for (int u = 0; u < nu; u++) {
        int64 ldf = (u_to_l[u] >= 0) ? l_df[u_to_l[u]] : 0;
        eff_df[u] = (ldf > df[u]) ? (df[u] + ldf) : df[u];
        if (total < eff_df[u]) total = eff_df[u];
    }
    for (int u = 0; u < nu; u++) {
        info_bits[u] = -log2((double)(df[u] + 1) / (double)(total + 1));
        eff_info[u] = -log2((double)(eff_df[u] + 1) / (double)(total + 1));
    }

    if (ng > 0 && (!scope || nscope > 0))
        lp_pg_salience_loss(phys_oid, u_ids, nu, u_glue, scope, nscope, loss_c);

    table_close(phys_parent, NoLock);

    /* Span lift (local span contraction & PMI) and normalized salience. */
    double mean_info = 0.0;
    if (ng > 0) {
        for (int k = 0; k < ng; k++) mean_info += eff_info[occ_to_u[ng_pos[k]]];
        mean_info /= (double)ng;
    }

    double *ng_lift_sum = palloc0(sizeof(double) * (size_t)(ng ? ng : 1));
    int *ng_lift_cnt = palloc0(sizeof(int) * (size_t)(ng ? ng : 1));
    double scale_denom = Max(16.0, 0.01 * (double)total);

    for (int k = 0; k < ng - 1; k++) {
        int pidx = step_pair[k];
        if (pidx < 0) continue;
        int ua = occ_to_u[ng_pos[k]], ub = occ_to_u[ng_pos[k + 1]];
        int64 co = pairs[pidx].co;
        double la = 0.0, lb = 0.0;
        if (co > 0 || pairs[pidx].stored) {
            double i_co = -log2((double)(co + 1) / (double)(total + 1));
            double pmi = eff_info[ua] + eff_info[ub] - i_co;
            double pmi_lift = pmi - log2(1.0 + (double)co / scale_denom);
            int64 min_df = Min(eff_df[ua], eff_df[ub]);
            double max_cond = (double)(co + 1) / (double)(min_df + 1);
            double base_lift = (max_cond < 0.5)
                ? log2(2.0 * max_cond)
                : (pmi_lift < 0.0 ? pmi_lift : pmi_lift * max_cond);
            if (pairs[pidx].stored) base_lift += 1.0;

            double sa = 1.0 / (double)(eff_df[ua] + 1), sb = 1.0 / (double)(eff_df[ub] + 1);
            double sh_a = sa / (sa + sb), sh_b = sb / (sa + sb);
            la = (base_lift >= 0.0 ? base_lift * sh_a : base_lift)
               + 0.5 * (eff_info[ua] - eff_info[ub]);
            lb = (base_lift >= 0.0 ? base_lift * sh_b : base_lift)
               + 0.5 * (eff_info[ub] - eff_info[ua]);
            if (base_lift < 0.0) {
                double cap_neg = 0.25 * base_lift;
                if (la > cap_neg) la = cap_neg;
                if (lb > cap_neg) lb = cap_neg;
            }
        }
        ng_lift_sum[k] += la; ng_lift_cnt[k]++;
        ng_lift_sum[k + 1] += lb; ng_lift_cnt[k + 1]++;
    }

    for (int i = 0; i < nocc; i++) {
        int u = occ_to_u[i];
        out[i].df = df[u];
        out[i].total = total;
        out[i].info_bits = info_bits[u];
        out[i].loss_contrast = loss_c[u];
        out[i].span_lift = is_glue[i] ? -1.0 : 0.0;
    }
    for (int k = 0; k < ng; k++) {
        int pos = ng_pos[k];
        int u = occ_to_u[pos];
        if (ng >= 2 && ng_lift_cnt[k] > 0) {
            double avg_nb = ng_lift_sum[k] / (double)ng_lift_cnt[k];
            out[pos].span_lift = 0.75 * avg_nb + 0.25 * (eff_info[u] - mean_info);
        } else {
            out[pos].span_lift = 0.0;
        }
    }

    double *raw = palloc0(sizeof(double) * (size_t)nocc);
    double raw_sum = 0.0;
    for (int i = 0; i < nocc; i++) {
        if (is_glue[i]) { out[i].salience = 0.0; continue; }
        int u = occ_to_u[i];
        double inv_df = 1.0 / sqrt((double)(eff_df[u] + 1));
        if (u_tiers[u] < 0 && df[u] == 0) inv_df *= 0.25;
        double clamped_lift = out[i].span_lift < -4.0 ? -4.0 : (out[i].span_lift > 4.0 ? 4.0 : out[i].span_lift);
        double lift_f = exp(0.25 * clamped_lift);
        double loss_f = 1.0 + (loss_c[u] > 0.0 ? loss_c[u] : 0.0);
        raw[i] = inv_df * lift_f * loss_f;
        raw_sum += raw[i];
    }
    if (raw_sum > 0.0) {
        for (int i = 0; i < nocc; i++) out[i].salience = raw[i] / raw_sum;
    }

    pfree(raw); pfree(ng_lift_cnt); pfree(ng_lift_sum);
    pfree(eff_info); pfree(eff_df);
    pfree(l_df); pfree(u_to_l); pfree(l_ids); lp_idmap_free(lmap);
    pfree(loss_c); pfree(info_bits); pfree(df);
    pfree(step_pair); pfree(pairs); pfree(ng_pos);
    pfree(u_glue); pfree(u_tiers);
    lp_idmap_free(umap);
    pfree(occ_to_u); pfree(is_glue); pfree(occ_tiers);
}

PG_FUNCTION_INFO_V1(laplace_salience);
Datum laplace_salience(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_salience", &td);
    if (PG_ARGISNULL(0)) PG_RETURN_NULL();
    int nocc = 0;
    lp_id *occ = ids_of(PG_GETARG_ARRAYTYPE_P(0), &nocc);
    if (nocc <= 0) { pfree(occ); PG_RETURN_NULL(); }

    lp_id *scope = NULL;
    int nscope = 0;
    if (PG_NARGS() > 1 && !PG_ARGISNULL(1))
        scope = ids_of(PG_GETARG_ARRAYTYPE_P(1), &nscope);

    PgSalience *sal = palloc(sizeof(PgSalience) * (size_t)nocc);
    lp_pg_salience(occ, nocc, scope, nscope, sal);

    for (int i = 0; i < nocc; i++) {
        Datum v[9] = {
            Int32GetDatum(i + 1),
            id_datum(&occ[i]),
            Int16GetDatum(sal[i].tier),
            Int64GetDatum(sal[i].df),
            Int64GetDatum(sal[i].total),
            Float8GetDatum(sal[i].info_bits),
            Float8GetDatum(sal[i].span_lift),
            Float8GetDatum(sal[i].loss_contrast),
            Float8GetDatum(sal[i].salience)
        };
        bool nl[9] = { false, false, false, false, false, false, false, false, false };
        set_put(fcinfo, ts, td, v, nl);
        pfree(DatumGetPointer(v[1]));
    }
    pfree(sal);
    if (scope) pfree(scope);
    pfree(occ);
    PG_RETURN_NULL();
}
