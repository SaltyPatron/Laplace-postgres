#include "couple_internal.h"

/* Ordered continuation operators. */
/* A separator can itself contain composed runs. Only a path whose
 * scalar children are all whitespace needs any further descent. */
typedef struct { lp_id id; size_t at,end; } BlankTest;
typedef struct {
    LexicalSkip *skip;
    lp_vec(BlankTest) tests;
    lp_vec(lp_id) children;
    lp_idmap *open;
} BlankBatch;

static void blank_segment(const lp_id *id,Datum path,Datum mask,void *ctx){
    BlankBatch *b=ctx;
    LexicalSkip *skip=b->skip;
    (void)mask;
    if (!path) return;
    ScopedGeo g=geo_of(path);
    bool blank=g.p.n>0;
    size_t start=b->children.n;
    for (size_t i=0;blank && i<g.p.n;i++) {
        lp_id child=lp_path_id(g.p,i);
        if (skip_whitespace(skip,&child)) continue;
        if (lp_tier0_codepoint(skip->t0,&child)>=0 ||
            (lp_idmap_find(skip->checked,&child)>=0 && lp_idmap_find(b->open,&child)<0))
            blank=false;
        else lp_push(&b->children,child);
    }
    if (!blank) b->children.n=start;
    else if (start==b->children.n) lp_idmap_put(skip->blanks,id,NULL);
    else {
        lp_idmap_put(b->open,id,NULL);
        lp_push(&b->tests,((BlankTest){*id,start,b->children.n}));
    }
    geo_free(&g);
}

static bool discover_blanks(LexicalSkip *skip,const lp_id *ids,size_t n){
    lp_vec(lp_id) pending={0};
    size_t old=lp_idmap_count(skip->checked);
    for (size_t i=0;i<n;i++) {
        if (lp_tier0_codepoint(skip->t0,ids+i)>=0) continue;
        bool fresh;
        lp_idmap_put(skip->checked,ids+i,&fresh);
        if (fresh) lp_push(&pending,ids[i]);
    }
    if (!pending.n) return false;
    size_t roots=pending.n;
    BlankBatch b={.skip=skip,.open=lp_idmap_new()};
    PG_TRY(); {
        while (pending.n || b.tests.n) {
            CHECK_FOR_INTERRUPTS();
            /* A sibling in this same set may be its nested separator. */
            if (pending.n) {
                for (size_t j=0;j<pending.n;j++) lp_idmap_put(b.open,pending.v+j,NULL);
                lp_pg_lookup_paths(pending.v,pending.n,false,blank_segment,&b);
            }
            pending.n=0;
            lp_idmap_clear(b.open);
            for (size_t j=0;j<b.tests.n;j++) lp_idmap_put(b.open,&b.tests.v[j].id,NULL);
            size_t kept=0;
            for (size_t j=0;j<b.tests.n;j++) {
                BlankTest test=b.tests.v[j];
                while (test.at<test.end && lp_idmap_find(skip->blanks,b.children.v+test.at)>=0)
                    test.at++;
                if (test.at==test.end) lp_idmap_put(skip->blanks,&test.id,NULL);
                else {
                    const lp_id *child=b.children.v+test.at;
                    bool fresh;
                    lp_idmap_put(skip->checked,child,&fresh);
                    if (fresh) {
                        lp_push(&pending,*child);
                        lp_idmap_put(b.open,child,NULL);
                    }
                    if (lp_idmap_find(b.open,child)>=0) b.tests.v[kept++]=test;
                }
            }
            if (!pending.n && kept==b.tests.n && kept)
                ereport(ERROR,(errmsg("cyclic separator composition")));
            b.tests.n=kept;
        }
    } PG_FINALLY(); {
        lp_idmap_free(b.open);
        lp_vec_free(&b.tests);
        lp_vec_free(&b.children);
    } PG_END_TRY();
    lp_vec_free(&pending);
    for (size_t i=0;i<roots;i++)
        if (lp_idmap_find(skip->blanks,lp_idmap_key(skip->checked,old+i))>=0) return true;
    return false;
}

bool lp_pg_continuation_label(const PgLabelEntry *entry){
    if (!entry || entry->is_hex || entry->len<=0) return false;
    const lp_layout *flags=lp_pg_flags();
    const lp_field *white=lp_flags_field(flags,"White_Space");
    size_t pos=0;
    uint32_t cp;
    while (lp_utf8_next((const uint8_t *)entry->text,(size_t)entry->len,&pos,&cp))
        if (!lp_flags_get(flags,cp,white)) return true;
    return false;
}

