#include "chess_roster_internal.h"
#include "access/table.h"
#include "access/gin.h"

typedef struct {
    RosterPlayer player;
    char *label;
    int label_len;
} CachedRosterItem;

static MemoryContext g_roster_cache_ctx = NULL;
static RosterKey g_roster_key;
static CachedRosterItem *g_roster_items = NULL;
static size_t g_roster_nitems = 0;
static bool g_roster_valid = false;
static bool g_roster_labels_valid = false;

static lp_id compute_trunks_sig(const lp_id *trunks, size_t n)
{
    lp_id zero = { { 0 } };
    if (n == 0) return zero;
    if (n == 1) return trunks[0];
    lp_id *tmp = (lp_id *)palloc(sizeof(lp_id) * n);
    memcpy(tmp, trunks, sizeof(lp_id) * n);
    size_t u = lp_ids_unique(tmp, n);
    lp_id sig = { { 0 } };
    if (u == 1) sig = tmp[0];
    else lp_id_compose(tmp, u, &sig);
    pfree(tmp);
    return sig;
}

static bool roster_ci_contains(const char *hay, int hlen, const char *ndl, int nlen)
{
    if (!hay || !ndl || nlen <= 0 || hlen < nlen) return false;
    for (int i = 0; i <= hlen - nlen; i++) {
        if (pg_strncasecmp(hay + i, ndl, (size_t)nlen) == 0)
            return true;
    }
    return false;
}

static void collect_witness_root(const lp_id *id, const lp_id *lineage, double trust, void *ctx)
{
    *(bool *)lp_idmap_get(ctx,id,NULL) = false;
}

