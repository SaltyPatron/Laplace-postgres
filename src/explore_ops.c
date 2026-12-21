/* Zero-SPI Native C explore graph, containers, 4D curves/neighbors, adjacency,
 * co-occurrence, matchup contrast, and governed relation band operators:
 *   - laplace_entity_mesh
 *   - laplace_entity_containers
 *   - laplace_entity_web
 *   - laplace_induced_edges
 *   - laplace_neighbors4d
 *   - laplace_compare_curves4d
 *   - laplace_matchup_contrast
 *   - laplace_relation_summary
 *   - laplace_entity_adjacency
 *   - laplace_entity_cooccurrence
 *   - laplace_relation_bands
 */
#include "pg_core.h"
#include "geo.h"
#include "catalog/pg_type.h"
#include "lib/stringinfo.h"
#include "utils/builtins.h"
#include <math.h>
#include <string.h>

static lp_id *exp_parse_bytea_ids(ArrayType *arr, int *out_n, const char *fn)
{
    return lp_pg_parse_bytea_ids(arr, out_n, fn, true, true);
}

static inline double exp_conf2(double rating, double dev, double vol)
{
    lp_rating r = { rating, dev, vol };
    return lp_confidence(&r, 2.0);
}

static inline double exp_conf0(double rating, double dev, double vol)
{
    lp_rating r = { rating, dev, vol };
    return lp_confidence(&r, 0.0);
}

/* ---------------------------------------------------------------- 1. laplace_entity_mesh */

typedef struct {
    const char *dir;
    lp_id peer, rel;
    double conf;
    int64 matches;
} MeshLink;

typedef lp_vec(MeshLink) MeshLinkVec;

/* Read the second logical occurrence, including an initial run. A relation
 * label and the endpoints do not require expanding the intervening path. */
static lp_id relation_label_id(lp_path path, lp_id member)
{
    if (lp_path_len(path) == 2) return member;
    return lp_path_id(path, lp_path_run(path, 0) > 1 ? 0 : 1);
}

typedef struct {
    const char *dir;
    bool outbound;
    lp_id id_member;
    MeshLinkVec *links;
} MeshClaimCtx;

static void mesh_claim_hit(const PgClaimHit *hit, void *ctx)
{
    MeshClaimCtx *c = (MeshClaimCtx *)ctx;
    if (!hit->path) return;
    Geo g = geo_of(hit->path);
    if (lp_path_len(g.p) < 2) return;
    MeshLink ml;
    ml.dir = c->dir;
    ml.peer = lp_path_id(g.p, c->outbound ? g.p.n - 1 : 0);
    ml.rel = relation_label_id(g.p, c->id_member);
    ml.conf = exp_conf2(hit->rating, hit->deviation, hit->volatility);
    ml.matches = hit->matches;
    lp_push(c->links, ml);
}

PG_FUNCTION_INFO_V1(laplace_entity_mesh);
Datum laplace_entity_mesh(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_entity_mesh", &td);
    if (PG_ARGISNULL(0)) PG_RETURN_NULL();

    bytea *ib = PG_GETARG_BYTEA_PP(0);
    if (VARSIZE_ANY_EXHDR(ib) != sizeof(lp_id))
        ereport(ERROR, (errcode(ERRCODE_INVALID_BINARY_REPRESENTATION),
                        errmsg("laplace_entity_mesh: id must be 16 bytes")));
    lp_id self_id;
    memcpy(self_id.b, VARDATA_ANY(ib), sizeof(lp_id));

    int32 out_lim = (PG_NARGS() > 1 && !PG_ARGISNULL(1)) ? PG_GETARG_INT32(1) : 32;
    int32 in_lim = (PG_NARGS() > 2 && !PG_ARGISNULL(2)) ? PG_GETARG_INT32(2) : 32;
    int32 max_text = (PG_NARGS() > 3 && !PG_ARGISNULL(3)) ? PG_GETARG_INT32(3) : 160;
    if (out_lim < 1) out_lim = 1;
    if (in_lim < 1) in_lim = 1;

    MemoryContext mctx = AllocSetContextCreate(CurrentMemoryContext, "laplace_entity_mesh", ALLOCSET_DEFAULT_SIZES);
    MeshLinkVec links = { 0 };
    lp_idmap *lmap = lp_idmap_sized(sizeof(PgLabelEntry));
    lp_idmap *meta_map = lp_idmap_sized(sizeof(PgEntityMeta));

    PG_TRY();
    {
        lp_id id_member = { { 0 } };
        lp_text_id(lp_pg_text_context(), "member", 6, &id_member);
        lp_mask claim_bits = lp_pg_kind_mask(LP_KIND_CLAIM);

        MeshClaimCtx out_ctx = { "up", true, id_member, &links };
        lp_pg_claims_each_direct(&self_id, 1, (int64)out_lim, claim_bits,
                                 NULL, 0, 1, NULL, 0, 0, NULL, 0, mesh_claim_hit, &out_ctx);
        MeshClaimCtx in_ctx = { "down", false, id_member, &links };
        lp_pg_claims_each_direct(&self_id, 1, (int64)in_lim, claim_bits,
                                 NULL, 0, 2, NULL, 0, 0, NULL, 0, mesh_claim_hit, &in_ctx);

        lp_idmap *req = lp_idmap_new();
        lp_idmap *ent_req = lp_idmap_new();
        lp_idmap_put(req, &self_id, NULL);
        lp_idmap_put(ent_req, &self_id, NULL);
        for (size_t i = 0; i < links.n; i++) {
            lp_idmap_put(req, &links.v[i].peer, NULL);
            lp_idmap_put(req, &links.v[i].rel, NULL);
            lp_idmap_put(ent_req, &links.v[i].peer, NULL);
        }
        lp_pg_realize_labels_map(lp_idmap_keys(req), lp_idmap_count(req), max_text, false, mctx, lmap);
        lp_pg_lookup_entity_meta(lp_idmap_keys(ent_req), lp_idmap_count(ent_req), meta_map);
        lp_idmap_free(ent_req);
        lp_idmap_free(req);

        /* Emit self row */
        {
            char shx[33];
            lp_id_hex(&self_id, shx);
            const PgLabelEntry *sl = (const PgLabelEntry *)lp_idmap_lookup(lmap, &self_id);
            const PgEntityMeta *sm = (const PgEntityMeta *)lp_idmap_lookup(meta_map, &self_id);
            PgEntityClass scls;
            lp_pg_classify_entity(&self_id, (sm && sm->present) ? (lp_mask)sm->mask : 0, 0, mctx, &scls);

            text *t_dir = cstring_to_text("self");
            bytea *b_id = bytes_datum(self_id.b, sizeof(lp_id));
            text *t_lbl = (sl && sl->text && sl->len > 0) ? cstring_to_text_with_len(sl->text, sl->len) : cstring_to_text_with_len(shx, 32);
            text *t_rel = cstring_to_text("");
            text *t_hub = scls.category ? cstring_to_text(scls.category) : NULL;

            Datum v[7] = {
                PointerGetDatum(t_dir), PointerGetDatum(b_id), PointerGetDatum(t_lbl),
                PointerGetDatum(t_rel), t_hub ? PointerGetDatum(t_hub) : (Datum)0,
                (Datum)0, Int64GetDatum(0)
            };
            bool nl[7] = { false, false, false, false, (t_hub == NULL), true, false };
            set_put(fcinfo, ts, td, v, nl);
            pfree(t_dir); pfree(b_id); pfree(t_lbl); pfree(t_rel);
            if (t_hub) pfree(t_hub);
        }

        /* Emit link rows */
        for (size_t i = 0; i < links.n; i++) {
            const MeshLink *ml = &links.v[i];
            char phx[33], rhx[33];
            lp_id_hex(&ml->peer, phx); lp_id_hex(&ml->rel, rhx);
            const PgLabelEntry *pl = (const PgLabelEntry *)lp_idmap_lookup(lmap, &ml->peer);
            const PgLabelEntry *rl = (const PgLabelEntry *)lp_idmap_lookup(lmap, &ml->rel);
            const PgEntityMeta *pm = (const PgEntityMeta *)lp_idmap_lookup(meta_map, &ml->peer);
            PgEntityClass pcls;
            lp_pg_classify_entity(&ml->peer, (pm && pm->present) ? (lp_mask)pm->mask : 0, 0, mctx, &pcls);

            text *t_dir = cstring_to_text(ml->dir);
            bytea *b_id = bytes_datum(ml->peer.b, sizeof(lp_id));
            text *t_lbl = (pl && pl->text && pl->len > 0) ? cstring_to_text_with_len(pl->text, pl->len) : cstring_to_text_with_len(phx, 32);
            text *t_rel = (rl && rl->text && rl->len > 0) ? cstring_to_text_with_len(rl->text, rl->len) : cstring_to_text_with_len(rhx, 32);
            text *t_hub = pcls.category ? cstring_to_text(pcls.category) : NULL;

            Datum v[7] = {
                PointerGetDatum(t_dir), PointerGetDatum(b_id), PointerGetDatum(t_lbl),
                PointerGetDatum(t_rel), t_hub ? PointerGetDatum(t_hub) : (Datum)0,
                Float8GetDatum(ml->conf), Int64GetDatum(ml->matches)
            };
            bool nl[7] = { false, false, false, false, (t_hub == NULL), false, false };
            set_put(fcinfo, ts, td, v, nl);
            pfree(t_dir); pfree(b_id); pfree(t_lbl); pfree(t_rel);
            if (t_hub) pfree(t_hub);
        }
    }
    PG_FINALLY();
    {
        lp_idmap_free(meta_map);
        lp_idmap_free(lmap);
        lp_vec_free(&links);
        MemoryContextDelete(mctx);
    }
    PG_END_TRY();
    PG_RETURN_NULL();
}

/* ---------------------------------------------------------------- 2. laplace_entity_containers */

typedef struct {
    lp_id entity;
    int16 tier;
    lp_mask pmask;
    int32 hops;
} ContItem;

