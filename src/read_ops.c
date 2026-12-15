/* Shared array/JSON adapters, 16-way consensus_standing merge cursor, and
 * substrate-native ISO-639 language scoring for zero-SPI read operators. */
#include "read_ops_internal.h"

lp_id *lp_pg_ro_bytea_array_to_ids(ArrayType *arr, const char *fn_name, int *out_n)
{
    if (ARR_NDIM(arr) > 1)
        ereport(ERROR, (errcode(ERRCODE_ARRAY_SUBSCRIPT_ERROR),
                        errmsg("%s: expected 1-D bytea[]", fn_name)));
    Datum *elems = NULL;
    bool *nulls = NULL;
    int n = 0;
    deconstruct_array(arr, BYTEAOID, -1, false, TYPALIGN_INT, &elems, &nulls, &n);
    lp_id *ids = palloc(sizeof(lp_id) * (Size)(n > 0 ? n : 1));
    for (int i = 0; i < n; i++) {
        if (nulls[i]) {
            pfree(ids); pfree(elems); pfree(nulls);
            ereport(ERROR, (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
                            errmsg("%s: seed IDs cannot be null", fn_name)));
        }
        bytea *b = DatumGetByteaPP(elems[i]);
        if (VARSIZE_ANY_EXHDR(b) != sizeof(lp_id)) {
            size_t got = (size_t)VARSIZE_ANY_EXHDR(b);
            pfree(ids); pfree(elems); pfree(nulls);
            ereport(ERROR, (errcode(ERRCODE_INVALID_BINARY_REPRESENTATION),
                            errmsg("%s: each ID must be 16 bytes (got %zu)", fn_name, got)));
        }
        memcpy(ids[i].b, VARDATA_ANY(b), sizeof(lp_id));
    }
    if (elems) pfree(elems);
    if (nulls) pfree(nulls);
    *out_n = n;
    return ids;
}

ArrayType *lp_pg_ro_int32_vec_to_array(const int32 *vals, size_t n)
{
    if (n == 0) return construct_empty_array(INT4OID);
    Datum *d = palloc(sizeof(Datum) * n);
    for (size_t i = 0; i < n; i++) d[i] = Int32GetDatum(vals[i]);
    ArrayType *a = construct_array(d, (int)n, INT4OID, sizeof(int32), true, TYPALIGN_INT);
    pfree(d);
    return a;
}

ArrayType *lp_pg_ro_id_vec_to_bytea_array(const lp_id *ids, size_t n)
{
    if (n == 0) return construct_empty_array(BYTEAOID);
    Datum *d = palloc(sizeof(Datum) * n);
    for (size_t i = 0; i < n; i++) d[i] = lp_pg_ro_id_bytea_datum(&ids[i]);
    ArrayType *a = construct_array(d, (int)n, BYTEAOID, -1, false, TYPALIGN_INT);
    for (size_t i = 0; i < n; i++) pfree(DatumGetPointer(d[i]));
    pfree(d);
    return a;
}

void lp_pg_ro_json_append_escaped(StringInfo out, const char *s, int len)
{
    appendStringInfoChar(out, '"');
    for (int i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        switch (c) {
            case '"':  appendStringInfoString(out, "\\\""); break;
            case '\\': appendStringInfoString(out, "\\\\"); break;
            case '\b': appendStringInfoString(out, "\\b"); break;
            case '\f': appendStringInfoString(out, "\\f"); break;
            case '\n': appendStringInfoString(out, "\\n"); break;
            case '\r': appendStringInfoString(out, "\\r"); break;
            case '\t': appendStringInfoString(out, "\\t"); break;
            default:
                if (c < 0x20u)
                    appendStringInfo(out, "\\u%04x", (unsigned)c);
                else
                    appendStringInfoChar(out, (char)c);
                break;
        }
    }
    appendStringInfoChar(out, '"');
}

/* ---------------------------------------------------------------- consensus_standing 16-way merge */

int lp_pg_ro_cmp_standing_row_desc(const void *a, const void *b)
{
    const StandingRow *x = a, *y = b;
    bool nx = isnan(x->confidence), ny = isnan(y->confidence);
    if (nx != ny) return nx ? 1 : -1;
    if (x->confidence != y->confidence) return x->confidence > y->confidence ? -1 : 1;
    if (x->matches != y->matches) return x->matches > y->matches ? -1 : 1;
    return memcmp(x->claim.b, y->claim.b, sizeof(lp_id));
}

static Oid find_consensus_standing_index(Relation part, AttrNumber a_claim, AttrNumber a_matches)
{
    List *idxs = RelationGetIndexList(part);
    ListCell *lc;
    Oid found = InvalidOid;
    foreach(lc, idxs) {
        Oid ioid = lfirst_oid(lc);
        Relation idx = index_open(ioid, AccessShareLock);
        if (idx->rd_rel->relam == BTREE_AM_OID && idx->rd_index &&
            idx->rd_index->indisvalid && idx->rd_index->indisready && idx->rd_index->indislive &&
            !idx->rd_index->indisunique &&
            idx->rd_index->indnkeyatts == 3 &&
            idx->rd_index->indkey.values[0] == 0 &&
            idx->rd_index->indkey.values[1] == a_matches &&
            idx->rd_index->indkey.values[2] == a_claim &&
            !heap_attisnull(idx->rd_indextuple, Anum_pg_index_indpred, NULL)) {
            found = ioid;
            index_close(idx, NoLock);
            break;
        }
        index_close(idx, NoLock);
    }
    list_free(idxs);
    return found;
}

