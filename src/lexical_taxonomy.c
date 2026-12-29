#include "lexical_internal.h"

/* ---------------------------------------------------------------- 2. laplace_taxonomy_tree */

typedef struct {
    int32 depth;
    lp_id parent;
    lp_id child;
    lp_id relation;
    lp_id claim;
    double rating;
    double deviation;
    double confidence;
    int64 matches;
} TaxEdge;

typedef lp_vec(TaxEdge) TaxEdgeVec;

typedef struct {
    const lp_id *frontier;
    int nfrontier;
    lp_id root;
    int32 depth;
    bool inverse;       /* false: [u, rel, v] -> child=v; true: [v, rel, u] -> child=v */
    lp_idmap *visited;
    lp_idmap *level_map; /* child -> TaxEdge (best edge at this depth) */
} TaxStepCollect;

static void tax_step_hit(const PgClaimHit *hit, void *context)
{
    TaxStepCollect *c = context;
    int idx = (int)hit->i - 1;
    if (idx < 0 || idx >= c->nfrontier || !hit->path) return;
    ScopedGeo g = geo_of(hit->path);
    lp_id part[4];
    if (lp_path_len(g.p) != 3 || lp_path_expand(g.p, part, 4) != 3) return;

    const lp_id *from_id = &c->frontier[idx];
    lp_id child;
    if (!c->inverse) {
        if (!lp_id_eq(&part[0], from_id)) return;
        child = part[2];
    } else {
        if (!lp_id_eq(&part[2], from_id)) return;
        child = part[0];
    }
    if (lp_idmap_find(c->visited, &child) >= 0) return;

    double conf = lex_confidence(hit->rating, hit->deviation);
    lp_id parent_out = (c->depth == 1) ? c->root : *from_id;

    bool fresh = false;
    TaxEdge *e = lp_idmap_get(c->level_map, &child, &fresh);
    if (fresh || conf > e->confidence ||
        (conf == e->confidence && hit->matches > e->matches) ||
        (conf == e->confidence && hit->matches == e->matches &&
         memcmp(hit->entity.b, e->claim.b, sizeof(lp_id)) < 0)) {
        e->depth = c->depth;
        e->parent = parent_out;
        e->child = child;
        e->relation = part[1];
        e->claim = hit->entity;
        e->rating = hit->rating;
        e->deviation = hit->deviation;
        e->confidence = conf;
        e->matches = hit->matches;
    }
}

static int cmp_tax_edge(const void *a, const void *b)
{
    const TaxEdge *x = a, *y = b;
    if (x->depth != y->depth) return x->depth < y->depth ? -1 : 1;
    bool nx = isnan(x->confidence), ny = isnan(y->confidence);
    if (nx != ny) return nx ? 1 : -1;
    if (x->confidence != y->confidence) return x->confidence > y->confidence ? -1 : 1;
    if (x->matches != y->matches) return x->matches > y->matches ? -1 : 1;
    return memcmp(x->child.b, y->child.b, sizeof(lp_id));
}

