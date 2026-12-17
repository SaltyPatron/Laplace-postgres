/* Stage load lease ownership/retirement (laplace_stage_own, laplace_stage_retire)
 * and stage merge conflict diagnostics (laplace_merge_diagnostics). */
#include "enrichment_internal.h"

static bool stage_name_matches_token(const char *relname, int64 token)
{
    if (!relname || strncmp(relname, "lp_", 3) != 0) return false;
    const char *p = relname + 3;
    if (*p < 'a' || *p > 'z') return false;
    char tokbuf[48];
    int toklen = snprintf(tokbuf, sizeof(tokbuf), "_%lld", (long long)token);
    if (toklen <= 1 || toklen >= (int)sizeof(tokbuf)) return false;
    size_t len = strlen(relname);
    const char *end = relname + len;
    const char *scan_end = end;
    /* Strip optional _[0-9]+ lane suffix before checking _<token>. */
    const char *q = end;
    while (q > p && isdigit((unsigned char)q[-1])) q--;
    if (q < end && q > p + 1 && q[-1] == '_')
        scan_end = q - 1;
    if ((size_t)(scan_end - (p + 1)) >= (size_t)toklen &&
        memcmp(scan_end - toklen, tokbuf, (size_t)toklen) == 0) {
        const char *mid_end = scan_end - toklen;
        for (const char *c = p + 1; c < mid_end; c++)
            if (!((*c >= 'a' && *c <= 'z') || (*c >= '0' && *c <= '9') || *c == '_'))
                goto try_unsuffixed;
        return true;
    }
try_unsuffixed:
    if (scan_end != end && (size_t)(end - (p + 1)) >= (size_t)toklen &&
        memcmp(end - toklen, tokbuf, (size_t)toklen) == 0) {
        const char *mid_end = end - toklen;
        for (const char *c = p + 1; c < mid_end; c++)
            if (!((*c >= 'a' && *c <= 'z') || (*c >= '0' && *c <= '9') || *c == '_'))
                return false;
        return true;
    }
    return false;
}

static bool parse_stage_comment(const char *desc, int32 *owner_pid, int64 *load_token)
{
    static const char prefix[] = "laplace:stage-load:1:";
    size_t plen = sizeof(prefix) - 1;
    if (!desc || strncmp(desc, prefix, plen) != 0) return false;
    const char *p = desc + plen;
    if (*p < '1' || *p > '9') return false;
    int64 pid = 0;
    while (*p >= '0' && *p <= '9') {
        pid = pid * 10 + (*p++ - '0');
        if (pid > PG_INT32_MAX) return false;
    }
    if (*p != ':') return false;
    p++;
    if (*p < '1' || *p > '9') return false;
    int64 tok = 0;
    while (*p >= '0' && *p <= '9') {
        if (tok > (PG_INT64_MAX - 9) / 10) return false;
        tok = tok * 10 + (*p++ - '0');
    }
    if (*p != '\0') return false;
    *owner_pid = (int32)pid;
    *load_token = tok;
    return true;
}

