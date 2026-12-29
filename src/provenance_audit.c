#include "pg_core.h"
#include "geo.h"
#include "access/table.h"
#include "access/tableam.h"
#include "access/relscan.h"
#include "access/htup_details.h"
#include "catalog/pg_inherits.h"
#include "utils/builtins.h"
#include "utils/rel.h"
#include "utils/snapmgr.h"
#include "laplace/highway.h"
#include <string.h>

typedef struct {
    lp_id witness;
    lp_id lineage;
    bool has_lineage;
    lp_id terminal;
    int8 state; /* 0 = unvisited, 1 = visiting, 2 = resolved, 3 = invalid cycle */
} WitnessNode;

typedef struct {
    lp_vec(WitnessNode) nodes;
    lp_idmap *by_id;
} WitnessGraphCtx;

static void collect_witness_node(const lp_id *id, const lp_id *lineage, double trust, void *ctx)
{
    (void)trust;
    WitnessGraphCtx *g = ctx;
    bool fresh = false;
    lp_idmap_put(g->by_id, id, &fresh);
    if (!fresh) return;
    WitnessNode w = {0};
    w.witness = *id;
    w.has_lineage = (lineage != NULL);
    if (lineage) w.lineage = *lineage;
    lp_push(&g->nodes, w);
}

static void resolve_witness_roots(WitnessGraphCtx *g, int64 *invalid_out)
{
    *invalid_out = 0;
    size_t n = g->nodes.n;
    lp_vec(size_t) stack = {0};
    for (size_t i = 0; i < n; i++) {
        if (g->nodes.v[i].state >= 2) continue;
        stack.n = 0;
        size_t cur = i;
        lp_id root = {0};
        bool cyclic = false;
        for (;;) {
            WitnessNode *wn = &g->nodes.v[cur];
            if (wn->state == 2) { root = wn->terminal; break; }
            if (wn->state == 1 || wn->state == 3) { cyclic = true; break; }
            wn->state = 1;
            lp_push(&stack, cur);
            if (!wn->has_lineage || lp_id_eq(&wn->lineage, &wn->witness)) {
                root = wn->witness;
                break;
            }
            int64 nxt = lp_idmap_find(g->by_id, &wn->lineage);
            if (nxt < 0) {
                root = wn->lineage;
                break;
            }
            cur = (size_t)nxt;
        }
        if (cyclic) {
            (*invalid_out)++;
            for (size_t k = 0; k < stack.n; k++) g->nodes.v[stack.v[k]].state = 3;
        } else {
            for (size_t k = 0; k < stack.n; k++) {
                g->nodes.v[stack.v[k]].terminal = root;
                g->nodes.v[stack.v[k]].state = 2;
            }
        }
    }
    lp_vec_free(&stack);
}

typedef struct {
    int32 list_idx;
    uint32 slot;
    size_t claim_ord;
} SlotClaimHit;

typedef struct {
    const lp_highway *hw;
    const bool *want_list;
    const lp_idmap *attested_claims; /* maps claim -> int32 head index into links */
    lp_vec(SlotClaimHit) hits;
} AuditPathCtx;

static void audit_visit_claim_path(const lp_id *claim, Datum path, Datum mask, void *ctx)
{
    (void)mask;
    AuditPathCtx *ac = ctx;
    int64 cord = lp_idmap_find(ac->attested_claims, claim);
    if (cord < 0) return; /* unattested claim: skip before detoasting path */
    ScopedGeo g = geo_of(path);
    size_t n = g.p.n;
    for (size_t i = 0; i < n; i++) {
        lp_id vid = lp_path_id(g.p, i);
        if (!lp_highway_contains(ac->hw, &vid)) continue;
        for (size_t li = 0; li < ac->hw->nlists; li++) {
            if (ac->want_list && !ac->want_list[li]) continue;
            int64 slot = lp_highway_slot(ac->hw, &ac->hw->list[li], &vid);
            if (slot < 0) continue;
            lp_push(&ac->hits, ((SlotClaimHit){ (int32)li, (uint32)slot, (size_t)cord }));
        }
    }
}

typedef struct {
    size_t list_slot_ord;
    size_t root_id_ord;
} SlotRootPair;


static int cmp_size_t(const void *a, const void *b)
{
    size_t x = *(const size_t *)a, y = *(const size_t *)b;
    return (x > y) - (x < y);
}

static size_t dedup_size_t(size_t *arr, size_t n)
{
    if (!n) return 0;
    lp_sort(arr, n, sizeof(size_t), cmp_size_t);
    size_t w = 1;
    for (size_t i = 1; i < n; i++) if (arr[i] != arr[w - 1]) arr[w++] = arr[i];
    return w;
}