static bool standing_read_slot(TupleTableSlot *slot, AttrNumber ac, AttrNumber ar,
                               AttrNumber ad, AttrNumber av, AttrNumber am,
                               int64 min_matches, StandingRow *out)
{
    bool nc = true, nr = true, nd = true, nv = true, nm = true;
    Datum dm = slot_getattr(slot, am, &nm);
    if (nm) return false;
    int64 matches = DatumGetInt64(dm);
    if (matches < min_matches) return false;
    Datum dc = slot_getattr(slot, ac, &nc);
    Datum dr = slot_getattr(slot, ar, &nr);
    Datum dd = slot_getattr(slot, ad, &nd);
    Datum dv = slot_getattr(slot, av, &nv);
    if (nc || nr || nd || nv) return false;
    memcpy(out->claim.b, DatumGetPointer(dc), sizeof(lp_id));
    out->rating = DatumGetFloat8(dr);
    out->deviation = DatumGetFloat8(dd);
    out->volatility = DatumGetFloat8(dv);
    out->confidence = lp_pg_ro_standing_confidence(out->rating, out->deviation);
    out->matches = matches;
    return true;
}

static bool standing_part_advance(StandingPartCursor *pc, int64 min_matches)
{
    if (pc->use_fallback) {
        if (pc->fallback_pos < pc->fallback_n) {
            pc->cur = pc->fallback_rows[pc->fallback_pos++];
            pc->active = true;
            return true;
        }
        pc->active = false;
        return false;
    }
    while (index_getnext_slot(pc->iscan, ForwardScanDirection, pc->slot)) {
        CHECK_FOR_INTERRUPTS();
        bool ok = standing_read_slot(pc->slot, pc->a_claim, pc->a_rating, pc->a_dev,
                                     pc->a_vol, pc->a_matches, min_matches, &pc->cur);
        ExecClearTuple(pc->slot);
        if (ok) {
            pc->active = true;
            return true;
        }
    }
    pc->active = false;
    return false;
}

void lp_pg_ro_standing_merge_open(StandingMerge *m, int64 min_matches)
{
    memset(m, 0, sizeof(*m));
    m->min_matches = min_matches;
    m->ctx = AllocSetContextCreate(CurrentMemoryContext, "StandingMerge", ALLOCSET_DEFAULT_SIZES);

    Oid target = lp_pg_relation("consensus");
    const char *selected[] = { "claim", "rating", "deviation", "volatility", "matches" };
    const char *column = NULL;
    Relation parent = lp_pg_read_parent(target, &column, selected, 5);
    table_close(parent, NoLock);

    const Oid *parts = NULL;
    int nparts = lp_pg_canonical_partitions("consensus", &parts, NULL, NULL, NULL);
    m->nparts = nparts;
    m->parts = MemoryContextAllocZero(m->ctx, (Size)Max(nparts, 1) * sizeof(StandingPartCursor));
    Snapshot snap = GetActiveSnapshot();

    for (int p = 0; p < nparts; p++) {
        CHECK_FOR_INTERRUPTS();
        StandingPartCursor *pc = &m->parts[p];
        pc->part = table_open(parts[p], AccessShareLock);
        pc->a_claim = get_attnum(parts[p], "claim");
        pc->a_rating = get_attnum(parts[p], "rating");
        pc->a_dev = get_attnum(parts[p], "deviation");
        pc->a_vol = get_attnum(parts[p], "volatility");
        pc->a_matches = get_attnum(parts[p], "matches");

        Oid idx_oid = (min_matches >= 1) ? find_consensus_standing_index(pc->part, pc->a_claim, pc->a_matches) : InvalidOid;
        if (OidIsValid(idx_oid)) {
            pc->idx = index_open(idx_oid, AccessShareLock);
            pc->slot = table_slot_create(pc->part, NULL);
            pc->iscan = index_beginscan(pc->part, pc->idx, snap, NULL, 0, 0);
            index_rescan(pc->iscan, NULL, 0, NULL, 0);
            (void)standing_part_advance(pc, min_matches);
        } else {
            pc->use_fallback = true;
            lp_vec(StandingRow) rows = { 0 };
            TableScanDesc tscan = table_beginscan(pc->part, snap, 0, NULL);
            TupleTableSlot *slot = table_slot_create(pc->part, NULL);
            while (table_scan_getnextslot(tscan, ForwardScanDirection, slot)) {
                CHECK_FOR_INTERRUPTS();
                StandingRow sr;
                if (standing_read_slot(slot, pc->a_claim, pc->a_rating, pc->a_dev,
                                       pc->a_vol, pc->a_matches, min_matches, &sr))
                    lp_push(&rows, sr);
                ExecClearTuple(slot);
            }
            ExecDropSingleTupleTableSlot(slot);
            table_endscan(tscan);
            if (rows.n > 1)
                lp_sort(rows.v, rows.n, sizeof(StandingRow), lp_pg_ro_cmp_standing_row_desc);
            if (rows.n > 0) {
                pc->fallback_rows = MemoryContextAlloc(m->ctx, rows.n * sizeof(StandingRow));
                memcpy(pc->fallback_rows, rows.v, rows.n * sizeof(StandingRow));
                pc->fallback_n = rows.n;
            }
            lp_vec_free(&rows);
            (void)standing_part_advance(pc, min_matches);
        }
    }
}

