#include "postgres.h"
#include "fmgr.h"
#include "funcapi.h"
#include "access/htup_details.h"
#include "access/visibilitymap.h"
#include "catalog/pg_type.h"
#include "catalog/namespace.h"
#include "commands/extension.h"
#include "common/hashfn.h"
#include "lib/stringinfo.h"
#include "libpq/pqformat.h"
#include "mb/pg_wchar.h"
#include "nodes/makefuncs.h"
#include "parser/parse_func.h"
#include "utils/array.h"
#include "utils/builtins.h"
#include "utils/guc.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/syscache.h"
#include "varatt.h"
#include <sys/stat.h>
#include "laplace/laplace.h"
#include "laplace/tier0.h"
#include "laplace/highway.h"
#include "laplace/perfcache.h"
#include "laplace/geometry.h"
#include "laplace/consensus.h"
#include "pg_core.h"
#include "geo.h"
#include "access/genam.h"
#include "access/skey.h"
#include "access/table.h"
#include "access/tableam.h"
#include "access/xact.h"
#include "access/xlog.h"
#include "catalog/pg_am_d.h"
#include "catalog/indexing.h"
#include "catalog/pg_class.h"
#include "catalog/pg_extension.h"
#include "catalog/pg_index.h"
#include "catalog/partition.h"
#include "commands/dbcommands.h"
#include "miscadmin.h"
#include "nodes/supportnodes.h"
#include "storage/bufmgr.h"
#include "storage/lockdefs.h"
#include "utils/fmgroids.h"
#include "utils/fmgrprotos.h"
#include "utils/jsonb.h"
#include "utils/numeric.h"
#include "utils/rel.h"
#include "utils/snapmgr.h"


/* ---------------------------------------------------------------- observability */
static inline text *fingerprint_text(const uint8 fp[32]){ char hex[65]; lp_hex(fp, 32, hex); return cstring_to_text(hex); }
PG_FUNCTION_INFO_V1(laplace_isa);
Datum laplace_isa(PG_FUNCTION_ARGS){
    char buf[256];
    snprintf(buf, sizeof buf, "cpu: %s; dispatch: %s", lp_cpu_describe(lp_cpu_features()), lp_cpu_describe(lp_cpu_active()));
    PG_RETURN_TEXT_P(cstring_to_text(buf));
}

static void jb_key(JsonbParseState **st, const char *k) {
    JsonbValue v = { .type = jbvString };
    v.val.string.len = (int)strlen(k);
    v.val.string.val = pstrdup(k);
    pushJsonbValue(st, WJB_KEY, &v);
}

static void jb_str(JsonbParseState **st, const char *k, const char *s) {
    jb_key(st, k);
    if (!s) {
        JsonbValue n = { .type = jbvNull };
        pushJsonbValue(st, WJB_VALUE, &n);
        return;
    }
    JsonbValue v = { .type = jbvString };
    v.val.string.len = (int)strlen(s);
    v.val.string.val = pstrdup(s);
    pushJsonbValue(st, WJB_VALUE, &v);
}

static void jb_i64(JsonbParseState **st, const char *k, int64 val) {
    jb_key(st, k);
    JsonbValue v = { .type = jbvNumeric };
    v.val.numeric = int64_to_numeric(val);
    pushJsonbValue(st, WJB_VALUE, &v);
}

static void jb_bool(JsonbParseState **st, const char *k, bool val) {
    jb_key(st, k);
    JsonbValue v = { .type = jbvBool };
    v.val.boolean = val;
    pushJsonbValue(st, WJB_VALUE, &v);
}

typedef struct {
    int64 rows;
    int64 bytes;
    int64 parts;
    int64 total_indexes;
    int64 gin_indexes;
    int64 gist_indexes;
    int64 btree_indexes;
    int64 unindexed_parts;
} PartRelStats;

