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
    return lp_confidence(&r, LP_QUERY_CONFIDENCE_K);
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
} ContWalkCtx;

static void cont_walk_visit(const lp_id *id, Datum path, Datum mask, void *ctx)
{
    (void)path;
    ContWalkCtx *c = (ContWalkCtx *)ctx;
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
        /* The posting order is not the presentation order. Complete each
         * requested level before slicing the unique (hop, tier, id) sequence.
         * A seed's posting frequency cannot count its transitive parents. */
        bool complete = true;
        const size_t page_end = (size_t)off + (size_t)lim;
        lp_idmap_put(seen, &seed, NULL);
        ExpIdVec frontier = { 0 };
        lp_push(&frontier, seed);

        for (int32 h = 1; frontier.n > 0; h++) {
            CHECK_FOR_INTERRUPTS();
            ExpIdVec next = { 0 };
            ContWalkCtx wctx = { seen, &items, (h < hops) ? &next : NULL, h };
            lp_pg_lookup_containers(frontier.v, frontier.n, true, false, cont_walk_visit, &wctx);
            lp_vec_free(&frontier);
            frontier = next;
            if (h == hops) break;
            /* One additional parent proves a continuation. Every subsequent
             * frontier has a strictly greater hop count than this page.
             * No total is known until the requested walk is exhausted. */
            if (items.n > page_end && frontier.n > 0) {
                complete = false;
                break;
            }
        }
        lp_vec_free(&frontier);

        if (items.n > 0) {
            /* Sort on structural tiers. Only rows on this page need entity
             * masks, classification, witness attribution and display labels. */
            lp_id *iids = palloc_array(lp_id, items.n);
            int16 *tiers = palloc_array(int16, items.n);
            for (size_t i = 0; i < items.n; i++) iids[i] = items.v[i].entity;
            lp_pg_lookup_entity_tiers(iids, items.n, tiers);
            for (size_t i = 0; i < items.n; i++) items.v[i].tier = tiers[i];
            pfree(tiers);
            pfree(iids);
            if (items.n > 1)
                lp_sort(items.v, items.n, sizeof(ContItem), cmp_cont_item);

            size_t from = (size_t)off < items.n ? (size_t)off : items.n;
            size_t to = from + (size_t)lim < items.n ? from + (size_t)lim : items.n;
            if (to > from) {
                size_t npage = to - from;
                lp_id *pids = (lp_id *)palloc(sizeof(lp_id) * npage);
                for (size_t i = 0; i < npage; i++) pids[i] = items.v[from + i].entity;
                lp_pg_lookup_entity_masks(pids, npage, meta_map);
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
                        Int64GetDatum((int64)items.n),
                        b_sid ? PointerGetDatum(b_sid) : (Datum)0,
                        t_slbl ? PointerGetDatum(t_slbl) : (Datum)0
                    };
                    bool nl[8] = { false, false, (t_cat == NULL), false, false, !complete, (b_sid == NULL), (t_slbl == NULL) };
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
    double a_conf=lp_confidence(&x->r,LP_QUERY_CONFIDENCE_K), b_conf=lp_confidence(&y->r,LP_QUERY_CONFIDENCE_K);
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
                double cost = cand->at->cost + lp_cost(&cand->cl->r, LP_QUERY_CONFIDENCE_K, 0.25) + step_bits;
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

