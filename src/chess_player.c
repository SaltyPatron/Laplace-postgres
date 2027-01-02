#include "chess_read_internal.h"

/* Single shared JSON emitter used for both DSM cache hits and cold builds,
 * ensuring bit-identical JSON across cached and uncached pages while realizing
 * display labels live for the caller's authorized snapshot. */
static text *emit_chess_player_json(const ChessRecord *overall,
                                    const ChessRecord by_side[2],
                                    const ChessElo *elos, size_t n_elos,
                                    const ChessRival *rivals, size_t n_rivals,
                                    const ChessAliasCount *aliases, size_t n_aliases,
                                    const CachedChessGame *games, size_t n_games,
                                    const char *dates, size_t dates_bytes,
                                    int32 lim, int32 off, int32 opp_lim,
                                    MemoryContext work_ctx, MemoryContext caller_ctx,
                                    lp_idmap *emit_lbl_req, lp_idmap *emit_labels)
{
    size_t n_opp = n_rivals < (size_t)opp_lim ? n_rivals : (size_t)opp_lim;
    for (size_t i = 0; i < n_opp; i++)
        lp_idmap_put(emit_lbl_req, &rivals[i].name, NULL);

    size_t from = (size_t)off < n_games ? (size_t)off : n_games;
    size_t to = from + (size_t)lim < n_games ? from + (size_t)lim : n_games;
    for (size_t i = from; i < to; i++) {
        const CachedChessGame *g = &games[i];
        if (g->flags & CG_FLAG_HAS_WHITE) lp_idmap_put(emit_lbl_req, &g->white_name, NULL);
        if (g->flags & CG_FLAG_HAS_BLACK) lp_idmap_put(emit_lbl_req, &g->black_name, NULL);
        if (g->flags & CG_FLAG_HAS_EVENT) lp_idmap_put(emit_lbl_req, &g->event_id, NULL);
        if (g->flags & CG_FLAG_HAS_ECO)   lp_idmap_put(emit_lbl_req, &g->eco_id, NULL);
    }
    if (lp_idmap_count(emit_lbl_req) > 0) {
        lp_pg_realize_text_map(lp_idmap_keys(emit_lbl_req), lp_idmap_count(emit_lbl_req),
                               512, work_ctx, emit_labels);
    }

    StringInfoData out;
    initStringInfo(&out);
    appendStringInfoString(&out, "{\"games_complete\":true");
    json_append_record(&out, "overall", overall);
    json_append_record(&out, "as_white", &by_side[0]);
    json_append_record(&out, "as_black", &by_side[1]);

    if (n_elos > 0)
        appendStringInfo(&out, ",\"peak_rating\":%d", elos[0].rating);
    else
        appendStringInfoString(&out, ",\"peak_rating\":null");

    appendStringInfoString(&out, ",\"ratings\":[");
    for (size_t i = 0; i < n_elos; i++) {
        appendStringInfo(&out, "%s{\"rating\":%d,\"games\":" INT64_FORMAT "}",
                         i ? "," : "", elos[i].rating, elos[i].games);
    }

    appendStringInfo(&out, "],\"opponents_total\":%zu,\"opponents\":[", n_rivals);
    for (size_t i = 0; i < n_opp; i++) {
        const PgLabelEntry *le = (const PgLabelEntry *)lp_idmap_lookup(emit_labels, &rivals[i].name);
        const ChessRecord *rr = &rivals[i].r;
        int64 scored = rr->wins + rr->draws + rr->losses;
        appendStringInfoString(&out, i ? ",{\"name\":" : "{\"name\":");
        if (le && le->text) json_append_cstr_len(&out, le->text, le->len);
        else appendStringInfoString(&out, "\"\"");
        appendStringInfo(&out, ",\"games\":" INT64_FORMAT ",\"wins\":" INT64_FORMAT
                               ",\"draws\":" INT64_FORMAT ",\"losses\":" INT64_FORMAT
                               ",\"unscored\":" INT64_FORMAT ",\"score\":",
                         rr->games, rr->wins, rr->draws, rr->losses, rr->unscored);
        if (scored > 0)
            appendStringInfo(&out, "%.6g}", ((double)rr->wins + (double)rr->draws / 2.0) / (double)scored);
        else
            appendStringInfoString(&out, "null}");
    }

    appendStringInfoString(&out, "],\"alias_counts\":[");
    for (size_t i = 0; i < n_aliases; i++) {
        appendStringInfoString(&out, i ? ",{\"id\":" : "{\"id\":");
        json_append_id_hex(&out, &aliases[i].id);
        appendStringInfo(&out, ",\"games\":" INT64_FORMAT "}", aliases[i].games);
    }

    appendStringInfo(&out, "],\"total\":%zu,\"offset\":%d,\"games\":[", n_games, off);
    for (size_t i = from; i < to; i++) {
        if (((i - from) & 4095u) == 0) CHECK_FOR_INTERRUPTS();
        const CachedChessGame *g = &games[i];

        appendStringInfoString(&out, i > from ? ",{\"id\":" : "{\"id\":");
        json_append_id_hex(&out, &g->rec);
        appendStringInfoString(&out, ",\"line\":");
        if (g->flags & CG_FLAG_HAS_LINE) json_append_id_hex(&out, &g->line);
        else appendStringInfoString(&out, "null");
        appendStringInfo(&out, ",\"replays\":%s", (g->flags & CG_FLAG_REPLAYS) ? "true" : "false");

        appendStringInfoString(&out, ",\"white\":");
        if (g->flags & CG_FLAG_HAS_WHITE) {
            const PgLabelEntry *le = (const PgLabelEntry *)lp_idmap_lookup(emit_labels, &g->white_name);
            if (le && le->text) json_append_cstr_len(&out, le->text, le->len);
            else appendStringInfoString(&out, "null");
        } else {
            appendStringInfoString(&out, "null");
        }

        appendStringInfoString(&out, ",\"black\":");
        if (g->flags & CG_FLAG_HAS_BLACK) {
            const PgLabelEntry *le = (const PgLabelEntry *)lp_idmap_lookup(emit_labels, &g->black_name);
            if (le && le->text) json_append_cstr_len(&out, le->text, le->len);
            else appendStringInfoString(&out, "null");
        } else {
            appendStringInfoString(&out, "null");
        }

        appendStringInfoString(&out, ",\"result\":");
        json_append_cstr(&out, chess_result_str(g->res_cp));

        appendStringInfoString(&out, ",\"date\":");
        const char *dstr = ((g->flags & CG_FLAG_HAS_DATE) && g->date_off > 0 && g->date_off < dates_bytes)
            ? (dates + g->date_off)
            : NULL;
        json_append_cstr(&out, dstr);

        appendStringInfoString(&out, ",\"event\":");
        if (g->flags & CG_FLAG_HAS_EVENT) {
            const PgLabelEntry *le = (const PgLabelEntry *)lp_idmap_lookup(emit_labels, &g->event_id);
            if (le && le->text) json_append_cstr_len(&out, le->text, le->len);
            else appendStringInfoString(&out, "null");
        } else {
            appendStringInfoString(&out, "null");
        }

        appendStringInfoString(&out, ",\"eco\":");
        if (g->flags & CG_FLAG_HAS_ECO) {
            const PgLabelEntry *le = (const PgLabelEntry *)lp_idmap_lookup(emit_labels, &g->eco_id);
            if (le && le->text) json_append_cstr_len(&out, le->text, le->len);
            else appendStringInfoString(&out, "null");
        } else {
            appendStringInfoString(&out, "null");
        }

        bool as_w = (g->side != 1u);
        bool both_s = (g->side == 2u);
        bool has_opp = (g->side == 1u) ? ((g->flags & CG_FLAG_HAS_WHITE) != 0) : ((g->flags & CG_FLAG_HAS_BLACK) != 0);
        const lp_id *opp_name = (g->side == 1u) ? &g->white_name : &g->black_name;
        appendStringInfo(&out, ",\"as_white\":%s,\"both_sides\":%s,\"opponent\":",
                         as_w ? "true" : "false", both_s ? "true" : "false");
        if (has_opp) {
            const PgLabelEntry *le = (const PgLabelEntry *)lp_idmap_lookup(emit_labels, opp_name);
            if (le && le->text) json_append_cstr_len(&out, le->text, le->len);
            else appendStringInfoString(&out, "null");
        } else {
            appendStringInfoString(&out, "null");
        }

        int outcome = -1;
        if (g->res_cp == '=') outcome = 1;
        else if (!both_s && g->res_cp == '1') outcome = as_w ? 2 : 0;
        else if (!both_s && g->res_cp == '0') outcome = as_w ? 0 : 2;
        if (outcome >= 0) appendStringInfo(&out, ",\"outcome\":%d}", outcome);
        else appendStringInfoString(&out, ",\"outcome\":null}");
    }
    appendStringInfoString(&out, "]}");

    MemoryContext old = MemoryContextSwitchTo(caller_ctx);
    text *result_text = cstring_to_text_with_len(out.data, out.len);
    MemoryContextSwitchTo(old);
    pfree(out.data);
    return result_text;
}