static void collect_canonical_stats(const char *relname, bool exact, int64 *tier_counts, PartRelStats *out) {
    memset(out, 0, sizeof(*out));
    const Oid *parts = NULL;
    int nparts = lp_pg_canonical_partitions(relname, &parts, NULL, NULL, NULL);
    out->parts = nparts;
    Snapshot snap = exact ? GetActiveSnapshot() : NULL;
    Relation pg_index = table_open(IndexRelationId, AccessShareLock);
    for (int p = 0; p < nparts; p++) {
        CHECK_FOR_INTERRUPTS();
        int32 relpages = 0;
        Oid toast_oid = InvalidOid;
        HeapTuple ctup = SearchSysCache1(RELOID, ObjectIdGetDatum(parts[p]));
        if (HeapTupleIsValid(ctup)) {
            Form_pg_class c = (Form_pg_class)GETSTRUCT(ctup);
            relpages = c->relpages;
            toast_oid = c->reltoastrelid;
            if (!exact && c->reltuples > 0.0f)
                out->rows += (int64)c->reltuples;
            ReleaseSysCache(ctup);
        }
        int part_indexes = 0;
        ScanKeyData ikey;
        ScanKeyInit(&ikey, Anum_pg_index_indrelid, BTEqualStrategyNumber, F_OIDEQ, ObjectIdGetDatum(parts[p]));
        SysScanDesc iscan = systable_beginscan(pg_index, IndexIndrelidIndexId, true, NULL, 1, &ikey);
        HeapTuple idx_tup;
        while (HeapTupleIsValid(idx_tup = systable_getnext(iscan))) {
            Form_pg_index idx_form = (Form_pg_index)GETSTRUCT(idx_tup);
            if (!idx_form->indislive) continue;
            part_indexes++;
            out->total_indexes++;
            HeapTuple itup = SearchSysCache1(RELOID, ObjectIdGetDatum(idx_form->indexrelid));
            if (HeapTupleIsValid(itup)) {
                Form_pg_class ic = (Form_pg_class)GETSTRUCT(itup);
                Oid relam = ic->relam;
                if (relam == GIN_AM_OID) out->gin_indexes++;
                else if (relam == GIST_AM_OID) out->gist_indexes++;
                else if (relam == BTREE_AM_OID) out->btree_indexes++;
                if (!exact && ic->relpages > 0)
                    out->bytes += (int64)ic->relpages * BLCKSZ;
                ReleaseSysCache(itup);
            }
        }
        systable_endscan(iscan);
        if (part_indexes == 0) out->unindexed_parts++;
        if (!exact) {
            if (relpages > 0) out->bytes += (int64)relpages * BLCKSZ;
            if (OidIsValid(toast_oid)) {
                HeapTuple ttup = SearchSysCache1(RELOID, ObjectIdGetDatum(toast_oid));
                if (HeapTupleIsValid(ttup)) {
                    Form_pg_class tc = (Form_pg_class)GETSTRUCT(ttup);
                    if (tc->relpages > 0) out->bytes += (int64)tc->relpages * BLCKSZ;
                    ReleaseSysCache(ttup);
                }
            }
            continue;
        }
        out->bytes += DatumGetInt64(DirectFunctionCall1(pg_total_relation_size, ObjectIdGetDatum(parts[p])));
        Relation part = table_open(parts[p], AccessShareLock);
        if (RelationGetNumberOfBlocks(part) > 0) {
            AttrNumber a_tier = tier_counts ? get_attnum(parts[p], "tier") : InvalidAttrNumber;
            TableScanDesc scan = table_beginscan(part, snap, 0, NULL);
            TupleTableSlot *slot = table_slot_create(part, NULL);
            while (table_scan_getnextslot(scan, ForwardScanDirection, slot)) {
                CHECK_FOR_INTERRUPTS();
                out->rows++;
                if (tier_counts && a_tier > 0) {
                    bool isnull = true;
                    Datum td = slot_getattr(slot, a_tier, &isnull);
                    if (!isnull) {
                        int16 tier = DatumGetInt16(td);
                        if (tier >= 0 && tier <= 255) tier_counts[tier]++;
                    }
                }
                ExecClearTuple(slot);
            }
            table_endscan(scan);
            ExecDropSingleTupleTableSlot(slot);
        }
        table_close(part, NoLock);
    }
    table_close(pg_index, AccessShareLock);
}

static void count_witness_cb(const lp_id *id, const lp_id *lineage, double trust, void *ctx) {
    (void)id; (void)lineage; (void)trust;
    (*(int64 *)ctx)++;
}

