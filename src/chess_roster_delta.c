/* Differential eligibility check for a registered witness change. A roster
 * can survive removal of non-contributors. For additions, walk the inverse
 * of the played-record proof in sets. An occurrence-shaped tuple is enough
 * to require the normal GIN reader, never enough to count a game here. */
#include "chess_roster_internal.h"

enum { ROOT_CONTAINER = 1, ROOT_RECORD = 2, ROOT_GAME = 4, ROOT_META = 8 };
typedef struct {
    const RosterConsts *rc;
    const lp_tier0_record *atoms;
    lp_idmap *seen, *front, *next;
    size_t budget;
    bool candidate, exceeded;
} RosterDelta;

/* An ID can occur in different roles within the same witness. Retire only
 * the roles already checked, regardless of depth, repeated paths or runs. */
static void remember_role(RosterDelta *d, const lp_id *id, uint8 roles)
{
    if (!roles || d->candidate || d->exceeded || lp_tier0_contains(d->atoms,id)) return;
    uint8 *done = lp_idmap_get(d->seen,id,NULL);
    roles &= ~*done;
    if (!roles) return;
    if (lp_idmap_count(d->seen) > d->budget) {
        d->exceeded = true;
        return;
    }
    *done |= roles;
    *(uint8 *)lp_idmap_get(d->next,id,NULL) |= roles;
}

static void read_roles(const lp_id *id, Datum path, Datum mask, void *context)
{
    RosterDelta *d = context;
    if (!path || d->candidate || d->exceeded) return;
    uint8 roles = *(const uint8 *)lp_idmap_lookup(d->front,id);
    Geo g = geo_of(path);
    if (roles & ROOT_META) {
        lp_id pair;
        d->candidate = roster_meta_pair(g.p,d->rc,&pair);
    }
    if (roles & ROOT_GAME) {
        lp_id metas[2];
        size_t count = roster_game_metas(g.p,metas);
        for (size_t i=0; i<count; i++) remember_role(d,metas+i,ROOT_META);
    }
    if ((roles & ROOT_RECORD) && roster_wrapper(g.p)) {
        lp_id game = lp_path_id(g.p,0);
        remember_role(d,&game,ROOT_GAME);
    }
    if (roles & ROOT_CONTAINER) {
        for (size_t i=0; i<g.p.n && !d->exceeded && !d->candidate; i++) {
            uint32 said = lp_path_said(g.p,i);
            if (said && said!=LP_SAID_HOLDS && said!=LP_SAID_RECORD) continue;
            lp_id child = lp_path_id(g.p,i);
            remember_role(d,&child,said==LP_SAID_RECORD ? ROOT_RECORD|ROOT_GAME : ROOT_CONTAINER);
        }
    }
    geo_free(&g);
}

bool roster_roots_compatible(const RosterRoot *previous, size_t count, lp_idmap *roots,
                             const RosterConsts *rc)
{
    /* A removed positive root can be shared by a surviving witness. Only
     * a new exact count can establish whether its games remain reachable. */
    for (size_t i=0; i<count; i++) {
        if (!previous[i].supplies_games) continue;
        if (lp_idmap_find(roots,&previous[i].id)<0) {
            elog(DEBUG1,"Laplace roster: contributing root removed, recounting");
            return false;
        }
    }
    lp_idmap *prior = lp_idmap_new();
    RosterDelta d = {.rc=rc, .atoms=lp_pg_tier0(), .seen=lp_idmap_sized(sizeof(uint8)),
                     .front=lp_idmap_sized(sizeof(uint8)), .next=lp_idmap_sized(sizeof(uint8)),
                     .budget=frontier_window_ids()};
    for (size_t i=0; i<count; i++) lp_idmap_put(prior,&previous[i].id,NULL);
    size_t added=0, waves=0;
    for (size_t i=0; i<lp_idmap_count(roots); i++) {
        const lp_id *id = lp_idmap_key(roots,i);
        if (lp_idmap_find(prior,id)>=0) continue;
        added++;
        remember_role(&d,id,ROOT_CONTAINER);
    }
    lp_idmap_free(prior);
    while (!d.candidate && !d.exceeded && lp_idmap_count(d.next)) {
        CHECK_FOR_INTERRUPTS();
        lp_idmap *prev = d.front;
        d.front = d.next;
        d.next = prev;
        lp_idmap_clear(d.next);
        lp_pg_lookup_paths(lp_idmap_keys(d.front),lp_idmap_count(d.front),false,read_roles,&d);
        waves++;
    }
    bool safe = !d.candidate && !d.exceeded;
    if (safe) {
        for (size_t i=0; i<count; i++)
            if (previous[i].supplies_games)
                *(bool *)lp_idmap_lookup(roots,&previous[i].id) = true;
    }
    elog(DEBUG1,"Laplace roster: %zu added roots, %zu removed, %zu changed-path IDs, %zu waves: %s",
         added, count + added - lp_idmap_count(roots), lp_idmap_count(d.seen), waves,
         safe ? "no new played records" : d.candidate ? "candidate game, recounting" :
         "frontier exceeds transfer memory, recounting");
    lp_idmap_free(d.seen);
    lp_idmap_free(d.front);
    lp_idmap_free(d.next);
    return safe;
}