static void run_taxonomy_bfs(const lp_id *root, const lp_id *anchors, size_t nanchors,
                             const lp_id *fwd_rels, int nfwd,
                             const lp_id *inv_rels, int ninv,
                             int32 max_depth, size_t max_collect,
                             TaxEdgeVec *out_edges)
{
    if (max_collect == 0 || (nfwd == 0 && ninv == 0) || nanchors == 0) return;
    lp_mask claim_mask = lp_pg_kind_mask(LP_KIND_CLAIM);
    lp_idmap *visited = lp_idmap_new();
    lp_idmap *level_map = lp_idmap_sized(sizeof(TaxEdge));
    lp_vec(lp_id) frontier = { 0 };
    lp_vec(lp_id) next_frontier = { 0 };

    PG_TRY();
    {
        for (size_t i = 0; i < nanchors; i++) {
            bool fresh = false;
            lp_idmap_put(visited, &anchors[i], &fresh);
            if (fresh) lp_push(&frontier, anchors[i]);
        }

        /* Finish the entire level before taking the remaining rows. A
         * deeper edge sorts after every edge already returned. */
        for (int64 d = 1; d <= max_depth && frontier.n > 0 && out_edges->n < max_collect; d++) {
            CHECK_FOR_INTERRUPTS();
            lp_idmap_clear(level_map);

            if (nfwd > 0) {
                TaxStepCollect sc = {
                    .frontier = frontier.v,
                    .nfrontier = (int)frontier.n,
                    .root = *root,
                    .depth = (int32)d,
                    .inverse = false,
                    .visited = visited,
                    .level_map = level_map
                };
                lp_pg_claims_each_direct(frontier.v, (int)frontier.n, -1, claim_mask,
                                         NULL, 0, 1, fwd_rels, nfwd, 3, NULL, 0,
                                         tax_step_hit, &sc);
            }
            if (ninv > 0) {
                TaxStepCollect sc = {
                    .frontier = frontier.v,
                    .nfrontier = (int)frontier.n,
                    .root = *root,
                    .depth = (int32)d,
                    .inverse = true,
                    .visited = visited,
                    .level_map = level_map
                };
                lp_pg_claims_each_direct(frontier.v, (int)frontier.n, -1, claim_mask,
                                         NULL, 0, 2, inv_rels, ninv, 3, NULL, 0,
                                         tax_step_hit, &sc);
            }

            size_t nl = lp_idmap_count(level_map);
            if (nl == 0) break;

            TaxEdge *arr = palloc(sizeof(TaxEdge) * nl);
            for (size_t i = 0; i < nl; i++)
                arr[i] = *(TaxEdge *)lp_idmap_at(level_map, i);
            if (nl > 1)
                lp_sort(arr, nl, sizeof(TaxEdge), cmp_tax_edge);

            next_frontier.n = 0;
            size_t room = max_collect - out_edges->n;
            size_t take = Min(nl, room);
            for (size_t i = 0; i < take; i++) {
                lp_idmap_put(visited, &arr[i].child, NULL);
                lp_push(out_edges, arr[i]);
                lp_push(&next_frontier, arr[i].child);
            }
            pfree(arr);

            frontier.n = 0;
            for (size_t i = 0; i < next_frontier.n; i++)
                lp_push(&frontier, next_frontier.v[i]);
        }
    }
    PG_FINALLY();
    {
        lp_vec_free(&next_frontier);
        lp_vec_free(&frontier);
        lp_idmap_free(level_map);
        lp_idmap_free(visited);
    }
    PG_END_TRY();
}

/* Optional WordNet ILI member-label enrichment (e.g., i46360 -> "dog, domestic dog")
 * Strictly ID/highway/role-bit gated: zero hardcoded UPOS/lexfile/"I hold" string filters. */
typedef lp_vec(lp_id) LexIdVec;

typedef struct {
    const lp_id *ili_ids;
    int nili;
    const lp_highway *hw;
    const lp_list *ili_list;
    LexIdVec *members; /* array of nili vectors */
    lp_idmap *all_member_ids;
} IliMemberCollect;

static bool valid_ili_member_id(const IliMemberCollect *c, const lp_id *cand)
{
    if (!cand) return false;
    if (c->hw) {
        int32_t bslot = -1;
        if (lp_highway_bank_of(c->hw, cand, &bslot) != NULL) return false;
        if (c->ili_list && lp_highway_slot(c->hw, c->ili_list, cand) >= 0) return false;
    }
    return true;
}

static void ili_member_hit(const PgClaimHit *hit, void *context)
{
    IliMemberCollect *c = context;
    int idx = (int)hit->i - 1;
    if (idx < 0 || idx >= c->nili || !hit->path) return;
    ScopedGeo g = geo_of(hit->path);
    if (lp_pg_path_is_packaging(g.p)) { geo_free(&g); return; }
    lp_id part[4];
    if (lp_path_len(g.p) != 2 || lp_path_expand(g.p, part, 4) != 2) { geo_free(&g); return; }
    geo_free(&g);
    if (!lp_id_eq(&part[0], &c->ili_ids[idx]) || !valid_ili_member_id(c, &part[1])) return;
    for (size_t k = 0; k < c->members[idx].n; k++) {
        if (lp_id_eq(&c->members[idx].v[k], &part[1])) return;
    }
    lp_push(&c->members[idx], part[1]);
    lp_idmap_put(c->all_member_ids, &part[1], NULL);
}