PG_FUNCTION_INFO_V1(laplace_estate_summary);
Datum laplace_estate_summary(PG_FUNCTION_ARGS) {
    bool exact = PG_NARGS() > 0 && !PG_ARGISNULL(0) ? PG_GETARG_BOOL(0) : false;

    char *dbname = get_database_name(MyDatabaseId);
    bool read_only = XactReadOnly || RecoveryInProgress();

    char *extversion = NULL;
    Oid ext_oid = get_extension_oid("laplace", true);
    if (OidIsValid(ext_oid)) {
        HeapTuple etup = SearchSysCache1(EXTENSIONOID, ObjectIdGetDatum(ext_oid));
        if (HeapTupleIsValid(etup)) {
            bool isnull = true;
            Datum d = SysCacheGetAttr(EXTENSIONOID, etup, Anum_pg_extension_extversion, &isnull);
            if (!isnull) extversion = TextDatumGetCString(d);
            ReleaseSysCache(etup);
        }
    }

    char isa[256];
    snprintf(isa, sizeof isa, "cpu: %s; dispatch: %s", lp_cpu_describe(lp_cpu_features()), lp_cpu_describe(lp_cpu_active()));

    char *t0_fp = NULL, *hw_fp = NULL, *chess_fp = NULL;
    const char *t0_opt = GetConfigOption("laplace.tier0", true, false);
    if (t0_opt && *t0_opt) {
        uint8 fp[32];
        lp_tier0_fingerprint(lp_pg_tier0(), fp);
        t0_fp = text_to_cstring(fingerprint_text(fp));
    }
    const char *hw_opt = GetConfigOption("laplace.highway", true, false);
    if (hw_opt && *hw_opt) {
        uint8 fp[32];
        lp_highway_fingerprint(lp_pg_highway(), fp);
        hw_fp = text_to_cstring(fingerprint_text(fp));
    }
    const lp_perfcache *chess = lp_pg_chess(false);
    if (chess) {
        uint8 fp[32];
        lp_perfcache_fingerprint(chess, fp);
        chess_fp = text_to_cstring(fingerprint_text(fp));
    }

    int64 *tier_counts = exact ? palloc0(sizeof(int64) * 256) : NULL;
    bool ent_has_tier = (get_attnum(lp_pg_relation("entity"), "tier") != InvalidAttrNumber);
    PartRelStats ent_s, path_s, att_s, con_s;
    collect_canonical_stats("entity", exact, ent_has_tier ? tier_counts : NULL, &ent_s);
    collect_canonical_stats("physicality", exact, ent_has_tier ? NULL : tier_counts, &path_s);
    collect_canonical_stats("attestation", exact, NULL, &att_s);
    collect_canonical_stats("consensus", exact, NULL, &con_s);
    int64 db_bytes = exact
        ? DatumGetInt64(DirectFunctionCall1(pg_database_size_oid, ObjectIdGetDatum(MyDatabaseId)))
        : (ent_s.bytes + path_s.bytes + att_s.bytes + con_s.bytes);
    if (!exact && db_bytes <= 0)
        db_bytes = DatumGetInt64(DirectFunctionCall1(pg_database_size_oid, ObjectIdGetDatum(MyDatabaseId)));

    int64 witness_count = 0;
    lp_pg_scan_all_witnesses(count_witness_cb, &witness_count);

    int64 stage_tables = 0;
    Oid stage_nsp = get_namespace_oid("stage", true);
    if (OidIsValid(stage_nsp)) {
        Relation rel_class = table_open(RelationRelationId, AccessShareLock);
        ScanKeyData skey;
        ScanKeyInit(&skey, Anum_pg_class_relnamespace, BTEqualStrategyNumber, F_OIDEQ, ObjectIdGetDatum(stage_nsp));
        SysScanDesc sscan = systable_beginscan(rel_class, InvalidOid, false, NULL, 1, &skey);
        HeapTuple ctup;
        while (HeapTupleIsValid(ctup = systable_getnext(sscan))) {
            Form_pg_class c = (Form_pg_class)GETSTRUCT(ctup);
            if (c->relkind == RELKIND_RELATION || c->relkind == RELKIND_PARTITIONED_TABLE)
                stage_tables++;
        }
        systable_endscan(sscan);
        table_close(rel_class, AccessShareLock);
    }

    JsonbParseState *st = NULL;
    pushJsonbValue(&st, WJB_BEGIN_OBJECT, NULL);
    jb_str(&st, "database", dbname);
    jb_bool(&st, "read_only", read_only);
    jb_i64(&st, "database_bytes", db_bytes);
    jb_str(&st, "count_kind", exact ? "exact" : "estimated");
    jb_str(&st, "extversion", extversion);
    jb_str(&st, "isa", isa);
    jb_str(&st, "tier0", t0_fp);
    jb_str(&st, "highway", hw_fp);
    jb_str(&st, "chess", chess_fp);
    jb_i64(&st, "entities", ent_s.rows);
    jb_i64(&st, "physicalities", path_s.rows);
    jb_i64(&st, "attestation_rows", att_s.rows);
    jb_i64(&st, "attestations", att_s.rows);
    jb_i64(&st, "standing_rows", con_s.rows);
    jb_i64(&st, "consensus", con_s.rows);
    jb_i64(&st, "registered_witness_rows", witness_count);
    jb_i64(&st, "entity_bytes", ent_s.bytes);
    jb_i64(&st, "physicality_bytes", path_s.bytes);
    jb_i64(&st, "attestation_bytes", att_s.bytes);
    jb_i64(&st, "consensus_bytes", con_s.bytes);
    jb_i64(&st, "entity_parts", ent_s.parts);
    jb_i64(&st, "physicality_parts", path_s.parts);
    jb_i64(&st, "attestation_parts", att_s.parts);
    jb_i64(&st, "consensus_parts", con_s.parts);
    jb_i64(&st, "entity_indexes", ent_s.total_indexes);
    jb_i64(&st, "entity_gist_indexes", ent_s.gist_indexes);
    jb_i64(&st, "physicality_indexes", path_s.total_indexes);
    jb_i64(&st, "physicality_gin_indexes", path_s.gin_indexes);
    jb_i64(&st, "unindexed_parts", ent_s.unindexed_parts + path_s.unindexed_parts + att_s.unindexed_parts + con_s.unindexed_parts);
    jb_i64(&st, "stage_tables", stage_tables);
    if (tier_counts) {
        jb_key(&st, "tiers");
        pushJsonbValue(&st, WJB_BEGIN_OBJECT, NULL);
        for (int t = 0; t <= 255; t++) {
            if (!tier_counts[t]) continue;
            char tkey[8];
            snprintf(tkey, sizeof tkey, "%d", t);
            jb_i64(&st, tkey, tier_counts[t]);
        }
        pushJsonbValue(&st, WJB_END_OBJECT, NULL);
        pfree(tier_counts);
    }
    JsonbValue *root = pushJsonbValue(&st, WJB_END_OBJECT, NULL);
    PG_RETURN_JSONB_P(JsonbValueToJsonb(root));
}

/* Planner SupportRequestRows hook so small ID arrays or page limits do not default to prorows=1000.
 * Unrecognized functions return NULL so PostgreSQL honors their declared pg_proc.prorows. */
static bool srf_const_int32(const List *args, int index, double *out)
{
    if (list_length(args) <= index) return false;
    Node *arg = (Node *)list_nth(args, index);
    if (IsA(arg, Const) && !((Const *)arg)->constisnull && ((Const *)arg)->consttype == INT4OID) {
        *out = (double)DatumGetInt32(((Const *)arg)->constvalue);
        return true;
    }
    return false;
}

static bool srf_arg0_array_len(const List *args, double *out)
{
    if (list_length(args) < 1) return false;
    Node *arg0 = (Node *)linitial(args);
    if (IsA(arg0, Const)) {
        Const *c = (Const *)arg0;
        if (c->constisnull) { *out = 1.0; return true; }
        if (get_element_type(c->consttype) != InvalidOid) {
            ArrayType *a = DatumGetArrayTypeP(c->constvalue);
            double n = (double)ArrayGetNItems(ARR_NDIM(a), ARR_DIMS(a));
            *out = n < 1.0 ? 1.0 : n;
            return true;
        }
    } else if (IsA(arg0, ArrayExpr)) {
        double n = (double)list_length(((ArrayExpr *)arg0)->elements);
        *out = n < 1.0 ? 1.0 : n;
        return true;
    }
    return false;
}