/* Continuation input uses UAX #29 occurrences, including separators.
 * The immediate children of a single word are its spelling. Looking for
 * that spelling as a sentence suffix answers a different question. */
static void continuation_segment(void *ctx, size_t off, size_t len, const lp_ref *ref){
    PgSegments *parts=ctx;
    (void)off; (void)len;
    if (parts->n>=PG_INT32_MAX)
        ereport(ERROR,(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),errmsg("continuation exceeds indexed ordinal range")));
    lp_push(parts,ref->id);
}

void lp_pg_continuation_text(text *prompt, PgSegments *parts){
    lp_text_segments(lp_pg_text_context(),(const uint8_t *)VARDATA_ANY(prompt),
                     VARSIZE_ANY_EXHDR(prompt),continuation_segment,parts);
}

void lp_pg_continuation_topic(const lp_id *topic, PgSegments *parts){
    /* Only the input handle needs segmentation. Confirm its identity on a
     * round trip before using text positions. An opaque or differently
     * nested composition remains one handle, including in a mixed context. */
    size_t base=parts->n;
    lp_idmap *input=lp_idmap_sized(sizeof(PgLabelEntry));
    PG_TRY(); {
        lp_pg_realize_labels_map(topic,1,0,false,CurrentMemoryContext,input);
        const PgLabelEntry *e=lp_idmap_lookup(input,topic);
        if (e && !e->is_hex && e->len>0) {
            lp_ref root=lp_text_segments(lp_pg_text_context(),(const uint8_t *)e->text,
                                         e->len,continuation_segment,parts);
            if (!lp_id_eq(&root.id,topic)) parts->n=base;
        }
        if (parts->n==base) {
            if (base>=PG_INT32_MAX)
                ereport(ERROR,(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),errmsg("continuation exceeds indexed ordinal range")));
            lp_push(parts,*topic);
        }
    } PG_FINALLY(); {
        lp_idmap_free(input);
    } PG_END_TRY();
}

static int cmp_comp_acc(const void *pa, const void *pb){
    const PgCompAcc *a=pa, *b=pb;
    if (a->best_span!=b->best_span) return a->best_span>b->best_span ? -1 : 1;
    if (a->total_times!=b->total_times) return a->total_times>b->total_times ? -1 : 1;
    if (a->total_paths!=b->total_paths) return a->total_paths>b->total_paths ? -1 : 1;
    return memcmp(a->id.b,b->id.b,sizeof(lp_id));
}

/* An exact match ending at a container boundary can continue in its
 * parent. Read the union once, in reverse, keeping runs compressed.
 * Preserve the sibling handle at this level of composition. */
static void parent_successors(const PgHolderHit *hit,void *ctx){
    SuffixScan *scan=ctx;
    if (!hit->path || hit->hub) ereport(ERROR,(errmsg("incomplete parent scan")));
    ScopedGeo g=geo_of(hit->path);
    lp_id after={{0}};
    bool have=false;
    MemoryContext old=MemoryContextSwitchTo(scan->owner);
    ++scan->epoch;
    /* A parent can also contain the suffix directly. Both placements
     * contribute occurrences, but a given successor gets one vote from
     * this path. Reuse the packed parent already in hand for the overlap. */
    if (lp_idmap_find(scan->direct,&hit->entity)>=0) {
        size_t n=couple_path_successors(g.p,scan->ids+scan->start,(size_t)(scan->n-scan->start),
                                 scan->skip,&scan->out,NULL);
        for (size_t i=0;i<n;i++) {
            PgCompAcc *a=lp_idmap_lookup(scan->observed,scan->out.v+i);
            if (a) a->last_path=scan->epoch;
        }
    }
    for (size_t k=g.p.n;k--;) {
        lp_id child=lp_path_id(g.p,k);
        bool blank=skip_whitespace(scan->skip,&child);
        const int32 *span=lp_idmap_lookup(scan->ascend,&child);
        if (span) {
            int64 run=lp_path_run(g.p,k);
            if (have) lp_pg_observed_successor(scan,&after,*span,blank ? run : 1);
            if (!blank && run>1) lp_pg_observed_successor(scan,&child,*span,run-1);
        }
        if (!blank) { after=child; have=true; }
    }
    MemoryContextSwitchTo(old);
    geo_free(&g);
}

