#include "chess_roster_internal.h"
#include "access/table.h"
#include "access/gin.h"
#include "utils/hsearch.h"
#include "read_ops_names.h"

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

static void collect_played(const RosterConsts *rc,lp_idmap *witnesses,const lp_idmap *names,
                           lp_idmap *by_name,RosterPlayerVec *roster)
{
    lp_idmap *pair_counts = lp_idmap_sized(sizeof(int64));
    roster_played_pairs(rc,witnesses,pair_counts,names);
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
            const RosterSeatName *seats[] = {s0,s1};
            for (size_t j=0;j<lengthof(seats);j++) {
                const RosterSeatName *seat = seats[j];
                if (!seat || !seat->has_name || (names && lp_idmap_find(names,&seat->name)<0)) continue;
                bool fresh;
                int *index = lp_idmap_get(by_name,&seat->name,&fresh);
                if (fresh) {
                    if (roster->n>=INT_MAX) elog(ERROR,"Too many players to enumerate");
                    *index=(int)roster->n;
                    lp_push(roster,((RosterPlayer){.name=seat->name}));
                }
                RosterPlayer *player = roster->v + *index;
                if (!j || !s0 || !s0->has_name || !lp_id_eq(&s0->name,&seat->name))
                    player->games += pairs.v[i].count;
                player->has_fide |= seat->has_fide;
            }
        }
        lp_idmap_free(seat_names);
        lp_vec_free(&pairs);
    }
    lp_idmap_free(pair_counts);
}

static void roster_cache_store(const RosterKey *key, const RosterPlayerVec *src, bool valid)
{
    if (g_roster_cache_ctx) {
        MemoryContextDelete(g_roster_cache_ctx);
        g_roster_cache_ctx = NULL;
    }
    g_roster_items = NULL;
    g_roster_nitems = 0;
    g_roster_valid = false;
    g_roster_labels_valid = false;

    g_roster_cache_ctx = AllocSetContextCreate(TopMemoryContext, "laplace_chess_roster_cache", ALLOCSET_DEFAULT_SIZES);
    if (src->n > 0) {
        g_roster_items = (CachedRosterItem *)MemoryContextAllocZero(g_roster_cache_ctx, sizeof(CachedRosterItem) * src->n);
        for (size_t i = 0; i < src->n; i++)
            g_roster_items[i].player = src->v[i];
    }
    g_roster_nitems = src->n;
    g_roster_key = *key;
    g_roster_valid = valid;
}

static RosterKey roster_current_key(Oid function, lp_idmap *witnesses)
{
    size_t nw = lp_idmap_count(witnesses);
    const char *fields[] = {"entity","tier","path","mask"};
    const char *column;
    Oid paths = lp_pg_relation("physicality");
    Relation parent = lp_pg_read_parent(paths,&column,fields,lengthof(fields));
    table_close(parent, NoLock);
    return (RosterKey){compute_trunks_sig(lp_idmap_keys(witnesses),nw),nw,
                       MyDatabaseId,GetUserId(),function,paths,lp_pg_relation("attestation")};
}

/* Reuse an already-published shared roster projection without ever triggering
 * a cold global rebuild from a filtered request. */
static bool try_trunk_roster_cached(const RosterConsts *rc, Oid function, lp_idmap *witnesses)
{
    if (!roster_can_share()) return false;
    RosterKey key = roster_current_key(function, witnesses);
    if (g_roster_valid && roster_same_key(&g_roster_key, &key))
        return true;
    RosterPlayerVec tmp_roster = { 0 };
    if (!roster_peek(&key, &tmp_roster, witnesses, rc)) {
        lp_vec_free(&tmp_roster);
        return false;
    }
    roster_cache_store(&key, &tmp_roster, true);
    lp_vec_free(&tmp_roster);
    return true;
}