static int cmp_cont_item(const void *a, const void *b)
{
    const ContItem *x = (const ContItem *)a, *y = (const ContItem *)b;
    if (x->hops != y->hops) return x->hops < y->hops ? -1 : 1;
    if (x->tier != y->tier) return x->tier < y->tier ? -1 : 1;
    return memcmp(x->entity.b, y->entity.b, sizeof(lp_id));
}

typedef lp_vec(ContItem) ContItemVec;
typedef lp_vec(lp_id) ExpIdVec;

typedef struct {
    lp_idmap *seen;
    ContItemVec *items;
    ExpIdVec *next;
    int32 cur_hop;
    int64 cap;
} ContWalkCtx;

static void cont_walk_visit(const lp_id *id, Datum path, Datum mask, void *ctx)
{
    (void)path;
    ContWalkCtx *c = (ContWalkCtx *)ctx;
    if ((int64)c->items->n >= c->cap) return;
    bool fresh = false;
    lp_idmap_put(c->seen, id, &fresh);
    if (!fresh) return;
    ContItem ci = { *id, 0, lp_pg_phys_mask_w0(mask), c->cur_hop };
    lp_push(c->items, ci);
    if (c->next) lp_push(c->next, *id);
}

typedef struct {
    lp_idmap *seen;
    ExpIdVec *next;
    int32 cap;
} AncWalkCtx;

static void anc_walk_visit(const lp_id *id, Datum path, Datum mask, void *ctx)
{
    (void)path; (void)mask;
    AncWalkCtx *c = (AncWalkCtx *)ctx;
    if ((int32)lp_idmap_count(c->seen) >= c->cap) return;
    bool fresh = false;
    lp_idmap_put(c->seen, id, &fresh);
    if (fresh) lp_push(c->next, *id);
}

PG_FUNCTION_INFO_V1(laplace_entity_containers);
Datum laplace_entity_containers(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_entity_containers", &td);
    if (PG_ARGISNULL(0)) PG_RETURN_NULL();

    bytea *ib = PG_GETARG_BYTEA_PP(0);
    if (VARSIZE_ANY_EXHDR(ib) != sizeof(lp_id))
        ereport(ERROR, (errcode(ERRCODE_INVALID_BINARY_REPRESENTATION),
                        errmsg("laplace_entity_containers: id must be 16 bytes")));
    lp_id seed;
    memcpy(seed.b, VARDATA_ANY(ib), sizeof(lp_id));

    int32 hops = (PG_NARGS() > 1 && !PG_ARGISNULL(1)) ? PG_GETARG_INT32(1) : 2;
    int32 lim = (PG_NARGS() > 2 && !PG_ARGISNULL(2)) ? PG_GETARG_INT32(2) : 32;
    int32 off = (PG_NARGS() > 3 && !PG_ARGISNULL(3)) ? PG_GETARG_INT32(3) : 0;
    int32 max_text = (PG_NARGS() > 4 && !PG_ARGISNULL(4)) ? PG_GETARG_INT32(4) : 160;
    if (hops < 1) hops = 1;
    if (lim < 1) lim = 1;
    if (off < 0) off = 0;

    MemoryContext cctx = AllocSetContextCreate(CurrentMemoryContext, "laplace_entity_containers", ALLOCSET_DEFAULT_SIZES);
    lp_idmap *seen = lp_idmap_new();
    ContItemVec items = { 0 };
    lp_idmap *meta_map = lp_idmap_sized(sizeof(PgEntityMeta));
    lp_idmap *lmap = lp_idmap_sized(sizeof(PgLabelEntry));
    lp_idmap *w_by_wit = lp_idmap_sized(sizeof(PgWitnessNameEntry));
    lp_idmap *w_by_rec = lp_idmap_sized(sizeof(PgWitnessNameEntry));

    PG_TRY();
    {
        int64 fetch_cap = (int64)off + (int64)lim + 64;
        if (fetch_cap < 128) fetch_cap = 128;

        lp_idmap_put(seen, &seed, NULL);
        ExpIdVec frontier = { 0 };
        lp_push(&frontier, seed);

        for (int32 h = 1; h <= hops && frontier.n > 0 && (int64)items.n < fetch_cap; h++) {
            CHECK_FOR_INTERRUPTS();
            ExpIdVec next = { 0 };
            ContWalkCtx wctx = { seen, &items, (h < hops) ? &next : NULL, h, fetch_cap };
            lp_pg_lookup_containers(frontier.v, frontier.n, true, false, cont_walk_visit, &wctx);
            lp_vec_free(&frontier);
            frontier = next;
        }
        lp_vec_free(&frontier);

        if (items.n > 0) {
            lp_id *iids = (lp_id *)palloc(sizeof(lp_id) * items.n);
            for (size_t i = 0; i < items.n; i++) iids[i] = items.v[i].entity;
            lp_pg_lookup_entity_meta(iids, items.n, meta_map);
            pfree(iids);

            for (size_t i = 0; i < items.n; i++) {
                const PgEntityMeta *em = (const PgEntityMeta *)lp_idmap_lookup(meta_map, &items.v[i].entity);
                if (em && em->present) items.v[i].tier = em->tier;
            }
            if (items.n > 1)
                lp_sort(items.v, items.n, sizeof(ContItem), cmp_cont_item);

            PgSalience sal = { 0 };
            lp_pg_salience_df(&seed, 1, &sal);
            int64 total_est = ((int64)items.n < fetch_cap && off == 0)
                            ? (int64)items.n
                            : (sal.df > (int64)items.n ? sal.df : (int64)items.n);

            size_t from = (size_t)off < items.n ? (size_t)off : items.n;
            size_t to = from + (size_t)lim < items.n ? from + (size_t)lim : items.n;
            if (to > from) {
                size_t npage = to - from;
                lp_id *pids = (lp_id *)palloc(sizeof(lp_id) * npage);
                for (size_t i = 0; i < npage; i++) pids[i] = items.v[from + i].entity;
                lp_pg_realize_labels_map(pids, npage, max_text, false, cctx, lmap);
                lp_pg_load_witness_names(cctx, w_by_wit, w_by_rec);
                pfree(pids);

                for (size_t i = from; i < to; i++) {
                    CHECK_FOR_INTERRUPTS();
                    const ContItem *ci = &items.v[i];
                    const PgEntityMeta *em = (const PgEntityMeta *)lp_idmap_lookup(meta_map, &ci->entity);
                    lp_mask emask = (em && em->present) ? (lp_mask)em->mask : 0;
                    PgEntityClass cls;
                    lp_pg_classify_entity(&ci->entity, emask, ci->pmask, cctx, &cls);

                    /* Resolve witness trunk attribution for this container (self or up to 4 hops above) */
                    lp_idmap *anc = lp_idmap_new();
                    lp_idmap_put(anc, &ci->entity, NULL);
                    ExpIdVec afr = { 0 };
                    lp_push(&afr, ci->entity);
                    for (int ah = 0; ah < 4 && afr.n > 0 && lp_idmap_count(anc) < 24; ah++) {
                        ExpIdVec anext = { 0 };
                        AncWalkCtx awc = { anc, &anext, 24 };
                        lp_pg_lookup_containers(afr.v, afr.n, false, false, anc_walk_visit, &awc);
                        lp_vec_free(&afr);
                        afr = anext;
                    }
                    lp_vec_free(&afr);

                    bool has_src = false;
                    lp_id best_src = { { 0 } };
                    const char *best_src_lbl = NULL;
                    int best_src_len = 0;
                    double best_trust = -1e9;

                    /* Direct witness/record match among ancestors */
                    for (size_t ai = 0; ai < lp_idmap_count(anc); ai++) {
                        const lp_id *aid = lp_idmap_key(anc, ai);
                        const PgWitnessNameEntry *wn = (const PgWitnessNameEntry *)lp_idmap_lookup(w_by_wit, aid);
                        if (!wn) wn = (const PgWitnessNameEntry *)lp_idmap_lookup(w_by_rec, aid);
                        if (wn && wn->trust > best_trust) {
                            has_src = true;
                            best_src = wn->witness;
                            best_src_lbl = wn->name;
                            best_src_len = wn->name_len;
                            best_trust = wn->trust;
                        }
                    }
                    if (!has_src) {
                        PgAttrRows att = { 0 };
                        lp_pg_read_attestation_rows(lp_idmap_keys(anc), (int)lp_idmap_count(anc), NULL, &att, NULL);
                        for (size_t ai = 0; ai < att.n; ai++) {
                            const PgWitnessNameEntry *wn = (const PgWitnessNameEntry *)lp_idmap_lookup(w_by_wit, &att.v[ai].trunk);
                            double tr = wn ? wn->trust : att.v[ai].trust;
                            if (!has_src || tr > best_trust) {
                                has_src = true;
                                best_src = att.v[ai].trunk;
                                if (wn && wn->name) {
                                    best_src_lbl = wn->name;
                                    best_src_len = wn->name_len;
                                }
                                best_trust = tr;
                            }
                        }
                        lp_vec_free(&att);
                    }
                    lp_idmap_free(anc);

                    char chx[33];
                    lp_id_hex(&ci->entity, chx);
                    const PgLabelEntry *le = (const PgLabelEntry *)lp_idmap_lookup(lmap, &ci->entity);
                    text *t_lbl = (le && le->text && le->len > 0)
                                ? cstring_to_text_with_len(le->text, le->len)
                                : cstring_to_text_with_len(chx, 32);
                    text *t_cat = cls.category ? cstring_to_text(cls.category) : NULL;
                    bytea *b_id = bytes_datum(ci->entity.b, sizeof(lp_id));
                    bytea *b_sid = has_src ? bytes_datum(best_src.b, sizeof(lp_id)) : NULL;
                    text *t_slbl = NULL;
                    if (has_src) {
                        if (best_src_lbl && best_src_len > 0) {
                            t_slbl = cstring_to_text_with_len(best_src_lbl, best_src_len);
                        } else {
                            char shx[33]; lp_id_hex(&best_src, shx);
                            t_slbl = cstring_to_text_with_len(shx, 32);
                        }
                    }

                    Datum v[8] = {
                        PointerGetDatum(b_id),
                        Int16GetDatum(ci->tier),
                        t_cat ? PointerGetDatum(t_cat) : (Datum)0,
                        Int32GetDatum(ci->hops),
                        PointerGetDatum(t_lbl),
                        Int64GetDatum(total_est),
                        b_sid ? PointerGetDatum(b_sid) : (Datum)0,
                        t_slbl ? PointerGetDatum(t_slbl) : (Datum)0
                    };
                    bool nl[8] = { false, false, (t_cat == NULL), false, false, false, (b_sid == NULL), (t_slbl == NULL) };
                    set_put(fcinfo, ts, td, v, nl);
                    pfree(b_id); pfree(t_lbl);
                    if (t_cat) pfree(t_cat);
                    if (b_sid) pfree(b_sid);
                    if (t_slbl) pfree(t_slbl);
                }
            }
        }
    }
    PG_FINALLY();
    {
        lp_idmap_free(w_by_rec);
        lp_idmap_free(w_by_wit);
        lp_idmap_free(lmap);
        lp_idmap_free(meta_map);
        lp_vec_free(&items);
        lp_idmap_free(seen);
        MemoryContextDelete(cctx);
    }
    PG_END_TRY();
    PG_RETURN_NULL();
}