/* ---------------------------------------------------------------- stage load ownership & retirement */
PG_FUNCTION_INFO_V1(laplace_stage_own);
Datum laplace_stage_own(PG_FUNCTION_ARGS)
{
    if (PG_ARGISNULL(0) || PG_ARGISNULL(1))
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_stage_own requires unclaimed private load tables owned by the caller")));
    int64 load_token = PG_GETARG_INT64(0);
    if (load_token <= 0)
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_stage_own requires unclaimed private load tables owned by the caller")));
    ArrayType *arr = PG_GETARG_ARRAYTYPE_P(1);
    Datum *elems; bool *nulls; int n;
    deconstruct_array(arr, OIDOID, sizeof(Oid), true, TYPALIGN_INT, &elems, &nulls, &n);
    if (n <= 0)
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_stage_own requires unclaimed private load tables owned by the caller")));

    Oid stage_ns = get_namespace_oid("stage", true);
    Oid uid = GetUserId();
    Oid *oids = palloc((Size)n * sizeof(Oid));
    for (int i = 0; i < n; i++) {
        if (nulls[i])
            ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                            errmsg("laplace_stage_own requires unclaimed private load tables owned by the caller")));
        Oid oid = DatumGetObjectId(elems[i]);
        Relation rel = try_relation_open(oid, AccessShareLock);
        bool kind_persist_ok = (rel && ((rel->rd_rel->relkind == RELKIND_RELATION && rel->rd_rel->relpersistence == RELPERSISTENCE_UNLOGGED) ||
                                        rel->rd_rel->relkind == RELKIND_PARTITIONED_TABLE));
        if (!rel || !OidIsValid(stage_ns) || RelationGetNamespace(rel) != stage_ns ||
            !kind_persist_ok ||
            !has_privs_of_role(uid, rel->rd_rel->relowner) ||
            !stage_name_matches_token(RelationGetRelationName(rel), load_token)) {
            if (rel) table_close(rel, NoLock);
            ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                            errmsg("laplace_stage_own requires unclaimed private load tables owned by the caller")));
        }
        table_close(rel, NoLock);
        char *existing = GetComment(oid, RelationRelationId, 0);
        if (existing != NULL) {
            pfree(existing);
            ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                            errmsg("laplace_stage_own requires unclaimed private load tables owned by the caller")));
        }
        oids[i] = oid;
    }
    pfree(elems);
    pfree(nulls);
    lp_sort(oids, (size_t)n, sizeof(Oid), lp_pg_enr_oid_cmp);
    int uniq = 0;
    for (int i = 0; i < n; i++)
        if (uniq == 0 || oids[uniq - 1] != oids[i]) oids[uniq++] = oids[i];

    int32 owner_pid = (int32)MyProcPid;
    LOCKTAG tag;
    SET_LOCKTAG_ADVISORY(tag, MyDatabaseId, (uint32)1279348804, (uint32)owner_pid, 2);
    LockAcquire(&tag, ExclusiveLock, true /* sessionLock */, false);
    PG_TRY(); {
        char *cmt = psprintf("laplace:stage-load:1:%d:%lld", owner_pid, (long long)load_token);
        for (int i = 0; i < uniq; i++)
            CreateComments(oids[i], RelationRelationId, 0, cmt);
        pfree(cmt);
        CommandCounterIncrement();
    } PG_CATCH(); {
        LockRelease(&tag, ExclusiveLock, true);
        PG_RE_THROW();
    } PG_END_TRY();
    pfree(oids);
    PG_RETURN_VOID();
}

typedef struct {
    char *desc;
    int32 pid;
    int64 token;
    Oid oid;
} AbandonedLeaseRow;

static int abandoned_cmp(const void *a, const void *b)
{
    const AbandonedLeaseRow *x = a, *y = b;
    int c = strcmp(x->desc, y->desc);
    return c ? c : lp_pg_enr_oid_cmp(&x->oid, &y->oid);
}