static void ensure_trunk_roster_cached(const RosterConsts *rc, Oid function)
{
    lp_idmap *witnesses = lp_idmap_sized(sizeof(bool));
    lp_pg_scan_all_witnesses(collect_witness_root,witnesses);
    size_t nw = lp_idmap_count(witnesses);
    RosterKey key = roster_current_key(function, witnesses);
    bool share = roster_can_share();
    if (share && g_roster_valid && roster_same_key(&g_roster_key,&key)) {
        lp_idmap_free(witnesses);
        return;
    }

    RosterPlayerVec tmp_roster = { 0 };
    lp_idmap *tmp_by_name = lp_idmap_sized(sizeof(int));

    bool reused = share && roster_acquire(&key, &tmp_roster, witnesses, rc);
    if (!reused && nw > 0) {
        collect_played(rc,witnesses,NULL,tmp_by_name,&tmp_roster);
    }

    if (!reused && tmp_roster.n > 1)
        lp_sort(tmp_roster.v, tmp_roster.n, sizeof(RosterPlayer), cmp_roster_player);

    if (share && !reused) roster_publish(&key, &tmp_roster, witnesses);
    lp_idmap_free(witnesses);
    roster_cache_store(&key, &tmp_roster, share);
    elog(DEBUG1, "Laplace roster: %zu ranked players", g_roster_nitems);

    lp_idmap_free(tmp_by_name);
    lp_vec_free(&tmp_roster);
}

/* Ordinary pages realize only their displayed handles. Substring search
 * needs the full names, so populate that additional cache on first use
 * and share it across backends in DSM under the same RosterKey. */
static void ensure_roster_labels(MemoryContext work_ctx)
{
    if (!g_roster_nitems || g_roster_labels_valid) return;
    if (g_roster_valid) {
        char **labels = palloc_array(char *, g_roster_nitems);
        int *lens = palloc_array(int, g_roster_nitems);
        bool hit = roster_labels_lookup(&g_roster_key, g_roster_nitems, g_roster_cache_ctx, labels, lens);
        if (hit) {
            for (size_t i = 0; i < g_roster_nitems; i++) {
                g_roster_items[i].label = labels[i];
                g_roster_items[i].label_len = lens[i];
            }
            pfree(lens);
            pfree(labels);
            g_roster_labels_valid = true;
            return;
        }
        pfree(lens);
        pfree(labels);
    }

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
    if (g_roster_valid) {
        const char **labels = palloc_array(const char *, g_roster_nitems);
        int *lens = palloc_array(int, g_roster_nitems);
        for (size_t i = 0; i < g_roster_nitems; i++) {
            labels[i] = g_roster_items[i].label;
            lens[i] = g_roster_items[i].label_len;
        }
        roster_labels_publish(&g_roster_key, g_roster_nitems, labels, lens);
        pfree(lens);
        pfree(labels);
    }
    g_roster_labels_valid = true;
}

static void merge_player(lp_idmap *by_name, RosterPlayerVec *roster, const RosterPlayer *item)
{
    bool fresh;
    int *index=lp_idmap_get(by_name,&item->name,&fresh);
    if (fresh) {
        if (roster->n>=INT_MAX) elog(ERROR,"Too many players to enumerate");
        *index=(int)roster->n;
        lp_push(roster,*item);
    } else {
        RosterPlayer *old=roster->v+*index;
        old->games=Max(old->games,item->games);
        old->has_fide|=item->has_fide;
    }
}

/* Input names and online handles are client identities. A supplied FIDE
 * node must decode to the expected tuple before its links participate. */