/* ---------------------------------------------------------------- 3. laplace_entity_web & laplace_induced_edges */

typedef struct {
    int64 i;
    lp_id claim;
    size_t nparts;
    lp_id p0, p1, p_last;
    lp_rating r;
    int64 matches;
} WebClaim;

typedef struct {
    lp_vec(WebClaim) rows;
} WebClaimCollect;

static void web_claim_visit(const PgClaimHit *hit, void *ctx)
{
    WebClaimCollect *c = (WebClaimCollect *)ctx;
    if (!hit->path) return;
    Geo g = geo_of(hit->path);
    size_t plen = lp_path_len(g.p);
    if (plen < 2) return;
    WebClaim wc = { 0 };
    wc.i = hit->i;
    wc.claim = hit->entity;
    wc.nparts = plen;
    wc.r = (lp_rating){ hit->rating, hit->deviation, hit->volatility };
    wc.matches = hit->matches;

    if (plen <= 3) {
        lp_id part[4];
        if (lp_path_expand(g.p, part, 4) == plen) {
            wc.p0 = part[0];
            wc.p1 = (plen == 3) ? part[1] : part[0];
            wc.p_last = part[plen - 1];
        } else {
            return;
        }
    } else {
        /* Attested N-part trajectory (e.g. [P0..P_k..Pn] chess game or frame claim) */
        wc.p0 = lp_path_id(g.p, 0);
        wc.p_last = lp_path_id(g.p, g.p.n - 1);
    }
    lp_push(&c->rows, wc);
}

static int cmp_web_claim(const void *a, const void *b)
{
    const WebClaim *x = (const WebClaim *)a, *y = (const WebClaim *)b;
    if (x->i != y->i) return x->i < y->i ? -1 : 1;
    double a_conf=lp_confidence(&x->r,2.0), b_conf=lp_confidence(&y->r,2.0);
    if (a_conf != b_conf) return a_conf > b_conf ? -1 : 1;
    return memcmp(x->claim.b, y->claim.b, sizeof(lp_id));
}

typedef struct {
    lp_id from, rel;
    double rating, deviation, volatility;
    int64 matches;
    int64 df;
    bool is_bank_type;
} WebNodeInfo;

typedef struct {
    int64 df;
    bool is_bank_type;
} WebDfCache;

typedef struct {
    const lp_reached *at;
    const WebClaim *cl;
    lp_id target;
    lp_id rel;
} WebCandidate;

PG_FUNCTION_INFO_V1(laplace_entity_web);
Datum laplace_entity_web(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_entity_web", &td);
    if (PG_ARGISNULL(0)) PG_RETURN_NULL();

    bytea *sb = PG_GETARG_BYTEA_PP(0);
    if (VARSIZE_ANY_EXHDR(sb) != sizeof(lp_id))
        ereport(ERROR, (errcode(ERRCODE_INVALID_BINARY_REPRESENTATION),
                        errmsg("laplace_entity_web: seed must be 16 bytes")));
    lp_id seed;
    memcpy(seed.b, VARDATA_ANY(sb), sizeof(lp_id));

    int32 maxhops = (PG_NARGS() > 1 && !PG_ARGISNULL(1)) ? PG_GETARG_INT32(1) : 2;
    int64 fan = (PG_NARGS() > 2 && !PG_ARGISNULL(2)) ? (int64)PG_GETARG_INT32(2) : 16;
    int64 max_nodes = (PG_NARGS() > 3 && !PG_ARGISNULL(3)) ? (int64)PG_GETARG_INT32(3) : 128;
    if (maxhops < 0 || fan < 0 || max_nodes < 0 || maxhops > PG_INT16_MAX)
        ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                       errmsg("laplace_entity_web: invalid hops, fanout or node budget")));
    if (!maxhops || !fan || max_nodes <= 1) PG_RETURN_NULL();

    const lp_highway *hw = lp_pg_highway();
    lp_id id_member = { { 0 } }, id_traj = { { 0 } };
    lp_text_id(lp_pg_text_context(), "member", 6, &id_member);
    lp_text_id(lp_pg_text_context(), "trajectory", 10, &id_traj);
    const int64 total_df_budget = 262144;
    int64 df_spent = 0;
    int64 df_expand_cap = Max((int64)4096, total_df_budget / Max((int64)4, max_nodes / 4));

    lp_frontier *f = lp_frontier_new();
    lp_idmap *info = lp_idmap_sized(sizeof(WebNodeInfo));
    lp_idmap *df_cache = lp_idmap_sized(sizeof(WebDfCache));
    lp_id *closed = (lp_id *)palloc(sizeof(lp_id) * (Size)(max_nodes + 4));
    int64 nclosed = 0;

    PG_TRY();
    {
        lp_frontier_reach(f, &seed, NULL, NULL, 0, 0, 0);
        while (nclosed < max_nodes) {
            CHECK_FOR_INTERRUPTS();
            lp_reached batch[64];
            int nb = 0;
            const lp_reached *x;
            /* Only settle a node after relaxing every cheaper predecessor.
             * Closing a whole prefetch batch here consumes the node budget
             * with superseded paths before their descendants can compete. */
            if ((x = lp_frontier_next(f)) != NULL) {
                batch[nb++] = *x;
                closed[nclosed++] = x->id;
            }
            if (!nb) break;

            lp_id ids[64];
            int who[64], m = 0;
            for (int i = 0; i < nb; i++) {
                if ((int32)batch[i].hops < maxhops) {
                    if (batch[i].hops >= 1) {
                        const WebNodeInfo *ni = (const WebNodeInfo *)lp_idmap_lookup(info, &batch[i].id);
                        if (ni && (ni->is_bank_type || ni->df > df_expand_cap || df_spent + ni->df > total_df_budget)) continue;
                        if (ni) df_spent += ni->df;
                    }
                    ids[m] = batch[i].id;
                    who[m++] = i;
                }
            }
            if (!m) continue;

            WebClaimCollect col = { { 0 } };
            lp_pg_claims_each_direct(ids, m, fan * 2 + 4, UINT64_C(1),
                                     NULL, 0, 0, NULL, 0, 0, NULL, 0,
                                     web_claim_visit, &col);
            if (col.rows.n > 1)
                lp_sort(col.rows.v, col.rows.n, sizeof(WebClaim), cmp_web_claim);

            lp_vec(WebCandidate) cands = { 0 };
            lp_vec(lp_id) uncached = { 0 };
            lp_idmap *uncached_set = lp_idmap_new();
            int64 used[64] = { 0 };
            for (size_t j = 0; j < col.rows.n; j++) {
                const WebClaim *cl = &col.rows.v[j];
                int e = (int)cl->i - 1;
                if (e < 0 || e >= m || used[e] >= fan) continue;
                const lp_reached *at = &batch[who[e]];

                lp_id target, rel;
                if (cl->nparts == 3) {
                    lp_id part[3] = { cl->p0, cl->p1, cl->p_last };
                    int other = lp_tuple_other(part, 3, &at->id);
                    if (other < 0) continue;
                    target = part[other];
                    rel = cl->p1;
                } else if (cl->nparts == 2) {
                    if (lp_id_eq(&cl->p0, &at->id)) target = cl->p_last;
                    else if (lp_id_eq(&cl->p_last, &at->id)) target = cl->p0;
                    else continue;
                    rel = id_member;
                } else {
                    /* Attested N-part trajectory holding at->id (e.g. played chess game [P0..P_k..Pn]) */
                    target = cl->claim;
                    rel = id_traj;
                }

                if (lp_id_eq(&target, &at->id)) continue;
                const lp_reached *prev = lp_frontier_find(f, &target);
                if (prev && prev->closed && prev->cost <= at->cost) continue;

                used[e]++;
                WebCandidate cand = { at, cl, target, rel };
                lp_push(&cands, cand);
                if (!lp_idmap_lookup(df_cache, &target)) {
                    bool fresh = false;
                    lp_idmap_put(uncached_set, &target, &fresh);
                    if (fresh) lp_push(&uncached, target);
                }
            }
            lp_idmap_free(uncached_set);

            if (uncached.n > 0) {
                PgSalience *sal = (PgSalience *)palloc0(sizeof(PgSalience) * uncached.n);
                lp_pg_salience_df(uncached.v, (int)uncached.n, sal);
                for (size_t k = 0; k < uncached.n; k++) {
                    int32_t bit = -1;
                    WebDfCache *dc = (WebDfCache *)lp_idmap_get(df_cache, &uncached.v[k], NULL);
                    dc->df = sal[k].df;
                    dc->is_bank_type = (hw != NULL && lp_highway_bank_of(hw, &uncached.v[k], &bit) != NULL);
                }
                pfree(sal);
            }
            lp_vec_free(&uncached);

            for (size_t k = 0; k < cands.n; k++) {
                const WebCandidate *cand = &cands.v[k];
                const WebDfCache *dc = (const WebDfCache *)lp_idmap_lookup(df_cache, &cand->target);
                int64 target_df = dc ? dc->df : 0;
                bool is_bank = dc ? dc->is_bank_type : false;
                double step_bits = log2((double)(target_df + 2));
                double cost = cand->at->cost + lp_cost(&cand->cl->r, 400.0, 0.25) + step_bits;
                if (lp_frontier_reach(f, &cand->target, &cand->at->id, &cand->cl->claim, cost, 0, cand->at->hops + 1)) {
                    WebNodeInfo *ni = (WebNodeInfo *)lp_idmap_get(info, &cand->target, NULL);
                    ni->from = cand->at->id;
                    ni->rel = cand->rel;
                    ni->rating = cand->cl->r.rating;
                    ni->deviation = cand->cl->r.deviation;
                    ni->volatility = cand->cl->r.volatility;
                    ni->matches = cand->cl->matches > 0 ? cand->cl->matches : 1;
                    ni->df = target_df;
                    ni->is_bank_type = is_bank;
                }
            }
            lp_vec_free(&cands);
            lp_vec_free(&col.rows);
        }

        for (int64 c = 0; c < nclosed; c++) {
            const lp_reached *r = lp_frontier_find(f, &closed[c]);
            if (!r || r->hops == 0) continue;
            const WebNodeInfo *ni = (const WebNodeInfo *)lp_idmap_lookup(info, &r->id);
            if (!ni) continue;

            bytea *b_src = bytes_datum(ni->from.b, sizeof(lp_id));
            bytea *b_typ = bytes_datum(ni->rel.b, sizeof(lp_id));
            bytea *b_obj = bytes_datum(r->id.b, sizeof(lp_id));
            double conf = exp_conf2(ni->rating, ni->deviation, ni->volatility);
            double cw = exp_conf0(ni->rating, ni->deviation, ni->volatility);
            bool refuted = (lp_claim_verdict(ni->rating, ni->deviation, (uint64_t)Max(ni->matches, (int64)1)) == LP_VERDICT_REFUTED);

            Datum v[8] = {
                PointerGetDatum(b_src),
                PointerGetDatum(b_typ),
                PointerGetDatum(b_obj),
                Int16GetDatum((int16)r->hops),
                Float8GetDatum(conf),
                Int64GetDatum(ni->matches),
                Float8GetDatum(cw),
                BoolGetDatum(refuted)
            };
            bool nl[8] = { false };
            set_put(fcinfo, ts, td, v, nl);
            pfree(b_src); pfree(b_typ); pfree(b_obj);
        }
    }
    PG_FINALLY();
    {
        lp_idmap_free(df_cache);
        lp_idmap_free(info);
        lp_frontier_free(f);
        pfree(closed);
    }
    PG_END_TRY();
    PG_RETURN_NULL();
}

