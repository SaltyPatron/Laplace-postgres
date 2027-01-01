/* Trajectory salience over physicality_paths GIN + LineStringZM
 * (lp_pg_salience, laplace_salience). */
#include "frontier_gin_internal.h"

/* Form and posting statistics feed salience. Outcome evidence uses
 * the same snapshot as the GIN membership counts. */
bool lp_pg_layout_id(const lp_tier0_record *t0,const lp_layout *flags,const lp_id *id)
{
    int64_t cp = lp_tier0_codepoint(t0, id);
    if (cp >= 0) return lp_is_separator_cp(flags, (uint32_t)cp);
    /* CRLF is one composite UAX segment. */
    static lp_id crlf;
    static bool ready;
    if (!ready) {
        lp_id pair[2];
        lp_id_codepoint('\r',pair);
        lp_id_codepoint('\n',pair+1);
        lp_id_compose(pair,2,&crlf);
        ready=true;
    }
    return lp_id_eq(id,&crlf);
}

static void project_loss(PgSalience *out, const PgLoss *measurements, int left, int right)
{
    if (left < 0 && right < 0) return;
    PgLoss value = measurements[left >= 0 ? left : right];
    if (left >= 0 && right >= 0 && left != right) {
        value.contrast = (value.contrast + measurements[right].contrast) / 2;
        value.present |= measurements[right].present;
    }
    out->loss_contrast = value.contrast;
    out->loss_present = value.present;
}

/* The occurrence reader can ask for local, ordered testimony. The key for
 * each adjacent window includes every separating vertex. Never use the
 * unordered intersection, compact pair or reverse window as its proof.
 * Repeated occurrences share lookups but retain their own neighborhoods. */
static void window_loss(Oid phys,const lp_id *ids,const int64 *df,const int *occ_to_u,
                        const int *pos,int ng,const lp_id *windows,const bool *verified,
                        const lp_id *occ,const int32 *sentences,const SalPair *pairs,const int *steps,
                        bool inline_windows,
                        const lp_id *scope,int ns,const lp_id *excluded,int ne,bool endpoints,
                        PgSalience *out)
{
    lp_idmap *keys=lp_idmap_new();
    int *edges=palloc_array(int,ng);
    for (int j=0;j<ng;j++) {
        CHECK_FOR_INTERRUPTS();
        edges[j]=j+1<ng && verified[j] ? (int)lp_idmap_put(keys,windows+j,NULL) : -1;
    }
    int nw=(int)lp_idmap_count(keys);
    int64 *counts=palloc0_array(int64,ng+nw);
    if (nw) lp_pg_member_counts(phys,lp_idmap_keys(keys),nw,counts,NULL,0,NULL,NULL,0);
    for (int j=0;j<ng;j++) if (edges[j]>=0 && !counts[edges[j]]) edges[j]=-1;
    /* A missing intermediate DAG node does not make its children
     * independent. Search the flat path for the identical ordered
     * interval. A zero co-posting count proves its absence. */
    int *flat=NULL;
    PgLoss *local=NULL;
    if (inline_windows) {
        flat=palloc_array(int,ng);
        PgLossSpan *spans=palloc_array(PgLossSpan,ng);
        lp_idmap *unique=lp_idmap_new();
        for (int j=0;j<ng;j++) {
            CHECK_FOR_INTERRUPTS();
            flat[j]=-1;
            if (j+1>=ng || edges[j]>=0 || sentences[pos[j]]!=sentences[pos[j+1]]) continue;
            if (j && edges[j-1]>=0 && edges[j+1]>=0) continue;
            int left=pos[j],right=pos[j+1];
            int a=occ_to_u[left],b=occ_to_u[right];
            if (!df[a] || !df[b] || (steps[j]>=0 && !pairs[steps[j]].co)) continue;
            bool fresh;
            int slot=(int)lp_idmap_put(unique,windows+j,&fresh);
            if (fresh) spans[slot]=(PgLossSpan){occ+left,right-left+1,df[a]<=df[b]?0:right-left};
            flat[j]=slot;
        }
        int ni=(int)lp_idmap_count(unique);
        lp_idmap_free(unique);
        if (ni) {
            local=palloc0_array(PgLoss,ni);
            lp_pg_loss_spans(phys,spans,ni,scope,ns,excluded,ne,endpoints,local);
        }
        elog(DEBUG1,"Laplace inline loss: %d distinct intervals",ni);
        pfree(spans);
    }
    int *single=palloc_array(int,ng);
    for (int j=0;j<ng;j++) {
        CHECK_FOR_INTERRUPTS();
        single[j]=-1;
        if (edges[j]>=0 || (j && edges[j-1]>=0)) continue;
        if (inline_windows &&
            ((j && sentences[pos[j-1]]==sentences[pos[j]]) ||
             (j+1<ng && sentences[pos[j]]==sentences[pos[j+1]]))) {
            int left=j ? flat[j-1] : -1, right=flat[j];
            project_loss(&out[pos[j]],local,left,right);
            continue;
        }
        int u=occ_to_u[pos[j]];
        if (df[u]>0) {
            single[j]=(int)lp_idmap_put(keys,ids+u,NULL);
            counts[single[j]]=df[u];
        }
    }
    int n=(int)lp_idmap_count(keys);
    if (n) {
        PgLoss *contrast=palloc0_array(PgLoss,n);
        lp_pg_salience_loss(phys,lp_idmap_keys(keys),n,counts,scope,ns,excluded,ne,endpoints,contrast);
        for (int j=0;j<ng;j++) {
            CHECK_FOR_INTERRUPTS();
            int left=j ? edges[j-1] : -1, right=edges[j];
            if (single[j]>=0) left=right=single[j];
            project_loss(&out[pos[j]],contrast,left,right);
        }
        pfree(contrast);
    }
    elog(DEBUG1,"Laplace local loss: %d exact windows, %d independent keys",nw,n-nw);
    if (flat) pfree(flat);
    if (local) pfree(local);
    pfree(single); pfree(counts); pfree(edges);
    lp_idmap_free(keys);
}