static void ili_synlemma_hit(const PgClaimHit *hit, void *context)
{
    IliMemberCollect *c = context;
    int idx = (int)hit->i - 1;
    if (idx < 0 || idx >= c->nili || !hit->path) return;
    ScopedGeo g = geo_of(hit->path);
    if (lp_pg_path_is_packaging(g.p)) { geo_free(&g); return; }
    lp_id part[4];
    if (lp_path_len(g.p) != 3 || lp_path_expand(g.p, part, 4) != 3) { geo_free(&g); return; }
    geo_free(&g);
    if (!lp_id_eq(&part[2], &c->ili_ids[idx]) || !valid_ili_member_id(c, &part[0])) return;
    for (size_t k = 0; k < c->members[idx].n; k++) {
        if (lp_id_eq(&c->members[idx].v[k], &part[0])) return;
    }
    lp_push(&c->members[idx], part[0]);
    lp_idmap_put(c->all_member_ids, &part[0], NULL);
}

static void enrich_ili_labels(lp_idmap *label_map, int32 max_text, MemoryContext ctx)
{
    const lp_highway *hw = lp_pg_highway();
    const lp_list *ili_list = hw ? lp_highway_list(hw, "ili") : NULL;
    if (!ili_list) return;

    lp_vec(lp_id) ili_ids = { 0 };
    for (size_t i = 0; i < lp_idmap_count(label_map); i++) {
        const lp_id *key = lp_idmap_key(label_map, i);
        if (lp_highway_slot(hw, ili_list, key) >= 0)
            lp_push(&ili_ids, *key);
    }
    if (ili_ids.n == 0) {
        lp_vec_free(&ili_ids);
        return;
    }

    LexIdVec *members = palloc0(sizeof(LexIdVec) * ili_ids.n);
    lp_idmap *all_mids = lp_idmap_new();
    lp_idmap *m_labels = lp_idmap_sized(sizeof(PgLabelEntry));
    lp_idmap *packaging = lp_idmap_new();

    PG_TRY();
    {
        IliMemberCollect mc = {
            .ili_ids = ili_ids.v,
            .nili = (int)ili_ids.n,
            .hw = hw,
            .ili_list = ili_list,
            .members = members,
            .all_member_ids = all_mids
        };
        lp_pg_claims_each_direct(ili_ids.v, (int)ili_ids.n, -1, lp_pg_kind_mask(LP_KIND_CLAIM),
                                 NULL, 0, 1, NULL, 0, 2, NULL, 0,
                                 ili_member_hit, &mc);
        lp_id id_syn_lemma = { { 0 } };
        if (lp_text_id(lp_pg_text_context(), "synset containing lemma", 23, &id_syn_lemma)) {
            lp_pg_claims_each_direct(ili_ids.v, (int)ili_ids.n, -1, lp_pg_kind_mask(LP_KIND_CLAIM),
                                     NULL, 0, 2, &id_syn_lemma, 1, 3, NULL, 0,
                                     ili_synlemma_hit, &mc);
        }
        if (lp_idmap_count(all_mids) > 0) {
            lp_pg_classify_claim_targets(hw, lp_idmap_keys(all_mids), lp_idmap_count(all_mids),
                                         packaging, NULL);
            lp_pg_realize_labels_map(lp_idmap_keys(all_mids), lp_idmap_count(all_mids),
                                     64, false, ctx, m_labels);
            for (size_t i = 0; i < ili_ids.n; i++) {
                if (members[i].n == 0) continue;
                StringInfoData joined;
                initStringInfo(&joined);
                for (size_t k = 0; k < members[i].n; k++) {
                    if (lp_idmap_find(packaging, &members[i].v[k]) >= 0) continue;
                    const PgLabelEntry *ml = lp_idmap_lookup(m_labels, &members[i].v[k]);
                    if (!ml || ml->is_hex || ml->len <= 0 || ml->len > 64) continue;
                    if (joined.len > 0) appendStringInfoString(&joined, ", ");
                    appendBinaryStringInfo(&joined, ml->text, ml->len);
                }
                if (joined.len > 0) {
                    int cut = lp_pg_lex_utf8_trunc(joined.data, joined.len, max_text);
                    char *copy = MemoryContextAlloc(ctx, (Size)cut + 1);
                    if (cut > 0) memcpy(copy, joined.data, (size_t)cut);
                    copy[cut] = '\0';
                    PgLabelEntry *dst = lp_idmap_lookup(label_map, &ili_ids.v[i]);
                    if (dst) {
                        dst->text = copy;
                        dst->len = cut;
                        dst->is_hex = false;
                    }
                }
                pfree(joined.data);
            }
        }
    }
    PG_FINALLY();
    {
        for (size_t i = 0; i < ili_ids.n; i++) lp_vec_free(&members[i]);
        pfree(members);
        lp_idmap_free(packaging);
        lp_idmap_free(m_labels);
        lp_idmap_free(all_mids);
        lp_vec_free(&ili_ids);
    }
    PG_END_TRY();
}

