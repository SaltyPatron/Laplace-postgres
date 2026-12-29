#include "lexical_internal.h"

void lp_pg_lex_parse_bytea_id(bytea *b, const char *fn_name, const char *arg_name, lp_id *out)
{
    size_t len = (size_t)VARSIZE_ANY_EXHDR(b);
    if (len != sizeof(lp_id))
        ereport(ERROR, (errcode(ERRCODE_INVALID_BINARY_REPRESENTATION),
                        errmsg("%s: %s must be 16 bytes (got %zu)", fn_name, arg_name, len)));
    memcpy(out->b, VARDATA_ANY(b), sizeof(lp_id));
}

/* Parse a 1-D text[] of relation names into deduplicated BLAKE3 text IDs.
 * Fail loud on >1-D arrays, NULL elements, or empty/unhashable names. */
lp_id *lp_pg_lex_parse_relation_names(ArrayType *arr, const char *fn_name, const char *arg_name, int *out_n)
{
    if (ARR_NDIM(arr) > 1)
        ereport(ERROR, (errcode(ERRCODE_ARRAY_SUBSCRIPT_ERROR),
                        errmsg("%s: %s must be a 1-D text[]", fn_name, arg_name)));
    Datum *elems = NULL;
    bool *nulls = NULL;
    int n = 0;
    deconstruct_array(arr, TEXTOID, -1, false, TYPALIGN_INT, &elems, &nulls, &n);
    if (n <= 0) {
        if (elems) pfree(elems);
        if (nulls) pfree(nulls);
        *out_n = 0;
        return NULL;
    }
    lp_text *tx = lp_pg_text_context();
    lp_id *ids = palloc(sizeof(lp_id) * (Size)n);
    for (int i = 0; i < n; i++) {
        if (nulls[i]) {
            pfree(ids); pfree(elems); pfree(nulls);
            ereport(ERROR, (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
                            errmsg("%s: %s cannot contain NULL elements", fn_name, arg_name)));
        }
        text *t = DatumGetTextPP(elems[i]);
        int tlen = VARSIZE_ANY_EXHDR(t);
        if (tlen <= 0 || !lp_text_id(tx, VARDATA_ANY(t), (size_t)tlen, &ids[i])) {
            pfree(ids); pfree(elems); pfree(nulls);
            ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                            errmsg("%s: %s contains an empty or invalid UTF-8 relation name", fn_name, arg_name)));
        }
    }
    if (elems) pfree(elems);
    if (nulls) pfree(nulls);
    *out_n = (int)lp_ids_unique(ids, (size_t)n);
    return ids;
}

text *lp_pg_lex_label_text_or_hex(lp_idmap *label_map, const lp_id *id)
{
    const PgLabelEntry *le = lp_idmap_lookup(label_map, id);
    if (le)
        return cstring_to_text_with_len(le->text, le->len);
    char hex[33];
    lp_id_hex(id, hex);
    return cstring_to_text_with_len(hex, 32);
}

int lp_pg_lex_utf8_trunc(const char *s, int len, int32 max_bytes)
{
    if (max_bytes <= 0 || len <= max_bytes) return len;
    return (int)lp_utf8_truncate(s, (size_t)len, (size_t)max_bytes);
}

/* ---------------------------------------------------------------- shared sense/synset bridge discovery */

static void bridge_record(lp_idmap *by_id, const lp_id *target, const lp_id *via_claim,
                          double conf, int64 matches)
{
    bool fresh = false;
    BridgeAnchor *ba = lp_idmap_get(by_id, target, &fresh);
    if (fresh || conf > ba->confidence ||
        (conf == ba->confidence && matches > ba->matches) ||
        (conf == ba->confidence && matches == ba->matches &&
         memcmp(via_claim->b, ba->via_claim.b, sizeof(lp_id)) < 0)) {
        ba->bridge_id = *target;
        ba->via_claim = *via_claim;
        ba->confidence = conf;
        ba->matches = matches;
    }
}