PG_FUNCTION_INFO_V1(laplace_srf_support);
Datum laplace_srf_support(PG_FUNCTION_ARGS) {
    Node *rawreq = (Node *)PG_GETARG_POINTER(0);
    Node *ret = NULL;
    if (IsA(rawreq, SupportRequestRows)) {
        SupportRequestRows *req = (SupportRequestRows *)rawreq;
        if (req->node && IsA(req->node, FuncExpr)) {
            FuncExpr *fe = (FuncExpr *)req->node;
            const char *fn = get_func_name(req->funcid);
            if (fn && list_length(fe->args) >= 1) {
                double est = 0.0;
                bool matched = false;
                double arr_n = 0.0;
                bool has_arr = srf_arg0_array_len(fe->args, &arr_n);

                if (strcmp(fn, "laplace_library_page") == 0) {
                    est = srf_const_int32(fe->args, 1, &est) ? est : 64.0;
                    matched = true;
                } else if (strcmp(fn, "laplace_knn4d") == 0 || strcmp(fn, "laplace_knn4d_masked") == 0) {
                    est = srf_const_int32(fe->args, 1, &est) ? est : 16.0;
                    matched = true;
                } else if (strcmp(fn, "laplace_hilbert_neighbors") == 0) {
                    est = srf_const_int32(fe->args, 2, &est) ? (2.0 * est) : 32.0;
                    matched = true;
                } else if (strcmp(fn, "laplace_constellation_sample") == 0) {
                    est = srf_const_int32(fe->args, 0, &est) ? est : 64.0;
                    matched = true;
                } else if (strcmp(fn, "laplace_leaderboard") == 0) {
                    est = srf_const_int32(fe->args, 1, &est) ? est : 50.0;
                    matched = true;
                } else if (strcmp(fn, "laplace_browse_entities") == 0) {
                    est = srf_const_int32(fe->args, 3, &est) ? est : 50.0;
                    matched = true;
                } else if (strcmp(fn, "laplace_lexical_resolve_many") == 0 || strcmp(fn, "laplace_lexical_resolve") == 0) {
                    /* Cost hint only. An unbounded query has no known row count. */
                    if (srf_const_int32(fe->args, 2, &est)) {
                        if (has_arr) est *= arr_n;
                        matched = true;
                    }
                } else if (strcmp(fn, "laplace_named_entities") == 0) {
                    est = srf_const_int32(fe->args, 2, &est) ? est : 20.0;
                    matched = true;
                } else if (strcmp(fn, "laplace_taxonomy_tree") == 0 || strcmp(fn, "laplace_search_code") == 0) {
                    est = srf_const_int32(fe->args, 4, &est) ? est : 64.0;
                    matched = true;
                } else if (strcmp(fn, "laplace_entity_claims") == 0) {
                    /* Argument 3 is filter_meta. The per-id limit is argument 2. */
                    if (srf_const_int32(fe->args, 2, &est) && est >= 0) {
                        if (has_arr) est *= arr_n;
                        matched = true;
                    }
                } else if (strcmp(fn, "laplace_walk_trace") == 0) {
                    est = srf_const_int32(fe->args, 2, &est) ? est : 64.0;
                    matched = true;
                } else if (strcmp(fn, "laplace_replay_export") == 0) {
                    est = 10000.0;
                    matched = true;
                } else if (strcmp(fn, "laplace_response_field") == 0) {
                    double k, rounds, nearest;
                    /* Per root: one containment group plus one strand group
                     * per round. Shape nominations are global to the field. */
                    if (has_arr && srf_const_int32(fe->args, 1, &k) &&
                        srf_const_int32(fe->args, 2, &rounds) &&
                        srf_const_int32(fe->args, 3, &nearest)) {
                        est = arr_n * k * (rounds + 1) + nearest;
                        matched = true;
                    }
                } else if (has_arr && (strcmp(fn, "laplace_below") == 0 || strcmp(fn, "laplace_containers") == 0 ||
                                       strcmp(fn, "laplace_paths") == 0 || strcmp(fn, "laplace_contained") == 0)) {
                    est = arr_n * 16.0;
                    matched = true;
                } else if (has_arr && (strcmp(fn, "laplace_forward") == 0 || strcmp(fn, "laplace_forward_suffix") == 0 ||
                                       strcmp(fn, "laplace_forward_suffix_sources") == 0 ||
                                       strcmp(fn, "laplace_claims_each") == 0 || strcmp(fn, "laplace_fills") == 0)) {
                    est = arr_n * 8.0;
                    matched = true;
                } else if (has_arr && (strcmp(fn, "laplace_text") == 0 || strcmp(fn, "laplace_physicalities") == 0 ||
                                       strcmp(fn, "laplace_standings") == 0 || strcmp(fn, "laplace_labels") == 0 ||
                                       strcmp(fn, "laplace_entity_coords") == 0 || strcmp(fn, "laplace_entity_points") == 0 ||
                                       strcmp(fn, "laplace_present_trunks") == 0 || strcmp(fn, "laplace_posting_stats") == 0 ||
                                       strcmp(fn, "laplace_path_endpoints") == 0 || strcmp(fn, "laplace_holder_counts") == 0 ||
                                       strcmp(fn, "laplace_witness_trust") == 0)) {
                    est = arr_n;
                    matched = true;
                }

                if (matched) {
                    if (est < 1.0) est = 1.0;
                    if (est > 1e7) est = 1e7;
                    req->rows = est;
                    ret = (Node *)req;
                }
            }
        }
    }
    PG_RETURN_POINTER(ret);
}