bool lp_pg_ro_standing_merge_next(StandingMerge *m, StandingRow *out)
{
    int best = -1;
    for (int p = 0; p < m->nparts; p++) {
        if (!m->parts[p].active) continue;
        if (best < 0 || lp_pg_ro_cmp_standing_row_desc(&m->parts[p].cur, &m->parts[best].cur) < 0)
            best = p;
    }
    if (best < 0) return false;
    *out = m->parts[best].cur;
    (void)standing_part_advance(&m->parts[best], m->min_matches);
    return true;
}

void lp_pg_ro_standing_merge_close(StandingMerge *m)
{
    if (m->parts) {
        for (int p = 0; p < m->nparts; p++) {
            StandingPartCursor *pc = &m->parts[p];
            if (pc->iscan) index_endscan(pc->iscan);
            if (pc->slot) ExecDropSingleTupleTableSlot(pc->slot);
            if (pc->idx) index_close(pc->idx, NoLock);
            if (pc->part) table_close(pc->part, NoLock);
        }
        m->parts = NULL;
    }
    if (m->ctx) {
        MemoryContextDelete(m->ctx);
        m->ctx = NULL;
    }
}

/* ---------------------------------------------------------------- strand & witness helpers */

void lp_pg_ro_strand_hit(const PgClaimHit *hit, void *context)
{
    RfStrandCollect *c = context;
    int idx = (int)hit->i - 1;
    if (idx < 0 || idx >= c->nanchors || !hit->path) return;
    Geo g = geo_of(hit->path);
    lp_id part[64];
    size_t np = lp_path_expand(g.p, part, 64);
    if (np < 2 || np > 64) return;
    int other = lp_tuple_other(part, np, &c->anchors[idx]);
    if (other < 0) return;
    RfRawStrand *s = lp_vec_add(&c->hits);
    s->seed_idx = idx;
    s->claim = hit->entity;
    s->target = part[other];
    if (np >= 3) {
        s->relation = part[1];
    } else {
        lp_id id_mem = { { 0 } };
        if (lp_text_id(lp_pg_text_context(), "member", 6, &id_mem))
            s->relation = id_mem;
        else
            s->relation = c->anchors[idx];
    }
    s->rating = hit->rating;
    s->deviation = hit->deviation;
    s->volatility = hit->volatility;
    s->confidence = lp_pg_ro_standing_confidence(hit->rating, hit->deviation);
    s->matches = hit->matches;
    s->outbound = lp_id_eq(&part[0], &c->anchors[idx]);
    s->lang_tier = 1;
}

int lp_pg_ro_cmp_raw_strand(const void *a, const void *b)
{
    const RfRawStrand *x = a, *y = b;
    if (x->lang_tier != y->lang_tier) return x->lang_tier > y->lang_tier ? -1 : 1;
    if (x->confidence != y->confidence) return x->confidence > y->confidence ? -1 : 1;
    if (x->matches != y->matches) return x->matches > y->matches ? -1 : 1;
    int c = memcmp(x->claim.b, y->claim.b, sizeof(lp_id));
    if (c) return c;
    return memcmp(x->target.b, y->target.b, sizeof(lp_id));
}

int lp_pg_ro_cmp_att_pair(const void *a, const void *b)
{
    const RfAttPair *x = a, *y = b;
    int c = memcmp(x->claim.b, y->claim.b, sizeof(lp_id));
    return c ? c : memcmp(x->trunk.b, y->trunk.b, sizeof(lp_id));
}

/* ---------------------------------------------------------------- substrate-native language helpers */

int lp_pg_ro_utf8_trunc(const char *s, int len, int32 max_bytes)
{
    if (max_bytes <= 0 || len <= max_bytes) return len;
    int cut = (int)max_bytes;
    while (cut > 0 && (((unsigned char)s[cut] & 0xC0u) == 0x80u)) cut--;
    return cut;
}

bool lp_pg_ro_is_iso_lang_code(const char *s, int len)
{
    if (!s || (len != 2 && len != 3)) return false;
    for (int i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c < 'a' || c > 'z') return false;
    }
    return true;
}

bool lp_pg_ro_is_cili_ili_code(const char *s, int len)
{
    if (!s || len < 2 || s[0] != 'i') return false;
    for (int i = 1; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c < '0' || c > '9') return false;
    }
    return true;
}

static bool rf_is_ascii_digits(const char *s, int len)
{
    if (!s || len <= 0) return false;
    for (int i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c < '0' || c > '9') return false;
    }
    return true;
}

static bool rf_is_pure_ascii(const char *s, int len)
{
    for (int i = 0; i < len; i++)
        if (((unsigned char)s[i]) >= 0x80u) return false;
    return true;
}