void lp_pg_collect_continuations(const lp_id *ids, int n, lp_idmap *acc){
    if (n<=0) return;
    const lp_layout *fl=lp_pg_flags();
    LexicalSkip skip={.t0=lp_pg_tier0(),.flags=fl,.white=fl ? lp_flags_field(fl,"White_Space") : NULL};
    if (!skip.t0 || !skip.white) ereport(ERROR,(errmsg("continuations require the Unicode ROM and White_Space field")));
    skip.blanks=lp_idmap_new(); skip.checked=lp_idmap_new();
    discover_blanks(&skip,ids,(size_t)n);
    int start=n-1;
    while (start>=0 && skip_whitespace(&skip,ids+start)) start--;
    if (start<0) { lp_idmap_free(skip.checked); lp_idmap_free(skip.blanks); return; }
    /* Keep every trailing separator in the ordered suffix. When a
     * preceding content handle exists, intersect its postings with the
     * separators before looking for parent continuations. A separator
     * by itself is still an addressable observation. */
    for (int i=start;i>=0;i--) {
        int64_t cp=lp_tier0_codepoint(skip.t0,ids+i);
        if (skip_whitespace(&skip,ids+i) ||
            (cp>=0 && lp_is_separator_cp(fl,(uint32_t)cp))) continue;
        start=i;
        break;
    }
    int16 *tiers=palloc(sizeof(int16)*(size_t)n);
    lp_pg_lookup_entity_tiers(ids,(size_t)n,tiers);
    SuffixScan scan={.ids=ids,.tiers=tiers,.n=n,.start=start,.owner=CurrentMemoryContext,
                     .wanted=lp_idmap_sized(sizeof(uint64)),.skip=&skip,.observed=acc,
                     .ascend=lp_idmap_sized(sizeof(int32)),.direct=lp_idmap_new()};
    PG_TRY(); {
        /* Each extra pass requires a previously unseen blank segment.
         * New boundaries can expose another separator or parent. Do not
         * retain counts from a pass whose successor set changed. */
        do {
            lp_idmap_clear(acc);
            lp_idmap_clear(scan.ascend);
            lp_idmap_clear(scan.direct);
            /* A singleton is already the exact key of the suffix scan.
             * Re-adding it here would count all its direct successors twice. */
            if (start>0 || start<n-1) {
                lp_id comp;
                int end=n;
                while (end>start+1 && skip_whitespace(&skip,ids+end-1)) end--;
                if (end>1) {
                    lp_id_compose(ids,(size_t)end,&comp);
                    *(int32 *)lp_idmap_get(scan.ascend,&comp,NULL)=end;
                }
            }
            int16 floor=tiers[start];
            for (int i=start+1;i<n;i++) floor=Max(floor,tiers[i]);
            lp_pg_scan_suffixes(&scan,floor);
            size_t na=lp_idmap_count(scan.ascend);
            if (na>PG_INT32_MAX)
                ereport(ERROR,(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),errmsg("too many ascent operands for GIN")));
            if (na) lp_pg_holders_direct(lp_idmap_keys(scan.ascend),(int)na,NULL,0,false,-1,-1,2,0,0,
                                         parent_successors,&scan);
        } while (discover_blanks(&skip,lp_idmap_keys(acc),lp_idmap_count(acc)));
    } PG_FINALLY(); {
        lp_idmap_free(skip.checked);
        lp_idmap_free(skip.blanks);
        lp_idmap_free(scan.ascend);
        lp_idmap_free(scan.direct);
        lp_idmap_free(scan.wanted);
        lp_vec_free(&scan.out);
        pfree(tiers);
    } PG_END_TRY();
}