static bool canonical_rel_nonempty(const char *relname, Snapshot snap)
{
    const Oid *parts = NULL, *pks = NULL;
    int nparts = lp_pg_canonical_partitions(relname, &parts, &pks, NULL, NULL);
    bool found = false;
    for (int p = 0; p < nparts && !found; p++) {
        CHECK_FOR_INTERRUPTS();
        Relation part = table_open(parts[p], AccessShareLock);
        if (!OidIsValid(pks[p]))
            ereport(ERROR, (errmsg("missing primary key for %s", RelationGetRelationName(part))));
        Relation index = index_open(pks[p], AccessShareLock);
        IndexScanDesc scan = index_beginscan(part, index, snap, NULL, 0, 0);
        index_rescan(scan, NULL, 0, NULL, 0);
        TupleTableSlot *slot = table_slot_create(part, NULL);
        found = index_getnext_slot(scan, ForwardScanDirection, slot);
        index_endscan(scan);
        ExecDropSingleTupleTableSlot(slot);
        index_close(index, NoLock);
        table_close(part, NoLock);
    }
    return found;
}

/* Direct-AM early-exit emptiness probe across entity and consensus partitions. */
PG_FUNCTION_INFO_V1(laplace_nonempty);
Datum laplace_nonempty(PG_FUNCTION_ARGS)
{
    TupleDesc desc;
    if (get_call_result_type(fcinfo, NULL, &desc) != TYPEFUNC_COMPOSITE)
        ereport(ERROR, (errmsg("laplace_nonempty requires composite result")));
    const char *ecols[] = { "id" }, *ccols[] = { "claim" }, *col = NULL;
    Relation ep = lp_pg_read_parent(lp_pg_relation("entity"), &col, ecols, 1);
    table_close(ep, NoLock);
    Relation cp = lp_pg_read_parent(lp_pg_relation("consensus"), &col, ccols, 1);
    table_close(cp, NoLock);

    Snapshot snap = GetActiveSnapshot();
    bool has_ent = canonical_rel_nonempty("entity", snap);
    bool has_con = canonical_rel_nonempty("consensus", snap);
    Datum vals[2] = { BoolGetDatum(has_ent), BoolGetDatum(has_con) };
    bool nulls[2] = { false, false };
    PG_RETURN_DATUM(HeapTupleGetDatum(heap_form_tuple(BlessTupleDesc(desc), vals, nulls)));
}

/* Direct-AM exact consensus match aggregates + estimated attestation count (zero SPI). */
PG_FUNCTION_INFO_V1(laplace_consensus_stats);
Datum laplace_consensus_stats(PG_FUNCTION_ARGS)
{
    TupleDesc desc;
    if (get_call_result_type(fcinfo, NULL, &desc) != TYPEFUNC_COMPOSITE)
        ereport(ERROR, (errmsg("laplace_consensus_stats requires composite result")));
    const char *acols[] = { "claim" }, *ccols[] = { "matches" }, *col = NULL;
    Relation ap = lp_pg_read_parent(lp_pg_relation("attestation"), &col, acols, 1);
    table_close(ap, NoLock);
    Relation cp = lp_pg_read_parent(lp_pg_relation("consensus"), &col, ccols, 1);
    table_close(cp, NoLock);

    PartRelStats att_s;
    collect_canonical_stats("attestation", false, NULL, &att_s);

    const Oid *parts = NULL;
    int nparts = lp_pg_canonical_partitions("consensus", &parts, NULL, NULL, NULL);
    Snapshot snap = GetActiveSnapshot();
    int64 con_rows = 0, max_m = 0, multi_rows = 0;
    double sum_m = 0.0;
    for (int p = 0; p < nparts; p++) {
        CHECK_FOR_INTERRUPTS();
        Relation part = table_open(parts[p], AccessShareLock);
        AttrNumber a_matches = get_attnum(parts[p], "matches");
        Oid st_idx = InvalidOid;
        List *idxs = RelationGetIndexList(part);
        ListCell *lc;
        foreach(lc, idxs) {
            Oid ioid = lfirst_oid(lc);
            Relation cand = index_open(ioid, AccessShareLock);
            /* consensus_standing is partial (WHERE matches > 0) with matches as key 2. */
            if (cand->rd_rel->relam == BTREE_AM_OID && cand->rd_index &&
                cand->rd_index->indisvalid && cand->rd_index->indisready && cand->rd_index->indislive &&
                cand->rd_indpred != NIL && cand->rd_index->indnkeyatts >= 2 &&
                cand->rd_index->indkey.values[1] == a_matches &&
                index_can_return(cand, 2)) {
                st_idx = ioid;
                index_close(cand, NoLock);
                break;
            }
            index_close(cand, NoLock);
        }
        list_free(idxs);

        TupleTableSlot *slot = table_slot_create(part, NULL);
        if (OidIsValid(st_idx)) {
            Relation idx = index_open(st_idx, AccessShareLock);
            IndexScanDesc iscan = index_beginscan(part, idx, snap, NULL, 0, 0);
            iscan->xs_want_itup = true;
            index_rescan(iscan, NULL, 0, NULL, 0);
            Buffer vmbuf = InvalidBuffer;
            ItemPointer tid;
            while ((tid = index_getnext_tid(iscan, ForwardScanDirection)) != NULL) {
                CHECK_FOR_INTERRUPTS();
                if (!VM_ALL_VISIBLE(part, ItemPointerGetBlockNumber(tid), &vmbuf)) {
                    if (!index_fetch_heap(iscan, slot)) continue;
                    ExecClearTuple(slot);
                }
                bool isnull = false;
                Datum dm = index_getattr(iscan->xs_itup, 2, iscan->xs_itupdesc, &isnull);
                if (isnull) continue;
                int64 m = DatumGetInt64(dm);
                if (m > 0) {
                    con_rows++;
                    sum_m += (double)m;
                    if (m > max_m) max_m = m;
                    if (m >= 2) multi_rows++;
                }
            }
            if (vmbuf != InvalidBuffer) ReleaseBuffer(vmbuf);
            index_endscan(iscan);
            index_close(idx, NoLock);
        } else {
            TableScanDesc scan = table_beginscan(part, snap, 0, NULL);
            while (table_scan_getnextslot(scan, ForwardScanDirection, slot)) {
                CHECK_FOR_INTERRUPTS();
                bool isnull = false;
                Datum dm = slot_getattr(slot, a_matches, &isnull);
                if (isnull) continue;
                int64 m = DatumGetInt64(dm);
                if (m > 0) {
                    con_rows++;
                    sum_m += (double)m;
                    if (m > max_m) max_m = m;
                    if (m >= 2) multi_rows++;
                }
                ExecClearTuple(slot);
            }
            table_endscan(scan);
        }
        ExecDropSingleTupleTableSlot(slot);
        table_close(part, NoLock);
    }

    Datum vals[6];
    bool nulls[6] = { false, false, true, true, true, false };
    vals[0] = Int64GetDatum(att_s.rows);
    vals[1] = Int64GetDatum(con_rows);
    if (con_rows > 0) {
        vals[2] = Float8GetDatum((double)att_s.rows / (double)con_rows);
        nulls[2] = false;
        vals[3] = Float8GetDatum(sum_m / (double)con_rows);
        nulls[3] = false;
        vals[4] = Int64GetDatum(max_m);
        nulls[4] = false;
    }
    vals[5] = Int64GetDatum(multi_rows);
    PG_RETURN_DATUM(HeapTupleGetDatum(heap_form_tuple(BlessTupleDesc(desc), vals, nulls)));
}

