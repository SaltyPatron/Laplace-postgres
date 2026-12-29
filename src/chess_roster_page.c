#include "chess_roster_internal.h"

/* The binary caller leaves name_labels NULL. Both callers keep ambiguous
 * name-to-registration joins unresolved and rank title claims identically. */
void roster_page_links(const RosterConsts *rc, const lp_id *shown, size_t nshown,
                              lp_idmap *name_labels, MemoryContext work_ctx, PageFideLink *page_fide)
{
    const lp_mask claim_bits=lp_pg_kind_mask(LP_KIND_CLAIM);
    if (nshown > 0 && rc->has_fide_lex) {
        PageFideCandVec cand_hits = { 0 };
        lp_idmap *cand_seen = lp_idmap_new();
        const lp_id rels[3] = { rc->fide_name, rc->chesscom_user, rc->lichess_user };
        RosterIdVec online_names = { 0 };
        RosterIntVec online_src = { 0 };
        for (size_t i = 0; i < nshown; i++) {
            lp_push(&online_names, shown[i]);
            lp_push(&online_src, (int)i);
            const PgLabelEntry *lbl = name_labels ? lp_idmap_lookup(name_labels, &shown[i]) : NULL;
            if (lbl && lbl->text && lbl->len > 0) {
                char *low=palloc((Size)lbl->len+1);
                lp_id low_id;
                if (roster_ascii_lower(lbl->text, (size_t)lbl->len, low) &&
                    lp_text_id(lp_pg_text_context(), low, (size_t)lbl->len, &low_id) &&
                    !lp_id_eq(&low_id, &shown[i])) {
                    lp_push(&online_names, low_id);
                    lp_push(&online_src, (int)i);
                }
                pfree(low);
            }
        }
        for (int r = 0; r < 3; r++) {
            const lp_id *qnames = (r == 0) ? shown : online_names.v;
            const int *qmap = (r == 0) ? NULL : online_src->v;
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
            VerifyFnodeCtx vfc = { rc->fide, valid_fn };
            lp_pg_lookup_paths(lp_idmap_keys(cand_seen), lp_idmap_count(cand_seen), false, verify_fnode_visit, &vfc);

            if (lp_idmap_count(valid_fn) > 0) {
                lp_idmap *digit_req = lp_idmap_new();
                for (size_t i = 0; i < lp_idmap_count(valid_fn); i++)
                    lp_idmap_put(digit_req, (const lp_id *)lp_idmap_at(valid_fn, i), NULL);
                lp_idmap *digit_lbls = lp_idmap_sized(sizeof(PgLabelEntry));
                if (name_labels) lp_pg_realize_text_map(lp_idmap_keys(digit_req), lp_idmap_count(digit_req), PG_INT32_MAX, work_ctx, digit_lbls);
                lp_idmap_free(digit_req);

                uint8_t *state = (uint8_t *)palloc0(nshown);
                for (size_t i = 0; i < cand_hits.n; i++) {
                    int s = cand_hits.v[i].src;
                    if (state[s] == 2) continue;
                    const lp_id *did = (const lp_id *)lp_idmap_lookup(valid_fn, &cand_hits.v[i].fnode);
                    if (!did) continue;
                    const PgLabelEntry *dl = (const PgLabelEntry *)lp_idmap_lookup(digit_lbls, did);
                    unsigned num = 0;
                    if (!name_labels || (dl && dl->text && roster_parse_uint(dl->text, dl->len, &num) && num > 0)) {
                        if (state[s] == 0) {
                            state[s] = 1;
                            page_fide[s].has_fide = 1;
                            page_fide[s].fnode = cand_hits.v[i].fnode;
                            page_fide[s].digits_id = *did;
                            if (!name_labels) continue;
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
                    PageTitleCtx ptc = { rc, u_fnodes.v, (int)u_fnodes.n, best };
                    lp_pg_claims_each_direct(u_fnodes.v, (int)u_fnodes.n, -1, claim_bits,
                                             NULL, 0, 1, NULL, 0, 2, NULL, 0,
                                             page_title_hit, &ptc);
                    for (size_t i = 0; i < nshown; i++) {
                        if (!page_fide[i].has_fide) continue;
                        const int *ui = (const int *)lp_idmap_lookup(u_map, &page_fide[i].fnode);
                        if (ui && best[*ui].has) {
                            page_fide[i].title = ROSTER_FIDE_TITLES[best[*ui].rank];
                            page_fide[i].title_id = rc->titles[best[*ui].rank];
                        }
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
}
