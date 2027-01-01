/* Per-snapshot closure diagnostics. Count every occurrence, but keep only
 * the lowest child IDs and each child's lowest (parent, tier, ordinal).
 * Once evicted a child can never re-enter, so retained totals are exact.
 * No realized content or personal labels enter this receipt. */
enum { AUDIT_CHILD_SAMPLE_CAPACITY = 16 };

typedef struct {
    lp_id id, parent;
    int16 tier;
    int64 ordinal, vertex, run, flags;
    int64 occurrences, parents, last_path;
    bool pathless;
} AuditChildSample;

typedef struct {
    const lp_tier0_record *rom;
    lp_idmap *seen;
    int64 absent, pathless, virtual_leaves;
    int64 absent_occurrences, pathless_occurrences, virtual_occurrences;
    size_t count;
    AuditChildSample sample[AUDIT_CHILD_SAMPLE_CAPACITY];
} AuditClosure;

static void audit_child_gap(AuditClosure *closure, const lp_id *id, bool has_entity,
                            const lp_id *parent, int16 tier, int64 path,
                            int64 ordinal, int64 vertex, double m)
{
    bool fresh;
    bool *scalar = lp_idmap_get(closure->seen, id, &fresh);
    int64 run = lp_m_run(m);
    if (fresh) {
        *scalar = lp_tier0_codepoint(closure->rom, id) >= 0;
        if (*scalar) closure->virtual_leaves++;
        else if (has_entity) closure->pathless++;
        else closure->absent++;
    }
    if (*scalar) {
        closure->virtual_occurrences += run;
        return;
    }
    if (has_entity) closure->pathless_occurrences += run;
    else closure->absent_occurrences += run;

    AuditChildSample *samples = closure->sample;
    size_t at = 0;
    while (at < closure->count && lp_id_cmp(&samples[at].id, id) < 0) at++;
    if (at == lengthof(closure->sample)) return;
    if (at == closure->count || !lp_id_eq(&samples[at].id, id)) {
        if (closure->count < lengthof(closure->sample)) closure->count++;
        memmove(samples + at + 1, samples + at, (closure->count - at - 1) * sizeof(*samples));
        samples[at] = (AuditChildSample){.id=*id, .pathless=has_entity};
    }
    AuditChildSample *s = samples + at;
    if (s->last_path != path) {
        s->parents++;
        s->last_path = path;
    }
    s->occurrences += run;
    int order = lp_id_cmp(parent, &s->parent);
    if (!s->ordinal || order < 0 || (!order && (tier < s->tier ||
        (tier == s->tier && ordinal < s->ordinal)))) {
        s->parent = *parent;
        s->tier = tier;
        s->ordinal = ordinal;
        s->vertex = vertex;
        s->run = run;
        s->flags = (int64)(lp_m_bits(m) >> LP_M_RUN_BITS);
    }
}

static void audit_write_closure(JsonbParseState **st, const AuditClosure *gaps)
{
    /* Independent indexed presence and tier reads only for the bounded
     * sample. Tier zero here means a PK hit without a stored path. */
    lp_id ids[AUDIT_CHILD_SAMPLE_CAPACITY];
    int16 tiers[AUDIT_CHILD_SAMPLE_CAPACITY];
    bool present[AUDIT_CHILD_SAMPLE_CAPACITY] = {false};
    int64 disagreements = 0;
    for (size_t i = 0; i < gaps->count; i++) ids[i] = gaps->sample[i].id;
    lp_pg_present(ids, gaps->count, present);
    lp_pg_lookup_entity_tiers(ids, gaps->count, tiers);
    audit_jb_key(st, "closure");
    pushJsonbValue(st, WJB_BEGIN_OBJECT, NULL);
    audit_jb_i64(st, "missing_entity_rows", gaps->absent + gaps->virtual_leaves);
    audit_jb_i64(st, "virtual_codepoints", gaps->virtual_leaves);
    audit_jb_i64(st, "virtual_occurrences", gaps->virtual_occurrences);
    audit_jb_i64(st, "absent_children", gaps->absent);
    audit_jb_i64(st, "absent_occurrences", gaps->absent_occurrences);
    audit_jb_i64(st, "pathless_children", gaps->pathless);
    audit_jb_i64(st, "pathless_occurrences", gaps->pathless_occurrences);
    audit_jb_i64(st, "unresolved_references", gaps->absent + gaps->pathless);
    audit_jb_i64(st, "unresolved_occurrences", gaps->absent_occurrences + gaps->pathless_occurrences);
    audit_jb_i64(st, "sample_limit", lengthof(gaps->sample));
    audit_jb_key(st, "samples");
    pushJsonbValue(st, WJB_BEGIN_ARRAY, NULL);
    for (size_t i = 0; i < gaps->count; i++) {
        const AuditChildSample *s = gaps->sample + i;
        bool mismatch = present[i] != s->pathless || tiers[i] != (s->pathless ? 0 : -1);
        if (mismatch) disagreements++;
        pushJsonbValue(st, WJB_BEGIN_OBJECT, NULL);
        audit_jb_str(st, "child", hex_id_str(&s->id));
        audit_jb_str(st, "parent", hex_id_str(&s->parent));
        audit_jb_str(st, "state", s->pathless ? "pathless" : "absent");
        audit_jb_str(st, "indexed_read", mismatch ? "disagrees" : "agrees");
        audit_jb_i64(st, "tier", s->tier);
        audit_jb_i64(st, "ordinal", s->ordinal);
        audit_jb_i64(st, "vertex", s->vertex);
        audit_jb_i64(st, "run", s->run);
        audit_jb_i64(st, "flags", s->flags);
        audit_jb_i64(st, "occurrences", s->occurrences);
        audit_jb_i64(st, "parent_paths", s->parents);
        pushJsonbValue(st, WJB_END_OBJECT, NULL);
    }
    pushJsonbValue(st, WJB_END_ARRAY, NULL);
    audit_jb_i64(st, "sample_read_disagreements", disagreements);
    pushJsonbValue(st, WJB_END_OBJECT, NULL);
}