typedef struct {
    const lp_id *seeds;
    int nseeds;
    const lp_idmap *allowed_rels;
    lp_idmap *out_cands;
} RfIsoCollect;

static void rf_iso_claim_hit(const PgClaimHit *hit, void *context)
{
    RfIsoCollect *c = context;
    int idx = (int)hit->i - 1;
    if (idx < 0 || idx >= c->nseeds || !hit->path) return;
    Geo g = geo_of(hit->path);
    lp_id part[8];
    size_t np = lp_path_expand(g.p, part, 8);
    if (np == 2) {
        int other = lp_tuple_other(part, 2, &c->seeds[idx]);
        if (other >= 0) lp_idmap_put(c->out_cands, &part[other], NULL);
    } else if (np == 3) {
        if (c->allowed_rels && lp_idmap_find(c->allowed_rels, &part[1]) < 0) return;
        int other = lp_tuple_other(part, 3, &c->seeds[idx]);
        if (other >= 0) lp_idmap_put(c->out_cands, &part[other], NULL);
    }
}

static void rf_add_text_id_list(lp_idmap *dst, const char *const *names, int n)
{
    lp_text *tx = lp_pg_text_context();
    for (int i = 0; i < n; i++) {
        lp_id id;
        if (lp_text_id(tx, names[i], strlen(names[i]), &id))
            lp_idmap_put(dst, &id, NULL);
    }
}