static void ensure_trunk_roster_cached(const RosterConsts *rc, Oid function)
{
    lp_idmap *witnesses = lp_idmap_sized(sizeof(bool));
    lp_pg_scan_all_witnesses(collect_witness_root,witnesses);
    size_t nw = lp_idmap_count(witnesses);
    const char *fields[] = {"entity","tier","path","mask"};
    const char *column;
    Oid paths = lp_pg_relation("physicality");
    Relation parent = lp_pg_read_parent(paths,&column,fields,lengthof(fields));
    table_close(parent, NoLock);
    RosterKey key = {compute_trunks_sig(lp_idmap_keys(witnesses),nw),nw,
                     MyDatabaseId,GetUserId(),function,paths,lp_pg_relation("attestation")};
    bool share = roster_can_share();
    if (share && g_roster_valid && roster_same_key(&g_roster_key,&key)) {
        lp_idmap_free(witnesses);
        return;
    }

    if (g_roster_cache_ctx) {
        MemoryContextDelete(g_roster_cache_ctx);
        g_roster_cache_ctx = NULL;
    }
    g_roster_items = NULL;
    g_roster_nitems = 0;
    g_roster_valid = false;
    g_roster_labels_valid = false;

    RosterPlayerVec tmp_roster = { 0 };
    lp_idmap *tmp_by_name = lp_idmap_sized(sizeof(int));

    bool reused = share && roster_acquire(&key, &tmp_roster, witnesses, rc);
    if (!reused && nw > 0) {
        lp_idmap *pair_counts = lp_idmap_sized(sizeof(int64));
        roster_played_pairs(rc,witnesses,pair_counts);
        elog(DEBUG1, "Laplace roster: %zu distinct pairs", lp_idmap_count(pair_counts));
        if (lp_idmap_count(pair_counts) > 0) {
            RosterPairEntryVec pairs = { 0 };
            lp_idmap *seat_set = lp_idmap_new();
            PairToSeatCtx psc = { pair_counts, &pairs, seat_set };
            lp_pg_lookup_paths(lp_idmap_keys(pair_counts), lp_idmap_count(pair_counts), false, pair_to_seat_visit, &psc);

            elog(DEBUG1, "Laplace roster: %zu distinct seats", lp_idmap_count(seat_set));
            lp_idmap *seat_names = lp_idmap_sized(sizeof(RosterSeatName));
            if (lp_idmap_count(seat_set) > 0) {
                SeatDecodeCtx sdc = { rc, seat_names };
                lp_pg_lookup_paths(lp_idmap_keys(seat_set), lp_idmap_count(seat_set), false, seat_decode_visit, &sdc);
            }
            lp_idmap_free(seat_set);

            for (size_t i = 0; i < pairs.n; i++) {
                const RosterSeatName *s0 = (const RosterSeatName *)lp_idmap_lookup(seat_names, &pairs.v[i].s0);
                const RosterSeatName *s1 = (const RosterSeatName *)lp_idmap_lookup(seat_names, &pairs.v[i].s1);
                if (s0 && s0->has_name) {
                    bool nf = false;
                    size_t slot = lp_idmap_put(tmp_by_name, &s0->name, &nf);
                    if (nf) {
                        *(int *)lp_idmap_at(tmp_by_name, slot) = (int)tmp_roster.n;
                        RosterPlayer *pe = lp_vec_add(&tmp_roster);
                        memset(pe, 0, sizeof(*pe));
                        pe->name = s0->name;
                    }
                    RosterPlayer *p0 = &tmp_roster.v[*(int *)lp_idmap_at(tmp_by_name, slot)];
                    p0->games += pairs.v[i].count;
                    p0->has_fide |= s0->has_fide;
                }
                if (s1 && s1->has_name && !(s0 && s0->has_name && lp_id_eq(&s0->name, &s1->name))) {
                    bool nf = false;
                    size_t slot = lp_idmap_put(tmp_by_name, &s1->name, &nf);
                    if (nf) {
                        *(int *)lp_idmap_at(tmp_by_name, slot) = (int)tmp_roster.n;
                        RosterPlayer *pe = lp_vec_add(&tmp_roster);
                        memset(pe, 0, sizeof(*pe));
                        pe->name = s1->name;
                    }
                    RosterPlayer *p1 = &tmp_roster.v[*(int *)lp_idmap_at(tmp_by_name, slot)];
                    p1->games += pairs.v[i].count;
                    p1->has_fide |= s1->has_fide;
                }
            }
            lp_idmap_free(seat_names);
            lp_vec_free(&pairs);
        }
        lp_idmap_free(pair_counts);
    }

    if (!reused && tmp_roster.n > 1)
        lp_sort(tmp_roster.v, tmp_roster.n, sizeof(RosterPlayer), cmp_roster_player);

    if (share && !reused) roster_publish(&key, &tmp_roster, witnesses);
    lp_idmap_free(witnesses);
    g_roster_cache_ctx = AllocSetContextCreate(TopMemoryContext, "laplace_chess_roster_cache", ALLOCSET_DEFAULT_SIZES);
    if (tmp_roster.n > 0) {
        g_roster_items = (CachedRosterItem *)MemoryContextAllocZero(g_roster_cache_ctx, sizeof(CachedRosterItem) * tmp_roster.n);
        for (size_t i = 0; i < tmp_roster.n; i++)
            g_roster_items[i].player = tmp_roster.v[i];
    }
    g_roster_nitems = tmp_roster.n;
    elog(DEBUG1, "Laplace roster: %zu ranked players", g_roster_nitems);
    g_roster_key = key;
    g_roster_valid = share;

    lp_idmap_free(tmp_by_name);
    lp_vec_free(&tmp_roster);
}

/* Ordinary pages realize only their displayed handles. Substring search
 * needs the full names, so populate that additional cache on first use. */
static void ensure_roster_labels(MemoryContext work_ctx)
{
    if (!g_roster_nitems || g_roster_labels_valid) return;
    lp_idmap *lbls = lp_idmap_sized(sizeof(PgLabelEntry));
    lp_id *nids = palloc_array(lp_id, g_roster_nitems);
    for (size_t i = 0; i < g_roster_nitems; i++) nids[i] = g_roster_items[i].player.name;
    lp_pg_realize_text_map(nids, g_roster_nitems, PG_INT32_MAX, work_ctx, lbls);
    for (size_t i = 0; i < g_roster_nitems; i++) {
        const PgLabelEntry *le = lp_idmap_lookup(lbls, nids+i);
        if (le && le->text && le->len > 0 && !g_roster_items[i].label) {
            char *label = MemoryContextAlloc(g_roster_cache_ctx, (Size)le->len+1);
            memcpy(label, le->text, (Size)le->len);
            label[le->len] = '\0';
            g_roster_items[i].label = label;
            g_roster_items[i].label_len = le->len;
        }
    }
    pfree(nids);
    lp_idmap_free(lbls);
    g_roster_labels_valid = true;
}