static int lex_position(const PgClaimHit *hit,const LexBatch *b){
    if (hit->i<1 || hit->i>b->count)
        ereport(ERROR,(errmsg("invalid lexical input ordinal")));
    return (int)(hit->i-1);
}

static void bridge_hit(const PgClaimHit *hit,void *context){
    LexBatch *b=context;
    int pos=lex_position(hit,b);
    int root=b->origins ? b->origins[pos].root : pos;
    ScopedGeo g=geo_of(hit->path);
    lp_claim_parts parts;
    bool ok=lp_claim_decode(g.p,&parts);
    geo_free(&g);
    if (!ok || (parts.arity!=2 && parts.arity!=3))
        ereport(ERROR,(errmsg("unexpected lexical bridge arity")));
    bool sense=parts.arity==3 && !b->origins;
    const lp_id *other=parts.arity==2 ? &parts.subj : &parts.obj;
    if (!sense && lp_id_eq(other,b->terms+root)) return;
    bridge_record(sense ? b->roots[root].senses : b->roots[root].bridges,other,&hit->entity,
                  lex_confidence(hit->rating,hit->deviation),hit->matches);
}

static int bridge_inputs(LexBatch *batch,bool senses,lp_id **ids,LexOrigin **origins){
    size_t count=0;
    for (int i=0;i<batch->count;i++) {
        LexRoot *r=batch->roots+i;
        size_t n=lp_idmap_count(senses ? r->senses : r->bridges);
        if (n>MaxAllocSize/sizeof(LexOrigin)-count)
            ereport(ERROR,(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),errmsg("lexical associations exceed addressable memory")));
        count+=n;
    }
    if (!count) return 0;
    *ids=palloc(count*sizeof(lp_id));
    *origins=palloc(count*sizeof(LexOrigin));
    size_t at=0;
    for (int i=0;i<batch->count;i++) {
        LexRoot *r=batch->roots+i;
        lp_idmap *map=senses ? r->senses : r->bridges;
        for (size_t j=0;j<lp_idmap_count(map);j++) {
            const BridgeAnchor *via=lp_idmap_at(map,j);
            (*ids)[at]=via->bridge_id;
            (*origins)[at++]=(LexOrigin){i,*via};
        }
    }
    return (int)count;
}

void lp_pg_lex_bridges(LexBatch *batch,bool include_binary,LexScope *scope){
    lp_mask mask=lp_pg_kind_mask(LP_KIND_CLAIM);
    lp_text *tx=lp_pg_text_context();
    lp_id relations[3];
    if (!lp_text_id(tx,"lexical sense",13,relations) ||
        !lp_text_id(tx,"sense",5,relations+1) ||
        !lp_text_id(tx,"reference",9,relations+2))
        ereport(ERROR,(errmsg("cannot resolve lexical relation handles")));
    lp_pg_claims_each_direct(batch->terms,batch->count,-1,mask,NULL,0,1,relations,
                             lengthof(relations),3,NULL,0,bridge_hit,batch);
    /* A sense may be an endpoint itself, or carry a structured concept.
     * Include both routes and retain the backing claim on each. */
    lp_id *ids=NULL;
    LexOrigin *owners=NULL;
    int n=bridge_inputs(batch,true,&ids,&owners);
    if (n) {
        lp_idmap *physical=lp_idmap_sized(sizeof(lp_claim_parts));
        PG_TRY(); {
            lp_pg_language_tuples(ids,n,physical);
            int kept=0;
            for (int i=0;i<n;i++) {
                const LexOrigin *o=owners+i;
                const lp_claim_parts *tuple=lp_idmap_lookup(physical,ids+i);
                const lp_id *concept=NULL;
                /* A witnessed roleset, for example, is a valid endpoint in
                 * its own right. Only a bound lexical tuple supplies another. */
                if (tuple && tuple->arity==3 && lp_id_eq(&tuple->subj,batch->terms+o->root)) {
                    if (scope && scope->language.active &&
                        lp_idmap_find(scope->language.lang_set,&tuple->rel)<0) continue;
                    concept=&tuple->obj;
                }
                ids[kept]=ids[i];
                owners[kept++]=*o;
                const lp_id *targets[]={ids+i,concept};
                for (size_t j=0;j<lengthof(targets);j++)
                    if (targets[j] && !lp_id_eq(targets[j],batch->terms+o->root))
                        bridge_record(batch->roots[o->root].bridges,targets[j],&o->via.via_claim,
                                      o->via.confidence,o->via.matches);
            }
            n=kept;
        } PG_FINALLY(); {
            lp_idmap_free(physical);
        } PG_END_TRY();
        LexBatch refs={batch->roots,batch->terms,owners,n};
        if (n) lp_pg_claims_each_direct(ids,n,-1,mask,NULL,0,1,relations+2,1,3,NULL,0,bridge_hit,&refs);
        pfree(ids);pfree(owners);
    }
    if (include_binary)
        lp_pg_claims_each_direct(batch->terms,batch->count,-1,mask,NULL,0,2,NULL,0,2,NULL,0,
                                 bridge_hit,batch);
}