void lp_pg_ro_pref_lang_init(RfPrefLang *pl, const char *raw_tag, int raw_len, MemoryContext ctx)
{
    memset(pl, 0, sizeof(*pl));
    if (!raw_tag || raw_len <= 0) return;

    /* Trim leading/trailing ASCII whitespace. */
    int start = 0, end = raw_len;
    while (start < end && isspace((unsigned char)raw_tag[start])) start++;
    while (end > start && isspace((unsigned char)raw_tag[end - 1])) end--;
    int len = end - start;
    if (len <= 0) return;
    const char *tag = raw_tag + start;

    /* Per-backend read-only cache for resolved ISO-639 language sets (invalidated on binding gen). */
    enum { RF_LANG_CACHE_SLOTS = 8, RF_LANG_CACHE_MAX_IDS = 32 };
    typedef struct {
        bool used;
        uint64 gen;
        char tag[33];
        int tag_len;
        int nlang;
        lp_id lang_ids[RF_LANG_CACHE_MAX_IDS];
        int ncodes;
        lp_id code_ids[RF_LANG_CACHE_MAX_IDS];
    } RfLangCacheEntry;
    static RfLangCacheEntry lang_cache[RF_LANG_CACHE_SLOTS];
    static int lang_cache_next = 0;

    bool cacheable = (len <= 32 && GetCurrentTransactionIdIfAny() == InvalidTransactionId);
    uint64 cur_gen = lp_pg_binding_generation();
    if (cacheable) {
        for (int i = 0; i < RF_LANG_CACHE_SLOTS; i++) {
            const RfLangCacheEntry *e = &lang_cache[i];
            if (e->used && e->gen == cur_gen && e->tag_len == len && memcmp(e->tag, tag, (size_t)len) == 0) {
                pl->lang_set = lp_idmap_new();
                pl->active = true;
                for (int k = 0; k < e->nlang; k++) lp_idmap_put(pl->lang_set, &e->lang_ids[k], NULL);
                for (int k = 0; k < e->ncodes; k++) lp_push(&pl->code_ids, e->code_ids[k]);
                return;
            }
        }
    }

    pl->lang_set = lp_idmap_new();
    lp_text *tx = lp_pg_text_context();
    lp_mask claim_mask = lp_pg_kind_mask("claim");

    static const char *const hop1_rel_names[] = {
        "iso 639-1", "iso 639-2", "iso 639-2b", "iso 639-2t", "iso 639-3",
        "Part1", "Part2b", "Part2t", "The code(s) to replace it",
        "name", "inverted name", "description"
    };
    static const char *const hop2_rel_names[] = {
        "iso 639-1", "iso 639-2", "iso 639-2b", "iso 639-2t", "iso 639-3",
        "Part1", "Part2b", "Part2t", "The code(s) to replace it"
    };

    lp_vec(lp_id) seeds = { 0 };
    lp_vec(lp_id) cand_codes = { 0 };

    /* 1. Verbatim tag ID */
    lp_id full_id;
    if (lp_text_id(tx, tag, (size_t)len, &full_id)) {
        lp_idmap_put(pl->lang_set, &full_id, NULL);
        lp_push(&seeds, full_id);
        if (lp_pg_ro_is_iso_lang_code(tag, len))
            lp_push(&cand_codes, full_id);
    }

    /* 2. Compound tag primary subtag before '-' or '_' (e.g. en-US -> en, ja-JP -> ja, fr-CA -> fr) */
    int sep = -1;
    for (int i = 0; i < len; i++) {
        if (tag[i] == '-' || tag[i] == '_') { sep = i; break; }
    }
    if (sep > 0 && sep <= 16) {
        char sub[17];
        for (int i = 0; i < sep; i++) sub[i] = (char)tolower((unsigned char)tag[i]);
        sub[sep] = '\0';
        lp_id sub_id;
        if (lp_text_id(tx, sub, (size_t)sep, &sub_id)) {
            bool fresh = false;
            lp_idmap_put(pl->lang_set, &sub_id, &fresh);
            if (fresh) lp_push(&seeds, sub_id);
            if (lp_pg_ro_is_iso_lang_code(sub, sep))
                lp_push(&cand_codes, sub_id);
        }
    } else if (len >= 2 && len <= 32 && rf_is_pure_ascii(tag, len)) {
        /* Also seed lowercase (for 2..3-char codes like "EN") or Titlecase (for names like "japanese"). */
        char vbuf[33];
        if (len <= 3) {
            for (int i = 0; i < len; i++) vbuf[i] = (char)tolower((unsigned char)tag[i]);
            vbuf[len] = '\0';
            lp_id lid;
            if (lp_text_id(tx, vbuf, (size_t)len, &lid)) {
                bool fresh = false;
                lp_idmap_put(pl->lang_set, &lid, &fresh);
                if (fresh) lp_push(&seeds, lid);
                if (lp_pg_ro_is_iso_lang_code(vbuf, len)) lp_push(&cand_codes, lid);
            }
        } else {
            for (int i = 0; i < len; i++)
                vbuf[i] = (char)(i == 0 ? toupper((unsigned char)tag[i]) : tolower((unsigned char)tag[i]));
            vbuf[len] = '\0';
            lp_id tid;
            if (lp_text_id(tx, vbuf, (size_t)len, &tid)) {
                bool fresh = false;
                lp_idmap_put(pl->lang_set, &tid, &fresh);
                if (fresh) lp_push(&seeds, tid);
            }
        }
    }

    /* Activate directly if any candidate 2..3-char ISO code is actually present in entity. */
    bool has_iso_code = (cand_codes.n > 0);
    if (cand_codes.n > 0) {
        size_t nc = lp_ids_unique(cand_codes.v, cand_codes.n);
        bool *present = palloc0(sizeof(bool) * nc);
        lp_pg_present(cand_codes.v, nc, present);
        for (size_t i = 0; i < nc; i++) {
            if (present[i]) {
                pl->active = true;
                lp_push(&pl->code_ids, cand_codes.v[i]);
            }
        }
        pfree(present);
    }
    lp_vec_free(&cand_codes);

    /* 3. Hop 1 & Hop 2 ISO-639 substrate thesaurus expansion. */
    lp_idmap *hop1_rels = lp_idmap_new();
    lp_idmap *hop2_rels = lp_idmap_new();
    rf_add_text_id_list(hop1_rels, hop1_rel_names, (int)lengthof(hop1_rel_names));
    rf_add_text_id_list(hop2_rels, hop2_rel_names, (int)lengthof(hop2_rel_names));

    lp_vec(lp_id) hop2_seeds = { 0 };
    for (int hop = 1; hop <= 2; hop++) {
        const lp_id *cur = (hop == 1) ? seeds.v : hop2_seeds.v;
        int ncur = (int)((hop == 1) ? seeds.n : hop2_seeds.n);
        if (ncur <= 0) break;

        const lp_idmap *allowed = (hop == 1 && !has_iso_code) ? hop1_rels : hop2_rels;
        lp_idmap *cands = lp_idmap_new();
        RfIsoCollect ic = {
            .seeds = cur,
            .nseeds = ncur,
            .allowed_rels = allowed,
            .out_cands = cands
        };
        lp_pg_claims_each_direct(cur, ncur, 64, claim_mask,
                                 NULL, 0, 3, lp_idmap_keys(allowed), (int)lp_idmap_count(allowed), 3,
                                 NULL, 0, rf_iso_claim_hit, &ic);

        size_t nc = lp_idmap_count(cands);
        if (nc > 0) {
            lp_idmap *ctxt = lp_idmap_sized(sizeof(PgLabelEntry));
            lp_pg_realize_text_map(lp_idmap_keys(cands), nc, 16, ctx, ctxt);
            for (size_t i = 0; i < nc; i++) {
                const lp_id *cid = lp_idmap_key(cands, i);
                const PgLabelEntry *ce = lp_idmap_lookup(ctxt, cid);
                if (!ce || ce->is_hex || !ce->text || !lp_pg_ro_is_iso_lang_code(ce->text, ce->len))
                    continue;
                bool fresh = false;
                lp_idmap_put(pl->lang_set, cid, &fresh);
                pl->active = true;
                bool dup_code = false;
                for (size_t k = 0; k < pl->code_ids.n; k++)
                    if (lp_id_eq(&pl->code_ids.v[k], cid)) { dup_code = true; break; }
                if (!dup_code) lp_push(&pl->code_ids, *cid);
                if (hop == 1 && fresh) lp_push(&hop2_seeds, *cid);
            }
            lp_idmap_free(ctxt);
        }
        lp_idmap_free(cands);
    }

    lp_vec_free(&hop2_seeds);
    lp_vec_free(&seeds);
    lp_idmap_free(hop2_rels);
    lp_idmap_free(hop1_rels);

    if (cacheable && pl->active && pl->code_ids.n >= 2 &&
        lp_idmap_count(pl->lang_set) <= RF_LANG_CACHE_MAX_IDS &&
        pl->code_ids.n <= RF_LANG_CACHE_MAX_IDS) {
        RfLangCacheEntry *e = &lang_cache[lang_cache_next % RF_LANG_CACHE_SLOTS];
        lang_cache_next = (lang_cache_next + 1) % RF_LANG_CACHE_SLOTS;
        e->used = true;
        e->gen = cur_gen;
        memcpy(e->tag, tag, (size_t)len);
        e->tag[len] = '\0';
        e->tag_len = len;
        e->nlang = (int)lp_idmap_count(pl->lang_set);
        memcpy(e->lang_ids, lp_idmap_keys(pl->lang_set), sizeof(lp_id) * (size_t)e->nlang);
        e->ncodes = (int)pl->code_ids.n;
        memcpy(e->code_ids, pl->code_ids.v, sizeof(lp_id) * (size_t)e->ncodes);
    }
}