PG_FUNCTION_INFO_V1(laplace_stage_retire);
Datum laplace_stage_retire(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *output = set_begin(fcinfo, "laplace_stage_retire", &td);
    Oid stage_ns = get_namespace_oid("stage", true);
    if (!OidIsValid(stage_ns)) PG_RETURN_NULL();
    Oid uid = GetUserId();

    lp_vec(AbandonedLeaseRow) list = {0};
    Relation drel = table_open(DescriptionRelationId, AccessShareLock);
    TableScanDesc scan = table_beginscan(drel, GetActiveSnapshot(), 0, NULL);
    TupleTableSlot *slot = table_slot_create(drel, NULL);
    while (table_scan_getnextslot(scan, ForwardScanDirection, slot)) {
        bool n1 = false, n2 = false, n3 = false, n4 = false;
        Oid objoid = DatumGetObjectId(slot_getattr(slot, Anum_pg_description_objoid, &n1));
        Oid classoid = DatumGetObjectId(slot_getattr(slot, Anum_pg_description_classoid, &n2));
        int32 objsubid = DatumGetInt32(slot_getattr(slot, Anum_pg_description_objsubid, &n3));
        Datum dd = slot_getattr(slot, Anum_pg_description_description, &n4);
        if (n1 || n2 || n3 || n4 || classoid != RelationRelationId || objsubid != 0) {
            ExecClearTuple(slot); continue;
        }
        char *desc = TextDatumGetCString(dd);
        int32 pid = 0; int64 tok = 0;
        if (!parse_stage_comment(desc, &pid, &tok)) { pfree(desc); ExecClearTuple(slot); continue; }
        HeapTuple ctup = SearchSysCache1(RELOID, ObjectIdGetDatum(objoid));
        if (!HeapTupleIsValid(ctup)) { pfree(desc); ExecClearTuple(slot); continue; }
        Form_pg_class cls = (Form_pg_class)GETSTRUCT(ctup);
        bool keep = (cls->relnamespace == stage_ns &&
                     ((cls->relkind == RELKIND_RELATION && cls->relpersistence == RELPERSISTENCE_UNLOGGED) ||
                      cls->relkind == RELKIND_PARTITIONED_TABLE) &&
                     has_privs_of_role(uid, cls->relowner) &&
                     stage_name_matches_token(NameStr(cls->relname), tok));
        ReleaseSysCache(ctup);
        if (!keep) { pfree(desc); ExecClearTuple(slot); continue; }
        AbandonedLeaseRow row = {.desc = desc, .pid = pid, .token = tok, .oid = objoid};
        lp_push(&list, row);
        ExecClearTuple(slot);
    }
    ExecDropSingleTupleTableSlot(slot);
    table_endscan(scan);
    table_close(drel, AccessShareLock);

    if (list.n > 1) lp_sort(list.v, list.n, sizeof(AbandonedLeaseRow), abandoned_cmp);

    for (size_t i = 0; i < list.n;) {
        size_t j = i + 1;
        while (j < list.n && strcmp(list.v[j].desc, list.v[i].desc) == 0) j++;
        int32 owner_pid = list.v[i].pid;
        int64 token = list.v[i].token;
        LOCKTAG tag;
        SET_LOCKTAG_ADVISORY(tag, MyDatabaseId, (uint32)1279348804, (uint32)owner_pid, 2);
        if (owner_pid != (int32)MyProcPid &&
            LockAcquire(&tag, ExclusiveLock, false /* xact */, true /* dontWait */) != LOCKACQUIRE_NOT_AVAIL) {
            ObjectAddresses *objs = new_object_addresses();
            int64 total_bytes = 0, rel_count = 0;
            for (size_t k = i; k < j; k++) {
                Relation rel = try_relation_open(list.v[k].oid, AccessExclusiveLock);
                if (!rel) continue;
                total_bytes += DatumGetInt64(DirectFunctionCall1(pg_total_relation_size, ObjectIdGetDatum(list.v[k].oid)));
                rel_count++;
                ObjectAddress addr = {RelationRelationId, list.v[k].oid, 0};
                add_exact_object_address(&addr, objs);
                table_close(rel, NoLock);
            }
            if (rel_count > 0) {
                performMultipleDeletions(objs, DROP_RESTRICT, 0);
                CommandCounterIncrement();
                Datum v[3] = {Int64GetDatum(token), Int64GetDatum(rel_count), Int64GetDatum(total_bytes)};
                bool nl[3] = {false, false, false};
                set_put(fcinfo, output, td, v, nl);
            }
            free_object_addresses(objs);
        }
        i = j;
    }

    for (size_t i = 0; i < list.n; i++) pfree(list.v[i].desc);
    lp_vec_free(&list);
    PG_RETURN_NULL();
}

/* ----------------------------------------------------- stage merge diagnostics */
typedef struct {
    lp_id id;
    int16 tier;
    lp_mask256 mask;
    int64 hilbert;
    bool tier_null, mask_null, hilbert_null, carrier_null, present;
    Datum carrier, mask_datum;
} DiagStageRow;
typedef lp_vec(DiagStageRow) DiagStageRowVec;

typedef struct {
    lp_id id;
    int64 count;
} DiagCountEntry;

typedef struct {
    lp_id id;
    bool found;
    int64 hilbert;
    Datum carrier;
    bytea *ewkb;
} DiagRecEntry;

typedef struct {
    char *reason;
    lp_id id;
    char *detail;
} DiagHit;

static int diag_hit_cmp(const void *a, const void *b)
{
    const DiagHit *x = a, *y = b;
    int c = strcmp(x->reason, y->reason);
    if (c) return c;
    c = lp_id_cmp(&x->id, &y->id);
    if (c) return c;
    return strcmp(x->detail, y->detail);
}

static char *diag_hex_prefix(const bytea *ewkb, size_t max_bytes)
{
    static const char hex[] = "0123456789abcdef";
    size_t n = (size_t)VARSIZE_ANY_EXHDR(ewkb);
    if (n > max_bytes) n = max_bytes;
    char *out = palloc(2 * n + 1);
    const uint8 *src = (const uint8 *)VARDATA_ANY(ewkb);
    for (size_t i = 0; i < n; i++) {
        out[2 * i] = hex[src[i] >> 4];
        out[2 * i + 1] = hex[src[i] & 0x0f];
    }
    out[2 * n] = '\0';
    return out;
}

static void diag_entity_rec_cb(int64 ordinal, const lp_id *id, int16 tier, Datum coord, int64 hilbert, void *context)
{
    (void)ordinal; (void)tier;
    typedef struct { MemoryContext ctx; lp_idmap *map; } Ctx;
    Ctx *c = context;
    int64 at = lp_idmap_find(c->map, id);
    if (at < 0) return;
    DiagRecEntry *e = lp_idmap_at(c->map, (size_t)at);
    MemoryContext old = MemoryContextSwitchTo(c->ctx);
    bytea *raw = (bytea *)PG_DETOAST_DATUM(coord);
    Size sz = VARSIZE_ANY(raw);
    bytea *cp = palloc(sz);
    memcpy(cp, raw, sz);
    e->carrier = PointerGetDatum(cp);
    e->ewkb = lp_pg_path_ewkb(coord);
    e->hilbert = hilbert;
    e->found = true;
    MemoryContextSwitchTo(old);
}

