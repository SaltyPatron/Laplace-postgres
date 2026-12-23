#include "chess_read_internal.h"

/* ---------------------------------------------------------------- SQL entry point */

PG_FUNCTION_INFO_V1(laplace_chess_player);
Datum laplace_chess_player(PG_FUNCTION_ARGS)
{
    if (PG_ARGISNULL(0))
        ereport(ERROR, (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
                        errmsg("laplace_chess_player: name_ids cannot be null")));

    int n_names = 0;
    lp_id *name_ids = parse_chess_name_ids(PG_GETARG_ARRAYTYPE_P(0), &n_names);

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

        /* ---- Realize labels ONLY for emitted top opponents and current page games ---- */
        size_t n_opp = rivals.n < (size_t)opp_lim ? rivals.n : (size_t)opp_lim;
        for (size_t i = 0; i < n_opp; i++)
            lp_idmap_put(emit_lbl_req, &rivals.v[i].name, NULL);

        size_t from = (size_t)off < games.n ? (size_t)off : games.n;
        size_t to = from + (size_t)lim < games.n ? from + (size_t)lim : games.n;
        for (size_t i = from; i < to; i++) {
            const ChessGame *g = &games.v[i];
            const ChessMeta *mi = (const ChessMeta *)lp_idmap_at(meta_map, (size_t)g->meta_idx);
            const ChessPair *pi = (const ChessPair *)lp_idmap_at(pair_map, (size_t)mi->pair_idx);
            const ChessSeat *s0 = (const ChessSeat *)lp_idmap_lookup(all_seats, &pi->seat[0]);
            const ChessSeat *s1 = (const ChessSeat *)lp_idmap_lookup(all_seats, &pi->seat[1]);
            if (s0 && s0->has_name) lp_idmap_put(emit_lbl_req, &s0->name, NULL);
            if (s1 && s1->has_name) lp_idmap_put(emit_lbl_req, &s1->name, NULL);
            if (mi->has_event) lp_idmap_put(emit_lbl_req, &mi->event_id, NULL);
            if (mi->has_eco)   lp_idmap_put(emit_lbl_req, &mi->eco_id, NULL);
        }
        if (lp_idmap_count(emit_lbl_req) > 0) {
            lp_pg_realize_text_map(lp_idmap_keys(emit_lbl_req), lp_idmap_count(emit_lbl_req),
                                   512, work_ctx, emit_labels);
        }

        /* ---- Emit JSON text ---- */
        StringInfoData out;
        initStringInfo(&out);
        appendStringInfoString(&out, "{\"games_complete\":true");
        json_append_record(&out, "overall", &overall);
        json_append_record(&out, "as_white", &by_side[0]);
        json_append_record(&out, "as_black", &by_side[1]);

        if (elos.n > 0)
            appendStringInfo(&out, ",\"peak_rating\":%d", elos.v[0].rating);
        else
            appendStringInfoString(&out, ",\"peak_rating\":null");

        appendStringInfoString(&out, ",\"ratings\":[");
        for (size_t i = 0; i < elos.n; i++) {
            appendStringInfo(&out, "%s{\"rating\":%d,\"games\":" INT64_FORMAT "}",
                             i ? "," : "", elos.v[i].rating, elos.v[i].games);
        }

        appendStringInfo(&out, "],\"opponents_total\":%zu,\"opponents\":[", rivals.n);
        for (size_t i = 0; i < n_opp; i++) {
            const PgLabelEntry *le = (const PgLabelEntry *)lp_idmap_lookup(emit_labels, &rivals.v[i].name);
            const ChessRecord *rr = &rivals.v[i].r;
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
        for (size_t i = 0; i < aliases.n; i++) {
            appendStringInfoString(&out, i ? ",{\"id\":" : "{\"id\":");
            json_append_id_hex(&out, &aliases.v[i].id);
            appendStringInfo(&out, ",\"games\":" INT64_FORMAT "}", aliases.v[i].games);
        }

        appendStringInfo(&out, "],\"total\":%zu,\"offset\":%d,\"games\":[", games.n, off);
        for (size_t i = from; i < to; i++) {
            const ChessGame *g = &games.v[i];
            const ChessMeta *mi = (const ChessMeta *)lp_idmap_at(meta_map, (size_t)g->meta_idx);
            const ChessPair *pi = (const ChessPair *)lp_idmap_at(pair_map, (size_t)mi->pair_idx);
            const ChessSeat *s0 = (const ChessSeat *)lp_idmap_lookup(all_seats, &pi->seat[0]);
            const ChessSeat *s1 = (const ChessSeat *)lp_idmap_lookup(all_seats, &pi->seat[1]);
            const ChessSeat *opp = (g->side == 1u) ? s0 : s1;

            appendStringInfoString(&out, i > from ? ",{\"id\":" : "{\"id\":");
            json_append_id_hex(&out, &g->rec);
            appendStringInfoString(&out, ",\"line\":");
            if (g->has_line) json_append_id_hex(&out, &g->line);
            else appendStringInfoString(&out, "null");
            appendStringInfo(&out, ",\"replays\":%s", g->replays ? "true" : "false");

            appendStringInfoString(&out, ",\"white\":");
            if (s0 && s0->has_name) {
                const PgLabelEntry *le = (const PgLabelEntry *)lp_idmap_lookup(emit_labels, &s0->name);
                if (le && le->text) json_append_cstr_len(&out, le->text, le->len);
                else appendStringInfoString(&out, "null");
            } else {
                appendStringInfoString(&out, "null");
            }

            appendStringInfoString(&out, ",\"black\":");
            if (s1 && s1->has_name) {
                const PgLabelEntry *le = (const PgLabelEntry *)lp_idmap_lookup(emit_labels, &s1->name);
                if (le && le->text) json_append_cstr_len(&out, le->text, le->len);
                else appendStringInfoString(&out, "null");
            } else {
                appendStringInfoString(&out, "null");
            }

            appendStringInfoString(&out, ",\"result\":");
            json_append_cstr(&out, chess_result_str(mi->res_cp));

            appendStringInfoString(&out, ",\"date\":");
            json_append_cstr(&out, mi->has_date ? mi->date_str : NULL);

            appendStringInfoString(&out, ",\"event\":");
            if (mi->has_event) {
                const PgLabelEntry *le = (const PgLabelEntry *)lp_idmap_lookup(emit_labels, &mi->event_id);
                if (le && le->text) json_append_cstr_len(&out, le->text, le->len);
                else appendStringInfoString(&out, "null");
            } else {
                appendStringInfoString(&out, "null");
            }

            appendStringInfoString(&out, ",\"eco\":");
            if (mi->has_eco) {
                const PgLabelEntry *le = (const PgLabelEntry *)lp_idmap_lookup(emit_labels, &mi->eco_id);
                if (le && le->text) json_append_cstr_len(&out, le->text, le->len);
                else appendStringInfoString(&out, "null");
            } else {
                appendStringInfoString(&out, "null");
            }

            bool as_w = (g->side != 1u);
            bool both_s = (g->side == 2u);
            appendStringInfo(&out, ",\"as_white\":%s,\"both_sides\":%s,\"opponent\":",
                             as_w ? "true" : "false", both_s ? "true" : "false");
            if (opp && opp->has_name) {
                const PgLabelEntry *le = (const PgLabelEntry *)lp_idmap_lookup(emit_labels, &opp->name);
                if (le && le->text) json_append_cstr_len(&out, le->text, le->len);
                else appendStringInfoString(&out, "null");
            } else {
                appendStringInfoString(&out, "null");
            }

            int outcome = -1;
            if (mi->res_cp == '=') outcome = 1;
            else if (!both_s && mi->res_cp == '1') outcome = as_w ? 2 : 0;
            else if (!both_s && mi->res_cp == '0') outcome = as_w ? 0 : 2;
            if (outcome >= 0) appendStringInfo(&out, ",\"outcome\":%d}", outcome);
            else appendStringInfoString(&out, ",\"outcome\":null}");
        }
        appendStringInfoString(&out, "]}");

        MemoryContext old = MemoryContextSwitchTo(caller_ctx);
        result_text = cstring_to_text_with_len(out.data, out.len);
        MemoryContextSwitchTo(old);
        pfree(out.data);
    }
    PG_FINALLY();
    {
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