void lp_pg_ro_pref_lang_free(RfPrefLang *pl)
{
    if (pl->lang_set) { lp_idmap_free(pl->lang_set); pl->lang_set = NULL; }
    lp_vec_free(&pl->code_ids);
    pl->active = false;
}

void lp_pg_ro_build_desc_rels(lp_idmap *dst)
{
    static const char *const names[] = {
        "definition", "example", "example usage", "synset gloss",
        "skos:definition", "definition of the synset",
        "English definition", "standard definition of the synset in the ILI"
    };
    rf_add_text_id_list(dst, names, (int)lengthof(names));
}

void lp_pg_ro_build_lex_rels(lp_idmap *dst)
{
    static const char *const names[] = {
        "lexical sense", "words in the synset", "sense", "synset containing lemma",
        "antonym", "synonym", "similar", "derivation", "pertainym", "also"
    };
    rf_add_text_id_list(dst, names, (int)lengthof(names));
}

void lp_pg_ro_target_path_visit(const lp_id *id, Datum path, Datum mask, void *context)
{
    RfTargetPathCollect *c = context;
    bool fresh = false;
    RfTargetPath *tp = lp_idmap_get(c->map, id, &fresh);
    if (!fresh) return;
    tp->mask = lp_pg_phys_mask_w0(mask);
    tp->v = NULL;
    tp->nv = 0;
    if (!path) return;
    Geo g = geo_of(path);
    size_t n = lp_path_len(g.p);
    if (n == 0) return;
    if (n > 64) n = 64;
    tp->v = MemoryContextAlloc(c->ctx, sizeof(lp_id) * n);
    tp->nv = (int)lp_path_expand(g.p, tp->v, n);
}

typedef struct {
    const lp_id *targets;
    int ntargets;
    const lp_idmap *pref_langs;
    lp_idmap *explicit_tier; /* lp_id -> int16 (0 or 2) */
} RfExplicitLangCollect;

static void rf_explicit_lang_hit(const PgClaimHit *hit, void *context)
{
    RfExplicitLangCollect *c = context;
    int idx = (int)hit->i - 1;
    if (idx < 0 || idx >= c->ntargets || !hit->path) return;
    Geo g = geo_of(hit->path);
    lp_id part[4];
    if (lp_path_len(g.p) != 3 || lp_path_expand(g.p, part, 4) != 3) return;
    bool is_pref = (lp_idmap_find(c->pref_langs, &part[2]) >= 0);
    bool fresh = false;
    int16 *slot = lp_idmap_get(c->explicit_tier, &c->targets[idx], &fresh);
    if (fresh) *slot = is_pref ? 2 : 0;
    else if (is_pref) *slot = 2;
}

typedef struct {
    bool *matched;
    const int *orig_idx;
    int nwords;
} RfWordLangProbe;

static void rf_word_lang_hit(const PgHolderHit *hit, void *context)
{
    /* Any hit (including cap=1 hub overflow) proves the word is attested with the language code. */
    RfWordLangProbe *p = context;
    int64 idx = hit->ordinal - 1;
    if (idx >= 0 && idx < p->nwords)
        p->matched[p->orig_idx[idx]] = true;
}