typedef struct {
    lp_idmap *node_set;
    lp_id id_member;
    lp_idmap *seen_claims;
    Tuplestorestate *ts;
    TupleDesc td;
    FunctionCallInfo fcinfo;
} InducedCtx;

static void induced_claim_hit(const PgClaimHit *hit, void *ctx)
{
    InducedCtx *c = (InducedCtx *)ctx;
    if (!hit->path) return;
    bool fresh = false;
    lp_idmap_put(c->seen_claims, &hit->entity, &fresh);
    if (!fresh) return;

    Geo g = geo_of(hit->path);
    lp_claim_parts claim;
    if (!lp_claim_decode(g.p, &claim)) return;
    if (lp_idmap_find(c->node_set, &claim.subj) < 0 || lp_idmap_find(c->node_set, &claim.obj) < 0)
        return;

    lp_id rel = claim.has_relation ? claim.rel : c->id_member;
    bytea *b_src = bytes_datum(claim.subj.b, sizeof(lp_id));
    bytea *b_typ = bytes_datum(rel.b, sizeof(lp_id));
    bytea *b_obj = bytes_datum(claim.obj.b, sizeof(lp_id));

    Datum v[10] = {
        PointerGetDatum(b_src),
        PointerGetDatum(b_typ),
        PointerGetDatum(b_obj),
        Float8GetDatum(hit->rating),
        Float8GetDatum(hit->deviation),
        Float8GetDatum(hit->volatility),
        Float8GetDatum(exp_conf2(hit->rating, hit->deviation, hit->volatility)),
        Int64GetDatum(hit->matches),
        Float8GetDatum(exp_conf0(hit->rating, hit->deviation, hit->volatility)),
        BoolGetDatum(lp_claim_verdict(hit->rating, hit->deviation, (uint64_t)Max(hit->matches, (int64)1)) == LP_VERDICT_REFUTED)
    };
    bool nl[10] = { false };
    set_put(c->fcinfo, c->ts, c->td, v, nl);
    pfree(b_src); pfree(b_typ); pfree(b_obj);
}

PG_FUNCTION_INFO_V1(laplace_induced_edges);
Datum laplace_induced_edges(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_induced_edges", &td);
    if (PG_ARGISNULL(0)) PG_RETURN_NULL();

    int n = 0;
    lp_id *nodes = exp_parse_bytea_ids(PG_GETARG_ARRAYTYPE_P(0), &n, "laplace_induced_edges");
    if (n <= 0) { pfree(nodes); PG_RETURN_NULL(); }
    int32 fan = (PG_NARGS() > 1 && !PG_ARGISNULL(1)) ? PG_GETARG_INT32(1) : 32;
    if (fan < 0) ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                                       errmsg("laplace_induced_edges: fanout cannot be negative")));
    if (!fan) { pfree(nodes); PG_RETURN_NULL(); }

    lp_idmap *nset = lp_idmap_new();
    lp_idmap *seen = lp_idmap_new();
    PG_TRY();
    {
        for (int i = 0; i < n; i++) lp_idmap_put(nset, &nodes[i], NULL);
        lp_id id_mem = { { 0 } };
        lp_text_id(lp_pg_text_context(), "member", 6, &id_mem);
        InducedCtx ic = { nset, id_mem, seen, ts, td, fcinfo };
        lp_pg_claims_each_direct(lp_idmap_keys(nset), (int)lp_idmap_count(nset),
                                 (int64)fan, lp_pg_kind_mask(LP_KIND_CLAIM),
                                 NULL, 0, 1, NULL, 0, 0,
                                 lp_idmap_keys(nset), (int)lp_idmap_count(nset),
                                 induced_claim_hit, &ic);
    }
    PG_FINALLY();
    {
        lp_idmap_free(seen);
        lp_idmap_free(nset);
        pfree(nodes);
    }
    PG_END_TRY();
    PG_RETURN_NULL();
}

/* ---------------------------------------------------------------- 4. 4D Curves & Neighbors */

typedef struct {
    lp_id *children;
    size_t n;
} ExpCurvePath;

typedef struct {
    lp_idmap *pmap;
    lp_idmap *child_set;
    MemoryContext ctx;
} ExpCurvePathCtx;

static void exp_curve_path_visit(const lp_id *id, Datum path, Datum mask, void *ctx)
{
    (void)mask;
    ExpCurvePathCtx *c = (ExpCurvePathCtx *)ctx;
    if (!path) return;
    Geo g = geo_of(path);
    size_t count = lp_path_len(g.p);
    if (!count) return;
    if (count > MaxAllocSize / (sizeof(double) * 4))
        ereport(ERROR, (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
                        errmsg("Curve exceeds PostgreSQL's allocation limit")));
    ExpCurvePath *ep = (ExpCurvePath *)lp_idmap_get(c->pmap, id, NULL);
    ep->children = MemoryContextAlloc(c->ctx, sizeof(lp_id) * count);
    ep->n = lp_path_expand(g.p, ep->children, count);
    for (size_t i = 0; i < g.p.n; i++) {
        lp_id child = lp_path_id(g.p, i);
        lp_idmap_put(c->child_set, &child, NULL);
    }
}

static size_t build_real_curve4d(const lp_id *entity, lp_idmap *pmap, lp_idmap *cmap,
                                 MemoryContext ctx, double **out_pts)
{
    const ExpCurvePath *ep = lp_idmap_lookup(pmap, entity);
    size_t count = ep ? ep->n : 1;
    double *pts = MemoryContextAlloc(ctx, sizeof(double) * 4 * count);
    if (!lp_pg_curve_points(cmap, ep ? ep->children : entity, count, pts)) {
        pfree(pts);
        *out_pts = NULL;
        return 0;
    }
    *out_pts = pts;
    return count;
}