static void emit_tax_row(FunctionCallInfo fcinfo, Tuplestorestate *ts, TupleDesc td,
                         const char *dir, int32 depth,
                         const lp_id *parent, const lp_id *child,
                         const lp_id *relation, const lp_id *claim,
                         bool has_standing, double rating, double deviation,
                         double confidence, int64 matches, lp_idmap *label_map)
{
    text *t_dir = cstring_to_text(dir);
    text *t_child = lp_pg_lex_label_text_or_hex(label_map, child);
    text *t_rel = relation ? lp_pg_lex_label_text_or_hex(label_map, relation) : NULL;

    Datum v[12] = {
        PointerGetDatum(t_dir),
        Int32GetDatum(depth),
        parent ? lex_id_bytea(parent) : (Datum)0,
        lex_id_bytea(child),
        PointerGetDatum(t_child),
        relation ? lex_id_bytea(relation) : (Datum)0,
        t_rel ? PointerGetDatum(t_rel) : (Datum)0,
        claim ? lex_id_bytea(claim) : (Datum)0,
        has_standing ? Float8GetDatum(rating) : (Datum)0,
        has_standing ? Float8GetDatum(deviation) : (Datum)0,
        has_standing ? Float8GetDatum(confidence) : (Datum)0,
        has_standing ? Int64GetDatum(matches) : (Datum)0
    };
    bool nl[12] = {
        false, false, parent == NULL, false, false,
        relation == NULL, t_rel == NULL, claim == NULL,
        !has_standing, !has_standing, !has_standing, !has_standing
    };
    set_put(fcinfo, ts, td, v, nl);

    pfree(t_dir);
    if (!nl[2]) pfree(DatumGetPointer(v[2]));
    pfree(DatumGetPointer(v[3]));
    pfree(t_child);
    if (!nl[5]) pfree(DatumGetPointer(v[5]));
    if (t_rel) pfree(t_rel);
    if (!nl[7]) pfree(DatumGetPointer(v[7]));
}