void lp_pg_lex_discover_sense_bridges(const lp_id *term,bool include_binary,lp_idmap *bridges){
    LexRoot root={.senses=lp_idmap_sized(sizeof(BridgeAnchor)),.bridges=bridges};
    LexBatch batch={&root,term,NULL,1};
    PG_TRY(); { lp_pg_lex_bridges(&batch,include_binary,NULL); }
    PG_FINALLY(); { lp_idmap_free(root.senses); } PG_END_TRY();
}



/* ---------------------------------------------------------------- 1. laplace_lexical_resolve */

typedef struct {
    int32 hop;
    lp_id subject;
    lp_id relation;
    lp_id target;
    lp_id claim;
    bool has_via;
    lp_id via_claim;
    double rating;
    double deviation;
    double confidence;
    int64 matches;
    int64 witnesses;
} LexRow;

/* The proof still names the whole [description, language] package.
 * Realize its content handle with the rest of the final label set. */
static const lp_id *lex_reading_content(const LexRow *row,const LexScope *scope,lp_idmap *tuples)
{
    if (tuples && lp_idmap_find(scope->descriptions,&row->relation)>=0) {
        const lp_claim_parts *p=lp_idmap_lookup(tuples,&row->target);
        if (p && p->arity==2) return &p->subj;
    }
    return &row->target;
}

static void lex_add_row(lp_idmap *by_claim, const LexRow *cand)
{
    bool fresh = false;
    LexRow *dst = lp_idmap_get(by_claim, &cand->claim, &fresh);
    if (fresh || cand->hop < dst->hop ||
        (cand->hop == dst->hop && cand->confidence > dst->confidence) ||
        (cand->hop == dst->hop && cand->confidence == dst->confidence && cand->matches > dst->matches)) {
        *dst = *cand;
    }
}

static void lex_claim_hit(const PgClaimHit *hit, void *context)
{
    LexBatch *batch = context;
    int pos = lex_position(hit, batch);
    int root = batch->origins ? batch->origins[pos].root : pos;
    ScopedGeo g = geo_of(hit->path);
    lp_claim_parts parts;
    bool ok = lp_claim_decode(g.p, &parts);
    geo_free(&g);
    if (!ok || parts.arity != 3)
        ereport(ERROR, (errmsg("unexpected lexical claim arity")));
    if (lp_id_eq(&parts.obj, batch->terms + root)) return;
    LexRow row = {
        .hop = batch->origins ? 2 : 1,
        .subject = parts.subj,
        .relation = parts.rel,
        .target = parts.obj,
        .claim = hit->entity,
        .has_via = false,
        .rating = hit->rating,
        .deviation = hit->deviation,
        .confidence = lex_confidence(hit->rating, hit->deviation),
        .matches = hit->matches,
        .witnesses = hit->matches
    };
    if (batch->origins) {
        row.has_via = true;
        row.via_claim = batch->origins[pos].via.via_claim;
    }
    lex_add_row(batch->roots[root].by_claim, &row);
}