/* ---------------------------------------------------------------- SQL entry point */

PG_FUNCTION_INFO_V1(laplace_chess_player);
Datum laplace_chess_player(PG_FUNCTION_ARGS)
{
    if (PG_ARGISNULL(0))
        ereport(ERROR, (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
                        errmsg("laplace_chess_player: name_ids cannot be null")));

    int n_names = 0;
    /* A confirmed registration can have no unambiguous untagged aliases. */
    lp_id *name_ids = lp_pg_parse_bytea_ids(PG_GETARG_ARRAYTYPE_P(0), &n_names,
        "laplace_chess_player", PG_NARGS() > 1 && !PG_ARGISNULL(1), false);

    bool has_fide_node = false;
    lp_id fide_node = { { 0 } };
    if (PG_NARGS() > 1 && !PG_ARGISNULL(1)) {
        bytea *fb = PG_GETARG_BYTEA_PP(1);
        size_t flen = (size_t)VARSIZE_ANY_EXHDR(fb);
        if (flen != sizeof(lp_id)) {
            pfree(name_ids);
            ereport(ERROR, (errcode(ERRCODE_INVALID_BINARY_REPRESENTATION),
                            errmsg("laplace_chess_player: fide_node must be 16 bytes (got %zu)", flen)));
        }
        memcpy(fide_node.b, VARDATA_ANY(fb), sizeof(lp_id));
        has_fide_node = true;
    }

    int32 lim = (PG_NARGS() > 2 && !PG_ARGISNULL(2)) ? PG_GETARG_INT32(2) : 25;
    int32 off = (PG_NARGS() > 3 && !PG_ARGISNULL(3)) ? PG_GETARG_INT32(3) : 0;
    int32 opp_lim = (PG_NARGS() > 4 && !PG_ARGISNULL(4)) ? PG_GETARG_INT32(4) : 25;

    if (lim < 1) {
        pfree(name_ids);
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_chess_player: lim must be positive (got %d)", lim)));
    }
    if (off < 0) {
        pfree(name_ids);
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_chess_player: off must be >= 0 (got %d)", off)));
    }
    if (opp_lim < 0) {
        pfree(name_ids);
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_chess_player: opp_lim must be nonnegative (got %d)", opp_lim)));
    }

    ChessCodepoints cp;
    chess_codepoints_init(&cp);

    MemoryContext caller_ctx = CurrentMemoryContext;
    MemoryContext work_ctx = AllocSetContextCreate(caller_ctx, "laplace_chess_player", ALLOCSET_DEFAULT_SIZES);

    lp_idmap *name_key_set = lp_idmap_new();
    lp_idmap *probe_keys = lp_idmap_new();
    lp_idmap *own_seats = lp_idmap_sized(sizeof(uint8_t));
    lp_idmap *all_seats = lp_idmap_sized(sizeof(ChessSeat));
    lp_idmap *missing_seats = lp_idmap_new();
    lp_idmap *pair_map = lp_idmap_sized(sizeof(ChessPair));
    lp_idmap *meta_map = lp_idmap_sized(sizeof(ChessMeta));
    lp_idmap *rival_at = lp_idmap_sized(sizeof(int32_t));
    lp_idmap *elo_counts = lp_idmap_sized(sizeof(int64));
    lp_idmap *alias_map = lp_idmap_sized(sizeof(int64));
    lp_idmap *date_map = lp_idmap_sized(sizeof(ChessDateInfo));
    lp_idmap *date_part_req = lp_idmap_new();
    lp_idmap *date_labels = lp_idmap_sized(sizeof(PgLabelEntry));
    lp_idmap *elo_labels = lp_idmap_sized(sizeof(PgLabelEntry));
    lp_idmap *emit_lbl_req = lp_idmap_new();
    lp_idmap *emit_labels = lp_idmap_sized(sizeof(PgLabelEntry));

    ChessGameVec games = { 0 };
    lp_vec(ChessRival) rivals = { 0 };
    lp_vec(ChessElo) elos = { 0 };
    lp_vec(ChessAliasCount) aliases = { 0 };

    dsm_segment *cached_seg = NULL;
    CachedChessGame *flat_games = NULL;
    text *result_text = NULL;
    const lp_mask tuple_bits = UINT64_C(1) << LP_KIND_TUPLE;

    PG_TRY();
    {
        /* Build unique probe key set */
        for (int i = 0; i < n_names; i++) {
            lp_idmap_put(name_key_set, &name_ids[i], NULL);
            lp_idmap_put(probe_keys, &name_ids[i], NULL);
        }
        if (has_fide_node)
            lp_idmap_put(probe_keys, &fide_node, NULL);

        PlayerCacheKey cache_key;
        bool cache_eligible = chess_player_cache_key(
            lp_idmap_keys(name_key_set), lp_idmap_count(name_key_set),
            has_fide_node, has_fide_node ? &fide_node : NULL, &cache_key);

        if (cache_eligible) {
            const PlayerCacheBlob *blob = NULL;
            cached_seg = chess_player_cache_attach(&cache_key, &blob);
            if (cached_seg && blob) {
                const char *base = (const char *)blob;
                Size off_elos    = sizeof(PlayerCacheBlob);
                Size off_rivals  = off_elos + blob->n_elos * sizeof(ChessElo);
                Size off_aliases = off_rivals + blob->n_rivals * sizeof(ChessRival);
                Size off_games   = off_aliases + blob->n_aliases * sizeof(ChessAliasCount);
                Size off_dates   = off_games + blob->n_games * sizeof(CachedChessGame);

                result_text = emit_chess_player_json(
                    &blob->overall, blob->by_side,
                    (const ChessElo *)(base + off_elos), blob->n_elos,
                    (const ChessRival *)(base + off_rivals), blob->n_rivals,
                    (const ChessAliasCount *)(base + off_aliases), blob->n_aliases,
                    (const CachedChessGame *)(base + off_games), blob->n_games,
                    base + off_dates, blob->dates_bytes,
                    lim, off, opp_lim, work_ctx, caller_ctx,
                    emit_lbl_req, emit_labels);
                goto emit_done;
            }
        }

        TimestampTz t0 = GetCurrentTimestamp();
        /* ---- Wave 1: Seats ([name, elo] or [fide, name, elo], tiers 2..4) ---- */
        Wave1SeatCtx w1 = {
            .name_key_set = name_key_set,
            .has_fide_node = has_fide_node,
            .fide_node = fide_node,
            .cp = &cp,
            .own_seats = own_seats,
            .all_seats = all_seats,
            .min_tier = -1,
            .max_tier = -1
        };
        lp_pg_holders_bounded_direct(lp_idmap_keys(probe_keys), (int)lp_idmap_count(probe_keys),
                                     NULL, 0, false, -1, 4, -1, 2, tuple_bits, 0,
                                     wave1_seat_hit, &w1);
        TimestampTz t1 = GetCurrentTimestamp();

        /* ---- Wave 2: Seat pairs ([seat_0, seat_1]) + tier-bounded opponent seats ---- */
        Wave2PairCtx w2 = {
            .own_seats = own_seats,
            .all_seats = all_seats,
            .missing_seats = missing_seats,
            .pair_map = pair_map,
            .min_tier = -1
        };
        if (lp_idmap_count(own_seats) > 0) {
            int16 floor2 = (w1.min_tier >= 0 && w1.min_tier < 255) ? w1.min_tier : -1;
            lp_pg_holders_bounded_direct(lp_idmap_keys(own_seats), (int)lp_idmap_count(own_seats),
                                         NULL, 0, false, floor2, 5, -1, 2, tuple_bits, 0,
                                         wave2_pair_hit, &w2);
        }
        TimestampTz t2 = GetCurrentTimestamp();
        if (lp_idmap_count(missing_seats) > 0) {
            OppSeatCtx octx = { .cp = &cp, .all_seats = all_seats };
            lp_pg_lookup_paths_tiers(lp_idmap_keys(missing_seats), lp_idmap_count(missing_seats),
                                     false, 2, 4, opp_seat_visit, &octx);
        }
        TimestampTz t2b = GetCurrentTimestamp();

        /* ---- Wave 3: Meta 10-tuples ([seats, result, date, event, ..., eco, ...], tiers 4..6) ---- */
        Wave3MetaCtx w3 = {
            .cp = &cp,
            .pair_map = pair_map,
            .meta_map = meta_map,
            .min_tier = -1
        };
        if (lp_idmap_count(pair_map) > 0) {
            size_t npairs = lp_idmap_count(pair_map);
            lp_vec(lp_id) bucket = { 0 };
            for (int16 tb = 0; tb <= 5; tb++) {
                bucket.n = 0;
                for (size_t i = 0; i < npairs; i++) {
                    const ChessPair *pi = (const ChessPair *)lp_idmap_at(pair_map, i);
                    int16 pt = pi->tier >= 0 ? pi->tier : (w2.min_tier >= 0 ? w2.min_tier : 0);
                    if (pt == tb) lp_push(&bucket, *lp_idmap_key(pair_map, i));
                }
                if (bucket.n > 0) {
                    lp_pg_holders_bounded_direct(bucket.v, (int)bucket.n,
                                                 NULL, 0, false, tb, 6, -1, 2, tuple_bits, 1,
                                                 wave3_meta_hit, &w3);
                }
            }
            lp_vec_free(&bucket);
        }
        TimestampTz t3 = GetCurrentTimestamp();

        /* ---- Wave 4: Game records ([line, meta(, clocks, notes)] | [meta, raw], tiers 5..7) ---- */
        if (lp_idmap_count(meta_map) > 0) {
            lp_idmap *seen_recs = lp_idmap_new();
            Wave4GameCtx w4 = {
                .pair_map = pair_map,
                .meta_map = meta_map,
                .seen_recs = seen_recs,
                .games = &games
            };
            size_t nmetas = lp_idmap_count(meta_map);
            lp_vec(lp_id) bucket = { 0 };
            for (int16 tb = 0; tb <= 6; tb++) {
                bucket.n = 0;
                for (size_t i = 0; i < nmetas; i++) {
                    const ChessMeta *mi = (const ChessMeta *)lp_idmap_at(meta_map, i);
                    int16 mt = mi->tier >= 0 ? mi->tier : (w3.min_tier >= 0 ? w3.min_tier : 0);
                    if (mt == tb) lp_push(&bucket, *lp_idmap_key(meta_map, i));
                }
                if (bucket.n > 0) {
                    lp_pg_holders_bounded_direct(bucket.v, (int)bucket.n,
                                                 NULL, 0, false, tb, 7, -1, 2, 0, 0,
                                                 wave4_game_hit, &w4);
                }
            }
            lp_vec_free(&bucket);
            lp_idmap_free(seen_recs);
        }
        TimestampTz t4 = GetCurrentTimestamp();
        elog(DEBUG1,
             "laplace_chess_player waves: w1=%zu seats (%.1f ms, min_t=%d) w2=%zu pairs (%.1f ms, min_t=%d) opp=%zu (%.1f ms) w3=%zu metas (%.1f ms, min_t=%d) w4=%zu games (%.1f ms)",
             lp_idmap_count(own_seats), (double)(t1 - t0) / 1000.0, (int)w1.min_tier,
             lp_idmap_count(pair_map), (double)(t2 - t1) / 1000.0, (int)w2.min_tier,
             lp_idmap_count(missing_seats), (double)(t2b - t2) / 1000.0,
             lp_idmap_count(meta_map), (double)(t3 - t2b) / 1000.0, (int)w3.min_tier,
             games.n, (double)(t4 - t3) / 1000.0);

        /* ---- Single-pass aggregation over all matched games ---- */
        ChessRecord overall = { 0 };
        ChessRecord by_side[2] = { { 0 }, { 0 } };

        for (size_t i = 0; i < games.n; i++) {
            if ((i & 4095u) == 0) CHECK_FOR_INTERRUPTS();
            const ChessGame *g = &games.v[i];
            const ChessMeta *mi = (const ChessMeta *)lp_idmap_at(meta_map, (size_t)g->meta_idx);
            const ChessPair *pi = (const ChessPair *)lp_idmap_at(pair_map, (size_t)mi->pair_idx);

            if (g->side == 2u) {
                const ChessSeat *s0 = (const ChessSeat *)lp_idmap_lookup(all_seats, &pi->seat[0]);
                const ChessSeat *s1 = (const ChessSeat *)lp_idmap_lookup(all_seats, &pi->seat[1]);
                record_tally_both(&overall, mi->res_cp);
                record_tally(&by_side[0], mi->res_cp, 0);
                record_tally(&by_side[1], mi->res_cp, 1);

                if (s0 && s0->has_name) {
                    int64 *ac = (int64 *)lp_idmap_get(alias_map, &s0->name, NULL);
                    (*ac)++;
                }
                if (s1 && s1->has_name && !(s0 && s0->has_name && lp_id_eq(&s0->name, &s1->name))) {
                    int64 *ac = (int64 *)lp_idmap_get(alias_map, &s1->name, NULL);
                    (*ac)++;
                }
                if (s0 && s0->has_elo) {
                    int64 *ec = (int64 *)lp_idmap_get(elo_counts, &s0->elo, NULL);
                    (*ec)++;
                }
                if (s1 && s1->has_elo && !(s0 && s0->has_elo && lp_id_eq(&s0->elo, &s1->elo))) {
                    int64 *ec = (int64 *)lp_idmap_get(elo_counts, &s1->elo, NULL);
                    (*ec)++;
                }
                if (s1 && s1->has_name && !lp_id_eq(&s1->name, &cp.qmark)) {
                    bool fresh = false;
                    size_t at = lp_idmap_put(rival_at, &s1->name, &fresh);
                    int32_t *ridx = (int32_t *)lp_idmap_at(rival_at, at);
                    if (fresh) {
                        *ridx = (int32_t)rivals.n;
                        ChessRival *rv = lp_vec_add(&rivals);
                        rv->name = s1->name;
                    }
                    record_tally_both(&rivals.v[*ridx].r, mi->res_cp);
                }
            } else {
                const ChessSeat *own = (const ChessSeat *)lp_idmap_lookup(all_seats, &pi->seat[g->side]);
                const ChessSeat *opp = (const ChessSeat *)lp_idmap_lookup(all_seats, &pi->seat[1u - g->side]);

                record_tally(&overall, mi->res_cp, g->side);
                record_tally(&by_side[g->side], mi->res_cp, g->side);

                if (own) {
                    if (own->has_name) {
                        int64 *ac = (int64 *)lp_idmap_get(alias_map, &own->name, NULL);
                        (*ac)++;
                    }
                    if (own->has_elo) {
                        int64 *ec = (int64 *)lp_idmap_get(elo_counts, &own->elo, NULL);
                        (*ec)++;
                    }
                }
                if (opp && opp->has_name && !lp_id_eq(&opp->name, &cp.qmark)) {
                    bool fresh = false;
                    size_t at = lp_idmap_put(rival_at, &opp->name, &fresh);
                    int32_t *ridx = (int32_t *)lp_idmap_at(rival_at, at);
                    if (fresh) {
                        *ridx = (int32_t)rivals.n;
                        ChessRival *rv = lp_vec_add(&rivals);
                        rv->name = opp->name;
                    }
                    record_tally(&rivals.v[*ridx].r, mi->res_cp, g->side);
                }
            }
            if (mi->has_date) {
                lp_idmap_put(date_map, &mi->date_id, NULL);
            }
        }

        /* ---- Batch-realize unique Elos & sort descending ---- */
        size_t nelo_ids = lp_idmap_count(elo_counts);
        if (nelo_ids > 0) {
            lp_pg_realize_text_map(lp_idmap_keys(elo_counts), nelo_ids, 32, work_ctx, elo_labels);
            for (size_t i = 0; i < nelo_ids; i++) {
                const lp_id *eid = lp_idmap_key(elo_counts, i);
                int64 cnt = *(const int64 *)lp_idmap_at(elo_counts, i);
                const PgLabelEntry *le = (const PgLabelEntry *)lp_idmap_lookup(elo_labels, eid);
                unsigned ev = 0;
                if (!le || !le->text || !parse_uint_slice(le->text, le->len, &ev) || ev == 0) continue;
                int rv = (int)ev;
                size_t k = 0;
                while (k < elos.n && elos.v[k].rating != rv) k++;
                if (k == elos.n) {
                    ChessElo *ce = lp_vec_add(&elos);
                    ce->rating = rv;
                    ce->games = cnt;
                } else {
                    elos.v[k].games += cnt;
                }
            }
            if (elos.n > 1)
                lp_sort(elos.v, elos.n, sizeof(ChessElo), cmp_chess_elo_desc);
        }

        /* ---- Batch-resolve unique Dates & assign exact strcmp lexicographic rank ---- */
        size_t ndates = lp_idmap_count(date_map);
        if (ndates > 0) {
            DatePathCtx dctx = { .date_map = date_map, .part_req = date_part_req };
            lp_pg_lookup_paths_tiers(lp_idmap_keys(date_map), ndates, false, 1, 3, date_path_visit, &dctx);

            for (size_t i = 0; i < ndates; i++) {
                const ChessDateInfo *di = (const ChessDateInfo *)lp_idmap_at(date_map, i);
                if (!di->has_parts)
                    lp_idmap_put(date_part_req, lp_idmap_key(date_map, i), NULL);
            }
            if (lp_idmap_count(date_part_req) > 0) {
                lp_pg_realize_text_map(lp_idmap_keys(date_part_req), lp_idmap_count(date_part_req),
                                       64, work_ctx, date_labels);
            }

            lp_vec(lp_id) fallback_dates = { 0 };
            for (size_t i = 0; i < ndates; i++) {
                ChessDateInfo *di = (ChessDateInfo *)lp_idmap_at(date_map, i);
                if (di->has_parts) {
                    unsigned y = 0, m = 0, d = 0;
                    const PgLabelEntry *ly = (const PgLabelEntry *)lp_idmap_lookup(date_labels, &di->part[0]);
                    const PgLabelEntry *lm = (const PgLabelEntry *)lp_idmap_lookup(date_labels, &di->part[1]);
                    const PgLabelEntry *ld = (const PgLabelEntry *)lp_idmap_lookup(date_labels, &di->part[2]);
                    if (ly && lm && ld && ly->text && lm->text && ld->text &&
                        parse_uint_slice(ly->text, ly->len, &y) &&
                        parse_uint_slice(lm->text, lm->len, &m) &&
                        parse_uint_slice(ld->text, ld->len, &d)) {
                        char ys[12], ms[12], ds[12];
                        if (y) snprintf(ys, sizeof ys, "%04u", y); else memcpy(ys, "????", 5);
                        if (m) snprintf(ms, sizeof ms, "%02u", m); else memcpy(ms, "??", 3);
                        if (d) snprintf(ds, sizeof ds, "%02u", d); else memcpy(ds, "??", 3);
                        char *buf = (char *)MemoryContextAlloc(work_ctx, 32);
                        snprintf(buf, 32, "%s.%s.%s", ys, ms, ds);
                        di->str = buf;
                        continue;
                    }
                    lp_push(&fallback_dates, *lp_idmap_key(date_map, i));
                } else {
                    const PgLabelEntry *le = (const PgLabelEntry *)lp_idmap_lookup(date_labels, lp_idmap_key(date_map, i));
                    if (le && le->text) di->str = le->text;
                }
            }
            if (fallback_dates.n > 0) {
                lp_pg_realize_text_map(fallback_dates.v, fallback_dates.n, 64, work_ctx, date_labels);
                for (size_t i = 0; i < fallback_dates.n; i++) {
                    ChessDateInfo *di = (ChessDateInfo *)lp_idmap_lookup(date_map, &fallback_dates.v[i]);
                    const PgLabelEntry *le = (const PgLabelEntry *)lp_idmap_lookup(date_labels, &fallback_dates.v[i]);
                    if (di && le && le->text) di->str = le->text;
                }
            }
            lp_vec_free(&fallback_dates);

            /* Sort unique dates lexicographically so date_rank matches strcmp(dy, dx) 100%. */
            DateSortItem *ditems = (DateSortItem *)MemoryContextAlloc(work_ctx, sizeof(DateSortItem) * ndates);
            for (size_t i = 0; i < ndates; i++) {
                const ChessDateInfo *di = (const ChessDateInfo *)lp_idmap_at(date_map, i);
                ditems[i].idx = i;
                ditems[i].str = di->str;
            }
            if (ndates > 1)
                lp_sort(ditems, ndates, sizeof(DateSortItem), cmp_date_sort_item);

            uint32_t cur_rank = 0;
            const char *prev_str = NULL;
            for (size_t i = 0; i < ndates; i++) {
                const char *s = ditems[i].str ? ditems[i].str : "";
                if (*s == '\0') {
                    ((ChessDateInfo *)lp_idmap_at(date_map, ditems[i].idx))->rank = 0;
                    continue;
                }
                if (!prev_str || strcmp(prev_str, s) != 0) {
                    cur_rank++;
                    prev_str = s;
                }
                ((ChessDateInfo *)lp_idmap_at(date_map, ditems[i].idx))->rank = cur_rank;
            }

            /* Stamp date_rank and date_str directly onto each ChessMeta. */
            size_t nmetas = lp_idmap_count(meta_map);
            for (size_t i = 0; i < nmetas; i++) {
                ChessMeta *mi = (ChessMeta *)lp_idmap_at(meta_map, i);
                if (!mi->has_date) continue;
                const ChessDateInfo *di = (const ChessDateInfo *)lp_idmap_lookup(date_map, &mi->date_id);
                if (di) {
                    mi->date_rank = di->rank;
                    mi->date_str = di->str;
                }
            }
            for (size_t i = 0; i < games.n; i++) {
                const ChessMeta *mi = (const ChessMeta *)lp_idmap_at(meta_map, (size_t)games.v[i].meta_idx);
                games.v[i].date_rank = mi->date_rank;
            }
        }

        /* ---- Sort games, rivals, and alias counts ---- */
        if (games.n > 1)
            lp_sort(games.v, games.n, sizeof(ChessGame), cmp_chess_game);
        if (rivals.n > 1)
            lp_sort(rivals.v, rivals.n, sizeof(ChessRival), cmp_chess_rival);

        size_t nalias = lp_idmap_count(alias_map);
        for (size_t i = 0; i < nalias; i++) {
            ChessAliasCount *ac = lp_vec_add(&aliases);
            ac->id = *lp_idmap_key(alias_map, i);
            ac->games = *(const int64 *)lp_idmap_at(alias_map, i);
        }
        if (aliases.n > 1)
            lp_sort(aliases.v, aliases.n, sizeof(ChessAliasCount), cmp_chess_alias);

        /* ---- Pack unique date strings & flat game records for caching + emission ---- */
        StringInfoData date_blob;
        initStringInfo(&date_blob);
        appendStringInfoChar(&date_blob, '\0'); /* offset 0 = NULL date */
        for (size_t i = 0; i < ndates; i++) {
            ChessDateInfo *di = (ChessDateInfo *)lp_idmap_at(date_map, i);
            if (di->str) {
                di->blob_off = (uint32_t)date_blob.len;
                appendStringInfoString(&date_blob, di->str);
                appendStringInfoChar(&date_blob, '\0');
            }
        }
        if (ndates > 0) {
            size_t nmetas = lp_idmap_count(meta_map);
            for (size_t i = 0; i < nmetas; i++) {
                ChessMeta *mi = (ChessMeta *)lp_idmap_at(meta_map, i);
                if (!mi->has_date) continue;
                const ChessDateInfo *di = (const ChessDateInfo *)lp_idmap_lookup(date_map, &mi->date_id);
                if (di) mi->date_off = di->blob_off;
            }
        }

        if (games.n > 0) {
            flat_games = (CachedChessGame *)malloc(games.n * sizeof(CachedChessGame));
            if (!flat_games)
                ereport(ERROR, (errcode(ERRCODE_OUT_OF_MEMORY), errmsg("out of memory")));
            for (size_t i = 0; i < games.n; i++) {
                if ((i & 4095u) == 0) CHECK_FOR_INTERRUPTS();
                const ChessGame *g = &games.v[i];
                const ChessMeta *mi = (const ChessMeta *)lp_idmap_at(meta_map, (size_t)g->meta_idx);
                const ChessPair *pi = (const ChessPair *)lp_idmap_at(pair_map, (size_t)mi->pair_idx);
                const ChessSeat *s0 = (const ChessSeat *)lp_idmap_lookup(all_seats, &pi->seat[0]);
                const ChessSeat *s1 = (const ChessSeat *)lp_idmap_lookup(all_seats, &pi->seat[1]);

                CachedChessGame *fg = &flat_games[i];
                memset(fg, 0, sizeof(*fg));
                fg->rec = g->rec;
                fg->line = g->line;
                fg->res_cp = mi->res_cp;
                fg->date_off = mi->has_date ? mi->date_off : 0u;
                fg->side = g->side;
                uint8_t fl = 0;
                if (g->has_line) fl |= CG_FLAG_HAS_LINE;
                if (g->replays)  fl |= CG_FLAG_REPLAYS;
                if (s0 && s0->has_name) { fg->white_name = s0->name; fl |= CG_FLAG_HAS_WHITE; }
                if (s1 && s1->has_name) { fg->black_name = s1->name; fl |= CG_FLAG_HAS_BLACK; }
                if (mi->has_event)      { fg->event_id = mi->event_id; fl |= CG_FLAG_HAS_EVENT; }
                if (mi->has_eco)        { fg->eco_id = mi->eco_id; fl |= CG_FLAG_HAS_ECO; }
                if (mi->has_date && mi->date_off > 0) fl |= CG_FLAG_HAS_DATE;
                fg->flags = fl;
            }
        }

        if (cache_eligible) {
            chess_player_cache_publish(
                &cache_key, &overall, by_side,
                elos.v, elos.n,
                rivals.v, rivals.n,
                aliases.v, aliases.n,
                flat_games, games.n,
                date_blob.data, (size_t)date_blob.len);
        }

        result_text = emit_chess_player_json(
            &overall, by_side,
            elos.v, elos.n,
            rivals.v, rivals.n,
            aliases.v, aliases.n,
            flat_games, games.n,
            date_blob.data, (size_t)date_blob.len,
            lim, off, opp_lim, work_ctx, caller_ctx,
            emit_lbl_req, emit_labels);
        pfree(date_blob.data);

emit_done:
        ;
    }
    PG_FINALLY();
    {
        if (cached_seg) dsm_detach(cached_seg);
        free(flat_games);
        lp_vec_free(&aliases);
        lp_vec_free(&elos);
        lp_vec_free(&rivals);
        lp_vec_free(&games);
        lp_idmap_free(emit_labels);
        lp_idmap_free(emit_lbl_req);
        lp_idmap_free(elo_labels);
        lp_idmap_free(date_labels);
        lp_idmap_free(date_part_req);
        lp_idmap_free(date_map);
        lp_idmap_free(alias_map);
        lp_idmap_free(elo_counts);
        lp_idmap_free(rival_at);
        lp_idmap_free(meta_map);
        lp_idmap_free(pair_map);
        lp_idmap_free(missing_seats);
        lp_idmap_free(all_seats);
        lp_idmap_free(own_seats);
        lp_idmap_free(probe_keys);
        lp_idmap_free(name_key_set);
        MemoryContextDelete(work_ctx);
        pfree(name_ids);
    }
    PG_END_TRY();

    PG_RETURN_TEXT_P(result_text);
}