PG_FUNCTION_INFO_V1(laplace_neighbors4d);
Datum laplace_neighbors4d(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_neighbors4d", &td);

    bool has_anchor_id = !PG_ARGISNULL(0);
    lp_id anchor_id = { { 0 } };
    if (has_anchor_id) {
        bytea *ab = PG_GETARG_BYTEA_PP(0);
        if (VARSIZE_ANY_EXHDR(ab) != sizeof(lp_id))
            ereport(ERROR, (errcode(ERRCODE_INVALID_BINARY_REPRESENTATION),
                            errmsg("laplace_neighbors4d: anchor_id must be 16 bytes")));
        memcpy(anchor_id.b, VARDATA_ANY(ab), sizeof(lp_id));
    }

    double query_pt[4] = { 0 };
    bool has_explicit_pt = (!PG_ARGISNULL(1) && !PG_ARGISNULL(2) && !PG_ARGISNULL(3) && !PG_ARGISNULL(4));
    if (has_explicit_pt) {
        query_pt[0] = PG_GETARG_FLOAT8(1);
        query_pt[1] = PG_GETARG_FLOAT8(2);
        query_pt[2] = PG_GETARG_FLOAT8(3);
        query_pt[3] = PG_GETARG_FLOAT8(4);
    }

    double *explicit_traj = NULL;
    size_t n_explicit_traj = 0;
    if (PG_NARGS() > 5 && !PG_ARGISNULL(5)) {
        ArrayType *ta = PG_GETARG_ARRAYTYPE_P(5);
        Datum *elems = NULL; bool *nulls = NULL; int nt = 0;
        deconstruct_array(ta, FLOAT8OID, sizeof(float8), FLOAT8PASSBYVAL, TYPALIGN_DOUBLE, &elems, &nulls, &nt);
        if (nt >= 4 && (nt % 4) == 0) {
            n_explicit_traj = (size_t)(nt / 4);
            explicit_traj = (double *)palloc(sizeof(double) * (Size)nt);
            for (int i = 0; i < nt; i++)
                explicit_traj[i] = nulls[i] ? 0.0 : DatumGetFloat8(elems[i]);
        }
        if (elems) pfree(elems);
        if (nulls) pfree(nulls);
    }

    int32 geo_k = (PG_NARGS() > 6 && !PG_ARGISNULL(6)) ? PG_GETARG_INT32(6) : 16;
    int32 frechet_k = (PG_NARGS() > 7 && !PG_ARGISNULL(7)) ? PG_GETARG_INT32(7) : 16;
    double frechet_max = (PG_NARGS() > 8 && !PG_ARGISNULL(8)) ? PG_GETARG_FLOAT8(8) : 1e9;
    int32 max_text = (PG_NARGS() > 9 && !PG_ARGISNULL(9)) ? PG_GETARG_INT32(9) : 160;
    if (geo_k < 1) geo_k = 1;
    if (geo_k > 256) geo_k = 256;
    if (frechet_k < 0) frechet_k = 0;

    MemoryContext nctx = AllocSetContextCreate(CurrentMemoryContext, "laplace_neighbors4d", ALLOCSET_DEFAULT_SIZES);
    lp_idmap *pmap = lp_idmap_sized(sizeof(ExpCurvePath));
    lp_idmap *cmap = lp_idmap_sized(sizeof(PgCoord4));
    lp_idmap *lmap = lp_idmap_sized(sizeof(PgLabelEntry));

    PG_TRY();
    {
        if (has_anchor_id && !has_explicit_pt) {
            lp_idmap_put(cmap, &anchor_id, NULL);
            lp_pg_coords_load(cmap);
            const PgCoord4 *ac = lp_idmap_lookup(cmap, &anchor_id);
            if (ac && ac->has) {
                memcpy(query_pt, ac->x, sizeof(query_pt));
                has_explicit_pt = true;
            }
        }

        if (has_explicit_pt) {
            PgKnnHit *hits = (PgKnnHit *)MemoryContextAllocZero(nctx, sizeof(PgKnnHit) * (Size)geo_k);
            int nhits = lp_pg_knn4d(query_pt, geo_k, false, 0, false, 0,
                                    has_anchor_id ? &anchor_id : NULL, hits, nctx);
            if (nhits > 0) {
                lp_vec(lp_id) curve_ents = { 0 };
                if (has_anchor_id && !explicit_traj) {
                    lp_push(&curve_ents, anchor_id);
                    lp_idmap_put(cmap, &anchor_id, NULL);
                }
                int fcap = frechet_k < nhits ? frechet_k : nhits;
                for (int i = 0; i < nhits; i++) {
                    lp_idmap_put(cmap, &hits[i].id, NULL);
                    if (i < fcap) lp_push(&curve_ents, hits[i].id);
                }

                if (curve_ents.n > 0) {
                    ExpCurvePathCtx epc = { pmap, cmap, nctx };
                    lp_pg_lookup_paths(curve_ents.v, curve_ents.n, false, exp_curve_path_visit, &epc);
                }
                lp_vec_free(&curve_ents);

                if (lp_idmap_count(cmap) > 0)
                    lp_pg_coords_load(cmap);

                lp_id *hids = (lp_id *)palloc(sizeof(lp_id) * (Size)nhits);
                for (int i = 0; i < nhits; i++) hids[i] = hits[i].id;
                lp_pg_realize_labels_map(hids, (size_t)nhits, max_text, false, nctx, lmap);
                pfree(hids);

                double *src_curve = explicit_traj;
                size_t n_src_curve = n_explicit_traj;
                if (!src_curve && has_anchor_id)
                    n_src_curve = build_real_curve4d(&anchor_id, pmap, cmap, nctx, &src_curve);

                for (int i = 0; i < nhits; i++) {
                    double hx = 0, hy = 0, hz = 0, hm = 0;
                    if (hits[i].coord) {
                        Geo g = geo_of(hits[i].coord);
                        if (g.p.n >= 1) {
                            double pts[4]; memcpy(pts, g.p.v, sizeof(pts));
                            hx = pts[0]; hy = pts[1]; hz = pts[2]; hm = pts[3];
                        }
                    } else {
                        const PgCoord4 *ec = (const PgCoord4 *)lp_idmap_lookup(cmap, &hits[i].id);
                        if (ec && ec->has) { hx = ec->x[0]; hy = ec->x[1]; hz = ec->x[2]; hm = ec->x[3]; }
                    }
                    double rad = sqrt(hx * hx + hy * hy + hz * hz + hm * hm);

                    bool has_fr = false;
                    double fr_val = 0.0;
                    if (src_curve && n_src_curve > 0 && i < fcap) {
                        double * nb_curve = NULL;
                        size_t n_nb_curve = build_real_curve4d(&hits[i].id, pmap, cmap, nctx, &nb_curve);
                        if (nb_curve && n_nb_curve > 0) {
                            fr_val = lp_frechet4(src_curve, n_src_curve, nb_curve, n_nb_curve);
                            has_fr = true;
                        }
                    }
                    if (has_fr && fr_val > frechet_max) continue;

                    const char *axis_s = (explicit_traj && has_fr) ? "shape" : "geodesic";
                    text *t_axis = cstring_to_text(axis_s);
                    bytea *b_id = bytes_datum(hits[i].id.b, sizeof(lp_id));
                    const PgLabelEntry *le = (const PgLabelEntry *)lp_idmap_lookup(lmap, &hits[i].id);
                    text *t_lbl = (le && !le->is_hex && le->text && le->len > 0)
                                ? cstring_to_text_with_len(le->text, le->len) : NULL;

                    Datum v[11] = {
                        PointerGetDatum(t_axis),
                        PointerGetDatum(b_id),
                        t_lbl ? PointerGetDatum(t_lbl) : (Datum)0,
                        Int16GetDatum(hits[i].tier),
                        Float8GetDatum(hits[i].distance),
                        has_fr ? Float8GetDatum(fr_val) : (Datum)0,
                        Float8GetDatum(hx),
                        Float8GetDatum(hy),
                        Float8GetDatum(hz),
                        Float8GetDatum(hm),
                        Float8GetDatum(rad)
                    };
                    bool nl[11] = { false, false, (t_lbl == NULL), false, false, !has_fr, false, false, false, false, false };
                    set_put(fcinfo, ts, td, v, nl);
                    pfree(t_axis); pfree(b_id);
                    if (t_lbl) pfree(t_lbl);
                }
            }
        }
    }
    PG_FINALLY();
    {
        lp_idmap_free(lmap);
        lp_idmap_free(cmap);
        lp_idmap_free(pmap);
        MemoryContextDelete(nctx);
        if (explicit_traj) pfree(explicit_traj);
    }
    PG_END_TRY();
    PG_RETURN_NULL();
}