PG_FUNCTION_INFO_V1(laplace_completions);
Datum laplace_completions(PG_FUNCTION_ARGS){
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_completions", &td);
    if (PG_ARGISNULL(0)) PG_RETURN_NULL();
    text *prompt = PG_GETARG_TEXT_PP(0);
    int32 lim = (PG_NARGS() > 1 && !PG_ARGISNULL(1)) ? PG_GETARG_INT32(1) : 16;
    if (lim <= 0 || VARSIZE_ANY_EXHDR(prompt) <= 0) PG_RETURN_NULL();

    MemoryContext cctx = AllocSetContextCreate(CurrentMemoryContext, "laplace_completions", ALLOCSET_DEFAULT_SIZES);
    lp_idmap *acc = lp_idmap_sized(sizeof(PgCompAcc));
    lp_idmap *labels = lp_idmap_sized(sizeof(PgLabelEntry));

    PG_TRY(); {
        PgSegments parts={0};
        lp_pg_continuation_text(prompt,&parts);
        lp_pg_collect_continuations(parts.v,(int)parts.n,acc);
        lp_vec_free(&parts);

        size_t ncand = lp_idmap_count(acc);
        if (ncand > 0) {
            PgCompAcc *rows = MemoryContextAlloc(cctx, sizeof(PgCompAcc) * ncand);
            for (size_t i = 0; i < ncand; i++) rows[i] = *(const PgCompAcc *)lp_idmap_at(acc, i);
            lp_sort(rows, ncand, sizeof(PgCompAcc), cmp_comp_acc);

            /* Blank and unresolved labels do not count toward the requested rows. */
            size_t lcap = ncand;
            size_t batch=Min(lcap,(size_t)lim), loaded=0;
            lp_id *lids=MemoryContextAlloc(cctx,sizeof(lp_id)*batch);
            /* Realize ranked pages until enough eligible rows have been emitted.
             * Page width never suppresses an observation or a later eligible label. */
            int32 emitted=0;
            for (size_t i=0; i<lcap && emitted<lim; i++) {
                if (i==loaded) {
                    size_t take=Min(batch,lcap-i);
                    for (size_t j=0;j<take;j++) lids[j]=rows[i+j].id;
                    lp_pg_realize_labels_map(lids,take,0,false,cctx,labels);
                    loaded+=take;
                }
                const PgLabelEntry *le=lp_idmap_lookup(labels,&rows[i].id);
                if (!lp_pg_continuation_label(le)) continue;
                text *t_lbl = cstring_to_text_with_len(le->text, le->len);
                Datum v[5] = {
                    PointerGetDatum(bytes_datum(rows[i].id.b, sizeof(lp_id))),
                    PointerGetDatum(t_lbl),
                    Int32GetDatum(rows[i].best_span),
                    Int64GetDatum(rows[i].total_times),
                    Int64GetDatum(rows[i].total_paths)
                };
                bool nl[5] = { false, false, false, false, false };
                set_put(fcinfo, ts, td, v, nl);
                pfree(DatumGetPointer(v[0]));
                pfree(t_lbl);
                emitted++;
            }
        }
    } PG_FINALLY(); {
        lp_idmap_free(labels);
        lp_idmap_free(acc);
        MemoryContextDelete(cctx);
    } PG_END_TRY();
    PG_RETURN_NULL();
}

typedef struct {
    lp_id id;
    int64 times;
    int64 paths;
    uint64 seed_tie;
} WalkContRow;

static int cmp_walk_cont(const void *pa, const void *pb){
    const WalkContRow *a = pa, *b = pb;
    if (a->paths != b->paths) return a->paths > b->paths ? -1 : 1;
    if (a->times != b->times) return a->times > b->times ? -1 : 1;
    if (a->seed_tie != b->seed_tie) return a->seed_tie < b->seed_tie ? -1 : 1;
    return memcmp(a->id.b, b->id.b, sizeof(lp_id));
}