static bool indexed_mask_present(const char *table, const char *index_name, int bits)
{
    const Oid *parts = NULL;
    int count = lp_pg_canonical_partitions(table, &parts, NULL, NULL, NULL);
    Oid parent = lp_pg_relation(index_name);
    for (int i = 0; i < count; i++) {
        CHECK_FOR_INTERRUPTS();
        Relation part = table_open(parts[i], AccessShareLock);
        Oid oid = index_get_partition(part, parent);
        if (!OidIsValid(oid))
            ereport(ERROR, (errmsg("missing %s partition for %s", index_name, RelationGetRelationName(part))));
        Relation idx = index_open(oid, AccessShareLock);
        AttrNumber mask = get_attnum(parts[i], "mask");
        int col = 0;
        for (int j = 0; j < idx->rd_index->indnkeyatts; j++)
            if (idx->rd_index->indkey.values[j] == mask) col = j + 1;
        if (!col || idx->rd_rel->relam != GIN_AM_OID || !idx->rd_index->indisvalid ||
            !idx->rd_index->indisready || !idx->rd_index->indislive ||
            TupleDescAttr(RelationGetDescr(idx), col - 1)->atttypid != INT2OID)
            ereport(ERROR, (errmsg("invalid mask index %s", RelationGetRelationName(idx))));
        bool found = lp_pg_gin_has_mask(part, idx, (AttrNumber)col, bits);
        index_close(idx, NoLock);
        table_close(part, NoLock);
        if (found) return true;
    }
    return false;
}

/* A registry entry is a cheap positive witness only. A substrate may have
 * masks on unrelated words or only on high-word structural occurrences. */
static bool registry_mask_present(const lp_highway *hw)
{
    const lp_tier0_record *r = lp_highway_at(hw, hw->bank[0].list, 0);
    if (!r) return false;
    lp_idmap *meta = lp_idmap_sized(sizeof(PgEntityMeta));
    lp_pg_lookup_entity_masks(&r->id, 1, meta);
    const PgEntityMeta *row = lp_idmap_lookup(meta, &r->id);
    bool found = row && row->present && row->mask != 0;
    lp_idmap_free(meta);
    return found;
}

PG_FUNCTION_INFO_V1(laplace_highway_ready);
Datum laplace_highway_ready(PG_FUNCTION_ARGS)
{
    TupleDesc desc;
    if (get_call_result_type(fcinfo, NULL, &desc) != TYPEFUNC_COMPOSITE)
        ereport(ERROR, (errmsg("laplace_highway_ready requires composite result")));
    const char *ecols[] = { "mask" }, *pcols[] = { "mask" }, *col = NULL;
    Relation ep = lp_pg_read_parent(lp_pg_relation("entity"), &col, ecols, 1);
    table_close(ep, NoLock);
    Relation pp = lp_pg_read_parent(lp_pg_relation("physicality"), &col, pcols, 1);
    table_close(pp, NoLock);

    const lp_highway *hw = lp_pg_highway();
    bool reg_ready = (hw != NULL && hw->nbanks > 0);
    bool has_mask = (reg_ready && registry_mask_present(hw)) ||
                    indexed_mask_present("entity", "entity_mask", LP_MASK_BITS) ||
                    indexed_mask_present("physicality", "physicality_paths", LP_MASK256_BITS);

    Datum vals[2] = { BoolGetDatum(reg_ready), BoolGetDatum(has_mask) };
    bool nulls[2] = { false, false };
    PG_RETURN_DATUM(HeapTupleGetDatum(heap_form_tuple(BlessTupleDesc(desc), vals, nulls)));
}