void roster_match_keys(Oid function, const RosterConsts *rc, const lp_id *sids,
                              int nsids, const lp_id *fnode, lp_idmap *by_name,
                              RosterPlayerVec *roster, const char *search, int search_len,
                              MemoryContext work_ctx)
{
    RosterSearchKey skey;
    bool can_cache = roster_search_key(function, sids, nsids, fnode, search, search_len, &skey);
    if (can_cache && roster_search_lookup(&skey, roster))
        return;

    const lp_mask claim_bits = lp_pg_kind_mask(LP_KIND_CLAIM);
    RosterIdVec values={0},cand_fnodes={0};
    lp_idmap *val_once=lp_idmap_new(), *cand_seen=lp_idmap_new();
    const lp_tier0_record *atoms = lp_pg_tier0();
    bool has_tier0_sid = false;
    for (int i=0;i<nsids;i++) {
        bool fresh;
        lp_idmap_put(val_once,sids+i,&fresh);
        if (fresh) lp_push(&values,sids[i]);
        if (!has_tier0_sid && atoms && lp_tier0_contains(atoms, sids + i))
            has_tier0_sid = true;
    }
    SuperstringCollect sc = {val_once,&values,0};
    /* Player names are plain text compositions (all vertices said==0), never
     * tuples, claims, files, or containers above seat altitude. Non-atom keys
     * (tier >= 1) can only appear as children in tier >= 2 superstrings. */
    lp_mask256 forbid_structured = { .w = { lp_pg_kind_mask(LP_KIND_TUPLE) | claim_bits | lp_pg_kind_mask(LP_KIND_FILE), 0, 0, 0 } };
    int16 super_floor = has_tier0_sid ? -1 : 1;
    lp_pg_holders_masked_direct(sids,nsids,NULL,0,false,super_floor,4,-1,2,NULL,&forbid_structured,0,superstring_holder_hit,&sc);
    /* Exact claim-tier ceiling: fnode=[FIDE, digits] (tier 2) and rels (tier 2)
     * paired with values bounded by max(sid tiers, superstring max_tier) cannot
     * form a claim above max(2, max_val_tier) + 1. */
    int16 max_val_tier = sc.max_tier;
    if (nsids > 0) {
        int16 *stiers = palloc_array(int16, nsids);
        lp_pg_lookup_entity_tiers(sids, (size_t)nsids, stiers);
        for (int i = 0; i < nsids; i++) {
            if (stiers[i] > max_val_tier) max_val_tier = stiers[i];
        }
        pfree(stiers);
    }
    int16 fide_max_claim_tier = (int16)(Max(2, max_val_tier) + 1);
    if (fnode) {
        lp_idmap_put(cand_seen,fnode,NULL);
        lp_push(&cand_fnodes,*fnode);
    }
    const lp_id fide_rels[3] = { rc->fide_name, rc->chesscom_user, rc->lichess_user };
    if (rc->has_fide_lex) {
        int base_n = (int)values.n;
        /* One endpoint union bounded by the exact claim tier ceiling.
         * Predicate-tier floor pruning automatically skips t1/t2. */
        FideReverseCollect frc = { values.v, base_n, cand_seen, &cand_fnodes };
        lp_pg_claims_each_bounded_direct(values.v, base_n, -1, claim_bits,
                                         NULL, 0, 2, fide_rels, lengthof(fide_rels), 3, NULL, 0,
                                         0, fide_max_claim_tier,
                                         fide_reverse_hit, &frc);
    }
    lp_idmap_free(cand_seen);

    lp_idmap *valid_fn = lp_idmap_sized(sizeof(lp_id));
    if (cand_fnodes.n > 0 && rc->has_fide_lex) {
        VerifyFnodeCtx vfc = { rc->fide, valid_fn };
        lp_pg_lookup_paths(cand_fnodes.v, cand_fnodes.n, false, verify_fnode_visit, &vfc);
        size_t n_valid = lp_idmap_count(valid_fn);
        if (n_valid > 0) {
            const lp_id *fn_keys = lp_idmap_keys(valid_fn);
            for (size_t i = 0; i < n_valid; i++) {
                bool fr = false;
                lp_idmap_put(val_once, &fn_keys[i], &fr);
                if (fr) lp_push(&values, fn_keys[i]);
            }
            FnodeExpandCtx fec = { rc, fn_keys, (int)n_valid, val_once, &values, by_name, roster };
            lp_pg_claims_each_direct(fn_keys, (int)n_valid, -1, claim_bits,
                                     NULL, 0, 1, fide_rels, lengthof(fide_rels), 3, NULL, 0,
                                     fnode_expand_hit, &fec);
        }
    }
    lp_vec_free(&cand_fnodes);

    if (!search) {
        /* Never populate the global roster from a filtered request. If a shared
         * roster projection is already live for this exact witness set, probe it
         * in RAM instead of re-walking seats -> pairs -> metas -> games. */
        lp_idmap *witnesses=lp_idmap_sized(sizeof(bool));
        lp_pg_scan_all_witnesses(collect_witness_root,witnesses);
        if (lp_idmap_count(witnesses) && lp_idmap_count(val_once)) {
            if (try_trunk_roster_cached(rc,function,witnesses)) {
                for (size_t i=0;i<g_roster_nitems;i++) {
                    const CachedRosterItem *ci=&g_roster_items[i];
                    if (lp_idmap_find(val_once,&ci->player.name)>=0)
                        merge_player(by_name,roster,&ci->player);
                }
            } else {
                collect_played(rc,witnesses,val_once,by_name,roster);
            }
        }
        lp_idmap_free(witnesses);
    } else {
        ensure_trunk_roster_cached(rc,function);
        ensure_roster_labels(work_ctx);
        for (size_t i=0;i<g_roster_nitems;i++) {
            const CachedRosterItem *ci=&g_roster_items[i];
            if (lp_idmap_find(val_once,&ci->player.name)>=0 ||
                roster_ci_contains(ci->label,ci->label_len,search,search_len))
                merge_player(by_name,roster,&ci->player);
        }
    }
    lp_idmap_free(valid_fn);
    lp_vec_free(&values);
    lp_idmap_free(val_once);
    if (roster->n > 1)
        lp_sort(roster->v, roster->n, sizeof(RosterPlayer), cmp_roster_player);
    if (can_cache)
        roster_search_publish(&skey, roster);
}