PG_FUNCTION_INFO_V1(laplace_compare_curves4d);
Datum laplace_compare_curves4d(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_compare_curves4d", &td);
    if (PG_ARGISNULL(0) || PG_ARGISNULL(1)) PG_RETURN_NULL();
    bool labeled=PG_NARGS()>2;
    if (td->natts!=(labeled ? 11 : 9))
        ereport(ERROR,(errmsg("curve result does not match its input signature")));
    int32 max_text=labeled && !PG_ARGISNULL(2) ? PG_GETARG_INT32(2) : 0;
    if (max_text<0)
        ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),errmsg("max_text must be nonnegative")));

    bytea *xb = PG_GETARG_BYTEA_PP(0), *yb = PG_GETARG_BYTEA_PP(1);
    if (VARSIZE_ANY_EXHDR(xb) != sizeof(lp_id) || VARSIZE_ANY_EXHDR(yb) != sizeof(lp_id))
        ereport(ERROR, (errcode(ERRCODE_INVALID_BINARY_REPRESENTATION),
                        errmsg("laplace_compare_curves4d: x_id and y_id must be 16 bytes")));
    lp_id pair[2];
    memcpy(pair[0].b, VARDATA_ANY(xb), sizeof(lp_id));
    memcpy(pair[1].b, VARDATA_ANY(yb), sizeof(lp_id));

    MemoryContext cctx = AllocSetContextCreate(CurrentMemoryContext, "laplace_compare_curves4d", ALLOCSET_DEFAULT_SIZES);
    lp_idmap *pmap = lp_idmap_sized(sizeof(ExpCurvePath));
    lp_idmap *cmap = lp_idmap_sized(sizeof(PgCoord4));
    lp_idmap *labels=labeled ? lp_idmap_sized(sizeof(PgLabelEntry)) : NULL;
    lp_idmap *selected=labeled ? lp_idmap_new() : NULL;

    PG_TRY();
    {
        lp_idmap_put(cmap, &pair[0], NULL);
        lp_idmap_put(cmap, &pair[1], NULL);
        ExpCurvePathCtx epc = { pmap, cmap, cctx };
        lp_pg_lookup_paths(pair, 2, false, exp_curve_path_visit, &epc);
        lp_pg_coords_load(cmap);

        double *ca = NULL, *cb = NULL;
        size_t na = build_real_curve4d(&pair[0], pmap, cmap, cctx, &ca);
        size_t nb = build_real_curve4d(&pair[1], pmap, cmap, cctx, &cb);
        bool both = (na > 0 && nb > 0);
        double fr = both ? lp_frechet4(ca, na, cb, nb) : 0.0;
        double dtw = both ? lp_dtw4(ca, na, cb, nb, NULL) : 0.0;
        double hd = both ? lp_hausdorff4(ca, na, cb, nb) : 0.0;

        const lp_id *children[2];
        for (int s=0;s<2;s++) {
            const ExpCurvePath *path=lp_idmap_lookup(pmap,pair+s);
            children[s]=path ? path->children : pair+s;
            if (labeled)
                for (size_t i=0;i<(s ? nb : na);i++) lp_idmap_put(selected,children[s]+i,NULL);
        }
        if (labeled && lp_idmap_count(selected))
            lp_pg_realize_labels_map(lp_idmap_keys(selected),lp_idmap_count(selected),max_text,false,cctx,labels);
        for (int s = 0; s < 2; s++) {
            const double *pts = (s == 0) ? ca : cb;
            size_t npts = (s == 0) ? na : nb;
            for (size_t i = 0; i < npts; i++) {
                Datum v[11] = {
                    Int32GetDatum(s + 1),
                    Int32GetDatum((int32)(i + 1)),
                    Float8GetDatum(pts[i * 4 + 0]),
                    Float8GetDatum(pts[i * 4 + 1]),
                    Float8GetDatum(pts[i * 4 + 2]),
                    Float8GetDatum(pts[i * 4 + 3]),
                    both ? Float8GetDatum(fr) : (Datum)0,
                    both ? Float8GetDatum(dtw) : (Datum)0,
                    both ? Float8GetDatum(hd) : (Datum)0
                };
                bool nl[11] = { false, false, false, false, false, false, !both, !both, !both, true, true };
                if (labeled) {
                    const lp_id *child=children[s]+i;
                    const PgLabelEntry *label=lp_idmap_lookup(labels,child);
                    v[9]=PointerGetDatum(bytes_datum(child->b,sizeof(lp_id)));
                    nl[9]=false;
                    if (label && label->text) {
                        v[10]=PointerGetDatum(cstring_to_text_with_len(label->text,label->len));
                        nl[10]=false;
                    }
                }
                set_put(fcinfo, ts, td, v, nl);
                if (!nl[9]) pfree(DatumGetPointer(v[9]));
                if (!nl[10]) pfree(DatumGetPointer(v[10]));
            }
        }
    }
    PG_FINALLY();
    {
        if (labels) lp_idmap_free(labels);
        if (selected) lp_idmap_free(selected);
        lp_idmap_free(cmap);
        lp_idmap_free(pmap);
        MemoryContextDelete(cctx);
    }
    PG_END_TRY();
    PG_RETURN_NULL();
}

/* ---------------------------------------------------------------- 5. Matchup Contrast & Relation Summary */

typedef struct {
    lp_id rel, obj;
    uint8 side_mask; /* 1 = x, 2 = y, 3 = both */
    double conf;
} ContrastItem;

static int cmp_contrast_item(const void *a, const void *b)
{
    const ContrastItem *x = (const ContrastItem *)a, *y = (const ContrastItem *)b;
    int rx = (x->side_mask == 3) ? 1 : 0;
    int ry = (y->side_mask == 3) ? 1 : 0;
    if (rx != ry) return rx > ry ? -1 : 1;
    if (x->conf != y->conf) return x->conf > y->conf ? -1 : 1;
    int c = memcmp(x->rel.b, y->rel.b, sizeof(lp_id));
    return c ? c : memcmp(x->obj.b, y->obj.b, sizeof(lp_id));
}

typedef lp_vec(ContrastItem) ContrastItemVec;

typedef struct {
    lp_id id_member;
    lp_strmap *by_key;
    ContrastItemVec *items;
} ContrastCollect;

static void contrast_claim_hit(const PgClaimHit *hit, void *ctx)
{
    ContrastCollect *c = (ContrastCollect *)ctx;
    if (!hit->path || (hit->i != 1 && hit->i != 2)) return;
    Geo g = geo_of(hit->path);
    lp_claim_parts claim;
    if (!lp_claim_decode(g.p, &claim)) return;

    lp_id rel = claim.has_relation ? claim.rel : c->id_member;
    lp_id obj = claim.obj;
    uint8 key[32];
    memcpy(key, rel.b, 16);
    memcpy(key + 16, obj.b, 16);

    bool fresh = false;
    size_t slot = lp_strmap_put(c->by_key, key, sizeof(key), &fresh);
    double conf = exp_conf2(hit->rating, hit->deviation, hit->volatility);
    uint8 sm = (hit->i == 1) ? 1u : 2u;

    if (fresh) {
        *(size_t *)lp_strmap_at(c->by_key, slot) = c->items->n;
        ContrastItem ci = { rel, obj, sm, conf };
        lp_push(c->items, ci);
    } else {
        size_t idx = *(size_t *)lp_strmap_at(c->by_key, slot);
        c->items->v[idx].side_mask |= sm;
        if (conf > c->items->v[idx].conf) c->items->v[idx].conf = conf;
    }
}

PG_FUNCTION_INFO_V1(laplace_matchup_contrast);
Datum laplace_matchup_contrast(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_matchup_contrast", &td);
    if (PG_ARGISNULL(0) || PG_ARGISNULL(1)) PG_RETURN_NULL();

    bytea *xb = PG_GETARG_BYTEA_PP(0), *yb = PG_GETARG_BYTEA_PP(1);
    if (VARSIZE_ANY_EXHDR(xb) != sizeof(lp_id) || VARSIZE_ANY_EXHDR(yb) != sizeof(lp_id))
        ereport(ERROR, (errcode(ERRCODE_INVALID_BINARY_REPRESENTATION),
                        errmsg("laplace_matchup_contrast: x_id and y_id must be 16 bytes")));
    lp_id pair[2];
    memcpy(pair[0].b, VARDATA_ANY(xb), sizeof(lp_id));
    memcpy(pair[1].b, VARDATA_ANY(yb), sizeof(lp_id));

    int32 lim = (PG_NARGS() > 2 && !PG_ARGISNULL(2)) ? PG_GETARG_INT32(2) : 32;
    int32 max_text = (PG_NARGS() > 3 && !PG_ARGISNULL(3)) ? PG_GETARG_INT32(3) : 160;
    if (lim <= 0) PG_RETURN_NULL();

    MemoryContext cctx = AllocSetContextCreate(CurrentMemoryContext, "laplace_matchup_contrast", ALLOCSET_DEFAULT_SIZES);
    ContrastItemVec items = { 0 };
    lp_strmap *by_key = lp_strmap_sized(sizeof(size_t));
    lp_idmap *lmap = lp_idmap_sized(sizeof(PgLabelEntry));

    PG_TRY();
    {
        lp_id id_mem = { { 0 } };
        lp_text_id(lp_pg_text_context(), "member", 6, &id_mem);
        ContrastCollect col = { id_mem, by_key, &items };
        lp_pg_claims_each_direct(pair, 2, (int64)lim * 2, lp_pg_kind_mask(LP_KIND_CLAIM),
                                 NULL, 0, 1, NULL, 0, 0, NULL, 0,
                                 contrast_claim_hit, &col);
        if (items.n > 0) {
            if (items.n > 1)
                lp_sort(items.v, items.n, sizeof(ContrastItem), cmp_contrast_item);
            size_t nout = items.n < (size_t)lim ? items.n : (size_t)lim;
            lp_idmap *req = lp_idmap_new();
            for (size_t i = 0; i < nout; i++) {
                lp_idmap_put(req, &items.v[i].rel, NULL);
                lp_idmap_put(req, &items.v[i].obj, NULL);
            }
            lp_pg_realize_labels_map(lp_idmap_keys(req), lp_idmap_count(req), max_text, false, cctx, lmap);
            lp_idmap_free(req);

            for (size_t i = 0; i < nout; i++) {
                const ContrastItem *ci = &items.v[i];
                const char *hstr = (ci->side_mask == 3) ? "both" : ((ci->side_mask == 1) ? "x-only" : "y-only");
                char rhx[33], ohx[33];
                lp_id_hex(&ci->rel, rhx); lp_id_hex(&ci->obj, ohx);
                const PgLabelEntry *rl = (const PgLabelEntry *)lp_idmap_lookup(lmap, &ci->rel);
                const PgLabelEntry *ol = (const PgLabelEntry *)lp_idmap_lookup(lmap, &ci->obj);

                text *t_h = cstring_to_text(hstr);
                text *t_r = (rl && rl->text && rl->len > 0) ? cstring_to_text_with_len(rl->text, rl->len) : cstring_to_text_with_len(rhx, 32);
                text *t_o = (ol && ol->text && ol->len > 0) ? cstring_to_text_with_len(ol->text, ol->len) : cstring_to_text_with_len(ohx, 32);

                Datum v[4] = {
                    PointerGetDatum(t_h), PointerGetDatum(t_r), PointerGetDatum(t_o), Float8GetDatum(ci->conf)
                };
                bool nl[4] = { false, false, false, false };
                set_put(fcinfo, ts, td, v, nl);
                pfree(t_h); pfree(t_r); pfree(t_o);
            }
        }
    }
    PG_FINALLY();
    {
        lp_idmap_free(lmap);
        lp_strmap_free(by_key);
        lp_vec_free(&items);
        MemoryContextDelete(cctx);
    }
    PG_END_TRY();
    PG_RETURN_NULL();
}

typedef struct {
    bool found;
    lp_id rel;
    double conf;
    int64 matches;
    lp_id id_member;
} RelSumBest;

static void rel_sum_hit(const PgClaimHit *hit, void *ctx)
{
    RelSumBest *b = (RelSumBest *)ctx;
    if (!hit->path) return;
    Geo g = geo_of(hit->path);
    if (lp_path_len(g.p) < 2) return;
    b->found = true;
    b->rel = relation_label_id(g.p, b->id_member);
    b->conf = exp_conf2(hit->rating, hit->deviation, hit->volatility);
    b->matches = hit->matches;
}