static void diag_path_rec_cb(TupleTableSlot *slot, const PresenceKey *key, void *context)
{
    typedef struct { MemoryContext ctx; AttrNumber a_path; lp_idmap *map; } Ctx;
    Ctx *c = context;
    int64 at = lp_idmap_find(c->map, &key->id);
    if (at < 0) return;
    bool np = false;
    Datum dp = slot_getattr(slot, c->a_path, &np);
    if (np) ereport(ERROR, (errcode(ERRCODE_DATA_EXCEPTION), errmsg("laplace_merge_diagnostics: null canonical path carrier")));
    DiagRecEntry *e = lp_idmap_at(c->map, (size_t)at);
    MemoryContext old = MemoryContextSwitchTo(c->ctx);
    bytea *raw = (bytea *)PG_DETOAST_DATUM(dp);
    Size sz = VARSIZE_ANY(raw);
    bytea *cp = palloc(sz);
    memcpy(cp, raw, sz);
    e->carrier = PointerGetDatum(cp);
    e->ewkb = lp_pg_path_ewkb(dp);
    e->found = true;
    MemoryContextSwitchTo(old);
}

static void diag_sample_path_cb(const lp_id *id, Datum path, Datum mask, void *context)
{
    (void)mask;
    typedef struct { MemoryContext ctx; lp_idmap *map; } Ctx;
    Ctx *c = context;
    int64 at = lp_idmap_find(c->map, id);
    if (at < 0) return;
    DiagRecEntry *e = lp_idmap_at(c->map, (size_t)at);
    MemoryContext old = MemoryContextSwitchTo(c->ctx);
    e->ewkb = lp_pg_path_ewkb(path);
    e->found = true;
    MemoryContextSwitchTo(old);
}

static void diag_scan_stage_rows(Relation rel, bool is_paths, MemoryContext ctx,
                                 DiagStageRowVec *rows, lp_idmap *counts)
{
    Oid relid = RelationGetRelid(rel);
    AttrNumber a_id = get_attnum(relid, is_paths ? "entity" : "id");
    AttrNumber a_tier = get_attnum(relid, "tier");
    AttrNumber a_carrier = get_attnum(relid, is_paths ? "path" : "coord");
    AttrNumber a_hilb = is_paths ? InvalidAttrNumber : get_attnum(relid, "hilbert");
    AttrNumber a_mask = get_attnum(relid, "mask");
    AttrNumber a_pres = get_attnum(relid, "present");
    if (a_id == InvalidAttrNumber || (is_paths && a_tier == InvalidAttrNumber) ||
        a_carrier == InvalidAttrNumber || (!is_paths && a_hilb == InvalidAttrNumber) || a_mask == InvalidAttrNumber)
        ereport(ERROR, (errcode(ERRCODE_UNDEFINED_COLUMN), errmsg("laplace_merge_diagnostics: missing required stage column")));
    bool use_pres = (a_pres != InvalidAttrNumber && get_atttype(relid, a_pres) == BOOLOID);

    Snapshot snap = GetActiveSnapshot();
    TableScanDesc scan = table_beginscan(rel, snap, 0, NULL);
    TupleTableSlot *slot = table_slot_create(rel, NULL);
    while (table_scan_getnextslot(scan, ForwardScanDirection, slot)) {
        CHECK_FOR_INTERRUPTS();
        bool ni = false, nt = (a_tier == InvalidAttrNumber), nc = false, nh = true, nm = false, np = false;
        Datum di = slot_getattr(slot, a_id, &ni);
        if (ni) { ExecClearTuple(slot); continue; }
        Datum dt = (a_tier != InvalidAttrNumber) ? slot_getattr(slot, a_tier, &nt) : (Datum)0;
        Datum dc = slot_getattr(slot, a_carrier, &nc);
        Datum dh = (!is_paths && a_hilb != InvalidAttrNumber) ? slot_getattr(slot, a_hilb, &nh) : (Datum)0;
        Datum dm = slot_getattr(slot, a_mask, &nm);
        bool pres = false;
        if (use_pres) {
            Datum dp = slot_getattr(slot, a_pres, &np);
            pres = !np && DatumGetBool(dp);
        }

        MemoryContext old = MemoryContextSwitchTo(ctx);
        DiagStageRow row = {
            .tier = nt ? -1 : DatumGetInt16(dt),
            .hilbert = nh ? 0 : DatumGetInt64(dh),
            .tier_null = nt, .mask_null = nm, .hilbert_null = nh,
            .carrier_null = nc, .present = pres
        };
        if (nm) lp_mask256_zero(&row.mask);
        else if (is_paths) row.mask = lp_pg_phys_mask256(dm);
        else lp_mask256_from64(lp_pg_entity_mask(dm), &row.mask);
        memcpy(row.id.b, DatumGetPointer(di), sizeof(lp_id));
        if (!nc) {
            bytea *raw = (bytea *)PG_DETOAST_DATUM(dc);
            Size sz = VARSIZE_ANY(raw);
            bytea *cp = palloc(sz);
            memcpy(cp, raw, sz);
            row.carrier = PointerGetDatum(cp);
        }
        bool fresh = false;
        size_t pos = lp_idmap_put(counts, &row.id, &fresh);
        DiagCountEntry *ce = lp_idmap_at(counts, pos);
        if (fresh) ce->id = row.id;
        ce->count++;
        lp_push(rows, row);
        MemoryContextSwitchTo(old);
        ExecClearTuple(slot);
    }
    ExecDropSingleTupleTableSlot(slot);
    table_endscan(scan);
}