bool roster_unfiltered(Oid function, const RosterConsts *rc, lp_idmap *by_name, RosterPlayerVec *roster)
{
    const lp_mask claim_bits=lp_pg_kind_mask(LP_KIND_CLAIM);
    ensure_trunk_roster_cached(rc,function);
    bool cached_page = g_roster_nitems != 0;

    /* Also include FIDE registered players when no played PGN trunks exist yet */
    if (!cached_page && roster->n == 0 && rc->has_fide_lex) {
        elog(DEBUG1, "Laplace roster: no played records, resolving registered names");
        UnfilteredFideCtx ufc = { rc, by_name, roster };
        lp_pg_claims_each_direct(&rc->fide_name, 1, -1, claim_bits,
                                 NULL, 0, 0, NULL, 0, 3, NULL, 0,
                                 unfiltered_fide_hit, &ufc);
    }
    return cached_page;
}

size_t roster_size(bool cached, const RosterPlayerVec *roster)
{
    return cached?g_roster_nitems:roster->n;
}

const RosterPlayer *roster_at(bool cached, const RosterPlayerVec *roster, size_t index)
{
    return cached?&g_roster_items[index].player:roster->v+index;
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
                lp_id sids[4] = {sid};
                int nsids = 1;
                char *vbuf=palloc((Size)search_len+1);
                for (int i=0;i<3;i++) {
                    bool changed=i==0 ? roster_ascii_lower(search,search_len,vbuf) :
                                 i==1 ? roster_ascii_title(search,search_len,vbuf) :
                                        roster_ascii_upper(search,search_len,vbuf);
                    if (changed && lp_text_id(lp_pg_text_context(),vbuf,search_len,&sids[nsids])) nsids++;
                }
                pfree(vbuf);
                lp_id fnode,*node=NULL;
                unsigned number=0;
                if (rc.has_fide_lex && roster_parse_uint(search,search_len,&number) && number) {
                    lp_id parts[]={rc.fide,sid};
                    lp_id_compose(parts,lengthof(parts),&fnode);
                    node=&fnode;
                }
                roster_match_keys(fcinfo->flinfo->fn_oid,&rc,sids,nsids,node,by_name,&roster,search,search_len,work_ctx);
            }
        } else {
            cached_page=roster_unfiltered(fcinfo->flinfo->fn_oid,&rc,by_name,&roster);
        }

        if (!result_text) {
            if (roster.n > 1)
                lp_sort(roster.v, roster.n, sizeof(RosterPlayer), cmp_roster_player);

            size_t total = roster_size(cached_page,&roster);
            size_t from = Min((size_t)off, total);
            size_t to = Min(from + (size_t)lim, total);
            size_t nshown = to - from;

            lp_vec(lp_id) shown = { 0 };
            for (size_t i = from; i < to; i++) lp_push(&shown, roster_at(cached_page,&roster,i)->name);

            lp_idmap *name_labels = lp_idmap_sized(sizeof(PgLabelEntry));
            if (nshown > 0)
                lp_pg_realize_text_map(shown.v, nshown, PG_INT32_MAX, work_ctx, name_labels);

            PageFideLink *page_fide = (PageFideLink *)palloc0(sizeof(PageFideLink) * (nshown ? nshown : 1));
            roster_page_links(&rc,shown.v,nshown,name_labels,work_ctx,page_fide);

            StringInfoData out;
            initStringInfo(&out);
            appendStringInfoString(&out, "{\"search\":");
            roster_json_cstr(&out, search, search_len);
            appendStringInfo(&out, ",\"offset\":%d,\"total\":%zu,\"players\":[", off, total);
            for (size_t i = 0; i < nshown; i++) {
                const RosterPlayer *pe = roster_at(cached_page,&roster,from+i);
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