/* Direct-AM uniform partition-stride tier distribution sample for status reporting. */
PG_FUNCTION_INFO_V1(laplace_entity_tier_sample);
Datum laplace_entity_tier_sample(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_entity_tier_sample", &td);
    const char *relname = "physicality";
    Oid target = lp_pg_relation(relname);
    const char *cols[] = { "tier" }, *col = NULL;
    Relation ep = lp_pg_read_parent(target, &col, cols, 1);
    table_close(ep, NoLock);

    const Oid *parts = NULL;
    const int16 *min_t = NULL, *max_t = NULL;
    int nparts = lp_pg_canonical_partitions(relname, &parts, NULL, NULL, NULL);
    (void)lp_pg_canonical_tier_bounds(relname, &min_t, &max_t);
    bool by_tier = (min_t && max_t && nparts > 0 && max_t[0] != INT16_MAX);
    double est_total = 0.0;
    double *part_est = palloc0(sizeof(double) * (Size)(nparts > 0 ? nparts : 1));
    for (int p = 0; p < nparts; p++) {
        HeapTuple ctup = SearchSysCache1(RELOID, ObjectIdGetDatum(parts[p]));
        if (HeapTupleIsValid(ctup)) {
            Form_pg_class c = (Form_pg_class)GETSTRUCT(ctup);
            if (c->reltuples > 0.0f) {
                part_est[p] = c->reltuples;
                est_total += c->reltuples;
            }
            ReleaseSysCache(ctup);
        }
    }

    int64 counts[256] = {0};
    double scale = 1.0;
    Snapshot snap = GetActiveSnapshot();
    if (by_tier) {
        /* Never stride across tier-range partitions (striding drops entire tiers).
         * On large tables, single-tier partitions (t0..t7) read O(1) reltuples;
         * mixed-tier partitions (t8plus) and small tables scan exactly. */
        for (int p = 0; p < nparts; p++) {
            CHECK_FOR_INTERRUPTS();
            if (est_total >= 100000.0 && min_t[p] == max_t[p] &&
                min_t[p] >= 0 && min_t[p] <= 255 && part_est[p] > 0.0) {
                counts[min_t[p]] += (int64)llround(part_est[p]);
                continue;
            }
            Relation part = table_open(parts[p], AccessShareLock);
            AttrNumber p_tier = get_attnum(parts[p], "tier");
            TableScanDesc scan = table_beginscan(part, snap, 0, NULL);
            TupleTableSlot *slot = table_slot_create(part, NULL);
            while (table_scan_getnextslot(scan, ForwardScanDirection, slot)) {
                CHECK_FOR_INTERRUPTS();
                bool isnull = true;
                Datum dt = slot_getattr(slot, p_tier, &isnull);
                if (!isnull) {
                    int16 tier = DatumGetInt16(dt);
                    if (tier >= 0 && tier <= 255) counts[tier]++;
                }
                ExecClearTuple(slot);
            }
            ExecDropSingleTupleTableSlot(slot);
            table_endscan(scan);
            table_close(part, NoLock);
        }
    } else {
        int step = (nparts >= 8 && est_total >= 100000.0) ? Max(1, nparts / 4) : 1;
        int sampled = 0;
        for (int p = 0; p < nparts; p += step) {
            CHECK_FOR_INTERRUPTS();
            sampled++;
            Relation part = table_open(parts[p], AccessShareLock);
            AttrNumber p_tier = get_attnum(parts[p], "tier");
            TableScanDesc scan = table_beginscan(part, snap, 0, NULL);
            TupleTableSlot *slot = table_slot_create(part, NULL);
            while (table_scan_getnextslot(scan, ForwardScanDirection, slot)) {
                CHECK_FOR_INTERRUPTS();
                bool isnull = true;
                Datum dt = slot_getattr(slot, p_tier, &isnull);
                if (!isnull) {
                    int16 tier = DatumGetInt16(dt);
                    if (tier >= 0 && tier <= 255) counts[tier]++;
                }
                ExecClearTuple(slot);
            }
            ExecDropSingleTupleTableSlot(slot);
            table_endscan(scan);
            table_close(part, NoLock);
        }
        scale = sampled > 0 ? ((double)nparts / (double)sampled) : 1.0;
    }
    pfree(part_est);

    for (int t = 0; t <= 255; t++) {
        if (!counts[t]) continue;
        Datum v[2] = { Int16GetDatum((int16)t), Int64GetDatum((int64)llround((double)counts[t] * scale)) };
        bool nl[2] = { false, false };
        set_put(fcinfo, ts, td, v, nl);
    }
    return (Datum)0;
}

static Oid find_tier_btree_index(Relation part, AttrNumber a_tier)
{
    List *idxs = RelationGetIndexList(part);
    ListCell *lc;
    Oid found = InvalidOid;
    foreach(lc, idxs) {
        Oid ioid = lfirst_oid(lc);
        Relation idx = index_open(ioid, AccessShareLock);
        if (idx->rd_rel->relam == BTREE_AM_OID && idx->rd_index &&
            idx->rd_index->indisvalid && idx->rd_index->indisready && idx->rd_index->indislive &&
            idx->rd_index->indnkeyatts >= 1 && idx->rd_index->indkey.values[0] == a_tier) {
            found = ioid;
            index_close(idx, NoLock);
            break;
        }
        index_close(idx, NoLock);
    }
    list_free(idxs);
    return found;
}