PG_FUNCTION_INFO_V1(laplace_chess_players);
Datum laplace_chess_players(PG_FUNCTION_ARGS)
{
    char *search = "";
    int search_len = 0;
    if (PG_NARGS() > 0 && !PG_ARGISNULL(0)) {
        text *st = PG_GETARG_TEXT_PP(0);
        search_len = VARSIZE_ANY_EXHDR(st);
        if (search_len > 0) search = pnstrdup(VARDATA_ANY(st), (Size)search_len);
    }
    int32 lim = (PG_NARGS() > 1 && !PG_ARGISNULL(1)) ? PG_GETARG_INT32(1) : 25;
    int32 off = (PG_NARGS() > 2 && !PG_ARGISNULL(2)) ? PG_GETARG_INT32(2) : 0;
    if (lim < 1)
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_chess_players: lim must be positive (got %d)", lim)));
    if (off < 0)
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_chess_players: off must be >= 0 (got %d)", off)));

    if (GinFuzzySearchLimit)
        ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                       errmsg("laplace_chess_players requires complete postings (gin_fuzzy_search_limit=0)")));
    RosterConsts rc;
    roster_consts_init(&rc);
    const lp_mask claim_bits = UINT64_C(1) << LP_KIND_CLAIM;

    MemoryContext caller_ctx = CurrentMemoryContext;
    MemoryContext work_ctx = AllocSetContextCreate(caller_ctx, "laplace_chess_players", ALLOCSET_DEFAULT_SIZES);
    MemoryContext old_ctx = MemoryContextSwitchTo(work_ctx);

    RosterPlayerVec roster = { 0 };
    bool cached_page = false;
    lp_idmap *by_name = lp_idmap_sized(sizeof(int));
    text *result_text = NULL;

    PG_TRY();
    {
        if (search_len > 0) {
            lp_id sid;
            if (!lp_text_id(lp_pg_text_context(), search, (size_t)search_len, &sid)) {
                StringInfoData err;
                initStringInfo(&err);
                appendStringInfoString(&err, "{\"error\":\"search: no text\"}");
                MemoryContextSwitchTo(caller_ctx);
                result_text = cstring_to_text_with_len(err.data, err.len);
            } else {
                RosterIdVec values = { 0 };
                lp_idmap *val_once = lp_idmap_new();
                lp_id sids[4];
                int nsids = 0;
                sids[nsids++] = sid;
                lp_idmap_put(val_once, &sid, NULL);
                lp_push(&values, sid);
                /* Original plus three distinct legacy spelling probes. */
                {
                    char *vbuf=palloc((Size)search_len+1);
                    lp_id vid;
                    if (roster_ascii_lower(search, (size_t)search_len, vbuf) &&
                        lp_text_id(lp_pg_text_context(), vbuf, (size_t)search_len, &vid)) {
                        bool fr = false;
                        lp_idmap_put(val_once, &vid, &fr);
                        if (fr) { sids[nsids++] = vid; lp_push(&values, vid); }
                    }
                    if (roster_ascii_title(search, (size_t)search_len, vbuf) &&
                        lp_text_id(lp_pg_text_context(), vbuf, (size_t)search_len, &vid)) {
                        bool fr = false;
                        lp_idmap_put(val_once, &vid, &fr);
                        if (fr) { sids[nsids++] = vid; lp_push(&values, vid); }
                    }
                    if (roster_ascii_upper(search, (size_t)search_len, vbuf) &&
                        lp_text_id(lp_pg_text_context(), vbuf, (size_t)search_len, &vid)) {
                        bool fr = false;
                        lp_idmap_put(val_once, &vid, &fr);
                        if (fr) { sids[nsids++] = vid; lp_push(&values, vid); }
                    }
                    pfree(vbuf);
                }

                SuperstringCollect sc = { val_once, &values };
                lp_pg_holders_direct(sids, nsids, NULL, 0, true, -1, -1, 2, 0, 0, superstring_holder_hit, &sc);

                RosterIdVec cand_fnodes = { 0 };
                lp_idmap *cand_seen = lp_idmap_new();
                unsigned fide_q = 0;
                if (rc.has_fide_lex && roster_parse_uint(search, search_len, &fide_q) && fide_q > 0) {
                    lp_id fk[2] = { rc.fide, sid }, fnode;
                    lp_id_compose(fk, 2, &fnode);
                    bool fr = false;
                    lp_idmap_put(val_once, &fnode, &fr);
                    if (fr) lp_push(&values, fnode);
                    lp_idmap_put(cand_seen, &fnode, &fr);
                    if (fr) lp_push(&cand_fnodes, fnode);
                }

                if (rc.has_fide_lex) {
                    const lp_id rels[3] = { rc.fide_name, rc.chesscom_user, rc.lichess_user };
                    int base_n = (int)values.n;
                    /* One endpoint union. The arity-three reader verifies the
                     * logical middle against the entire relation set. */
                    FideReverseCollect frc = { values.v, base_n, cand_seen, &cand_fnodes };
                    lp_pg_claims_each_direct(values.v, base_n, -1, claim_bits,
                                             NULL, 0, 2, rels, lengthof(rels), 3, NULL, 0,
                                             fide_reverse_hit, &frc);
                }
                lp_idmap_free(cand_seen);

                lp_idmap *valid_fn = lp_idmap_sized(sizeof(lp_id));
                if (cand_fnodes.n > 0 && rc.has_fide_lex) {
                    VerifyFnodeCtx vfc = { rc.fide, valid_fn };
                    lp_pg_lookup_paths(cand_fnodes.v, cand_fnodes.n, false, verify_fnode_visit, &vfc);
                    size_t n_valid = lp_idmap_count(valid_fn);
                    if (n_valid > 0) {
                        const lp_id *fn_keys = lp_idmap_keys(valid_fn);
                        for (size_t i = 0; i < n_valid; i++) {
                            bool fr = false;
                            lp_idmap_put(val_once, &fn_keys[i], &fr);
                            if (fr) lp_push(&values, fn_keys[i]);
                        }
                        FnodeExpandCtx fec = { &rc, fn_keys, (int)n_valid, val_once, &values, by_name, &roster };
                        lp_pg_claims_each_direct(fn_keys, (int)n_valid, -1, claim_bits,
                                                 NULL, 0, 1, NULL, 0, 3, NULL, 0,
                                                 fnode_expand_hit, &fec);
                    }
                }
                lp_vec_free(&cand_fnodes);

                ensure_trunk_roster_cached(&rc,fcinfo->flinfo->fn_oid);
                if (g_roster_nitems > 0) {
                    /* Match both FIDE-expanded handles (val_once) and case-insensitive substrings directly against cached trunk roster */
                    ensure_roster_labels(work_ctx);
                    for (size_t i = 0; i < g_roster_nitems; i++) {
                        const CachedRosterItem *ci = &g_roster_items[i];
                        bool matched = (lp_idmap_find(val_once, &ci->player.name) >= 0) ||
                                       roster_ci_contains(ci->label, ci->label_len, search, search_len);
                        if (!matched) continue;
                        bool nf = false;
                        size_t slot = lp_idmap_put(by_name, &ci->player.name, &nf);
                        if (nf) {
                            *(int *)lp_idmap_at(by_name, slot) = (int)roster.n;
                            lp_push(&roster, ci->player);
                        } else {
                            RosterPlayer *ex = &roster.v[*(int *)lp_idmap_at(by_name, slot)];
                            if (ci->player.games > ex->games) ex->games = ci->player.games;
                            ex->has_fide |= ci->player.has_fide;
                        }
                    }
                }
                lp_idmap_free(valid_fn);
                lp_vec_free(&values);
                lp_idmap_free(val_once);
            }
        } else {
            ensure_trunk_roster_cached(&rc,fcinfo->flinfo->fn_oid);
            cached_page = g_roster_nitems != 0;

            /* Also include FIDE registered players when no played PGN trunks exist yet */
            if (!cached_page && roster.n == 0 && rc.has_fide_lex) {
                elog(DEBUG1, "Laplace roster: no played records, resolving registered names");
                UnfilteredFideCtx ufc = { &rc, by_name, &roster };
                lp_pg_claims_each_direct(&rc.fide_name, 1, -1, claim_bits,
                                         NULL, 0, 0, NULL, 0, 3, NULL, 0,
                                         unfiltered_fide_hit, &ufc);
            }
        }

        if (!result_text) {
            if (roster.n > 1)
                lp_sort(roster.v, roster.n, sizeof(RosterPlayer), cmp_roster_player);

            size_t total = cached_page ? g_roster_nitems : roster.n;
            size_t from = Min((size_t)off, total);
            size_t to = Min(from + (size_t)lim, total);
            size_t nshown = to - from;

            lp_vec(lp_id) shown = { 0 };
            for (size_t i = from; i < to; i++) lp_push(&shown, cached_page ? g_roster_items[i].player.name : roster.v[i].name);

            lp_idmap *name_labels = lp_idmap_sized(sizeof(PgLabelEntry));
            if (nshown > 0)
                lp_pg_realize_text_map(shown.v, nshown, PG_INT32_MAX, work_ctx, name_labels);

            PageFideLink *page_fide = (PageFideLink *)palloc0(sizeof(PageFideLink) * (nshown ? nshown : 1));
            if (nshown > 0 && rc.has_fide_lex) {
                PageFideCandVec cand_hits = { 0 };
                lp_idmap *cand_seen = lp_idmap_new();
                const lp_id rels[3] = { rc.fide_name, rc.chesscom_user, rc.lichess_user };
                RosterIdVec online_names = { 0 };
                RosterIntVec online_src = { 0 };
                for (size_t i = 0; i < nshown; i++) {
                    lp_push(&online_names, shown.v[i]);
                    lp_push(&online_src, (int)i);
                    const PgLabelEntry *lbl = (const PgLabelEntry *)lp_idmap_lookup(name_labels, &shown.v[i]);
                    if (lbl && lbl->text && lbl->len > 0) {
                        char *low=palloc((Size)lbl->len+1);
                        lp_id low_id;
                        if (roster_ascii_lower(lbl->text, (size_t)lbl->len, low) &&
                            lp_text_id(lp_pg_text_context(), low, (size_t)lbl->len, &low_id) &&
                            !lp_id_eq(&low_id, &shown.v[i])) {
                            lp_push(&online_names, low_id);
                            lp_push(&online_src, (int)i);
                        }
                        pfree(low);
                    }
                }
                for (int r = 0; r < 3; r++) {
                    const lp_id *qnames = (r == 0) ? shown.v : online_names.v;
                    const int *qmap = (r == 0) ? NULL : online_src.v;
                    int qn = (r == 0) ? (int)nshown : (int)online_names.n;
                    PageFideCandCtx pfcc = { qnames, qmap, qn, rels[r], &cand_hits, cand_seen };
                    lp_pg_claims_each_direct(qnames, qn, -1, claim_bits,
                                             NULL, 0, 2, &rels[r], 1, 3, NULL, 0,
                                             page_fide_cand_hit, &pfcc);
                }
                lp_vec_free(&online_names);
                lp_vec_free(&online_src);
                if (lp_idmap_count(cand_seen) > 0) {
                    lp_idmap *valid_fn = lp_idmap_sized(sizeof(lp_id));
                    VerifyFnodeCtx vfc = { rc.fide, valid_fn };
                    lp_pg_lookup_paths(lp_idmap_keys(cand_seen), lp_idmap_count(cand_seen), false, verify_fnode_visit, &vfc);

                    if (lp_idmap_count(valid_fn) > 0) {
                        lp_idmap *digit_req = lp_idmap_new();
                        for (size_t i = 0; i < lp_idmap_count(valid_fn); i++)
                            lp_idmap_put(digit_req, (const lp_id *)lp_idmap_at(valid_fn, i), NULL);
                        lp_idmap *digit_lbls = lp_idmap_sized(sizeof(PgLabelEntry));
                        lp_pg_realize_text_map(lp_idmap_keys(digit_req), lp_idmap_count(digit_req), PG_INT32_MAX, work_ctx, digit_lbls);
                        lp_idmap_free(digit_req);

                        uint8_t *state = (uint8_t *)palloc0(nshown);
                        for (size_t i = 0; i < cand_hits.n; i++) {
                            int s = cand_hits.v[i].src;
                            if (state[s] == 2) continue;
                            const lp_id *did = (const lp_id *)lp_idmap_lookup(valid_fn, &cand_hits.v[i].fnode);
                            if (!did) continue;
                            const PgLabelEntry *dl = (const PgLabelEntry *)lp_idmap_lookup(digit_lbls, did);
                            unsigned num = 0;
                            if (dl && dl->text && roster_parse_uint(dl->text, dl->len, &num) && num > 0) {
                                if (state[s] == 0) {
                                    state[s] = 1;
                                    page_fide[s].has_fide = 1;
                                    page_fide[s].fnode = cand_hits.v[i].fnode;
                                    int cp_len = dl->len < 31 ? dl->len : 31;
                                    memcpy(page_fide[s].digits, dl->text, (size_t)cp_len);
                                    page_fide[s].digits[cp_len] = '\0';
                                } else if (!lp_id_eq(&page_fide[s].fnode, &cand_hits.v[i].fnode)) {
                                    state[s] = 2;
                                    page_fide[s].has_fide = 0;
                                    page_fide[s].digits[0] = '\0';
                                }
                            }
                        }
                        lp_idmap_free(digit_lbls);

                        lp_vec(lp_id) u_fnodes = { 0 };
                        lp_idmap *u_map = lp_idmap_sized(sizeof(int));
                        for (size_t i = 0; i < nshown; i++) {
                            if (!page_fide[i].has_fide) continue;
                            bool fr = false;
                            size_t at = lp_idmap_put(u_map, &page_fide[i].fnode, &fr);
                            if (fr) {
                                *(int *)lp_idmap_at(u_map, at) = (int)u_fnodes.n;
                                lp_push(&u_fnodes, page_fide[i].fnode);
                            }
                        }
                        if (u_fnodes.n > 0) {
                            BestTitleEntry *best = (BestTitleEntry *)palloc0(sizeof(BestTitleEntry) * u_fnodes.n);
                            PageTitleCtx ptc = { &rc, u_fnodes.v, (int)u_fnodes.n, best };
                            lp_pg_claims_each_direct(u_fnodes.v, (int)u_fnodes.n, -1, claim_bits,
                                                     NULL, 0, 1, NULL, 0, 2, NULL, 0,
                                                     page_title_hit, &ptc);
                            for (size_t i = 0; i < nshown; i++) {
                                if (!page_fide[i].has_fide) continue;
                                const int *ui = (const int *)lp_idmap_lookup(u_map, &page_fide[i].fnode);
                                if (ui && best[*ui].has)
                                    page_fide[i].title = ROSTER_FIDE_TITLES[best[*ui].rank];
                            }
                        }
                        lp_idmap_free(u_map);
                        lp_vec_free(&u_fnodes);
                    }
                    lp_idmap_free(valid_fn);
                }
                lp_idmap_free(cand_seen);
                lp_vec_free(&cand_hits);
            }

            StringInfoData out;
            initStringInfo(&out);
            appendStringInfoString(&out, "{\"search\":");
            roster_json_cstr(&out, search, search_len);
            appendStringInfo(&out, ",\"offset\":%d,\"total\":%zu,\"players\":[", off, total);
            for (size_t i = 0; i < nshown; i++) {
                const RosterPlayer *pe = cached_page ? &g_roster_items[from + i].player : &roster.v[from + i];
                const PageFideLink *fl = &page_fide[i];
                const PgLabelEntry *nl = (const PgLabelEntry *)lp_idmap_lookup(name_labels, &pe->name);
                appendStringInfo(&out, "%s{\"name\":", i > 0 ? "," : "");
                if (nl && nl->text) roster_json_cstr(&out, nl->text, nl->len);
                else roster_json_cstr(&out, "", 0);
                appendStringInfo(&out, ",\"games\":" INT64_FORMAT ",\"games_complete\":true,\"fide_id\":",pe->games);
                if (fl->has_fide && fl->digits[0]) roster_json_cstr(&out, fl->digits, (int)strlen(fl->digits));
                else appendStringInfoString(&out, "null");
                appendStringInfoString(&out, ",\"title\":");
                if (fl->has_fide && fl->title) roster_json_cstr(&out, fl->title, (int)strlen(fl->title));
                else appendStringInfoString(&out, "null");
                appendStringInfoChar(&out, '}');
            }
            appendStringInfoString(&out, "]}");

            MemoryContextSwitchTo(caller_ctx);
            result_text = cstring_to_text_with_len(out.data, out.len);
        }
    }
    PG_FINALLY();
    {
        MemoryContextSwitchTo(old_ctx);
        lp_idmap_free(by_name);
        lp_vec_free(&roster);
        MemoryContextDelete(work_ctx);
        if (search_len > 0) pfree(search);
    }
    PG_END_TRY();

    PG_RETURN_TEXT_P(result_text);
}

