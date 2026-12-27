#include "chess_roster_internal.h"

typedef struct {
    RosterPlayer player;
    char *label;
    int label_len;
} CachedRosterItem;

static MemoryContext g_roster_cache_ctx = NULL;
static lp_id g_roster_trunk_sig = { { 0 } };
static size_t g_roster_trunk_count = 0;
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

static void ensure_trunk_roster_cached(const RosterConsts *rc, const RosterIdVec *trunks)
{
    lp_id sig = compute_trunks_sig(trunks->v, trunks->n);
    if (g_roster_valid && g_roster_trunk_count == trunks->n && lp_id_eq(&g_roster_trunk_sig, &sig))
        return;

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

    if (trunks->n > 0) {
        RosterIdVec level = { 0 };
        RosterIdVec held_recs = { 0 };
        lp_idmap *seen = lp_idmap_new();
        for (size_t i = 0; i < trunks->n; i++) {
            bool fr = false;
            lp_idmap_put(seen, &trunks->v[i], &fr);
            if (fr) lp_push(&level, trunks->v[i]);
        }
        for (int depth = 0; depth < 12 && level.n > 0; depth++) {
            CHECK_FOR_INTERRUPTS();
            RosterIdVec next = { 0 };
            WalkContainerCtx wcc = { depth, seen, &next, &held_recs };
            lp_pg_lookup_paths(level.v, level.n, false, walk_container_visit, &wcc);
            lp_vec_free(&level);
            level = next;
        }
        lp_vec_free(&level);
        lp_idmap_free(seen);

        elog(DEBUG1, "Laplace roster: %zu trunks, %zu distinct records", trunks->n, held_recs.n);
        if (held_recs.n > 0) {
            lp_idmap *rec_once = lp_idmap_new();
            RosterIdVec direct_meta_cands = { 0 };
            RosterIdVec wrapped_games = { 0 };
            UnwrapRecCtx urc = { rec_once, &direct_meta_cands, &wrapped_games };
            lp_pg_lookup_paths(held_recs.v, held_recs.n, false, unwrap_rec_visit, &urc);
            elog(DEBUG1, "Laplace roster: %zu direct metadata candidates, %zu wrapped games",
                 direct_meta_cands.n, wrapped_games.n);
            lp_idmap_free(rec_once);
            lp_vec_free(&held_recs);

            lp_idmap *meta_counts = lp_idmap_sized(sizeof(int64));
            for (size_t i = 0; i < direct_meta_cands.n; i++)
                (*(int64 *)lp_idmap_get(meta_counts, &direct_meta_cands.v[i], NULL))++;
            lp_vec_free(&direct_meta_cands);

            if (wrapped_games.n > 0) {
                GameToMetaCtx gmc = { meta_counts };
                lp_pg_lookup_paths(wrapped_games.v, wrapped_games.n, false, game_to_meta_visit, &gmc);
            }
            lp_vec_free(&wrapped_games);

            elog(DEBUG1, "Laplace roster: %zu distinct metadata handles", lp_idmap_count(meta_counts));
            if (lp_idmap_count(meta_counts) > 0) {
                lp_idmap *pair_counts = lp_idmap_sized(sizeof(int64));
                MetaToPairCtx mpc = { rc, meta_counts, pair_counts };
                lp_pg_lookup_paths(lp_idmap_keys(meta_counts), lp_idmap_count(meta_counts), false, meta_to_pair_visit, &mpc);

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
            lp_idmap_free(meta_counts);
        }
    }

    if (tmp_roster.n > 1)
        lp_sort(tmp_roster.v, tmp_roster.n, sizeof(RosterPlayer), cmp_roster_player);

    g_roster_cache_ctx = AllocSetContextCreate(TopMemoryContext, "laplace_chess_roster_cache", ALLOCSET_DEFAULT_SIZES);
    if (tmp_roster.n > 0) {
        g_roster_items = (CachedRosterItem *)MemoryContextAllocZero(g_roster_cache_ctx, sizeof(CachedRosterItem) * tmp_roster.n);
        for (size_t i = 0; i < tmp_roster.n; i++)
            g_roster_items[i].player = tmp_roster.v[i];
    }
    g_roster_nitems = tmp_roster.n;
    elog(DEBUG1, "Laplace roster: %zu ranked players", g_roster_nitems);
    g_roster_trunk_sig = sig;
    g_roster_trunk_count = trunks->n;
    g_roster_valid = true;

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

    RosterConsts rc;
    roster_consts_init(&rc);
    const lp_mask tuple_bits = UINT64_C(1) << LP_KIND_TUPLE;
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
                    for (int r = 0; r < 3; r++) {
                        FideReverseCollect frc = { values.v, base_n, rels[r], cand_seen, &cand_fnodes };
                        lp_pg_claims_each_direct(values.v, base_n, -1, claim_bits,
                                                 NULL, 0, 2, &rels[r], 1, 3, NULL, 0,
                                                 fide_reverse_hit, &frc);
                    }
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

                RosterIdVec trunks = { 0 };
                discover_chess_trunks_direct(&rc, work_ctx, &trunks);
                if (trunks.n > 0) {
                    /* Match both FIDE-expanded handles (val_once) and case-insensitive substrings directly against cached trunk roster */
                    ensure_trunk_roster_cached(&rc, &trunks);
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
                    lp_idmap_free(valid_fn);
                    lp_vec_free(&values);
                    lp_idmap_free(val_once);
                } else {
                    lp_idmap_free(val_once);
                    RosterIdVec seat_ids = { 0 };
                    RosterIntVec seat_owner = { 0 };
                    lp_idmap *seat_owners = lp_idmap_sized(sizeof(int));
                    if (values.n > 0) {
                        SearchSeatCtx ssc = { &rc, values.v, (int)values.n, valid_fn, by_name, &roster, seat_owners, &seat_ids, &seat_owner };
                        lp_pg_holders_direct(values.v, (int)values.n, NULL, 0, true, -1, -1, 2, tuple_bits, 0, search_seat_hit, &ssc);
                    }
                    lp_idmap_free(valid_fn);
                    lp_vec_free(&values);

                    if (seat_ids.n > 0 && roster.n > 0) {
                        PairOwnerVec pairs = { 0 };
                        SearchPairCtx spc = { seat_owners, &pairs };
                        lp_pg_holders_direct(seat_ids.v, (int)seat_ids.n, NULL, 0, false, -1, -1, 2, tuple_bits, 0, search_pair_hit, &spc);
                        if (pairs.n > 0) {
                            RosterIdVec u_pairs = { 0 };
                            RosterIntVec pair_head = { 0 };
                            int *pair_next = (int *)palloc(sizeof(int) * pairs.n);
                            lp_idmap *pair_idx = lp_idmap_sized(sizeof(int));
                            for (size_t i = 0; i < pairs.n; i++) {
                                bool fr = false;
                                size_t at = lp_idmap_put(pair_idx, &pairs.v[i].pair, &fr);
                                int u;
                                if (fr) {
                                    u = (int)u_pairs.n;
                                    *(int *)lp_idmap_at(pair_idx, at) = u;
                                    lp_push(&u_pairs, pairs.v[i].pair);
                                    lp_push(&pair_head, -1);
                                } else {
                                    u = *(int *)lp_idmap_at(pair_idx, at);
                                }
                                pair_next[i] = pair_head.v[u];
                                pair_head.v[u] = (int)i;
                            }
                            MetaUPairVec metas = { 0 };
                            SearchMetaCtx smc = { &rc, pair_idx, &metas };
                            lp_pg_holders_direct(u_pairs.v, (int)u_pairs.n, NULL, 0, false, -1, -1, 2, tuple_bits, 1, search_meta_hit, &smc);
                            if (metas.n > 0) {
                                RosterIdVec u_metas = { 0 };
                                RosterIntVec meta_head = { 0 };
                                int *meta_next = (int *)palloc(sizeof(int) * metas.n);
                                lp_idmap *meta_idx = lp_idmap_sized(sizeof(int));
                                for (size_t i = 0; i < metas.n; i++) {
                                    bool fr = false;
                                    size_t at = lp_idmap_put(meta_idx, &metas.v[i].meta, &fr);
                                    int um;
                                    if (fr) {
                                        um = (int)u_metas.n;
                                        *(int *)lp_idmap_at(meta_idx, at) = um;
                                        lp_push(&u_metas, metas.v[i].meta);
                                        lp_push(&meta_head, -1);
                                    } else {
                                        um = *(int *)lp_idmap_at(meta_idx, at);
                                    }
                                    meta_next[i] = meta_head.v[um];
                                    meta_head.v[um] = (int)i;
                                }
                                GameUMetaVec games = { 0 };
                                SearchGameCtx sgc = { meta_idx, &games };
                                lp_pg_holders_direct(u_metas.v, (int)u_metas.n, NULL, 0, false, -1, -1, 2, 0, 0, search_game_hit, &sgc);
                                lp_strmap *og_seen = lp_strmap_sized(1);
                                for (size_t i = 0; i < games.n; i++) {
                                    for (int mi = meta_head.v[games.v[i].u_meta]; mi >= 0; mi = meta_next[mi]) {
                                        int up = metas.v[mi].u_pair;
                                        for (int pi = pair_head.v[up]; pi >= 0; pi = pair_next[pi]) {
                                            int owner = pairs.v[pi].owner;
                                            uint8_t key[20];
                                            memcpy(key, games.v[i].rec.b, 16);
                                            memcpy(key + 16, &owner, 4);
                                            bool fr = false;
                                            lp_strmap_put(og_seen, key, sizeof(key), &fr);
                                            if (fr) roster.v[owner].games++;
                                        }
                                    }
                                }
                                lp_strmap_free(og_seen);
                                lp_vec_free(&games);
                                lp_idmap_free(meta_idx);
                                lp_vec_free(&meta_head);
                                lp_vec_free(&u_metas);
                            }
                            lp_vec_free(&metas);
                            lp_idmap_free(pair_idx);
                            lp_vec_free(&pair_head);
                            lp_vec_free(&u_pairs);
                        }
                        lp_vec_free(&pairs);
                    }
                    lp_idmap_free(seat_owners);
                    lp_vec_free(&seat_ids);
                    lp_vec_free(&seat_owner);
                }
                lp_vec_free(&trunks);

                size_t keep = 0;
                for (size_t i = 0; i < roster.n; i++) {
                    if (roster.v[i].games > 0 || roster.v[i].has_fide || roster.v[i].capped)
                        roster.v[keep++] = roster.v[i];
                }
                roster.n = keep;
            }
        } else {
            /* Unfiltered roster: trunk-signature-verified cache over chess witness trunks */
            RosterIdVec trunks = { 0 };
            discover_chess_trunks_direct(&rc, work_ctx, &trunks);
            if (trunks.n > 0) {
                ensure_trunk_roster_cached(&rc, &trunks);
                cached_page = g_roster_nitems != 0;
            }
            lp_vec_free(&trunks);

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
                appendStringInfo(&out, ",\"games\":" INT64_FORMAT ",\"games_complete\":%s,\"fide_id\":",
                                 pe->games, pe->capped ? "false" : "true");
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