/* Direct-AM exact entity count at target_tier using per-partition (tier, hilbert, id) B-trees. */
PG_FUNCTION_INFO_V1(laplace_entity_tier_count);
Datum laplace_entity_tier_count(PG_FUNCTION_ARGS)
{
    int16 target_tier = PG_GETARG_INT16(0);
    const char *relname = "physicality";
    Oid target = lp_pg_relation(relname);
    const char *cols[] = { "tier" }, *col = NULL;
    Relation ep = lp_pg_read_parent(target, &col, cols, 1);
    table_close(ep, NoLock);

    const Oid *parts = NULL;
    const int16 *min_t = NULL, *max_t = NULL;
    int nparts = lp_pg_canonical_partitions(relname, &parts, NULL, NULL, NULL);
    (void)lp_pg_canonical_tier_bounds(relname, &min_t, &max_t);
    Snapshot snap = GetActiveSnapshot();
    int64 total = 0;

    for (int p = 0; p < nparts; p++) {
        CHECK_FOR_INTERRUPTS();
        if (min_t && max_t && (target_tier < min_t[p] || target_tier > max_t[p]))
            continue;
        Relation part = table_open(parts[p], AccessShareLock);
        if (RelationGetNumberOfBlocks(part) == 0) {
            table_close(part, NoLock);
            continue;
        }
        bool single_tier = (min_t && max_t && min_t[p] == max_t[p] && min_t[p] == target_tier);
        AttrNumber p_tier = get_attnum(parts[p], "tier");
        Oid idx_oid = single_tier ? InvalidOid : find_tier_btree_index(part, p_tier);
        TupleTableSlot *slot = table_slot_create(part, NULL);
        if (single_tier) {
            /* Every live tuple in a single-tier partition matches target_tier.
             * Prefer an index-only scan on the PK with VM visibility checks to avoid
             * reading wide path heap pages when pages are all-visible. */
            Oid pk_oid = RelationGetPrimaryKeyIndex(part, false);
            Relation idx = OidIsValid(pk_oid) ? index_open(pk_oid, AccessShareLock) : NULL;
            if (idx && index_can_return(idx, 1)) {
                IndexScanDesc scan = index_beginscan(part, idx, snap, NULL, 0, 0);
                scan->xs_want_itup = true;
                index_rescan(scan, NULL, 0, NULL, 0);
                Buffer vmbuf = InvalidBuffer;
                ItemPointer tid;
                while ((tid = index_getnext_tid(scan, ForwardScanDirection)) != NULL) {
                    CHECK_FOR_INTERRUPTS();
                    if (!VM_ALL_VISIBLE(part, ItemPointerGetBlockNumber(tid), &vmbuf)) {
                        if (!index_fetch_heap(scan, slot)) continue;
                        ExecClearTuple(slot);
                    }
                    total++;
                }
                if (vmbuf != InvalidBuffer) ReleaseBuffer(vmbuf);
                index_endscan(scan);
                index_close(idx, NoLock);
            } else {
                if (idx) index_close(idx, NoLock);
                TableScanDesc scan = table_beginscan(part, snap, 0, NULL);
                while (table_scan_getnextslot(scan, ForwardScanDirection, slot)) {
                    CHECK_FOR_INTERRUPTS();
                    total++;
                    ExecClearTuple(slot);
                }
                table_endscan(scan);
            }
        } else if (OidIsValid(idx_oid)) {
            Relation idx = index_open(idx_oid, AccessShareLock);
            ScanKeyData sk;
            ScanKeyEntryInitialize(&sk, 0, 1, BTEqualStrategyNumber, INT2OID,
                                   idx->rd_indcollation[0], F_INT2EQ, Int16GetDatum(target_tier));
            IndexScanDesc scan = index_beginscan(part, idx, snap, NULL, 1, 0);
            index_rescan(scan, &sk, 1, NULL, 0);
            while (index_getnext_slot(scan, ForwardScanDirection, slot)) {
                CHECK_FOR_INTERRUPTS();
                total++;
                ExecClearTuple(slot);
            }
            index_endscan(scan);
            index_close(idx, NoLock);
        } else {
            TableScanDesc scan = table_beginscan(part, snap, 0, NULL);
            while (table_scan_getnextslot(scan, ForwardScanDirection, slot)) {
                CHECK_FOR_INTERRUPTS();
                bool isnull = true;
                Datum dt = slot_getattr(slot, p_tier, &isnull);
                if (!isnull && DatumGetInt16(dt) == target_tier) total++;
                ExecClearTuple(slot);
            }
            table_endscan(scan);
        }
        ExecDropSingleTupleTableSlot(slot);
        table_close(part, NoLock);
    }
    PG_RETURN_INT64(total);
}

static PgScanCounters lp_backend_scan_counters = { 0, 0, 0, 0, 0 };

void lp_pg_record_scan_counters(uint64 gin_scans, uint64 nominated, uint64 visited,
                                uint64 exact_pages, uint64 lossy_pages)
{
    lp_backend_scan_counters.gin_scans += gin_scans;
    lp_backend_scan_counters.postings_nominated += nominated;
    lp_backend_scan_counters.heap_visited += visited;
    lp_backend_scan_counters.exact_pages += exact_pages;
    lp_backend_scan_counters.lossy_pages += lossy_pages;
}

PgScanCounters lp_pg_get_scan_counters(bool reset)
{
    PgScanCounters snap = lp_backend_scan_counters;
    if (reset) memset(&lp_backend_scan_counters, 0, sizeof(lp_backend_scan_counters));
    return snap;
}

PG_FUNCTION_INFO_V1(laplace_scan_counters);
Datum laplace_scan_counters(PG_FUNCTION_ARGS)
{
    bool reset = (PG_NARGS() > 0 && !PG_ARGISNULL(0)) ? PG_GETARG_BOOL(0) : false;
    PgScanCounters snap = lp_pg_get_scan_counters(reset);
    TupleDesc td;
    if (get_call_result_type(fcinfo, NULL, &td) != TYPEFUNC_COMPOSITE)
        ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                        errmsg("laplace_scan_counters requires composite result context")));
    BlessTupleDesc(td);
    Datum vals[5] = {
        Int64GetDatum((int64)snap.gin_scans),
        Int64GetDatum((int64)snap.postings_nominated),
        Int64GetDatum((int64)snap.heap_visited),
        Int64GetDatum((int64)snap.exact_pages),
        Int64GetDatum((int64)snap.lossy_pages)
    };
    bool nulls[5] = { false, false, false, false, false };
    PG_RETURN_DATUM(HeapTupleGetDatum(heap_form_tuple(td, vals, nulls)));
}