void lp_pg_ro_score_strand_langs(RfRawStrand *hits, size_t nhits,
                                 const RfPrefLang *pl,
                                 const lp_idmap *desc_rels,
                                 const lp_idmap *lex_rels,
                                 const lp_id *id_language,
                                 bool has_id_language,
                                 MemoryContext ctx)
{
    for (size_t i = 0; i < nhits; i++) hits[i].lang_tier = 1;
    if (!pl || !pl->active || nhits == 0) return;

    lp_mask claim_mask = lp_pg_kind_mask("claim");
    lp_mask tuple_mask = lp_pg_kind_mask("tuple");
    const lp_tier0_record *t0 = lp_pg_tier0();

    /* Step A: Batch-lookup physicality(path, mask) for all candidate targets. */
    lp_idmap *tgt_set = lp_idmap_new();
    for (size_t i = 0; i < nhits; i++) lp_idmap_put(tgt_set, &hits[i].target, NULL);

    lp_idmap *tgt_paths = lp_idmap_sized(sizeof(RfTargetPath));
    RfTargetPathCollect tpc = { .map = tgt_paths, .ctx = ctx };
    lp_pg_lookup_paths(lp_idmap_keys(tgt_set), lp_idmap_count(tgt_set), true, lp_pg_ro_target_path_visit, &tpc);
    lp_idmap_free(tgt_set);

    /* Step B: Inspect 3-vertex lexical senses [lemma, lang, concept] and 2-vertex [text, lang] values. */
    lp_idmap *check_lang_ids = lp_idmap_new();
    for (size_t i = 0; i < nhits; i++) {
        const RfTargetPath *tp = lp_idmap_lookup(tgt_paths, &hits[i].target);
        if (!tp) continue;
        if ((tp->mask & claim_mask) != 0 && (tp->mask & tuple_mask) == 0) continue;
        if (tp->nv == 3) {
            if (lp_idmap_find(pl->lang_set, &tp->v[1]) >= 0) {
                hits[i].lang_tier = 2;
            } else {
                lp_idmap_put(check_lang_ids, &tp->v[1], NULL);
            }
        } else if (tp->nv == 2) {
            bool is_lang_rel = (lp_idmap_find(desc_rels, &hits[i].relation) >= 0 ||
                                lp_idmap_find(lex_rels, &hits[i].relation) >= 0);
            if (lp_idmap_find(pl->lang_set, &tp->v[1]) >= 0) {
                hits[i].lang_tier = 2;
            } else if (((tp->mask & tuple_mask) != 0 || is_lang_rel)) {
                lp_idmap_put(check_lang_ids, &tp->v[1], NULL);
            }
        }
    }

    if (lp_idmap_count(check_lang_ids) > 0) {
        lp_idmap *lang_txt = lp_idmap_sized(sizeof(PgLabelEntry));
        lp_pg_realize_text_map(lp_idmap_keys(check_lang_ids), lp_idmap_count(check_lang_ids), 16, ctx, lang_txt);
        for (size_t i = 0; i < nhits; i++) {
            if (hits[i].lang_tier != 1) continue;
            const RfTargetPath *tp = lp_idmap_lookup(tgt_paths, &hits[i].target);
            if (!tp) continue;
            if ((tp->mask & claim_mask) != 0 && (tp->mask & tuple_mask) == 0) continue;
            bool check = (tp->nv == 3) ||
                         (tp->nv == 2 && ((tp->mask & tuple_mask) != 0 ||
                                          lp_idmap_find(desc_rels, &hits[i].relation) >= 0 ||
                                          lp_idmap_find(lex_rels, &hits[i].relation) >= 0));
            if (!check) continue;
            const PgLabelEntry *le = lp_idmap_lookup(lang_txt, &tp->v[1]);
            if (le && !le->is_hex && le->text && lp_pg_ro_is_iso_lang_code(le->text, le->len))
                hits[i].lang_tier = 0;
        }
        lp_idmap_free(lang_txt);
    }
    lp_idmap_free(check_lang_ids);

    /* Step C: Score remaining undecided descriptive targets (definition / example / gloss). */
    lp_idmap *desc_tgts = lp_idmap_new();
    for (size_t i = 0; i < nhits; i++) {
        if (hits[i].lang_tier == 1 && lp_idmap_find(desc_rels, &hits[i].relation) >= 0)
            lp_idmap_put(desc_tgts, &hits[i].target, NULL);
    }

    size_t ndesc = lp_idmap_count(desc_tgts);
    if (ndesc > 0) {
        lp_idmap *desc_tier = lp_idmap_sized(sizeof(int16));

        /* C1: Explicit [target, "language", lang_id] claims. */
        if (has_id_language) {
            RfExplicitLangCollect elc = {
                .targets = lp_idmap_keys(desc_tgts),
                .ntargets = (int)ndesc,
                .pref_langs = pl->lang_set,
                .explicit_tier = desc_tier
            };
            lp_pg_claims_each_direct(lp_idmap_keys(desc_tgts), (int)ndesc, 8, claim_mask,
                                     NULL, 0, 1, id_language, 1, 3, NULL, 0,
                                     rf_explicit_lang_hit, &elc);
        }

        /* C2: Constituent-word probe against preferred language codes for targets without explicit language claims. */
        if (pl->code_ids.n > 0) {
            typedef struct {
                lp_id target;
                lp_id raw_words[12];
                int nraw;
                lp_id words[6];
                int nwords;
            } DescSample;
            lp_vec(DescSample) samples = { 0 };
            lp_idmap *raw_word_set = lp_idmap_new();

            for (size_t i = 0; i < ndesc; i++) {
                const lp_id *tid = lp_idmap_key(desc_tgts, i);
                if (lp_idmap_find(desc_tier, tid) >= 0) continue;
                const RfTargetPath *tp = lp_idmap_lookup(tgt_paths, tid);
                if (!tp || tp->nv <= 0) continue;

                DescSample ds = { .target = *tid, .nraw = 0, .nwords = 0 };
                bool all_tier0 = true;
                for (int k = 0; k < tp->nv && ds.nraw < 12; k++) {
                    if (lp_tier0_codepoint(t0, &tp->v[k]) >= 0) continue;
                    all_tier0 = false;
                    bool dup = false;
                    for (int j = 0; j < ds.nraw; j++)
                        if (lp_id_eq(&ds.raw_words[j], &tp->v[k])) { dup = true; break; }
                    if (!dup) {
                        ds.raw_words[ds.nraw++] = tp->v[k];
                        lp_idmap_put(raw_word_set, &tp->v[k], NULL);
                    }
                }
                if (all_tier0 && ds.nraw == 0) {
                    /* Single-word definition/example (e.g. tier-1 token): probe the target itself. */
                    ds.raw_words[ds.nraw++] = *tid;
                    lp_idmap_put(raw_word_set, tid, NULL);
                }
                if (ds.nraw > 0) lp_push(&samples, ds);
            }

            if (samples.n > 0 && lp_idmap_count(raw_word_set) > 0) {
                lp_idmap *wtxt = lp_idmap_sized(sizeof(PgLabelEntry));
                lp_pg_realize_text_map(lp_idmap_keys(raw_word_set), lp_idmap_count(raw_word_set), 64, ctx, wtxt);

                lp_idmap *probe_set = lp_idmap_sized(sizeof(int));
                lp_vec(lp_id) probe_words = { 0 };

                for (size_t i = 0; i < samples.n; i++) {
                    DescSample *ds = &samples.v[i];
                    for (int k = 0; k < ds->nraw && ds->nwords < 3; k++) {
                        const PgLabelEntry *we = lp_idmap_lookup(wtxt, &ds->raw_words[k]);
                        if (!we || we->is_hex || !we->text || we->len <= 0) continue;
                        if (rf_is_ascii_digits(we->text, we->len)) continue;
                        if (rf_is_pure_ascii(we->text, we->len) && we->len < 3) continue;
                        ds->words[ds->nwords++] = ds->raw_words[k];
                        bool fresh = false;
                        int *widx = lp_idmap_get(probe_set, &ds->raw_words[k], &fresh);
                        if (fresh) {
                            *widx = (int)probe_words.n;
                            lp_push(&probe_words, ds->raw_words[k]);
                        }
                    }
                }
                lp_idmap_free(wtxt);

                if (probe_words.n > 0) {
                    bool *wmatched = palloc0(sizeof(bool) * probe_words.n);
                    lp_id *rem_words = palloc(sizeof(lp_id) * probe_words.n);
                    int *rem_orig = palloc(sizeof(int) * probe_words.n);
                    for (size_t ci = 0; ci < pl->code_ids.n; ci++) {
                        int nrem = 0;
                        for (size_t wi = 0; wi < probe_words.n; wi++) {
                            if (!wmatched[wi]) {
                                rem_words[nrem] = probe_words.v[wi];
                                rem_orig[nrem] = (int)wi;
                                nrem++;
                            }
                        }
                        if (nrem == 0) break;
                        RfWordLangProbe wp = { .matched = wmatched, .orig_idx = rem_orig, .nwords = nrem };
                        lp_pg_holders_bounded_direct(rem_words, nrem,
                                                     &pl->code_ids.v[ci], 1,
                                                     true, 0, 2, 1, 3, 0, 0,
                                                     rf_word_lang_hit, &wp);
                    }
                    for (size_t ci = 0; ci < pl->code_ids.n; ci++) {
                        int nrem = 0;
                        for (size_t wi = 0; wi < probe_words.n; wi++) {
                            if (!wmatched[wi]) {
                                rem_words[nrem] = probe_words.v[wi];
                                rem_orig[nrem] = (int)wi;
                                nrem++;
                            }
                        }
                        if (nrem == 0) break;
                        RfWordLangProbe wp = { .matched = wmatched, .orig_idx = rem_orig, .nwords = nrem };
                        lp_pg_holders_bounded_direct(rem_words, nrem,
                                                     &pl->code_ids.v[ci], 1,
                                                     true, 2, 3, 1, 3, 0, 1,
                                                     rf_word_lang_hit, &wp);
                    }
                    pfree(rem_orig);
                    pfree(rem_words);
                    for (size_t i = 0; i < samples.n; i++) {
                        const DescSample *ds = &samples.v[i];
                        if (ds->nwords == 0) continue;
                        int matched = 0;
                        for (int k = 0; k < ds->nwords; k++) {
                            const int *widx = lp_idmap_lookup(probe_set, &ds->words[k]);
                            if (widx && *widx >= 0 && (size_t)*widx < probe_words.n && wmatched[*widx])
                                matched++;
                        }
                        bool pass = (ds->nwords <= 2) ? (matched >= 1) : (matched * 2 >= ds->nwords);
                        *(int16 *)lp_idmap_get(desc_tier, &ds->target, NULL) = pass ? 2 : 0;
                    }
                    pfree(wmatched);
                }
                lp_vec_free(&probe_words);
                lp_idmap_free(probe_set);
            }
            lp_idmap_free(raw_word_set);
            lp_vec_free(&samples);
        }

        for (size_t i = 0; i < nhits; i++) {
            if (hits[i].lang_tier != 1) continue;
            if (lp_idmap_find(desc_rels, &hits[i].relation) < 0) continue;
            const int16 *dt = lp_idmap_lookup(desc_tier, &hits[i].target);
            if (dt) hits[i].lang_tier = *dt;
        }
        lp_idmap_free(desc_tier);
    }

    lp_idmap_free(desc_tgts);
    lp_idmap_free(tgt_paths);
}