static int cmp_lex_row(const void *a, const void *b)
{
    const LexRow *x = a, *y = b;
    bool nx = isnan(x->confidence), ny = isnan(y->confidence);
    if (nx != ny) return nx ? 1 : -1;
    if (x->confidence != y->confidence) return x->confidence > y->confidence ? -1 : 1;
    if (x->matches != y->matches) return x->matches > y->matches ? -1 : 1;
    if (x->hop != y->hop) return x->hop < y->hop ? -1 : 1;
    return memcmp(x->claim.b, y->claim.b, sizeof(lp_id));
}

typedef struct {
    lp_id claim;
    lp_id trunk;
} LexAttPair;

static int cmp_lex_att_pair(const void *a, const void *b)
{
    const LexAttPair *x = a, *y = b;
    int c = memcmp(x->claim.b, y->claim.b, sizeof(lp_id));
    return c ? c : memcmp(x->trunk.b, y->trunk.b, sizeof(lp_id));
}

/* Only the qualified reading subjects supply POS. A spelling's union of
 * possible roles must not be copied onto each of its senses. */
static void lex_reading_roles(lp_idmap *subjects,lp_idmap *masks)
{
    const lp_highway *hw=lp_pg_highway();
    const lp_bank *upos=lp_highway_bank(hw,"upos");
    if (!upos || !upos->flags || !upos->list)
        ereport(ERROR,(errmsg("the active highway lacks the UPOS flag bank")));
    lp_pg_lookup_entity_masks(lp_idmap_keys(subjects),lp_idmap_count(subjects),masks);
    uint32 limit=Min(upos->width,upos->list->count);
    Datum *names=palloc_array(Datum,limit);
    for (size_t i=0;i<lp_idmap_count(subjects);i++) {
        const PgEntityMeta *m=lp_idmap_lookup(masks,lp_idmap_key(subjects,i));
        int n=0;
        for (uint32 slot=0;m && m->present && slot<limit;slot++) {
            if (!lp_mask_has((lp_mask)m->mask,upos,slot)) continue;
            const char *name=lp_highway_identifier(hw,upos->list,slot);
            if (!name || !*name) ereport(ERROR,(errmsg("unnamed UPOS slot %u",slot)));
            names[n++]=CStringGetTextDatum(name);
        }
        *(ArrayType **)lp_idmap_at(subjects,i)=n ?
            construct_array(names,n,TEXTOID,-1,false,TYPALIGN_INT) : construct_empty_array(TEXTOID);
        for (int j=0;j<n;j++) pfree(DatumGetPointer(names[j]));
    }
    pfree(names);
}