PG_FUNCTION_INFO_V1(laplace_relation_summary);
Datum laplace_relation_summary(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    if (get_call_result_type(fcinfo, NULL, &td) != TYPEFUNC_COMPOSITE)
        ereport(ERROR, (errmsg("laplace_relation_summary: composite result expected")));
    td = BlessTupleDesc(td);

    if (PG_ARGISNULL(0) || PG_ARGISNULL(1)) PG_RETURN_NULL();
    bytea *xb = PG_GETARG_BYTEA_PP(0), *yb = PG_GETARG_BYTEA_PP(1);
    if (VARSIZE_ANY_EXHDR(xb) != sizeof(lp_id) || VARSIZE_ANY_EXHDR(yb) != sizeof(lp_id))
        ereport(ERROR, (errcode(ERRCODE_INVALID_BINARY_REPRESENTATION),
                        errmsg("laplace_relation_summary: x_id and y_id must be 16 bytes")));
    lp_id pair[2];
    memcpy(pair[0].b, VARDATA_ANY(xb), sizeof(lp_id));
    memcpy(pair[1].b, VARDATA_ANY(yb), sizeof(lp_id));
    int32 max_text = (PG_NARGS() > 2 && !PG_ARGISNULL(2)) ? PG_GETARG_INT32(2) : 160;

    MemoryContext rctx = AllocSetContextCreate(CurrentMemoryContext, "laplace_relation_summary", ALLOCSET_DEFAULT_SIZES);
    lp_idmap *cmap = lp_idmap_sized(sizeof(PgCoord4));
    lp_idmap *lmap = lp_idmap_sized(sizeof(PgLabelEntry));
    HeapTuple tup = NULL;

    PG_TRY();
    {
        lp_idmap_put(cmap, &pair[0], NULL);
        lp_idmap_put(cmap, &pair[1], NULL);
        lp_pg_coords_load(cmap);
        const PgCoord4 *ca = (const PgCoord4 *)lp_idmap_lookup(cmap, &pair[0]);
        const PgCoord4 *cb = (const PgCoord4 *)lp_idmap_lookup(cmap, &pair[1]);
        bool has_geo = (ca && ca->has && cb && cb->has);
        double geo = has_geo ? lp_distance4(ca->x, cb->x) : 0.0;

        RelSumBest best = { 0 };
        lp_text_id(lp_pg_text_context(), "member", 6, &best.id_member);
        /* x -> y is ordered. The frontier qualifies both endpoints before
         * selecting the single best standing (confidence, then claim ID).
         * A reverse assertion must never be presented as x -> y. */
        lp_pg_claims_each_direct(&pair[0], 1, 1, lp_pg_kind_mask(LP_KIND_CLAIM),
                                 NULL, 0, 1, NULL, 0, 0, &pair[1], 1,
                                 rel_sum_hit, &best);

        text *t_rel = NULL;
        if (best.found) {
            lp_pg_realize_labels_map(&best.rel, 1, max_text, false, rctx, lmap);
            const PgLabelEntry *rl = (const PgLabelEntry *)lp_idmap_lookup(lmap, &best.rel);
            if (rl && rl->text && rl->len > 0)
                t_rel = cstring_to_text_with_len(rl->text, rl->len);
        }
        text *t_plane = cstring_to_text(best.found ? "relation" : "geometric");
        text *t_verd = cstring_to_text(!best.found ? "unattested" : (best.conf >= 0.5 ? "supported" : "contested"));

        Datum v[6] = {
            t_rel ? PointerGetDatum(t_rel) : (Datum)0,
            PointerGetDatum(t_plane),
            best.found ? Float8GetDatum(best.conf) : (Datum)0,
            best.found ? Int64GetDatum(best.matches) : (Datum)0,
            has_geo ? Float8GetDatum(geo) : (Datum)0,
            PointerGetDatum(t_verd)
        };
        bool nl[6] = { (t_rel == NULL), false, !best.found, !best.found, !has_geo, false };
        tup = heap_form_tuple(td, v, nl);
    }
    PG_FINALLY();
    {
        lp_idmap_free(lmap);
        lp_idmap_free(cmap);
        MemoryContextDelete(rctx);
    }
    PG_END_TRY();
    PG_RETURN_DATUM(HeapTupleGetDatum(tup));
}

/* ---------------------------------------------------------------- 6. Next-to (Adjacency) & Occurs-with (Co-occurrence) */

static bool is_sep_entity(const lp_id *id, const lp_tier0_record *t0)
{
    if (!t0) return false;
    int64_t cp = lp_tier0_codepoint(t0, id);
    if (cp < 0) return false;
    return (cp <= 0x20 || cp == ',' || cp == '.' || cp == ';' || cp == ':' ||
            cp == '(' || cp == ')' || cp == '[' || cp == ']' || cp == '"' || cp == '\'');
}

typedef struct {
    lp_id peer;
    bool after;
    int64 occs;
    int64 paths;
} AdjEntry;

static int cmp_adj_entry(const void *a, const void *b)
{
    const AdjEntry *x = (const AdjEntry *)a, *y = (const AdjEntry *)b;
    if (x->after != y->after) return !x->after ? -1 : 1;
    if (x->occs != y->occs) return x->occs > y->occs ? -1 : 1;
    if (x->paths != y->paths) return x->paths > y->paths ? -1 : 1;
    return memcmp(x->peer.b, y->peer.b, sizeof(lp_id));
}

typedef lp_vec(AdjEntry) AdjEntryVec;

typedef struct {
    lp_id target;
    const lp_tier0_record *t0;
    lp_idmap *before_idx;
    lp_idmap *after_idx;
    AdjEntryVec *entries;
} AdjCollect;

static void adj_holder_hit(const PgHolderHit *hit, void *ctx)
{
    AdjCollect *c = (AdjCollect *)ctx;
    if (!hit->path) return;
    Geo g = geo_of(hit->path);
    if (g.p.n < 2) return;

    lp_idmap *seen_b = lp_idmap_new();
    lp_idmap *seen_a = lp_idmap_new();

    for (size_t i = 0; i < g.p.n; i++) {
        lp_id cur = lp_path_id(g.p, i);
        if (!lp_id_eq(&cur, &c->target)) continue;

        /* Step backward across whitespace/punctuation separators */
        for (size_t b = i; b-- > 0;) {
            lp_id pid = lp_path_id(g.p, b);
            if (is_sep_entity(&pid, c->t0)) continue;
            if (!lp_id_eq(&pid, &c->target)) {
                bool fr = false;
                size_t slot = lp_idmap_put(c->before_idx, &pid, &fr);
                if (fr) {
                    *(size_t *)lp_idmap_at(c->before_idx, slot) = c->entries->n;
                    AdjEntry ae = { pid, false, 0, 0 };
                    lp_push(c->entries, ae);
                }
                size_t idx = *(size_t *)lp_idmap_at(c->before_idx, slot);
                c->entries->v[idx].occs++;
                bool pfr = false;
                lp_idmap_put(seen_b, &pid, &pfr);
                if (pfr) c->entries->v[idx].paths++;
            }
            break;
        }
        /* Step forward across whitespace/punctuation separators */
        for (size_t a = i + 1; a < g.p.n; a++) {
            lp_id nid = lp_path_id(g.p, a);
            if (is_sep_entity(&nid, c->t0)) continue;
            if (!lp_id_eq(&nid, &c->target)) {
                bool fr = false;
                size_t slot = lp_idmap_put(c->after_idx, &nid, &fr);
                if (fr) {
                    *(size_t *)lp_idmap_at(c->after_idx, slot) = c->entries->n;
                    AdjEntry ae = { nid, true, 0, 0 };
                    lp_push(c->entries, ae);
                }
                size_t idx = *(size_t *)lp_idmap_at(c->after_idx, slot);
                c->entries->v[idx].occs++;
                bool pfr = false;
                lp_idmap_put(seen_a, &nid, &pfr);
                if (pfr) c->entries->v[idx].paths++;
            }
            break;
        }
    }
    lp_idmap_free(seen_a);
    lp_idmap_free(seen_b);
}