PG_FUNCTION_INFO_V1(laplace_walk_continuations);
Datum laplace_walk_continuations(PG_FUNCTION_ARGS){
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_walk_continuations", &td);
    if (PG_ARGISNULL(0)) PG_RETURN_NULL();
    bytea *topic_b = PG_GETARG_BYTEA_PP(0);
    if (VARSIZE_ANY_EXHDR(topic_b) != sizeof(lp_id))
        ereport(ERROR, (errcode(ERRCODE_INVALID_BINARY_REPRESENTATION),
                        errmsg("laplace_walk_continuations: topic must be 16 bytes")));
    lp_id topic;
    memcpy(topic.b, VARDATA_ANY(topic_b), sizeof(lp_id));

    int32 steps = (PG_NARGS() > 1 && !PG_ARGISNULL(1)) ? PG_GETARG_INT32(1) : 8;
    int32 max_stride = (PG_NARGS() > 2 && !PG_ARGISNULL(2)) ? PG_GETARG_INT32(2) : 0;
    double spread = (PG_NARGS() > 3 && !PG_ARGISNULL(3)) ? PG_GETARG_FLOAT8(3) : 0.25;
    int32 breadth = (PG_NARGS() > 4 && !PG_ARGISNULL(4)) ? PG_GETARG_INT32(4) : 32;
    if (steps < 1 || breadth < 1 || max_stride < 0 || !(spread >= 0.0 && spread <= 1.0))
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE), errmsg("invalid continuation controls")));
    bool has_seed = (PG_NARGS() > 5 && !PG_ARGISNULL(5));
    uint64 seed = has_seed ? (uint64)PG_GETARG_INT64(5) : 0;

    MemoryContext wctx = AllocSetContextCreate(CurrentMemoryContext, "laplace_walk_continuations", ALLOCSET_DEFAULT_SIZES);
    lp_idmap *acc = lp_idmap_sized(sizeof(PgCompAcc));
    lp_idmap *labels = lp_idmap_sized(sizeof(PgLabelEntry));

    PG_TRY(); {
        PgSegments parts={0};
        lp_pg_continuation_topic(&topic,&parts);
        const lp_id *seq=parts.v;
        int seq_n=(int)parts.n;
        if (max_stride > 0 && seq_n > max_stride) {
            seq += (seq_n - max_stride);
            seq_n = max_stride;
        }
        lp_pg_collect_continuations(seq, seq_n, acc);
        lp_vec_free(&parts);

        size_t ncand = lp_idmap_count(acc);
        if (ncand > 0) {
            int64 max_t = 0;
            for (size_t i = 0; i < ncand; i++) {
                const PgCompAcc *a = lp_idmap_at(acc, i);
                if (a->total_times > max_t) max_t = a->total_times;
            }
            double floor_t = (double)max_t * (1.0 - spread);
            WalkContRow *rows = MemoryContextAlloc(wctx, sizeof(WalkContRow) * ncand);
            size_t nr = 0;
            for (size_t i = 0; i < ncand; i++) {
                const PgCompAcc *a = lp_idmap_at(acc, i);
                if (max_t > 0 && (double)a->total_times + 1e-9 < floor_t) continue;
                uint64 tie = 0;
                if (has_seed) {
                    uint8 buf[24];
                    memcpy(buf, a->id.b, 16);
                    memcpy(buf + 16, &seed, 8);
                    tie = lp_hash_bytes(buf, 24);
                }
                rows[nr++] = (WalkContRow){ a->id, a->total_times, a->total_paths, tie };
            }
            if (nr > 0) {
                lp_sort(rows, nr, sizeof(WalkContRow), cmp_walk_cont);
                size_t lcap = nr;
                size_t batch=Min(lcap,(size_t)breadth), loaded=0;
                lp_id *lids=MemoryContextAlloc(wctx,sizeof(lp_id)*batch);
                /* Realize ranked pages until enough eligible rows have been emitted.
                 * Page width never suppresses an observation or a later eligible label. */
                int32 emitted=0;
                for (size_t i=0; i<lcap && emitted<steps; i++) {
                    if (i==loaded) {
                        size_t take=Min(batch,lcap-i);
                        for (size_t j=0;j<take;j++) lids[j]=rows[i+j].id;
                        lp_pg_realize_labels_map(lids,take,0,false,wctx,labels);
                        loaded+=take;
                    }
                    const PgLabelEntry *le=lp_idmap_lookup(labels,&rows[i].id);
                    if (!lp_pg_continuation_label(le)) continue;
                    text *t_rep=cstring_to_text_with_len(le->text,le->len);
                    Datum v[3] = {
                        PointerGetDatum(t_rep),
                        Float8GetDatum((double)rows[i].times),
                        Int64GetDatum(rows[i].paths)
                    };
                    bool nl[3] = { false, false, false };
                    set_put(fcinfo, ts, td, v, nl);
                    pfree(t_rep);
                    emitted++;
                }
            }
        }
    } PG_FINALLY(); {
        lp_idmap_free(labels);
        lp_idmap_free(acc);
        MemoryContextDelete(wctx);
    } PG_END_TRY();
    PG_RETURN_NULL();
}