/* Count membership without detoasting paths. Loss evidence uses the same
 * snapshot and still inspects ordered arguments and outcomes on its hits. */

static void salience(const lp_id *occ, int nocc, const lp_id *scope, int nscope,
                     const lp_id *exclude, int nexclude, bool claim_endpoints,
                     const int32 *sentences, bool inline_windows, PgSalience *out)
{
    if (nocc <= 0 || !out) return;
    memset(out, 0, sizeof(PgSalience) * (size_t)nocc);

    const lp_tier0_record *t0 = lp_pg_tier0();
    const lp_layout *flags = lp_pg_flags();

    int16 *occ_tiers = palloc(sizeof(int16) * (size_t)nocc);
    lp_pg_lookup_entity_tiers(occ, (size_t)nocc, occ_tiers);
    bool *is_glue = palloc0(sizeof(bool) * (size_t)nocc);
    int *occ_to_u = palloc(sizeof(int) * (size_t)nocc);
    lp_idmap *umap = lp_idmap_sized(sizeof(int));
    int nu = 0, ng = 0;

    for (int i = 0; i < nocc; i++) {
        CHECK_FOR_INTERRUPTS();
        if (occ_tiers[i] < 0 && lp_tier0_codepoint(t0, &occ[i]) >= 0) occ_tiers[i] = 0;
        out[i].tier = occ_tiers[i];
        out[i].layout = is_glue[i] = lp_pg_layout_id(t0,flags,&occ[i]);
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
    bool *stored = palloc0_array(bool,ng > 1 ? ng - 1 : 1);
    /* The unordered posting intersection is shared by forward/reverse
     * spans. Each occurrence still has its own lift and stored-span probe. */
    lp_strmap *pair_ids = ng > 1 ? lp_strmap_sized(0) : NULL;
    for (int k = 0; k < ng - 1; k++) {
        CHECK_FOR_INTERRUPTS();
        int ua = occ_to_u[ng_pos[k]], ub = occ_to_u[ng_pos[k + 1]];
        if (ua == ub || (sentences && sentences[ng_pos[k]] != sentences[ng_pos[k + 1]])) {
            step_pair[k] = -1;
            continue;
        }
        int lo = ua < ub ? ua : ub, hi = ua < ub ? ub : ua;
        int key[] = {lo, hi};
        bool fresh;
        int found = (int)lp_strmap_put(pair_ids, key, sizeof(key), &fresh);
        if (fresh) pairs[npairs++] = (SalPair){lo, hi, 0};
        step_pair[k] = found;
    }
    if (pair_ids) lp_strmap_free(pair_ids);
    lp_id *windows=sentences && ng>1 ? palloc_array(lp_id,ng-1) : NULL;
    bool *verified=windows ? palloc0_array(bool,ng-1) : NULL;
    if (ng > 1) {
        lp_id *cand_ids = palloc(sizeof(lp_id) * (size_t)(2 * (ng - 1)));
        int16 *cand_tiers = palloc(sizeof(int16) * (size_t)(2 * (ng - 1)));
        int *cand_step = palloc(sizeof(int) * (size_t)(2 * (ng - 1)));
        int ncand = 0;
        for (int k = 0; k < ng - 1; k++) {
            CHECK_FOR_INTERRUPTS();
            if (step_pair[k] < 0 && !windows) continue;
            int pa = ng_pos[k], pb = ng_pos[k + 1];
            if (sentences && sentences[pa]!=sentences[pb]) continue;
            lp_id full_id;
            lp_id_compose(&occ[pa], (size_t)(pb - pa + 1), &full_id);
            cand_ids[ncand] = full_id;
            cand_step[ncand] = k;
            if (windows) windows[k]=full_id;
            ncand++;
            if (pb - pa > 1 && step_pair[k]>=0) {
                lp_id pair_id;
                lp_id two[2] = { occ[pa], occ[pb] };
                lp_id_compose(two, 2, &pair_id);
                cand_ids[ncand] = pair_id;
                cand_step[ncand] = ~k;
                ncand++;
            }
        }
        if (ncand > 0) {
            lp_pg_lookup_entity_tiers(cand_ids, (size_t)ncand, cand_tiers);
            for (int c=0;c<ncand;c++) {
                if (cand_tiers[c]<0) continue;
                int k=cand_step[c]>=0 ? cand_step[c] : ~cand_step[c];
                stored[k]=true;
                if (windows && cand_step[c]>=0) verified[k]=true;
            }
        }
        pfree(cand_step); pfree(cand_tiers); pfree(cand_ids);
    }

    int64 *df = palloc0(sizeof(int64) * (size_t)nu);
    int64 total = 0;
    double *info_bits = palloc0(sizeof(double) * (size_t)nu);
    PgLoss *loss_c = palloc0_array(PgLoss,nu);

    /* Layout has no posting obligation in the sequence reader. Its df
     * remains zero here, unlike the unfiltered laplace_salience_df view. */
    lp_id *ng_u_ids = palloc(sizeof(lp_id) * (size_t)(nu ? nu : 1));
    int *u_to_ng = palloc(sizeof(int) * (size_t)(nu ? nu : 1));
    int *ng_to_u = palloc(sizeof(int) * (size_t)(nu ? nu : 1));
    int n_ng_u = 0;
    for (int u = 0; u < nu; u++) {
        if (u_glue[u]) {
            u_to_ng[u] = -1;
        } else {
            u_to_ng[u] = n_ng_u;
            ng_to_u[n_ng_u] = u;
            ng_u_ids[n_ng_u++] = u_ids[u];
        }
    }
    int64 *ng_df = palloc0(sizeof(int64) * (size_t)(n_ng_u ? n_ng_u : 1));
    SalPair *ng_pairs = palloc(sizeof(SalPair) * (size_t)(npairs ? npairs : 1));
    for (int j = 0; j < npairs; j++) {
        ng_pairs[j] = (SalPair){ u_to_ng[pairs[j].ua], u_to_ng[pairs[j].ub], 0 };
    }

    Oid phys_oid = lp_pg_relation("physicality");
    Relation phys_parent = table_open(phys_oid, AccessShareLock);
    total = lp_pg_member_counts(phys_oid, ng_u_ids, n_ng_u, ng_df, NULL, 0, NULL, ng_pairs, npairs);
    int active = 0;
    for (int k = 0; k < n_ng_u; k++) {
        df[ng_to_u[k]] = ng_df[k];
        if (ng_df[k] > 0) active++;
    }
    for (int j = 0; j < npairs; j++) pairs[j].co = ng_pairs[j].co;
    pfree(ng_pairs); pfree(ng_df); pfree(ng_to_u); pfree(u_to_ng); pfree(ng_u_ids);

    int64 *eff_df = palloc(sizeof(int64) * (size_t)nu);
    double *eff_info = palloc(sizeof(double) * (size_t)nu);
    for (int u = 0; u < nu; u++) {
        eff_df[u] = df[u];
        if (total < eff_df[u]) total = eff_df[u];
    }
    for (int u = 0; u < nu; u++) {
        info_bits[u] = -log2((double)(df[u] + 1) / (double)(total + 1));
        eff_info[u] = info_bits[u];
    }

    /* Only zero visible members prove that no claim or marked parent
     * can contribute. A large observation count proves neither. */
    if (active && (!scope || nscope > 0)) {
        if (windows)
            window_loss(phys_oid,u_ids,df,occ_to_u,ng_pos,ng,windows,verified,
                        occ,sentences,pairs,step_pair,inline_windows,
                        scope,nscope,exclude,nexclude,claim_endpoints,out);
        else
            lp_pg_salience_loss(phys_oid, u_ids, nu, df, scope, nscope, exclude, nexclude, claim_endpoints, loss_c);
    }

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
        CHECK_FOR_INTERRUPTS();
        int pidx = step_pair[k];
        if (pidx < 0) continue;
        int ua = occ_to_u[ng_pos[k]], ub = occ_to_u[ng_pos[k + 1]];
        int64 co = pairs[pidx].co;
        double la = 0.0, lb = 0.0;
        if (co > 0 || stored[k]) {
            double i_co = -log2((double)(co + 1) / (double)(total + 1));
            double pmi = eff_info[ua] + eff_info[ub] - i_co;
            double pmi_lift = pmi - log2(1.0 + (double)co / scale_denom);
            int64 min_df = Min(eff_df[ua], eff_df[ub]);
            double max_cond = (double)(co + 1) / (double)(min_df + 1);
            double base_lift = (max_cond < 0.5)
                ? log2(2.0 * max_cond)
                : (pmi_lift < 0.0 ? pmi_lift : pmi_lift * max_cond);
            if (stored[k]) base_lift += 1.0;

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
        if (!windows) project_loss(out+i,loss_c,u,u);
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
        double loss_f = 1.0 + Max(0.0,out[i].loss_contrast);
        raw[i] = inv_df * lift_f * loss_f;
        raw_sum += raw[i];
    }
    if (raw_sum > 0.0) {
        for (int i = 0; i < nocc; i++) out[i].salience = raw[i] / raw_sum;
    }

    pfree(raw); pfree(ng_lift_cnt); pfree(ng_lift_sum);
    pfree(eff_info); pfree(eff_df);
    if (windows) { pfree(verified); pfree(windows); }
    pfree(loss_c); pfree(info_bits); pfree(df);
    pfree(stored); pfree(step_pair); pfree(pairs); pfree(ng_pos);
    pfree(u_glue); pfree(u_tiers);
    lp_idmap_free(umap);
    pfree(occ_to_u); pfree(is_glue); pfree(occ_tiers);
}

void lp_pg_salience(const lp_id *occ, int nocc, const lp_id *scope, int nscope, PgSalience *out)
{
    salience(occ, nocc, scope, nscope, NULL, 0, false, NULL, false, out);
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
    int nexclude = 0;
    lp_id *exclude = NULL;
    if (PG_NARGS() > 2) {
        if (PG_ARGISNULL(2))
            ereport(ERROR, (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
                            errmsg("prompt salience requires an explicit predicate set")));
        exclude = ids_of(PG_GETARG_ARRAYTYPE_P(2), &nexclude);
    }
    if (PG_NARGS()>3 && PG_ARGISNULL(3))
        ereport(ERROR,(errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),errmsg("prompt salience requires explicit claim positions")));
    int32 *sentences=NULL;
    /* The evidence projection supports independent keys and ordered
     * windows. Older prompt overloads still require supplied ordinals. */
    if (PG_NARGS()>4 && (td->natts==9 || !PG_ARGISNULL(4))) {
        ArrayType *a=PG_ARGISNULL(4) ? NULL : PG_GETARG_ARRAYTYPE_P(4);
        if (!a || ARR_NDIM(a)!=1 || ARR_DIMS(a)[0]!=nocc || ARR_HASNULL(a))
            ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                           errmsg("prompt salience requires one sentence ordinal per occurrence")));
        sentences=(int32 *)ARR_DATA_PTR(a);
        for (int i=1;i<nocc;i++) if (sentences[i]<sentences[i-1])
            ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                           errmsg("prompt sentence ordinals must be nondecreasing")));
    }
    if (PG_NARGS()>5 && PG_ARGISNULL(5))
        ereport(ERROR,(errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),errmsg("prompt salience requires an explicit inline window policy")));
    if (PG_NARGS()>5 && PG_GETARG_BOOL(5) && !sentences)
        ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),errmsg("inline windows require sentence ordinals")));
    salience(occ,nocc,scope,nscope,exclude,nexclude,PG_NARGS()>3 && PG_GETARG_BOOL(3),
             sentences,PG_NARGS()>5 && PG_GETARG_BOOL(5),sal);
    if (exclude) pfree(exclude);

    for (int i = 0; i < nocc; i++) {
        Datum v[10] = {
            Int32GetDatum(i + 1),
            id_datum(&occ[i]),
            Int16GetDatum(sal[i].tier),
            Int64GetDatum(sal[i].df),
            Int64GetDatum(sal[i].total),
            Float8GetDatum(sal[i].info_bits),
            Float8GetDatum(sal[i].span_lift),
            Float8GetDatum(sal[i].loss_contrast),
            Float8GetDatum(sal[i].salience),
            BoolGetDatum(sal[i].loss_present)
        };
        bool nl[10] = { false };
        set_put(fcinfo, ts, td, v, nl);
        pfree(DatumGetPointer(v[1]));
    }
    pfree(sal);
    if (scope) pfree(scope);
    pfree(occ);
    PG_RETURN_NULL();
}