static char *diag_format_point_zm(Datum coord)
{
    Geo g = geo_of(coord);
    const double *p = xyzm(&g);
    return psprintf("POINT ZM (%.15g %.15g %.15g %.15g)", p[0], p[1], p[2], p[3]);
}

PG_FUNCTION_INFO_V1(laplace_merge_diagnostics);
Datum laplace_merge_diagnostics(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *output = set_begin(fcinfo, "laplace_merge_diagnostics", &td);

    Oid e_oid = PG_GETARG_OID(0), p_oid = PG_GETARG_OID(1);
    Relation stage_e = try_relation_open(e_oid, AccessShareLock);
    Relation stage_p = try_relation_open(p_oid, AccessShareLock);
    if (!stage_e || !stage_p || e_oid == p_oid ||
        !lp_pg_enr_stage_is_private_unlogged(stage_e, true) || !lp_pg_enr_stage_is_private_unlogged(stage_p, true)) {
        if (stage_e) table_close(stage_e, NoLock);
        if (stage_p) table_close(stage_p, NoLock);
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_merge_diagnostics requires distinct UNLOGGED stage input tables")));
    }
    bool stage_e_has_tier = (get_attnum(e_oid, "tier") != InvalidAttrNumber);
    if (stage_e_has_tier)
        lp_pg_enr_require_table_or_col_acl(e_oid, ACL_SELECT, (const char *[]){"id", "tier", "coord", "hilbert", "mask"}, 5);
    else
        lp_pg_enr_require_table_or_col_acl(e_oid, ACL_SELECT, (const char *[]){"id", "coord", "hilbert", "mask"}, 4);
    lp_pg_enr_require_table_or_col_acl(p_oid, ACL_SELECT, (const char *[]){"entity", "tier", "path", "mask"}, 4);

    Oid ent_oid = lp_pg_relation("entity"), path_oid = lp_pg_relation("physicality");
    bool ent_has_tier = (get_attnum(ent_oid, "tier") != InvalidAttrNumber);
    const char *e_cols_t[] = {"id", "tier", "coord", "hilbert"};
    const char *e_cols_nt[] = {"id", "coord", "hilbert"};
    const char *p_cols[] = {"entity", "path"};
    const char *e_pk_col = NULL, *p_pk_col = NULL;
    Relation ent_parent = lp_pg_read_parent(ent_oid, &e_pk_col, ent_has_tier ? e_cols_t : e_cols_nt, ent_has_tier ? 4 : 3);
    Relation path_parent = lp_pg_read_parent(path_oid, &p_pk_col, p_cols, 2);

    MemoryContext diag_ctx = AllocSetContextCreate(CurrentMemoryContext, "Native merge diagnostics", ALLOCSET_DEFAULT_SIZES);
    DiagStageRowVec erows = {0}, prows = {0};
    lp_vec(DiagHit) hits = {0};
    lp_idmap *ecounts = lp_idmap_sized(sizeof(DiagCountEntry));
    lp_idmap *pcounts = lp_idmap_sized(sizeof(DiagCountEntry));
    lp_idmap *erec_map = lp_idmap_sized(sizeof(DiagRecEntry));
    lp_idmap *prec_map = lp_idmap_sized(sizeof(DiagRecEntry));

    PG_TRY(); {
        diag_scan_stage_rows(stage_e, false, diag_ctx, &erows, ecounts);
        diag_scan_stage_rows(stage_p, true, diag_ctx, &prows, pcounts);
        table_close(stage_e, NoLock); stage_e = NULL;
        table_close(stage_p, NoLock); stage_p = NULL;

        MemoryContext old = MemoryContextSwitchTo(diag_ctx);
        const lp_highway *hw = lp_pg_highway();

        /* 1. duplicate entity */
        for (size_t i = 0; i < lp_idmap_count(ecounts); i++) {
            const DiagCountEntry *ce = lp_idmap_at(ecounts, i);
            if (ce->count != 1)
                lp_push(&hits, ((DiagHit){.reason = "duplicate entity", .id = ce->id, .detail = psprintf("rows=%lld", (long long)ce->count)}));
        }
        /* 2. duplicate path */
        for (size_t i = 0; i < lp_idmap_count(pcounts); i++) {
            const DiagCountEntry *ce = lp_idmap_at(pcounts, i);
            if (ce->count != 1)
                lp_push(&hits, ((DiagHit){.reason = "duplicate path", .id = ce->id, .detail = psprintf("rows=%lld", (long long)ce->count)}));
        }
        /* 3. invalid entity carrier/tier */
        for (size_t i = 0; i < erows.n; i++) {
            const DiagStageRow *r = &erows.v[i];
            lp_mask dummy = 0;
            bool bad_tier = stage_e_has_tier && (r->tier_null || r->tier < 1 || r->tier > 255);
            if (bad_tier || r->mask_null || !lp_mask_merge(hw, r->mask.w[0], 0, &dummy)) {
                char *ms = r->mask_null ? "NULL" : psprintf("0x%016llx", (unsigned long long)r->mask.w[0]);
                char *ts = r->tier_null ? "NULL" : psprintf("%d", (int)r->tier);
                lp_push(&hits, ((DiagHit){.reason = "invalid entity carrier/tier", .id = r->id, .detail = psprintf("tier=%s mask=%s", ts, ms)}));
            }
        }
        /* 4. invalid path carrier/tier */
        for (size_t i = 0; i < prows.n; i++) {
            const DiagStageRow *r = &prows.v[i];
            lp_mask256 z, dummy;
            lp_mask256_zero(&z);
            if (r->tier_null || r->mask_null || r->tier < 1 || r->tier > 255 || !lp_mask256_merge(hw, &r->mask, &z, &dummy)) {
                char *ms = r->mask_null ? "NULL" : psprintf("0x%016llx%016llx%016llx%016llx",
                    (unsigned long long)r->mask.w[3], (unsigned long long)r->mask.w[2],
                    (unsigned long long)r->mask.w[1], (unsigned long long)r->mask.w[0]);
                char *ts = r->tier_null ? "NULL" : psprintf("%d", (int)r->tier);
                lp_push(&hits, ((DiagHit){.reason = "invalid path carrier/tier", .id = r->id, .detail = psprintf("tier=%s mask=%s", ts, ms)}));
            }
        }

        /* Collect canonical entity lookup IDs for checks 5 & 8 */
        lp_vec(lp_id) e_probe = {0};
        for (size_t i = 0; i < erows.n; i++) {
            if (!erows.v[i].carrier_null || !erows.v[i].hilbert_null) {
                bool fresh = false;
                size_t at = lp_idmap_put(erec_map, &erows.v[i].id, &fresh);
                if (fresh) {
                    DiagRecEntry *e = lp_idmap_at(erec_map, at);
                    e->id = erows.v[i].id;
                    lp_push(&e_probe, erows.v[i].id);
                }
            }
        }
        if (e_probe.n > 0) {
            struct { MemoryContext ctx; lp_idmap *map; } ectx = {diag_ctx, erec_map};
            lp_pg_lookup_entity_coords(e_probe.v, e_probe.n, diag_entity_rec_cb, &ectx);
        }
        lp_vec_free(&e_probe);

        /* 5. entity identity conflict */
        for (size_t i = 0; i < erows.n; i++) {
            const DiagStageRow *s = &erows.v[i];
            if (s->carrier_null && s->hilbert_null) continue;
            int64 at = lp_idmap_find(erec_map, &s->id);
            if (at < 0) continue;
            const DiagRecEntry *d = lp_idmap_at(erec_map, (size_t)at);
            if (!d->found) continue;
            bool coord_eq = false, hilb_eq = (!s->hilbert_null && s->hilbert == d->hilbert);
            bytea *sewkb = NULL;
            if (!s->carrier_null) {
                sewkb = lp_pg_path_ewkb(s->carrier);
                coord_eq = (VARSIZE_ANY_EXHDR(sewkb) == VARSIZE_ANY_EXHDR(d->ewkb) &&
                            memcmp(VARDATA_ANY(sewkb), VARDATA_ANY(d->ewkb), (size_t)VARSIZE_ANY_EXHDR(sewkb)) == 0);
                pfree(sewkb);
            }
            bool conflict = (!s->carrier_null && !coord_eq) || (!s->hilbert_null && !hilb_eq);
            if (conflict) {
                char *swkt = s->carrier_null ? "NULL" : diag_format_point_zm(s->carrier);
                char *dwkt = diag_format_point_zm(d->carrier);
                const char *ce_str = s->carrier_null ? "null" : (coord_eq ? "t" : "f");
                const char *he_str = s->hilbert_null ? "null" : (hilb_eq ? "t" : "f");
                lp_push(&hits, ((DiagHit){
                    .reason = "entity identity conflict", .id = s->id,
                    .detail = psprintf("coord_equal=%s hilbert_equal=%s staged=%s recorded=%s", ce_str, he_str, swkt, dwkt)
                }));
            }
        }

        /* Collect canonical physicality lookup IDs for checks 6 & 7 */
        for (size_t i = 0; i < prows.n; i++) {
            if (!prows.v[i].carrier_null) {
                bool fresh = false;
                size_t at = lp_idmap_put(prec_map, &prows.v[i].id, &fresh);
                if (fresh) { ((DiagRecEntry *)lp_idmap_at(prec_map, at))->id = prows.v[i].id; }
            }
        }
        for (size_t i = 0; i < erows.n; i++) {
            if (!erows.v[i].present && lp_idmap_find(pcounts, &erows.v[i].id) < 0) {
                bool fresh = false;
                size_t at = lp_idmap_put(prec_map, &erows.v[i].id, &fresh);
                if (fresh) { ((DiagRecEntry *)lp_idmap_at(prec_map, at))->id = erows.v[i].id; }
            }
        }
        size_t np_probe = lp_idmap_count(prec_map);
        if (np_probe > 0) {
            PresenceKey *pkeys = palloc(np_probe * sizeof(PresenceKey));
            for (size_t i = 0; i < np_probe; i++) {
                const DiagRecEntry *re = lp_idmap_at(prec_map, i);
                pkeys[i] = (PresenceKey){.id = re->id, .ordinal = (int64)i + 1};
            }
            struct { MemoryContext ctx; AttrNumber a_path; lp_idmap *map; } pctx = {
                diag_ctx, get_attnum(path_oid, "path"), prec_map
            };
            lp_pg_indexed_keys(path_parent, p_pk_col, pkeys, np_probe, diag_path_rec_cb, &pctx);
            pfree(pkeys);
        }

        /* 6. path identity conflict */
        for (size_t i = 0; i < prows.n; i++) {
            const DiagStageRow *s = &prows.v[i];
            if (s->carrier_null) continue;
            int64 at = lp_idmap_find(prec_map, &s->id);
            if (at < 0) continue;
            const DiagRecEntry *d = lp_idmap_at(prec_map, (size_t)at);
            if (!d->found) continue;
            bool ewkb_eq = false, enriched = false;
            bytea *sewkb = lp_pg_path_ewkb(s->carrier);
            ewkb_eq = (VARSIZE_ANY_EXHDR(sewkb) == VARSIZE_ANY_EXHDR(d->ewkb) &&
                       memcmp(VARDATA_ANY(sewkb), VARDATA_ANY(d->ewkb), (size_t)VARSIZE_ANY_EXHDR(sewkb)) == 0);
            if (!ewkb_eq) {
                bytea *merged = lp_pg_merge_path_ewkb(d->ewkb, sewkb);
                enriched = merged != NULL;
                if (merged) pfree(merged);
            }
            bool conflict = !ewkb_eq && !enriched;
            if (conflict) {
                int snv = 0, rnv = 0;
                lp_id *sk = lp_pg_path_keys(sewkb, &snv);
                lp_id *rk = lp_pg_path_keys(d->ewkb, &rnv);
                bool ids_eq = (snv == rnv && memcmp(sk, rk, (size_t)snv * sizeof(lp_id)) == 0);
                const char *ie_str = ids_eq ? "t" : "f";
                char *sprefix = diag_hex_prefix(sewkb, 160);
                char *rprefix = diag_hex_prefix(d->ewkb, 160);
                lp_push(&hits, ((DiagHit){
                    .reason = "path identity conflict", .id = s->id,
                    .detail = psprintf("ids_equal=%s staged_vertices=%d recorded_vertices=%d staged_prefix=%s recorded_prefix=%s",
                                       ie_str, snv, rnv, sprefix, rprefix)
                }));
                pfree(sk); pfree(rk);
                pfree(sprefix); pfree(rprefix);
            }
            pfree(sewkb);
        }

        /* 7. entity without path */
        for (size_t i = 0; i < erows.n; i++) {
            const DiagStageRow *s = &erows.v[i];
            if (s->present || lp_idmap_find(pcounts, &s->id) >= 0) continue;
            int64 at = lp_idmap_find(prec_map, &s->id);
            if (at >= 0 && ((const DiagRecEntry *)lp_idmap_at(prec_map, (size_t)at))->found) continue;
            lp_push(&hits, ((DiagHit){.reason = "entity without path", .id = s->id, .detail = ""}));
        }

        /* 8. path without entity (probe canonical entity table directly, independent of physicality) */
        lp_vec(lp_id) miss_ent_ids = {0};
        lp_vec(int16) miss_ent_tiers = {0};
        for (size_t i = 0; i < prows.n; i++) {
            const DiagStageRow *s = &prows.v[i];
            if (s->present || lp_idmap_find(ecounts, &s->id) >= 0) continue;
            lp_push(&miss_ent_ids, s->id);
            lp_push(&miss_ent_tiers, s->tier);
        }
        if (miss_ent_ids.n > 0) {
            bool *present_ent = palloc0(miss_ent_ids.n * sizeof(bool));
            lp_pg_present_tiers(miss_ent_ids.v, miss_ent_tiers.v, miss_ent_ids.n, present_ent);
            for (size_t k = 0; k < miss_ent_ids.n; k++) {
                if (!present_ent[k])
                    lp_push(&hits, ((DiagHit){.reason = "path without entity", .id = miss_ent_ids.v[k], .detail = ""}));
            }
            pfree(present_ent);
        }
        lp_vec_free(&miss_ent_ids); lp_vec_free(&miss_ent_tiers);

        /* Order by (reason, id) and emit LIMIT 8 with recorded physicality EWKB */
        if (hits.n > 1) lp_sort(hits.v, hits.n, sizeof(DiagHit), diag_hit_cmp);
        size_t n_emit = Min(hits.n, (size_t)8);
        if (n_emit > 0) {
            lp_idmap *sample_paths = lp_idmap_sized(sizeof(DiagRecEntry));
            lp_vec(lp_id) sids = {0};
            for (size_t i = 0; i < n_emit; i++) {
                bool fresh = false;
                size_t at = lp_idmap_put(sample_paths, &hits.v[i].id, &fresh);
                if (fresh) {
                    ((DiagRecEntry *)lp_idmap_at(sample_paths, at))->id = hits.v[i].id;
                    lp_push(&sids, hits.v[i].id);
                }
            }
            struct { MemoryContext ctx; lp_idmap *map; } sctx = {diag_ctx, sample_paths};
            lp_pg_lookup_paths(sids.v, sids.n, false, diag_sample_path_cb, &sctx);
            for (size_t i = 0; i < n_emit; i++) {
                int64 at = lp_idmap_find(sample_paths, &hits.v[i].id);
                const DiagRecEntry *rec = (at >= 0) ? lp_idmap_at(sample_paths, (size_t)at) : NULL;
                bool has_ewkb = (rec && rec->found && rec->ewkb);
                Datum vals[4] = {
                    CStringGetTextDatum(hits.v[i].reason),
                    id_datum(&hits.v[i].id),
                    CStringGetTextDatum(hits.v[i].detail),
                    has_ewkb ? PointerGetDatum(rec->ewkb) : (Datum)0
                };
                bool nulls[4] = {false, false, false, !has_ewkb};
                set_put(fcinfo, output, td, vals, nulls);
                pfree(DatumGetPointer(vals[0]));
                pfree(DatumGetPointer(vals[1]));
                if (hits.v[i].detail[0] != '\0') pfree(DatumGetPointer(vals[2]));
            }
            lp_vec_free(&sids);
            lp_idmap_free(sample_paths);
        }
        MemoryContextSwitchTo(old);
    } PG_FINALLY(); {
        if (stage_e) table_close(stage_e, NoLock);
        if (stage_p) table_close(stage_p, NoLock);
        table_close(ent_parent, NoLock);
        table_close(path_parent, NoLock);
        lp_vec_free(&erows); lp_vec_free(&prows); lp_vec_free(&hits);
        lp_idmap_free(ecounts); lp_idmap_free(pcounts);
        lp_idmap_free(erec_map); lp_idmap_free(prec_map);
        MemoryContextDelete(diag_ctx);
    } PG_END_TRY();
    PG_RETURN_NULL();
}