/* Native Direct-AM highway provenance and 1-hop crosswalk audit (zero SPI). */
PG_FUNCTION_INFO_V1(laplace_highway_audit);
Datum laplace_highway_audit(PG_FUNCTION_ARGS)
{
    static const char *const audit_lists[8] = {
        "ili", "Synset", "fnframe", "fnfe", "fnlu", "vnclass", "pbroleset", "vaframe"
    };
    typedef struct { uint32 root_ord; int32 next; } ClaimRootLink;
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_highway_audit", &td);
    const lp_highway *hw = lp_pg_highway();

    WitnessGraphCtx wgraph = { {0}, lp_idmap_new() };
    bool *want_list = (hw && hw->nlists > 0) ? palloc0(sizeof(bool) * hw->nlists) : NULL;
    lp_idmap *attested_claims = lp_idmap_sized(sizeof(int32));
    lp_vec(ClaimRootLink) links = {0};
    AuditPathCtx apctx = { hw, want_list, attested_claims, {0} };
    lp_idmap *distinct_roots = lp_idmap_new();

    PG_TRY();
    {
        lp_pg_scan_all_witnesses(collect_witness_node, &wgraph);
        int64 invalid_lineage = 0;
        resolve_witness_roots(&wgraph, &invalid_lineage);

        if (hw && want_list) {
            for (int li = 0; li < 8; li++) {
                const lp_list *lst = lp_highway_list(hw, audit_lists[li]);
                if (!lst) continue;
                size_t src_idx = (size_t)(lst - hw->list);
                if (src_idx < hw->nlists) want_list[src_idx] = true;
                for (size_t el = 0; el < hw->nedgelists; el++) {
                    if (strcmp(hw->edges[el].a, audit_lists[li]) != 0) continue;
                    const lp_list *dst = lp_highway_list(hw, hw->edges[el].b);
                    if (!dst) continue;
                    size_t dst_idx = (size_t)(dst - hw->list);
                    if (dst_idx < hw->nlists) want_list[dst_idx] = true;
                }
            }
        }

        const Oid *att_parts = NULL;
        int n_att_parts = lp_pg_canonical_partitions("attestation", &att_parts, NULL, NULL, NULL);
        Snapshot snap = GetActiveSnapshot();
        for (int p = 0; p < n_att_parts; p++) {
            CHECK_FOR_INTERRUPTS();
            Relation part = table_open(att_parts[p], AccessShareLock);
            if (part->rd_rel->relkind == RELKIND_PARTITIONED_TABLE) {
                table_close(part, NoLock);
                continue;
            }
            AttrNumber a_claim = get_attnum(att_parts[p], "claim");
            AttrNumber a_witness = get_attnum(att_parts[p], "witness");
            TableScanDesc scan = table_beginscan(part, snap, 0, NULL);
            TupleTableSlot *slot = table_slot_create(part, NULL);
            while (table_scan_getnextslot(scan, ForwardScanDirection, slot)) {
                CHECK_FOR_INTERRUPTS();
                bool c_null = true, w_null = true;
                Datum dc = slot_getattr(slot, a_claim, &c_null);
                Datum dw = slot_getattr(slot, a_witness, &w_null);
                if (!c_null && !w_null) {
                    const lp_id claim_id = *(const lp_id *)DatumGetPointer(dc);
                    lp_id term = *(const lp_id *)DatumGetPointer(dw);
                    if (lp_id_eq(&claim_id, &term)) { ExecClearTuple(slot); continue; }
                    int64 widx = lp_idmap_find(wgraph.by_id, &term);
                    bool cyclic = false;
                    if (widx >= 0) {
                        if (wgraph.nodes.v[widx].state == 3) cyclic = true;
                        else if (wgraph.nodes.v[widx].state == 2) term = wgraph.nodes.v[widx].terminal;
                    }
                    if (!cyclic) {
                        uint32 rord = (uint32)lp_idmap_put(distinct_roots, &term, NULL);
                        bool fresh = false;
                        size_t cord = lp_idmap_put(attested_claims, &claim_id, &fresh);
                        int32 *head = lp_idmap_at(attested_claims, cord);
                        if (fresh) *head = -1;
                        int32 node = (int32)links.n;
                        lp_push(&links, ((ClaimRootLink){ rord, *head }));
                        *head = node;
                    }
                }
                ExecClearTuple(slot);
            }
            table_endscan(scan);
            ExecDropSingleTupleTableSlot(slot);
            table_close(part, NoLock);
        }

        if (lp_idmap_count(attested_claims) > 0)
            lp_pg_scan_claims_by_mask((lp_mask256){.w={lp_pg_kind_mask(LP_KIND_CLAIM)}}, audit_visit_claim_path, &apctx);

        size_t n_slots = hw ? hw->nrec : 0;
        lp_vec(SlotRootPair) sr_pairs = {0};
        for (size_t i = 0; i < apctx.hits.n; i++) {
            SlotClaimHit *h = &apctx.hits.v[i];
            int32 node = *(const int32 *)lp_idmap_at(attested_claims, h->claim_ord);
            if (node < 0) continue;
            size_t sord = (size_t)hw->list[h->list_idx].first + h->slot;
            if (sord >= n_slots) continue;
            for (; node >= 0; node = links.v[node].next)
                lp_push(&sr_pairs, ((SlotRootPair){ sord, (size_t)links.v[node].root_ord }));
        }
        lp_vec_free(&links);
        lp_idmap_free(attested_claims);
        attested_claims = NULL;

        size_t *s_counts = n_slots ? palloc0(sizeof(size_t) * n_slots) : NULL;
        size_t *s_begin = n_slots ? palloc0(sizeof(size_t) * n_slots) : NULL;
        size_t *s_end = n_slots ? palloc0(sizeof(size_t) * n_slots) : NULL;
        for (size_t i = 0; i < sr_pairs.n; i++) s_counts[sr_pairs.v[i].list_slot_ord]++;
        size_t total_sr = 0;
        for (size_t i = 0; i < n_slots; i++) {
            s_begin[i] = total_sr;
            s_end[i] = total_sr;
            total_sr += s_counts[i];
        }
        size_t *s_flat = total_sr ? palloc(sizeof(size_t) * total_sr) : NULL;
        for (size_t i = 0; i < sr_pairs.n; i++) {
            size_t s = sr_pairs.v[i].list_slot_ord;
            s_flat[s_end[s]++] = sr_pairs.v[i].root_id_ord;
        }
        lp_vec_free(&sr_pairs);
        if (s_counts) pfree(s_counts);
        for (size_t i = 0; i < n_slots; i++)
            s_end[i] = s_begin[i] + dedup_size_t(&s_flat[s_begin[i]], s_end[i] - s_begin[i]);

        lp_vec(size_t) scratch = {0};

        for (int li = 0; li < 8; li++) {
            const char *lname = audit_lists[li];
            const lp_list *lst = lp_highway_list(hw, lname);
            int src_list_idx = lst ? (int)(lst - hw->list) : -1;
            int64 cached = 0, attested = 0, ind2 = 0, ind3 = 0, ind4 = 0, xw2 = 0, xw3 = 0, xw4 = 0;
            if (lst && src_list_idx >= 0) {
                for (uint32 s = 0; s < lst->count; s++) {
                    CHECK_FOR_INTERRUPTS();
                    if (!lp_highway_at(hw, lst, s)) continue;
                    cached++;

                    size_t sord = (size_t)lst->first + s;
                    size_t direct_n = (sord < n_slots) ? (s_end[sord] - s_begin[sord]) : 0;
                    const size_t *direct_ptr = direct_n ? &s_flat[s_begin[sord]] : NULL;
                    if (direct_n > 0) {
                        attested++;
                        if (direct_n >= 2) ind2++;
                        if (direct_n >= 3) ind3++;
                        if (direct_n >= 4) ind4++;
                    }

                    scratch.n = 0;
                    for (size_t k = 0; k < direct_n; k++) lp_push(&scratch, direct_ptr[k]);

                    for (size_t el = 0; el < hw->nedgelists; el++) {
                        if (strcmp(hw->edges[el].a, lname) != 0) continue;
                        const lp_list *dst_lst = lp_highway_list(hw, hw->edges[el].b);
                        if (!dst_lst) continue;
                        const lp_edge *edges = NULL;
                        size_t ne = lp_highway_edges(hw, lname, s, hw->edges[el].b, &edges);
                        for (size_t k = 0; k < ne; k++) {
                            if (!lp_highway_at(hw, dst_lst, edges[k].to)) continue;
                            size_t tord = (size_t)dst_lst->first + edges[k].to;
                            if (tord >= n_slots) continue;
                            size_t tn = s_end[tord] - s_begin[tord];
                            for (size_t j = 0; j < tn; j++) lp_push(&scratch, s_flat[s_begin[tord] + j]);
                        }
                    }

                    size_t xw_n = dedup_size_t(scratch.v, scratch.n);
                    if (xw_n >= 2) xw2++;
                    if (xw_n >= 3) xw3++;
                    if (xw_n >= 4) xw4++;
                }
            }

            Datum v[10] = {
                CStringGetTextDatum(lname),
                Int64GetDatum(cached),
                Int64GetDatum(attested),
                Int64GetDatum(ind2),
                Int64GetDatum(ind3),
                Int64GetDatum(ind4),
                Int64GetDatum(xw2),
                Int64GetDatum(xw3),
                Int64GetDatum(xw4),
                Int64GetDatum(invalid_lineage)
            };
            bool nl[10] = { false };
            set_put(fcinfo, ts, td, v, nl);
            pfree(DatumGetPointer(v[0]));
        }

        lp_vec_free(&scratch);
        if (s_flat) pfree(s_flat);
        if (s_begin) pfree(s_begin);
        if (s_end) pfree(s_end);
    }
    PG_FINALLY();
    {
        lp_idmap_free(distinct_roots);
        lp_vec_free(&links);
        if (attested_claims) lp_idmap_free(attested_claims);
        lp_vec_free(&apctx.hits);
        if (want_list) pfree(want_list);
        lp_idmap_free(wgraph.by_id);
        lp_vec_free(&wgraph.nodes);
    }
    PG_END_TRY();
    return (Datum)0;
}