PG_FUNCTION_INFO_V1(laplace_entity_adjacency);
Datum laplace_entity_adjacency(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_entity_adjacency", &td);
    if (PG_ARGISNULL(0)) PG_RETURN_NULL();

    bytea *ib = PG_GETARG_BYTEA_PP(0);
    if (VARSIZE_ANY_EXHDR(ib) != sizeof(lp_id))
        ereport(ERROR, (errcode(ERRCODE_INVALID_BINARY_REPRESENTATION),
                        errmsg("laplace_entity_adjacency: id must be 16 bytes")));
    lp_id target;
    memcpy(target.b, VARDATA_ANY(ib), sizeof(lp_id));
    int32 lim = (PG_NARGS() > 1 && !PG_ARGISNULL(1)) ? PG_GETARG_INT32(1) : 24;
    int32 max_text = (PG_NARGS() > 2 && !PG_ARGISNULL(2)) ? PG_GETARG_INT32(2) : 160;
    if (lim < 1) lim = 1;

    MemoryContext actx = AllocSetContextCreate(CurrentMemoryContext, "laplace_entity_adjacency", ALLOCSET_DEFAULT_SIZES);
    AdjEntryVec entries = { 0 };
    lp_idmap *b_idx = lp_idmap_sized(sizeof(size_t));
    lp_idmap *a_idx = lp_idmap_sized(sizeof(size_t));
    lp_idmap *lmap = lp_idmap_sized(sizeof(PgLabelEntry));

    PG_TRY();
    {
        AdjCollect col = { target, lp_pg_tier0(), b_idx, a_idx, &entries };
        lp_pg_holders_direct(&target, 1, NULL, 0, false, -1, -1, 3, 0, 0, adj_holder_hit, &col);
        if (entries.n > 0) {
            if (entries.n > 1)
                lp_sort(entries.v, entries.n, sizeof(AdjEntry), cmp_adj_entry);

            lp_vec(AdjEntry) kept = { 0 };
            int32 nb = 0, na = 0;
            for (size_t i = 0; i < entries.n; i++) {
                if (!entries.v[i].after) {
                    if (nb >= lim) continue;
                    nb++;
                } else {
                    if (na >= lim) continue;
                    na++;
                }
                lp_push(&kept, entries.v[i]);
            }

            lp_idmap *req = lp_idmap_new();
            for (size_t i = 0; i < kept.n; i++) lp_idmap_put(req, &kept.v[i].peer, NULL);
            lp_pg_realize_labels_map(lp_idmap_keys(req), lp_idmap_count(req), max_text, false, actx, lmap);
            lp_idmap_free(req);

            for (size_t i = 0; i < kept.n; i++) {
                const AdjEntry *ae = &kept.v[i];
                char phx[33]; lp_id_hex(&ae->peer, phx);
                const PgLabelEntry *pl = (const PgLabelEntry *)lp_idmap_lookup(lmap, &ae->peer);
                text *t_dir = cstring_to_text(ae->after ? "follows" : "precedes");
                bytea *b_pr = bytes_datum(ae->peer.b, sizeof(lp_id));
                text *t_lbl = (pl && pl->text && pl->len > 0) ? cstring_to_text_with_len(pl->text, pl->len) : cstring_to_text_with_len(phx, 32);

                Datum v[5] = {
                    PointerGetDatum(t_dir), PointerGetDatum(b_pr), PointerGetDatum(t_lbl),
                    Int64GetDatum(ae->occs), Int64GetDatum(ae->paths)
                };
                bool nl[5] = { false };
                set_put(fcinfo, ts, td, v, nl);
                pfree(t_dir); pfree(b_pr); pfree(t_lbl);
            }
            lp_vec_free(&kept);
        }
    }
    PG_FINALLY();
    {
        lp_idmap_free(lmap);
        lp_idmap_free(a_idx);
        lp_idmap_free(b_idx);
        lp_vec_free(&entries);
        MemoryContextDelete(actx);
    }
    PG_END_TRY();
    PG_RETURN_NULL();
}

typedef struct {
    lp_id peer;
    int64 co_paths;
    double salience;
    double score;
} CooccEntry;

static int cmp_coocc_entry(const void *a, const void *b)
{
    const CooccEntry *x = (const CooccEntry *)a, *y = (const CooccEntry *)b;
    if (x->score != y->score) return x->score > y->score ? -1 : 1;
    if (x->co_paths != y->co_paths) return x->co_paths > y->co_paths ? -1 : 1;
    return memcmp(x->peer.b, y->peer.b, sizeof(lp_id));
}

typedef struct {
    lp_id target;
    const lp_tier0_record *t0;
    lp_idmap *counts;
} CooccCollect;

static void coocc_holder_hit(const PgHolderHit *hit, void *ctx)
{
    CooccCollect *c = (CooccCollect *)ctx;
    if (!hit->path) return;
    Geo g = geo_of(hit->path);
    if (g.p.n < 2) return;

    lp_idmap *path_seen = lp_idmap_new();
    for (size_t i = 0; i < g.p.n; i++) {
        lp_id cid = lp_path_id(g.p, i);
        if (lp_id_eq(&cid, &c->target) || is_sep_entity(&cid, c->t0)) continue;
        if (c->t0 && lp_tier0_codepoint(c->t0, &cid) >= 0) continue;
        bool fr = false;
        lp_idmap_put(path_seen, &cid, &fr);
        if (fr) (*(int64 *)lp_idmap_get(c->counts, &cid, NULL))++;
    }
    lp_idmap_free(path_seen);
}

PG_FUNCTION_INFO_V1(laplace_entity_cooccurrence);
Datum laplace_entity_cooccurrence(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_entity_cooccurrence", &td);
    if (PG_ARGISNULL(0)) PG_RETURN_NULL();

    bytea *ib = PG_GETARG_BYTEA_PP(0);
    if (VARSIZE_ANY_EXHDR(ib) != sizeof(lp_id))
        ereport(ERROR, (errcode(ERRCODE_INVALID_BINARY_REPRESENTATION),
                        errmsg("laplace_entity_cooccurrence: id must be 16 bytes")));
    lp_id target;
    memcpy(target.b, VARDATA_ANY(ib), sizeof(lp_id));
    int32 lim = (PG_NARGS() > 1 && !PG_ARGISNULL(1)) ? PG_GETARG_INT32(1) : 24;
    int32 max_text = (PG_NARGS() > 2 && !PG_ARGISNULL(2)) ? PG_GETARG_INT32(2) : 160;
    if (lim < 1) lim = 1;

    MemoryContext cctx = AllocSetContextCreate(CurrentMemoryContext, "laplace_entity_cooccurrence", ALLOCSET_DEFAULT_SIZES);
    lp_idmap *counts = lp_idmap_sized(sizeof(int64));
    lp_idmap *lmap = lp_idmap_sized(sizeof(PgLabelEntry));

    PG_TRY();
    {
        CooccCollect col = { target, lp_pg_tier0(), counts };
        lp_pg_holders_direct(&target, 1, NULL, 0, false, -1, -1, 3, 0, 0, coocc_holder_hit, &col);
        size_t nc = lp_idmap_count(counts);
        if (nc > 0) {
            /* Frequency alone cannot bound the final information-weighted
             * score. Send the complete peer set through one salience probe. */
            if (nc > MaxAllocSize / sizeof(CooccEntry) || nc > MaxAllocSize / sizeof(PgSalience))
                ereport(ERROR, (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
                                errmsg("cooccurrence peer set exceeds addressable memory")));
            CooccEntry *arr = (CooccEntry *)palloc0(sizeof(CooccEntry) * nc);
            for (size_t i = 0; i < nc; i++) {
                arr[i].peer = *lp_idmap_key(counts, i);
                arr[i].co_paths = *(const int64 *)lp_idmap_at(counts, i);
            }
            PgSalience *sals = (PgSalience *)palloc(sizeof(PgSalience) * nc);
            lp_pg_salience_df(lp_idmap_keys(counts), (int)nc, sals);

            for (size_t i = 0; i < nc; i++) {
                arr[i].salience = sals[i].salience;
                double ib = sals[i].info_bits > 0.0 ? sals[i].info_bits : 0.0;
                arr[i].score = (double)arr[i].co_paths * sals[i].salience * ib;
            }
            pfree(sals);
            if (nc > 1) lp_sort(arr, nc, sizeof(CooccEntry), cmp_coocc_entry);

            size_t nout = nc < (size_t)lim ? nc : (size_t)lim;
            lp_id *oids = (lp_id *)palloc(sizeof(lp_id) * nout);
            for (size_t i = 0; i < nout; i++) oids[i] = arr[i].peer;
            lp_pg_realize_labels_map(oids, nout, max_text, false, cctx, lmap);
            pfree(oids);

            for (size_t i = 0; i < nout; i++) {
                char phx[33]; lp_id_hex(&arr[i].peer, phx);
                const PgLabelEntry *pl = (const PgLabelEntry *)lp_idmap_lookup(lmap, &arr[i].peer);
                bytea *b_pr = bytes_datum(arr[i].peer.b, sizeof(lp_id));
                text *t_lbl = (pl && pl->text && pl->len > 0) ? cstring_to_text_with_len(pl->text, pl->len) : cstring_to_text_with_len(phx, 32);

                Datum v[4] = {
                    PointerGetDatum(b_pr), PointerGetDatum(t_lbl),
                    Int64GetDatum(arr[i].co_paths), Float8GetDatum(arr[i].salience)
                };
                bool nl[4] = { false };
                set_put(fcinfo, ts, td, v, nl);
                pfree(b_pr); pfree(t_lbl);
            }
            pfree(arr);
        }
    }
    PG_FINALLY();
    {
        lp_idmap_free(lmap);
        lp_idmap_free(counts);
        MemoryContextDelete(cctx);
    }
    PG_END_TRY();
    PG_RETURN_NULL();
}

/* ---------------------------------------------------------------- 7. laplace_relation_bands */

PG_FUNCTION_INFO_V1(laplace_relation_bands);
Datum laplace_relation_bands(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_relation_bands", &td);

    int nbands = 0;
    const PgGovernedBandDef *defs = lp_pg_governed_bands(&nbands);
    lp_text *tx = lp_pg_text_context();

    for (int bi = 0; bi < nbands; bi++) {
        const PgGovernedBandDef *d = &defs[bi];
        int64 rel_types = 0;
        int64 cons_rows = 0;
        lp_vec(lp_id) pids = { 0 };
        for (int k = 0; k < d->npreds; k++) {
            lp_id pid;
            if (tx && lp_text_id(tx, d->preds[k], strlen(d->preds[k]), &pid))
                lp_push(&pids, pid);
        }
        if (pids.n > 0) {
            bool *pres = (bool *)palloc0(sizeof(bool) * pids.n);
            lp_pg_present(pids.v, pids.n, pres);
            PgSalience *sals = (PgSalience *)palloc0(sizeof(PgSalience) * pids.n);
            lp_pg_salience_df(pids.v, (int)pids.n, sals);
            for (size_t k = 0; k < pids.n; k++) {
                if (pres[k] || sals[k].df > 0) rel_types++;
                cons_rows += sals[k].df;
            }
            pfree(sals);
            pfree(pres);
        }
        lp_vec_free(&pids);

        text *t_name = cstring_to_text(d->name);
        Datum v[5] = {
            Int32GetDatum(d->band),
            PointerGetDatum(t_name),
            Int32GetDatum(d->band),
            Int64GetDatum(rel_types > 0 ? rel_types : (int64)d->npreds),
            Int64GetDatum(cons_rows)
        };
        bool nl[5] = { false };
        set_put(fcinfo, ts, td, v, nl);
        pfree(t_name);
    }
    PG_RETURN_NULL();
}