PG_FUNCTION_INFO_V1(laplace_lexical_resolve);
Datum laplace_lexical_resolve(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_lexical_resolve", &td);

    if (PG_ARGISNULL(0)) PG_RETURN_NULL();
    bool many = get_fn_expr_argtype(fcinfo->flinfo, 0) == BYTEAARRAYOID;
    bool reading_roles=many && td->natts==16;
    if (!reading_roles && td->natts != (many ? 15 : 14))
        ereport(ERROR, (errmsg("lexical resolver result does not match its input signature")));
    lp_id scalar, *input = &scalar;
    int nin = 1;
    if (many)
        input = lp_pg_parse_bytea_ids(PG_GETARG_ARRAYTYPE_P(0), &nin, "laplace_lexical_resolve", true, false);
    else
        lp_pg_lex_parse_bytea_id(PG_GETARG_BYTEA_PP(0), "laplace_lexical_resolve", "term", &scalar);

    bool all = PG_NARGS() < 3 || PG_ARGISNULL(2);
    int32 lim = all ? 0 : PG_GETARG_INT32(2);
    int32 max_text = (PG_NARGS() > 3 && !PG_ARGISNULL(3)) ? PG_GETARG_INT32(3) : 0;
    if (lim < 0)
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_lexical_resolve: lim must be >= 0 (got %d)", lim)));
    if (max_text < 0)
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_lexical_resolve: max_text must be >= 0 (got %d)", max_text)));

    bool has_rels = (PG_NARGS() > 1 && !PG_ARGISNULL(1));
    int nrels = 0;
    lp_id *rel_ids = has_rels
        ? lp_pg_lex_parse_relation_names(PG_GETARG_ARRAYTYPE_P(1), "laplace_lexical_resolve", "relation_names", &nrels)
        : NULL;
    if (!nin || (!all && lim == 0) || (has_rels && nrels == 0)) {
        if (rel_ids) pfree(rel_ids);
        PG_RETURN_NULL();
    }

    MemoryContext lctx = AllocSetContextCreate(CurrentMemoryContext, "laplace_lexical_resolve", ALLOCSET_DEFAULT_SIZES);
    lp_idmap *witness_counts = lp_idmap_sized(sizeof(int64));
    lp_idmap *subjects=reading_roles ? lp_idmap_sized(sizeof(ArrayType *)) : NULL;
    lp_idmap *masks=reading_roles ? lp_idmap_sized(sizeof(PgEntityMeta)) : NULL;
    lp_idmap *tuples=reading_roles ? lp_idmap_sized(sizeof(lp_claim_parts)) : NULL;
    lp_idmap *label_map = lp_idmap_sized(sizeof(PgLabelEntry));
    lp_idmap *distinct = lp_idmap_new(), *claims = lp_idmap_new(), *lbl_ids = lp_idmap_new();
    int *ordinal = palloc_array(int, nin);
    for (int i = 0; i < nin; i++)
        ordinal[i] = (int)lp_idmap_put(distinct, input + i, NULL);
    int n = (int)lp_idmap_count(distinct);
    LexRoot *roots = palloc0_array(LexRoot, n);
    LexBatch batch = {roots, lp_idmap_keys(distinct), NULL, n};
    LexScope *scope = palloc0_object(LexScope);
    /* The PG_FINALLY block must see the current vector after longjmp. */
    lp_vec(LexRow) *ranked = palloc0(sizeof(*ranked));

    PG_TRY();
    {
        if (PG_NARGS() > 4 && !PG_ARGISNULL(4)) {
            text *lang=PG_GETARG_TEXT_PP(4);
            lp_pg_ro_pref_lang_init(&scope->language,VARDATA_ANY(lang),VARSIZE_ANY_EXHDR(lang),lctx);
        }
        if (scope->language.active || reading_roles) {
            scope->descriptions=lp_idmap_new();
            scope->lexical=lp_idmap_new();
            lp_pg_ro_build_desc_rels(scope->descriptions);
            lp_pg_ro_build_lex_rels(scope->lexical);
            scope->has_language=lp_text_id(lp_pg_text_context(),"language",8,&scope->language_id);
        }
        for (int i = 0; i < n; i++) {
            roots[i].senses = lp_idmap_sized(sizeof(BridgeAnchor));
            roots[i].bridges = lp_idmap_sized(sizeof(BridgeAnchor));
            roots[i].by_claim = lp_idmap_sized(sizeof(LexRow));
        }
        /* One indexed read per relation/direction across the whole input.
         * Resolve direct claims and sense-mediated claims before ranking. */
        lp_mask mask = lp_pg_kind_mask(LP_KIND_CLAIM);
        lp_pg_claims_each_direct(batch.terms, n, -1, mask, NULL, 0, 1, rel_ids, nrels,
                                 3, NULL, 0, lex_claim_hit, &batch);
        lp_pg_lex_bridges(&batch, true, scope);
        lp_id *ids = NULL;
        LexOrigin *owners = NULL;
        int nb = bridge_inputs(&batch, false, &ids, &owners);
        if (nb) {
            LexBatch reached = {roots, batch.terms, owners, nb};
            lp_pg_claims_each_direct(ids, nb, -1, mask, NULL, 0, 1, rel_ids, nrels,
                                     3, NULL, 0, lex_claim_hit, &reached);
            pfree(ids);
            pfree(owners);
        }

        /* Resolve language evidence across all roots before taking any
         * per-occurrence prefix. Keep neutral targets with no language claim. */
        RfRawStrand *targets=NULL;
        if (scope->language.active || reading_roles) {
            size_t count=0;
            for (int i=0;i<n;i++)
                count=add_size(count,lp_idmap_count(roots[i].by_claim));
            if (count) {
                targets=palloc0_array(RfRawStrand,count);
                size_t at=0;
                for (int i=0;i<n;i++) {
                    lp_idmap *rows=roots[i].by_claim;
                    for (size_t j=0;j<lp_idmap_count(rows);j++) {
                        const LexRow *r=lp_idmap_at(rows,j);
                        targets[at].target=r->target;
                        targets[at++].relation=r->relation;
                    }
                }
                lp_pg_ro_score_strand_langs(targets,count,&scope->language,scope->descriptions,
                                             scope->lexical,&scope->language_id,scope->has_language,tuples);
            }
        }
        size_t offset=0;
        /* A requested output count is per occurrence. Witnesses and labels
         * are independent of occurrence and need only one lookup per key. */
        for (int i = 0; i < n; i++) {
            LexRoot *root = roots + i;
            size_t total = lp_idmap_count(root->by_claim);
            root->begin = ranked->n;
            for (size_t j = 0; j < total; j++) {
                if (targets && !targets[offset+j].lang_tier) continue;
                lp_push(ranked, *(LexRow *)lp_idmap_at(root->by_claim, j));
            }
            offset+=total;
            total=ranked->n-root->begin;
            if (total > 1)
                lp_sort(ranked->v + root->begin, total, sizeof(LexRow), cmp_lex_row);
            if (!all) ranked->n = root->begin + Min(total, (size_t)lim);
            root->end = ranked->n;
            for (size_t j = root->begin; j < root->end; j++) {
                const LexRow *r = ranked->v + j;
                lp_idmap_put(claims, &r->claim, NULL);
                lp_idmap_put(lbl_ids, &r->subject, NULL);
                if (subjects) lp_idmap_put(subjects,&r->subject,NULL);
                lp_idmap_put(lbl_ids, &r->relation, NULL);
                lp_idmap_put(lbl_ids, lex_reading_content(r,scope,tuples), NULL);
            }
        }
        if (targets) pfree(targets);
        size_t nclaims = lp_idmap_count(claims);
        if (nclaims > PG_INT32_MAX)
            ereport(ERROR, (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED), errmsg("lexical claim count exceeds index reader range")));
        if (nclaims) {
            if (subjects) lex_reading_roles(subjects,masks);
            PgAttrRows att = {0};
            lp_pg_read_attestation_pk(lp_idmap_keys(claims), (int)nclaims, NULL, &att, NULL);
            if (att.n > 0) {
                LexAttPair *pairs = palloc(sizeof(LexAttPair) * att.n);
                for (size_t i = 0; i < att.n; i++)
                    pairs[i] = (LexAttPair){ att.v[i].claim, att.v[i].trunk };
                if (att.n > 1) lp_sort(pairs, att.n, sizeof(LexAttPair), cmp_lex_att_pair);
                size_t i = 0;
                while (i < att.n) {
                    int64 wcnt = 1;
                    size_t j = i + 1;
                    while (j < att.n && lp_id_eq(&pairs[j].claim, &pairs[i].claim)) {
                        if (!lp_id_eq(&pairs[j].trunk, &pairs[j - 1].trunk)) wcnt++;
                        j++;
                    }
                    *(int64 *)lp_idmap_get(witness_counts, &pairs[i].claim, NULL) = wcnt;
                    i = j;
                }
                pfree(pairs);
            }
            lp_vec_free(&att);
            lp_pg_realize_labels_map(lp_idmap_keys(lbl_ids), lp_idmap_count(lbl_ids),
                                     max_text, false, lctx, label_map);
        }
        for (int k = 0; k < nin; k++) {
            const LexRoot *root = roots + ordinal[k];
            for (size_t i = root->begin; i < root->end; i++) {
                CHECK_FOR_INTERRUPTS();
                const LexRow *r = ranked->v + i;
                int64 wits = r->witnesses;
                const int64 *wc = lp_idmap_lookup(witness_counts, &r->claim);
                if (wc && *wc > 0) wits = *wc;

                text *t_subj = lp_pg_lex_label_text_or_hex(label_map, &r->subject);
                text *t_rel  = lp_pg_lex_label_text_or_hex(label_map, &r->relation);
                text *t_tgt  = lp_pg_lex_label_text_or_hex(label_map, lex_reading_content(r,scope,tuples));

                Datum v[16] = {
                    Int32GetDatum(r->hop),
                    lex_id_bytea(&r->subject),
                    PointerGetDatum(t_subj),
                    lex_id_bytea(&r->relation),
                    PointerGetDatum(t_rel),
                    lex_id_bytea(&r->target),
                    PointerGetDatum(t_tgt),
                    lex_id_bytea(&r->claim),
                    r->has_via ? lex_id_bytea(&r->via_claim) : (Datum)0,
                    Float8GetDatum(r->rating),
                    Float8GetDatum(r->deviation),
                    Float8GetDatum(r->confidence),
                    Int64GetDatum(r->matches),
                    Int64GetDatum(wits),
                    Int32GetDatum(k + 1),
                    subjects ? PointerGetDatum(*(ArrayType **)lp_idmap_lookup(subjects,&r->subject)) : (Datum)0
                };
                bool nl[16] = {
                    false, false, false, false, false, false, false, false,
                    !r->has_via, false, false, false, false, false
                };
                set_put(fcinfo, ts, td, v, nl);

                pfree(DatumGetPointer(v[1]));
                pfree(t_subj);
                pfree(DatumGetPointer(v[3]));
                pfree(t_rel);
                pfree(DatumGetPointer(v[5]));
                pfree(t_tgt);
                pfree(DatumGetPointer(v[7]));
                if (!nl[8]) pfree(DatumGetPointer(v[8]));
            }
        }
    }
    PG_FINALLY();
    {
        lp_vec_free(ranked);
        lp_pg_ro_pref_lang_free(&scope->language);
        if (scope->descriptions) lp_idmap_free(scope->descriptions);
        if (scope->lexical) lp_idmap_free(scope->lexical);
        for (int i = 0; i < n; i++) {
            lp_idmap_free(roots[i].senses);
            lp_idmap_free(roots[i].bridges);
            lp_idmap_free(roots[i].by_claim);
        }
        lp_idmap_free(distinct);
        lp_idmap_free(claims);
        lp_idmap_free(lbl_ids);
        lp_idmap_free(label_map);
        lp_idmap_free(witness_counts);
        if (subjects) lp_idmap_free(subjects);
        if (masks) lp_idmap_free(masks);
        if (tuples) lp_idmap_free(tuples);
        MemoryContextDelete(lctx);
        if (rel_ids) pfree(rel_ids);
    }
    PG_END_TRY();
    PG_RETURN_NULL();
}