PG_FUNCTION_INFO_V1(laplace_taxonomy_tree);
Datum laplace_taxonomy_tree(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_taxonomy_tree", &td);

    if (PG_ARGISNULL(0)) PG_RETURN_NULL();
    lp_id root;
    lp_pg_lex_parse_bytea_id(PG_GETARG_BYTEA_PP(0), "laplace_taxonomy_tree", "root", &root);

    int32 max_depth = (PG_NARGS() > 3 && !PG_ARGISNULL(3)) ? PG_GETARG_INT32(3) : 3;
    int32 max_nodes = (PG_NARGS() > 4 && !PG_ARGISNULL(4)) ? PG_GETARG_INT32(4) : 64;
    int32 max_text = (PG_NARGS() > 5 && !PG_ARGISNULL(5)) ? PG_GETARG_INT32(5) : 160;

    if (max_depth < 1)
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_taxonomy_tree: max_depth must be positive (got %d)", max_depth)));
    if (max_nodes < 1)
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_taxonomy_tree: max_nodes must be >= 1 (got %d)", max_nodes)));
    if (max_text < 0)
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_taxonomy_tree: max_text must be >= 0 (got %d)", max_text)));

    int n_up = 0, n_down = 0;
    lp_id *up_ids = (PG_NARGS() > 1 && !PG_ARGISNULL(1))
        ? lp_pg_lex_parse_relation_names(PG_GETARG_ARRAYTYPE_P(1), "laplace_taxonomy_tree", "up_relations", &n_up)
        : NULL;
    lp_id *down_ids = (PG_NARGS() > 2 && !PG_ARGISNULL(2))
        ? lp_pg_lex_parse_relation_names(PG_GETARG_ARRAYTYPE_P(2), "laplace_taxonomy_tree", "down_relations", &n_down)
        : NULL;

    MemoryContext tctx = AllocSetContextCreate(CurrentMemoryContext, "laplace_taxonomy_tree", ALLOCSET_DEFAULT_SIZES);
    lp_idmap *bridges = lp_idmap_sized(sizeof(BridgeAnchor));
    lp_idmap *label_map = lp_idmap_sized(sizeof(PgLabelEntry));
    lp_vec(lp_id) anchors = { 0 };
    TaxEdgeVec up_edges = { 0 };
    TaxEdgeVec down_edges = { 0 };

    PG_TRY();
    {
        /* Build anchor set: root + any sense/synset bridges of root */
        lp_push(&anchors, root);
        lp_pg_lex_discover_sense_bridges(&root, false, bridges);
        for (size_t i = 0; i < lp_idmap_count(bridges); i++) {
            const BridgeAnchor *ba = lp_idmap_at(bridges, i);
            lp_push(&anchors, ba->bridge_id);
        }

        size_t budget = (size_t)(max_nodes - 1); /* reserve 1 slot for 'self' */
        if (budget > 0) {
            if (n_up > 0) {
                run_taxonomy_bfs(&root, anchors.v, anchors.n,
                                 up_ids, n_up, NULL, 0,
                                 max_depth, budget, &up_edges);
            }
            if (n_down > 0) {
                run_taxonomy_bfs(&root, anchors.v, anchors.n,
                                 down_ids, n_down, up_ids, n_up,
                                 max_depth, budget, &down_edges);
            }
        }

        /* Balance up & down budgets so total emitted rows (1 + keep_up + keep_down) <= max_nodes */
        size_t keep_up = up_edges.n;
        size_t keep_down = down_edges.n;
        if (keep_up + keep_down > budget) {
            size_t half_up = (budget + 1) / 2;
            size_t half_down = budget - half_up;
            if (keep_up < half_up) {
                keep_down = Min(keep_down, budget - keep_up);
            } else if (keep_down < half_down) {
                keep_up = Min(keep_up, budget - keep_down);
            } else {
                keep_up = half_up;
                keep_down = half_down;
            }
        }

        /* Batch-realize all labels (root, children, relations) in one pass */
        lp_idmap *lbl_ids = lp_idmap_new();
        lp_idmap_put(lbl_ids, &root, NULL);
        for (size_t i = 0; i < keep_up; i++) {
            lp_idmap_put(lbl_ids, &up_edges.v[i].child, NULL);
            lp_idmap_put(lbl_ids, &up_edges.v[i].relation, NULL);
        }
        for (size_t i = 0; i < keep_down; i++) {
            lp_idmap_put(lbl_ids, &down_edges.v[i].child, NULL);
            lp_idmap_put(lbl_ids, &down_edges.v[i].relation, NULL);
        }
        lp_pg_realize_labels_map(lp_idmap_keys(lbl_ids), lp_idmap_count(lbl_ids),
                                 max_text, false, tctx, label_map);
        lp_idmap_free(lbl_ids);

        /* Enrich any WordNet ILI synset labels (i12345) via batched 2-part member lookup */
        enrich_ili_labels(label_map, max_text, tctx);

        /* Emit 'self', then 'up', then 'down' */
        emit_tax_row(fcinfo, ts, td, "self", 0, NULL, &root, NULL, NULL,
                     false, 0.0, 0.0, 0.0, 0, label_map);

        for (size_t i = 0; i < keep_up; i++) {
            CHECK_FOR_INTERRUPTS();
            const TaxEdge *e = &up_edges.v[i];
            emit_tax_row(fcinfo, ts, td, "up", e->depth, &e->parent, &e->child,
                         &e->relation, &e->claim, true,
                         e->rating, e->deviation, e->confidence, e->matches, label_map);
        }
        for (size_t i = 0; i < keep_down; i++) {
            CHECK_FOR_INTERRUPTS();
            const TaxEdge *e = &down_edges.v[i];
            emit_tax_row(fcinfo, ts, td, "down", e->depth, &e->parent, &e->child,
                         &e->relation, &e->claim, true,
                         e->rating, e->deviation, e->confidence, e->matches, label_map);
        }
    }
    PG_FINALLY();
    {
        lp_vec_free(&down_edges);
        lp_vec_free(&up_edges);
        lp_vec_free(&anchors);
        lp_idmap_free(label_map);
        lp_idmap_free(bridges);
        MemoryContextDelete(tctx);
        if (up_ids) pfree(up_ids);
        if (down_ids) pfree(down_ids);
    }
    PG_END_TRY();
    PG_RETURN_NULL();
}

