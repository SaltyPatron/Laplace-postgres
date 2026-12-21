/* Zero-SPI Native C lexical & taxonomy read operators retiring C# inline SQL CTE pyramids:
 *   - laplace_lexical_resolve: 1-hop direct + 2-hop sense/synset-bridged claim resolution
 *   - laplace_taxonomy_tree:   multi-depth upward & downward taxonomy traversal
 */
#include "read_ops_internal.h"
#include "catalog/pg_type.h"
#include "lib/stringinfo.h"
#include "utils/builtins.h"
#include <math.h>
#include <string.h>

/* ---------------------------------------------------------------- shared helpers */

static inline double lex_confidence(double rating, double deviation)
{
    lp_rating r = { rating, deviation, LP_GLICKO_VOLATILITY };
    return lp_confidence(&r, 2.0);
}

static inline Datum lex_id_bytea(const lp_id *id)
{
    return PointerGetDatum(bytes_datum(id->b, sizeof(lp_id)));
}

static void parse_bytea_id(bytea *b, const char *fn_name, const char *arg_name, lp_id *out)
{
    size_t len = (size_t)VARSIZE_ANY_EXHDR(b);
    if (len != sizeof(lp_id))
        ereport(ERROR, (errcode(ERRCODE_INVALID_BINARY_REPRESENTATION),
                        errmsg("%s: %s must be 16 bytes (got %zu)", fn_name, arg_name, len)));
    memcpy(out->b, VARDATA_ANY(b), sizeof(lp_id));
}

/* Parse a 1-D text[] of relation names into deduplicated BLAKE3 text IDs.
 * Fail loud on >1-D arrays, NULL elements, or empty/unhashable names. */
static lp_id *parse_relation_names(ArrayType *arr, const char *fn_name, const char *arg_name, int *out_n)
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

static text *label_text_or_hex(lp_idmap *label_map, const lp_id *id)
{
    const PgLabelEntry *le = lp_idmap_lookup(label_map, id);
    if (le)
        return cstring_to_text_with_len(le->text, le->len);
    char hex[33];
    lp_id_hex(id, hex);
    return cstring_to_text_with_len(hex, 32);
}

static int lex_utf8_trunc(const char *s, int len, int32 max_bytes)
{
    if (max_bytes <= 0 || len <= max_bytes) return len;
    return (int)lp_utf8_truncate(s, (size_t)len, (size_t)max_bytes);
}

/* ---------------------------------------------------------------- shared sense/synset bridge discovery */

typedef struct {
    lp_id bridge_id;
    lp_id via_claim;
    double confidence;
    int64 matches;
} BridgeAnchor;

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
/* The ordinal returned by claims_each identifies an input occurrence.
 * A sense shared by two subjects must carry both routes to the next read. */
typedef struct {
    lp_idmap *senses, *bridges, *by_claim;
    size_t begin, end;
} LexRoot;
typedef struct {
    int root;
    BridgeAnchor via;
} LexOrigin;
typedef struct {
    LexRoot *roots;
    const lp_id *terms;
    const LexOrigin *origins;
    int count;
} LexBatch;

static int lex_position(const PgClaimHit *hit,const LexBatch *b){
    if (hit->i<1 || hit->i>b->count)
        ereport(ERROR,(errmsg("invalid lexical input ordinal")));
    return (int)(hit->i-1);
}

static void bridge_hit(const PgClaimHit *hit,void *context){
    LexBatch *b=context;
    int pos=lex_position(hit,b);
    int root=b->origins ? b->origins[pos].root : pos;
    Geo g=geo_of(hit->path);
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

typedef struct {
    RfPrefLang language;
    lp_idmap *descriptions, *lexical;
    lp_id language_id;
    bool has_language;
} LexScope;

static void lex_bridges(LexBatch *batch,bool include_binary,LexScope *scope){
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

static void discover_sense_bridges(const lp_id *term,bool include_binary,lp_idmap *bridges){
    LexRoot root={.senses=lp_idmap_sized(sizeof(BridgeAnchor)),.bridges=bridges};
    LexBatch batch={&root,term,NULL,1};
    PG_TRY(); { lex_bridges(&batch,include_binary,NULL); }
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
    Geo g = geo_of(hit->path);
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
        parse_bytea_id(PG_GETARG_BYTEA_PP(0), "laplace_lexical_resolve", "term", &scalar);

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
        ? parse_relation_names(PG_GETARG_ARRAYTYPE_P(1), "laplace_lexical_resolve", "relation_names", &nrels)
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
        lex_bridges(&batch, true, scope);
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

                text *t_subj = label_text_or_hex(label_map, &r->subject);
                text *t_rel  = label_text_or_hex(label_map, &r->relation);
                text *t_tgt  = label_text_or_hex(label_map, lex_reading_content(r,scope,tuples));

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

/* ---------------------------------------------------------------- 2. laplace_taxonomy_tree */

typedef struct {
    int32 depth;
    lp_id parent;
    lp_id child;
    lp_id relation;
    lp_id claim;
    double rating;
    double deviation;
    double confidence;
    int64 matches;
} TaxEdge;

typedef lp_vec(TaxEdge) TaxEdgeVec;

typedef struct {
    const lp_id *frontier;
    int nfrontier;
    lp_id root;
    int32 depth;
    bool inverse;       /* false: [u, rel, v] -> child=v; true: [v, rel, u] -> child=v */
    lp_idmap *visited;
    lp_idmap *level_map; /* child -> TaxEdge (best edge at this depth) */
} TaxStepCollect;

static void tax_step_hit(const PgClaimHit *hit, void *context)
{
    TaxStepCollect *c = context;
    int idx = (int)hit->i - 1;
    if (idx < 0 || idx >= c->nfrontier || !hit->path) return;
    Geo g = geo_of(hit->path);
    lp_id part[4];
    if (lp_path_len(g.p) != 3 || lp_path_expand(g.p, part, 4) != 3) return;

    const lp_id *from_id = &c->frontier[idx];
    lp_id child;
    if (!c->inverse) {
        if (!lp_id_eq(&part[0], from_id)) return;
        child = part[2];
    } else {
        if (!lp_id_eq(&part[2], from_id)) return;
        child = part[0];
    }
    if (lp_idmap_find(c->visited, &child) >= 0) return;

    double conf = lex_confidence(hit->rating, hit->deviation);
    lp_id parent_out = (c->depth == 1) ? c->root : *from_id;

    bool fresh = false;
    TaxEdge *e = lp_idmap_get(c->level_map, &child, &fresh);
    if (fresh || conf > e->confidence ||
        (conf == e->confidence && hit->matches > e->matches) ||
        (conf == e->confidence && hit->matches == e->matches &&
         memcmp(hit->entity.b, e->claim.b, sizeof(lp_id)) < 0)) {
        e->depth = c->depth;
        e->parent = parent_out;
        e->child = child;
        e->relation = part[1];
        e->claim = hit->entity;
        e->rating = hit->rating;
        e->deviation = hit->deviation;
        e->confidence = conf;
        e->matches = hit->matches;
    }
}

static int cmp_tax_edge(const void *a, const void *b)
{
    const TaxEdge *x = a, *y = b;
    if (x->depth != y->depth) return x->depth < y->depth ? -1 : 1;
    bool nx = isnan(x->confidence), ny = isnan(y->confidence);
    if (nx != ny) return nx ? 1 : -1;
    if (x->confidence != y->confidence) return x->confidence > y->confidence ? -1 : 1;
    if (x->matches != y->matches) return x->matches > y->matches ? -1 : 1;
    return memcmp(x->child.b, y->child.b, sizeof(lp_id));
}

static void run_taxonomy_bfs(const lp_id *root, const lp_id *anchors, size_t nanchors,
                             const lp_id *fwd_rels, int nfwd,
                             const lp_id *inv_rels, int ninv,
                             int32 max_depth, size_t max_collect,
                             TaxEdgeVec *out_edges)
{
    if (max_collect == 0 || (nfwd == 0 && ninv == 0) || nanchors == 0) return;
    lp_mask claim_mask = lp_pg_kind_mask(LP_KIND_CLAIM);
    lp_idmap *visited = lp_idmap_new();
    lp_idmap *level_map = lp_idmap_sized(sizeof(TaxEdge));
    lp_vec(lp_id) frontier = { 0 };
    lp_vec(lp_id) next_frontier = { 0 };

    PG_TRY();
    {
        for (size_t i = 0; i < nanchors; i++) {
            bool fresh = false;
            lp_idmap_put(visited, &anchors[i], &fresh);
            if (fresh) lp_push(&frontier, anchors[i]);
        }

        /* Finish the entire level before taking the remaining rows. A
         * deeper edge sorts after every edge already returned. */
        for (int64 d = 1; d <= max_depth && frontier.n > 0 && out_edges->n < max_collect; d++) {
            CHECK_FOR_INTERRUPTS();
            lp_idmap_clear(level_map);

            if (nfwd > 0) {
                TaxStepCollect sc = {
                    .frontier = frontier.v,
                    .nfrontier = (int)frontier.n,
                    .root = *root,
                    .depth = (int32)d,
                    .inverse = false,
                    .visited = visited,
                    .level_map = level_map
                };
                lp_pg_claims_each_direct(frontier.v, (int)frontier.n, -1, claim_mask,
                                         NULL, 0, 1, fwd_rels, nfwd, 3, NULL, 0,
                                         tax_step_hit, &sc);
            }
            if (ninv > 0) {
                TaxStepCollect sc = {
                    .frontier = frontier.v,
                    .nfrontier = (int)frontier.n,
                    .root = *root,
                    .depth = (int32)d,
                    .inverse = true,
                    .visited = visited,
                    .level_map = level_map
                };
                lp_pg_claims_each_direct(frontier.v, (int)frontier.n, -1, claim_mask,
                                         NULL, 0, 2, inv_rels, ninv, 3, NULL, 0,
                                         tax_step_hit, &sc);
            }

            size_t nl = lp_idmap_count(level_map);
            if (nl == 0) break;

            TaxEdge *arr = palloc(sizeof(TaxEdge) * nl);
            for (size_t i = 0; i < nl; i++)
                arr[i] = *(TaxEdge *)lp_idmap_at(level_map, i);
            if (nl > 1)
                lp_sort(arr, nl, sizeof(TaxEdge), cmp_tax_edge);

            next_frontier.n = 0;
            size_t room = max_collect - out_edges->n;
            size_t take = Min(nl, room);
            for (size_t i = 0; i < take; i++) {
                lp_idmap_put(visited, &arr[i].child, NULL);
                lp_push(out_edges, arr[i]);
                lp_push(&next_frontier, arr[i].child);
            }
            pfree(arr);

            frontier.n = 0;
            for (size_t i = 0; i < next_frontier.n; i++)
                lp_push(&frontier, next_frontier.v[i]);
        }
    }
    PG_FINALLY();
    {
        lp_vec_free(&next_frontier);
        lp_vec_free(&frontier);
        lp_idmap_free(level_map);
        lp_idmap_free(visited);
    }
    PG_END_TRY();
}

/* Optional WordNet ILI member-label enrichment (e.g., i46360 -> "dog, domestic dog") */
static bool is_ili_code_str(const char *s, int len)
{
    if (len < 2 || s[0] != 'i') return false;
    for (int i = 1; i < len; i++) {
        if (s[i] < '0' || s[i] > '9') return false;
    }
    return true;
}

static bool is_clean_member_label(const char *s, int len)
{
    if (len <= 0 || len > 64) return false;
    if (is_ili_code_str(s, len)) return false;
    if (len >= 8 && memcmp(s, "I hold \"", 8) == 0) return false;
    if ((len > 5 && memcmp(s, "noun.", 5) == 0) ||
        (len > 5 && memcmp(s, "verb.", 5) == 0) ||
        (len > 4 && memcmp(s, "adj.", 4) == 0) ||
        (len > 4 && memcmp(s, "adv.", 4) == 0))
        return false;
    static const char *const upos[] = {
        "NOUN", "VERB", "ADJ", "ADV", "PROPN", "PRON", "DET", "ADP",
        "CONJ", "SCONJ", "CCONJ", "NUM", "PART", "INTJ", "AUX", "SYM", "PUNCT", "X"
    };
    for (size_t i = 0; i < lengthof(upos); i++) {
        if ((int)strlen(upos[i]) == len && memcmp(s, upos[i], (size_t)len) == 0)
            return false;
    }
    return true;
}

typedef lp_vec(lp_id) LexIdVec;

typedef struct {
    const lp_id *ili_ids;
    int nili;
    LexIdVec *members; /* array of nili vectors */
    lp_idmap *all_member_ids;
} IliMemberCollect;

static void ili_member_hit(const PgClaimHit *hit, void *context)
{
    IliMemberCollect *c = context;
    int idx = (int)hit->i - 1;
    if (idx < 0 || idx >= c->nili || !hit->path) return;
    Geo g = geo_of(hit->path);
    lp_id part[4];
    if (lp_path_len(g.p) != 2 || lp_path_expand(g.p, part, 4) != 2) return;
    if (!lp_id_eq(&part[0], &c->ili_ids[idx])) return;
    for (size_t k = 0; k < c->members[idx].n; k++) {
        if (lp_id_eq(&c->members[idx].v[k], &part[1])) return;
    }
    lp_push(&c->members[idx], part[1]);
    lp_idmap_put(c->all_member_ids, &part[1], NULL);
}

static void ili_synlemma_hit(const PgClaimHit *hit, void *context)
{
    IliMemberCollect *c = context;
    int idx = (int)hit->i - 1;
    if (idx < 0 || idx >= c->nili || !hit->path) return;
    Geo g = geo_of(hit->path);
    lp_id part[4];
    if (lp_path_len(g.p) != 3 || lp_path_expand(g.p, part, 4) != 3) return;
    if (!lp_id_eq(&part[2], &c->ili_ids[idx])) return;
    for (size_t k = 0; k < c->members[idx].n; k++) {
        if (lp_id_eq(&c->members[idx].v[k], &part[0])) return;
    }
    lp_push(&c->members[idx], part[0]);
    lp_idmap_put(c->all_member_ids, &part[0], NULL);
}

static void enrich_ili_labels(lp_idmap *label_map, int32 max_text, MemoryContext ctx)
{
    lp_vec(lp_id) ili_ids = { 0 };
    for (size_t i = 0; i < lp_idmap_count(label_map); i++) {
        const PgLabelEntry *le = lp_idmap_at(label_map, i);
        if (le && !le->is_hex && is_ili_code_str(le->text, le->len))
            lp_push(&ili_ids, *lp_idmap_key(label_map, i));
    }
    if (ili_ids.n == 0) {
        lp_vec_free(&ili_ids);
        return;
    }

    LexIdVec *members = palloc0(sizeof(LexIdVec) * ili_ids.n);
    lp_idmap *all_mids = lp_idmap_new();
    lp_idmap *m_labels = lp_idmap_sized(sizeof(PgLabelEntry));

    PG_TRY();
    {
        IliMemberCollect mc = {
            .ili_ids = ili_ids.v,
            .nili = (int)ili_ids.n,
            .members = members,
            .all_member_ids = all_mids
        };
        lp_pg_claims_each_direct(ili_ids.v, (int)ili_ids.n, -1, lp_pg_kind_mask(LP_KIND_CLAIM),
                                 NULL, 0, 1, NULL, 0, 2, NULL, 0,
                                 ili_member_hit, &mc);
        lp_id id_syn_lemma = { { 0 } };
        if (lp_text_id(lp_pg_text_context(), "synset containing lemma", 23, &id_syn_lemma)) {
            lp_pg_claims_each_direct(ili_ids.v, (int)ili_ids.n, -1, lp_pg_kind_mask(LP_KIND_CLAIM),
                                     NULL, 0, 2, &id_syn_lemma, 1, 3, NULL, 0,
                                     ili_synlemma_hit, &mc);
        }
        if (lp_idmap_count(all_mids) > 0) {
            lp_pg_realize_labels_map(lp_idmap_keys(all_mids), lp_idmap_count(all_mids),
                                     64, false, ctx, m_labels);
            for (size_t i = 0; i < ili_ids.n; i++) {
                if (members[i].n == 0) continue;
                StringInfoData joined;
                initStringInfo(&joined);
                for (size_t k = 0; k < members[i].n; k++) {
                    const PgLabelEntry *ml = lp_idmap_lookup(m_labels, &members[i].v[k]);
                    if (!ml || ml->is_hex || !is_clean_member_label(ml->text, ml->len)) continue;
                    if (joined.len > 0) appendStringInfoString(&joined, ", ");
                    appendBinaryStringInfo(&joined, ml->text, ml->len);
                }
                if (joined.len > 0) {
                    int cut = lex_utf8_trunc(joined.data, joined.len, max_text);
                    char *copy = MemoryContextAlloc(ctx, (Size)cut + 1);
                    if (cut > 0) memcpy(copy, joined.data, (size_t)cut);
                    copy[cut] = '\0';
                    PgLabelEntry *dst = lp_idmap_lookup(label_map, &ili_ids.v[i]);
                    if (dst) {
                        dst->text = copy;
                        dst->len = cut;
                        dst->is_hex = false;
                    }
                }
                pfree(joined.data);
            }
        }
    }
    PG_FINALLY();
    {
        for (size_t i = 0; i < ili_ids.n; i++) lp_vec_free(&members[i]);
        pfree(members);
        lp_idmap_free(m_labels);
        lp_idmap_free(all_mids);
        lp_vec_free(&ili_ids);
    }
    PG_END_TRY();
}

static void emit_tax_row(FunctionCallInfo fcinfo, Tuplestorestate *ts, TupleDesc td,
                         const char *dir, int32 depth,
                         const lp_id *parent, const lp_id *child,
                         const lp_id *relation, const lp_id *claim,
                         bool has_standing, double rating, double deviation,
                         double confidence, int64 matches, lp_idmap *label_map)
{
    text *t_dir = cstring_to_text(dir);
    text *t_child = label_text_or_hex(label_map, child);
    text *t_rel = relation ? label_text_or_hex(label_map, relation) : NULL;

    Datum v[12] = {
        PointerGetDatum(t_dir),
        Int32GetDatum(depth),
        parent ? lex_id_bytea(parent) : (Datum)0,
        lex_id_bytea(child),
        PointerGetDatum(t_child),
        relation ? lex_id_bytea(relation) : (Datum)0,
        t_rel ? PointerGetDatum(t_rel) : (Datum)0,
        claim ? lex_id_bytea(claim) : (Datum)0,
        has_standing ? Float8GetDatum(rating) : (Datum)0,
        has_standing ? Float8GetDatum(deviation) : (Datum)0,
        has_standing ? Float8GetDatum(confidence) : (Datum)0,
        has_standing ? Int64GetDatum(matches) : (Datum)0
    };
    bool nl[12] = {
        false, false, parent == NULL, false, false,
        relation == NULL, t_rel == NULL, claim == NULL,
        !has_standing, !has_standing, !has_standing, !has_standing
    };
    set_put(fcinfo, ts, td, v, nl);

    pfree(t_dir);
    if (!nl[2]) pfree(DatumGetPointer(v[2]));
    pfree(DatumGetPointer(v[3]));
    pfree(t_child);
    if (!nl[5]) pfree(DatumGetPointer(v[5]));
    if (t_rel) pfree(t_rel);
    if (!nl[7]) pfree(DatumGetPointer(v[7]));
}

PG_FUNCTION_INFO_V1(laplace_taxonomy_tree);
Datum laplace_taxonomy_tree(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_taxonomy_tree", &td);

    if (PG_ARGISNULL(0)) PG_RETURN_NULL();
    lp_id root;
    parse_bytea_id(PG_GETARG_BYTEA_PP(0), "laplace_taxonomy_tree", "root", &root);

    int32 max_depth = (PG_NARGS() > 3 && !PG_ARGISNULL(3)) ? PG_GETARG_INT32(3) : 3;
    int32 max_nodes = (PG_NARGS() > 4 && !PG_ARGISNULL(4)) ? PG_GETARG_INT32(4) : 64;
    int32 max_text = (PG_NARGS() > 5 && !PG_ARGISNULL(5)) ? PG_GETARG_INT32(5) : 160;

    if (max_depth < 1)
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_taxonomy_tree: max_depth must be positive (got %d)", max_depth)));
    if (max_nodes < 1)
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_taxonomy_tree: max_nodes must be >= 1 (got %d)", max_nodes)));
    if (max_text < 0)
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("laplace_taxonomy_tree: max_text must be >= 0 (got %d)", max_text)));

    int n_up = 0, n_down = 0;
    lp_id *up_ids = (PG_NARGS() > 1 && !PG_ARGISNULL(1))
        ? parse_relation_names(PG_GETARG_ARRAYTYPE_P(1), "laplace_taxonomy_tree", "up_relations", &n_up)
        : NULL;
    lp_id *down_ids = (PG_NARGS() > 2 && !PG_ARGISNULL(2))
        ? parse_relation_names(PG_GETARG_ARRAYTYPE_P(2), "laplace_taxonomy_tree", "down_relations", &n_down)
        : NULL;

    MemoryContext tctx = AllocSetContextCreate(CurrentMemoryContext, "laplace_taxonomy_tree", ALLOCSET_DEFAULT_SIZES);
    lp_idmap *bridges = lp_idmap_sized(sizeof(BridgeAnchor));
    lp_idmap *label_map = lp_idmap_sized(sizeof(PgLabelEntry));
    lp_vec(lp_id) anchors = { 0 };
    TaxEdgeVec up_edges = { 0 };
    TaxEdgeVec down_edges = { 0 };

    PG_TRY();
    {
        /* Build anchor set: root + any sense/synset bridges of root */
        lp_push(&anchors, root);
        discover_sense_bridges(&root, false, bridges);
        for (size_t i = 0; i < lp_idmap_count(bridges); i++) {
            const BridgeAnchor *ba = lp_idmap_at(bridges, i);
            lp_push(&anchors, ba->bridge_id);
        }

        size_t budget = (size_t)(max_nodes - 1); /* reserve 1 slot for 'self' */
        if (budget > 0) {
            if (n_up > 0) {
                run_taxonomy_bfs(&root, anchors.v, anchors.n,
                                 up_ids, n_up, NULL, 0,
                                 max_depth, budget, &up_edges);
            }
            if (n_down > 0) {
                run_taxonomy_bfs(&root, anchors.v, anchors.n,
                                 down_ids, n_down, up_ids, n_up,
                                 max_depth, budget, &down_edges);
            }
        }

        /* Balance up & down budgets so total emitted rows (1 + keep_up + keep_down) <= max_nodes */
        size_t keep_up = up_edges.n;
        size_t keep_down = down_edges.n;
        if (keep_up + keep_down > budget) {
            size_t half_up = (budget + 1) / 2;
            size_t half_down = budget - half_up;
            if (keep_up < half_up) {
                keep_down = Min(keep_down, budget - keep_up);
            } else if (keep_down < half_down) {
                keep_up = Min(keep_up, budget - keep_down);
            } else {
                keep_up = half_up;
                keep_down = half_down;
            }
        }

        /* Batch-realize all labels (root, children, relations) in one pass */
        lp_idmap *lbl_ids = lp_idmap_new();
        lp_idmap_put(lbl_ids, &root, NULL);
        for (size_t i = 0; i < keep_up; i++) {
            lp_idmap_put(lbl_ids, &up_edges.v[i].child, NULL);
            lp_idmap_put(lbl_ids, &up_edges.v[i].relation, NULL);
        }
        for (size_t i = 0; i < keep_down; i++) {
            lp_idmap_put(lbl_ids, &down_edges.v[i].child, NULL);
            lp_idmap_put(lbl_ids, &down_edges.v[i].relation, NULL);
        }
        lp_pg_realize_labels_map(lp_idmap_keys(lbl_ids), lp_idmap_count(lbl_ids),
                                 max_text, false, tctx, label_map);
        lp_idmap_free(lbl_ids);

        /* Enrich any WordNet ILI synset labels (i12345) via batched 2-part member lookup */
        enrich_ili_labels(label_map, max_text, tctx);

        /* Emit 'self', then 'up', then 'down' */
        emit_tax_row(fcinfo, ts, td, "self", 0, NULL, &root, NULL, NULL,
                     false, 0.0, 0.0, 0.0, 0, label_map);

        for (size_t i = 0; i < keep_up; i++) {
            CHECK_FOR_INTERRUPTS();
            const TaxEdge *e = &up_edges.v[i];
            emit_tax_row(fcinfo, ts, td, "up", e->depth, &e->parent, &e->child,
                         &e->relation, &e->claim, true,
                         e->rating, e->deviation, e->confidence, e->matches, label_map);
        }
        for (size_t i = 0; i < keep_down; i++) {
            CHECK_FOR_INTERRUPTS();
            const TaxEdge *e = &down_edges.v[i];
            emit_tax_row(fcinfo, ts, td, "down", e->depth, &e->parent, &e->child,
                         &e->relation, &e->claim, true,
                         e->rating, e->deviation, e->confidence, e->matches, label_map);
        }
    }
    PG_FINALLY();
    {
        lp_vec_free(&down_edges);
        lp_vec_free(&up_edges);
        lp_vec_free(&anchors);
        lp_idmap_free(label_map);
        lp_idmap_free(bridges);
        MemoryContextDelete(tctx);
        if (up_ids) pfree(up_ids);
        if (down_ids) pfree(down_ids);
    }
    PG_END_TRY();
    PG_RETURN_NULL();
}

/* ---------------------------------------------------------------- zero-SPI sense ranking & multilingual ILI translations */

typedef struct {
    lp_id claim_id;
    lp_id sense_id;
    lp_id src_lemma;
    lp_id src_lang;
    lp_id ili_id;
    double claim_conf;
    double sense_conf;
    double def_conf;
    int64 claim_matches;
    int64 def_matches;
    int64 uses;
    int32 ord_pos;
    lp_id gloss_id;
    bool has_ili;
    bool has_gloss;
} RawSenseCand;
typedef lp_vec(RawSenseCand) RawSenseVec;

static void raw_sense_claim_hit(const PgClaimHit *hit, void *context)
{
    RawSenseVec *v = context;
    if (!hit->path) return;
    Geo g = geo_of(hit->path);
    lp_id part[4];
    if (lp_path_len(g.p) != 3 || lp_path_expand(g.p, part, 4) != 3) return;
    RawSenseCand c = {
        .claim_id = hit->entity,
        .sense_id = part[2],
        .claim_conf = lex_confidence(hit->rating, hit->deviation),
        .sense_conf = 0.0,
        .def_conf = 0.0,
        .claim_matches = hit->matches > 0 ? hit->matches : 1,
        .def_matches = 0,
        .uses = 0,
        .ord_pos = PG_INT32_MAX,
        .has_ili = false,
        .has_gloss = false
    };
    lp_push(v, c);
}

typedef struct { lp_id lemma, lang, ili; bool valid; } SenseTuple3;
static void sense_tuple_visit(const lp_id *id, Datum path, Datum mask, void *context)
{
    (void)mask;
    lp_idmap *m = context;
    SenseTuple3 *st = lp_idmap_lookup(m, id);
    if (!st || !path) return;
    Geo g = geo_of(path);
    lp_claim_parts claim;
    if (!lp_claim_decode(g.p, &claim) || !claim.has_relation) return;
    st->lemma = claim.subj;
    st->lang = claim.rel;
    st->ili = claim.obj;
    st->valid = true;
}

typedef struct {
    const lp_id *ilis;
    int nilis;
    lp_id *best_obj;
    double *best_conf;
    int64 *best_matches;
    bool *has_def;
} IliDefCollect;

static void ili_def_hit(const PgClaimHit *hit, void *context)
{
    IliDefCollect *c = context;
    int idx = (int)hit->i - 1;
    if (idx < 0 || idx >= c->nilis || !hit->path) return;
    Geo g = geo_of(hit->path);
    lp_claim_parts claim;
    if (!lp_claim_decode(g.p, &claim) || !claim.has_relation) return;
    double conf = lex_confidence(hit->rating, hit->deviation);
    if (!c->has_def[idx] || conf > c->best_conf[idx] ||
        (conf == c->best_conf[idx] && hit->matches > c->best_matches[idx])) {
        c->best_obj[idx] = claim.obj;
        c->best_conf[idx] = conf;
        c->best_matches[idx] = hit->matches;
        c->has_def[idx] = true;
    }
}

typedef struct { lp_id unwrapped; bool has_two; } GlossUnwrap;
static void gloss_unwrap_visit(const lp_id *id, Datum path, Datum mask, void *context)
{
    (void)mask;
    lp_idmap *m = context;
    GlossUnwrap *gu = lp_idmap_lookup(m, id);
    if (!gu || !path) return;
    Geo g = geo_of(path);
    lp_id part[4];
    if (lp_path_len(g.p) == 2 && lp_path_expand(g.p, part, 4) == 2) {
        gu->unwrapped = part[0];
        gu->has_two = true;
    }
}

static int cmp_sense_cand(const void *pa, const void *pb)
{
    const RawSenseCand *a = pa, *b = pb;
    if (a->uses != b->uses) return a->uses > b->uses ? -1 : 1;
    if (a->ord_pos != b->ord_pos) return a->ord_pos < b->ord_pos ? -1 : 1;
    double ea = Max(a->sense_conf, Max(a->claim_conf, a->def_conf));
    double eb = Max(b->sense_conf, Max(b->claim_conf, b->def_conf));
    if (ea != eb) return ea > eb ? -1 : 1;
    int64 wa = Max(a->claim_matches, a->def_matches);
    int64 wb = Max(b->claim_matches, b->def_matches);
    if (wa != wb) return wa > wb ? -1 : 1;
    return memcmp(a->ili_id.b, b->ili_id.b, sizeof(lp_id));
}

PG_FUNCTION_INFO_V1(laplace_lexical_senses);
Datum laplace_lexical_senses(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_lexical_senses", &td);
    if (PG_ARGISNULL(0)) PG_RETURN_NULL();

    lp_id term;
    parse_bytea_id(PG_GETARG_BYTEA_PP(0), "laplace_lexical_senses", "term", &term);

    int ndef = 0;
    lp_id *def_ids = (PG_NARGS() > 1 && !PG_ARGISNULL(1))
        ? parse_relation_names(PG_GETARG_ARRAYTYPE_P(1), "laplace_lexical_senses", "def_relations", &ndef)
        : NULL;
    int32 lim = (PG_NARGS() > 2 && !PG_ARGISNULL(2)) ? PG_GETARG_INT32(2) : 12;
    if (lim <= 0) {
        if (def_ids) pfree(def_ids);
        PG_RETURN_NULL();
    }

    lp_text *tx = lp_pg_text_context();
    lp_id id_lex_sense = { { 0 } };
    if (!lp_text_id(tx, "lexical sense", 13, &id_lex_sense)) {
        if (def_ids) pfree(def_ids);
        PG_RETURN_NULL();
    }

    MemoryContext sctx = AllocSetContextCreate(CurrentMemoryContext, "laplace_lexical_senses", ALLOCSET_DEFAULT_SIZES);
    RawSenseVec raw = { 0 };
    lp_idmap *sense_tuples = lp_idmap_sized(sizeof(SenseTuple3));
    lp_idmap *att_Lookup = lp_idmap_new();
    lp_idmap *sense_standings = lp_idmap_sized(sizeof(PgStandingEntry));
    lp_idmap *ili_map = lp_idmap_new();
    lp_idmap *gloss_wrap = lp_idmap_sized(sizeof(GlossUnwrap));
    lp_idmap *label_map = lp_idmap_sized(sizeof(PgLabelEntry));
    PgAttrRows att_rows = { 0 };

    PG_TRY();
    {
        lp_pg_claims_each_direct(&term, 1, -1, lp_pg_kind_mask(LP_KIND_CLAIM),
                                 NULL, 0, 1, &id_lex_sense, 1, 3, NULL, 0,
                                 raw_sense_claim_hit, &raw);
        if (raw.n > 0) {
            for (size_t i = 0; i < raw.n; i++) {
                lp_idmap_get(sense_tuples, &raw.v[i].sense_id, NULL);
                lp_idmap_put(att_Lookup, &raw.v[i].sense_id, NULL);
                lp_idmap_put(att_Lookup, &raw.v[i].claim_id, NULL);
            }
            lp_pg_lookup_paths(lp_idmap_keys(sense_tuples), lp_idmap_count(sense_tuples),
                               false, sense_tuple_visit, sense_tuples);
            lp_pg_lookup_standings(lp_idmap_keys(sense_tuples), lp_idmap_count(sense_tuples), sense_standings);
            lp_pg_read_attestation_pk(lp_idmap_keys(att_Lookup), (int)lp_idmap_count(att_Lookup),
                                      NULL, &att_rows, NULL);

            lp_idmap *max_games = lp_idmap_sized(sizeof(int64));
            lp_idmap *min_pos = lp_idmap_sized(sizeof(int32));
            for (size_t i = 0; i < att_rows.n; i++) {
                const PgAttrRow *ar = &att_rows.v[i];
                int64 g = (int64)llround(ar->games);
                bool fg = false;
                int64 *mg = lp_idmap_get(max_games, &ar->claim, &fg);
                if (fg || g > *mg) *mg = g;
                if (ar->position > 0) {
                    bool fp = false;
                    int32 *mp = lp_idmap_get(min_pos, &ar->claim, &fp);
                    if (fp || (int32)ar->position < *mp) *mp = (int32)ar->position;
                }
            }

            size_t kept = 0;
            for (size_t i = 0; i < raw.n; i++) {
                const SenseTuple3 *st = lp_idmap_lookup(sense_tuples, &raw.v[i].sense_id);
                if (!st || !st->valid) continue;
                raw.v[i].src_lemma = st->lemma;
                raw.v[i].src_lang = st->lang;
                raw.v[i].ili_id = st->ili;
                raw.v[i].has_ili = true;
                const int64 *mg = lp_idmap_lookup(max_games, &raw.v[i].sense_id);
                if (mg) raw.v[i].uses = *mg;
                const int32 *mp = lp_idmap_lookup(min_pos, &raw.v[i].claim_id);
                if (mp) raw.v[i].ord_pos = *mp;
                const PgStandingEntry *se = lp_idmap_lookup(sense_standings, &raw.v[i].sense_id);
                if (se && se->present) raw.v[i].sense_conf = lex_confidence(se->rating, se->deviation);
                lp_idmap_put(ili_map, &st->ili, NULL);
                raw.v[kept++] = raw.v[i];
            }
            raw.n = kept;
            lp_idmap_free(min_pos);
            lp_idmap_free(max_games);

            size_t nili = lp_idmap_count(ili_map);
            if (nili > 0 && ndef > 0) {
                const lp_id *ilis = lp_idmap_keys(ili_map);
                lp_id *bobj = MemoryContextAllocZero(sctx, sizeof(lp_id) * nili);
                double *bconf = MemoryContextAllocZero(sctx, sizeof(double) * nili);
                int64 *bmat = MemoryContextAllocZero(sctx, sizeof(int64) * nili);
                bool *hdef = MemoryContextAllocZero(sctx, sizeof(bool) * nili);
                IliDefCollect dc = { ilis, (int)nili, bobj, bconf, bmat, hdef };
                lp_pg_claims_each_direct(ilis, (int)nili, -1, lp_pg_kind_mask(LP_KIND_CLAIM),
                                         NULL, 0, 1, def_ids, ndef, 0, NULL, 0,
                                         ili_def_hit, &dc);
                for (size_t k = 0; k < nili; k++) {
                    if (hdef[k]) lp_idmap_get(gloss_wrap, &bobj[k], NULL);
                }
                if (lp_idmap_count(gloss_wrap) > 0) {
                    lp_pg_lookup_paths(lp_idmap_keys(gloss_wrap), lp_idmap_count(gloss_wrap),
                                       false, gloss_unwrap_visit, gloss_wrap);
                }
                for (size_t i = 0; i < raw.n; i++) {
                    int64_t idx = lp_idmap_find(ili_map, &raw.v[i].ili_id);
                    if (idx >= 0 && hdef[idx]) {
                        const GlossUnwrap *gu = lp_idmap_lookup(gloss_wrap, &bobj[idx]);
                        raw.v[i].gloss_id = (gu && gu->has_two) ? gu->unwrapped : bobj[idx];
                        raw.v[i].def_conf = bconf[idx];
                        raw.v[i].def_matches = bmat[idx];
                        raw.v[i].has_gloss = true;
                    }
                }
            }

            if (raw.n > 0) {
                lp_sort(raw.v, raw.n, sizeof(RawSenseCand), cmp_sense_cand);
                /* Deduplicate per ILI keeping best-ranked sense, then batch-realize labels */
                lp_idmap *seen_ili = lp_idmap_new();
                lp_idmap *lbl_ids = lp_idmap_new();
                size_t uniq_n = 0;
                for (size_t i = 0; i < raw.n; i++) {
                    bool fresh = false;
                    lp_idmap_put(seen_ili, &raw.v[i].ili_id, &fresh);
                    if (!fresh) continue;
                    raw.v[uniq_n] = raw.v[i];
                    if (raw.v[uniq_n].has_gloss) lp_idmap_put(lbl_ids, &raw.v[uniq_n].gloss_id, NULL);
                    lp_idmap_put(lbl_ids, &raw.v[uniq_n].ili_id, NULL);
                    uniq_n++;
                    if ((int32)uniq_n >= lim) break;
                }
                lp_idmap_free(seen_ili);
                if (lp_idmap_count(lbl_ids) > 0) {
                    lp_pg_realize_labels_map(lp_idmap_keys(lbl_ids), lp_idmap_count(lbl_ids),
                                             512, false, sctx, label_map);
                }
                lp_idmap_free(lbl_ids);

                for (size_t i = 0; i < uniq_n; i++) {
                    const RawSenseCand *sc = &raw.v[i];
                    const PgLabelEntry *le = sc->has_gloss ? lp_idmap_lookup(label_map, &sc->gloss_id) : NULL;
                    if (!le || le->is_hex || le->len <= 0)
                        le = lp_idmap_lookup(label_map, &sc->ili_id);
                    text *t_lbl = le && le->len > 0
                        ? cstring_to_text_with_len(le->text, le->len)
                        : label_text_or_hex(label_map, &sc->ili_id);
                    double eff_mu = Max(sc->sense_conf, Max(sc->claim_conf, sc->def_conf));
                    int64 wits = Max(sc->claim_matches, sc->def_matches);
                    Datum v[5] = {
                        lex_id_bytea(&sc->sense_id),
                        lex_id_bytea(&sc->ili_id),
                        PointerGetDatum(t_lbl),
                        Float8GetDatum(eff_mu),
                        Int64GetDatum(wits)
                    };
                    bool nl[5] = { false, false, false, false, false };
                    set_put(fcinfo, ts, td, v, nl);
                    pfree(DatumGetPointer(v[0]));
                    pfree(DatumGetPointer(v[1]));
                    pfree(t_lbl);
                }
            }
        }
    }
    PG_FINALLY();
    {
        lp_vec_free(&att_rows);
        lp_idmap_free(label_map);
        lp_idmap_free(gloss_wrap);
        lp_idmap_free(ili_map);
        lp_idmap_free(sense_standings);
        lp_idmap_free(att_Lookup);
        lp_idmap_free(sense_tuples);
        lp_vec_free(&raw);
        MemoryContextDelete(sctx);
        if (def_ids) pfree(def_ids);
    }
    PG_END_TRY();
    PG_RETURN_NULL();
}

/* ---------------------------------------------------------------- zero-SPI multilingual ILI translations */
typedef struct {
    const lp_id *src_langs;
    int nsrc;
    lp_idmap *all_langs;
} IsoEquivCollect;

static void iso_equiv_hit(const PgClaimHit *hit, void *context)
{
    IsoEquivCollect *c = context;
    int idx = (int)hit->i - 1;
    if (idx < 0 || idx >= c->nsrc || !hit->path) return;
    Geo g = geo_of(hit->path);
    lp_claim_parts claim;
    if (!lp_claim_decode(g.p, &claim) || !claim.has_relation) return;
    const lp_id *other = lp_id_eq(&claim.subj, &c->src_langs[idx]) ? &claim.obj : &claim.subj;
    lp_idmap_put(c->all_langs, other, NULL);
}

typedef struct {
    lp_id sense_id;
    lp_id lemma;
    lp_id lang;
    lp_id ili;
    int32 sense_rank;
    double conf;
    int64 matches;
} TgtSenseHolder;
typedef lp_vec(TgtSenseHolder) TgtHolderVec;

typedef struct {
    const lp_id *ilis;
    int nilis;
    lp_idmap *src_langs;
    TgtHolderVec *out;
} IliHolderCollect;

static void ili_trans_holder_hit(const PgHolderHit *hit, void *context)
{
    IliHolderCollect *c = context;
    if (hit->hub || !hit->path) return;
    int idx = (int)hit->ordinal - 1;
    if (idx < 0 || idx >= c->nilis) return;
    Geo g = geo_of(hit->path);
    lp_id part[4];
    if (lp_path_len(g.p) != 3 || lp_path_expand(g.p, part, 4) != 3) return;
    if (!lp_id_eq(&part[2], &c->ilis[idx])) return;
    if (lp_idmap_find(c->src_langs, &part[1]) >= 0) return;
    TgtSenseHolder h = {
        .sense_id = hit->entity,
        .lemma = part[0],
        .lang = part[1],
        .ili = c->ilis[idx],
        .sense_rank = idx + 1,
        .conf = 0.0,
        .matches = 0
    };
    lp_push(c->out, h);
}

typedef struct {
    const lp_id *sense_ids;
    int nsenses;
    double *best_conf;
    int64 *sum_matches;
    bool *verified;
} TgtSenseVerify;

static void tgt_sense_verify_hit(const PgClaimHit *hit, void *context)
{
    TgtSenseVerify *c = context;
    int idx = (int)hit->i - 1;
    if (idx < 0 || idx >= c->nsenses) return;
    double conf = lex_confidence(hit->rating, hit->deviation);
    if (!c->verified[idx] || conf > c->best_conf[idx]) c->best_conf[idx] = conf;
    c->sum_matches[idx] += (hit->matches > 0 ? hit->matches : 1);
    c->verified[idx] = true;
}

static bool is_iso_lang_code(const char *s, int len)
{
    if (len < 2 || len > 12) return false;
    int alpha = 0, i = 0;
    while (i < len && s[i] >= 'a' && s[i] <= 'z') { alpha++; i++; }
    if (alpha < 2 || alpha > 3) return false;
    if (i == len) return true;
    if (s[i] != '-') return false;
    i++;
    int sub = 0;
    while (i < len) {
        char ch = s[i++];
        if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9')))
            return false;
        sub++;
    }
    return sub >= 2 && sub <= 8;
}

typedef struct {
    const char *translation;
    int trans_len;
    const char *language;
    int lang_len;
    double conf;
    int64 witnesses;
    int32 sense_rank;
    int32 lang_slot;
} TransRow;

static int cmp_trans_dedup(const void *pa, const void *pb)
{
    const TransRow *a = pa, *b = pb;
    int lm = Min(a->trans_len, b->trans_len);
    int c1 = lm > 0 ? memcmp(a->translation, b->translation, (size_t)lm) : 0;
    if (c1 != 0) return c1;
    if (a->trans_len != b->trans_len) return a->trans_len < b->trans_len ? -1 : 1;
    int ll = Min(a->lang_len, b->lang_len);
    int c2 = ll > 0 ? memcmp(a->language, b->language, (size_t)ll) : 0;
    if (c2 != 0) return c2;
    if (a->lang_len != b->lang_len) return a->lang_len < b->lang_len ? -1 : 1;
    if (a->sense_rank != b->sense_rank) return a->sense_rank < b->sense_rank ? -1 : 1;
    if (a->conf != b->conf) return a->conf > b->conf ? -1 : 1;
    if (a->witnesses != b->witnesses) return a->witnesses > b->witnesses ? -1 : 1;
    return 0;
}

static int cmp_trans_lang_group(const void *pa, const void *pb)
{
    const TransRow *a = pa, *b = pb;
    if (a->sense_rank != b->sense_rank) return a->sense_rank < b->sense_rank ? -1 : 1;
    int ll = Min(a->lang_len, b->lang_len);
    int c2 = ll > 0 ? memcmp(a->language, b->language, (size_t)ll) : 0;
    if (c2 != 0) return c2;
    if (a->lang_len != b->lang_len) return a->lang_len < b->lang_len ? -1 : 1;
    if (a->conf != b->conf) return a->conf > b->conf ? -1 : 1;
    if (a->witnesses != b->witnesses) return a->witnesses > b->witnesses ? -1 : 1;
    int lm = Min(a->trans_len, b->trans_len);
    int c1 = lm > 0 ? memcmp(a->translation, b->translation, (size_t)lm) : 0;
    if (c1 != 0) return c1;
    return a->trans_len < b->trans_len ? -1 : (a->trans_len > b->trans_len ? 1 : 0);
}

static int cmp_trans_final(const void *pa, const void *pb)
{
    const TransRow *a = pa, *b = pb;
    if (a->sense_rank != b->sense_rank) return a->sense_rank < b->sense_rank ? -1 : 1;
    int top_a = a->lang_slot <= 2 ? 1 : 0;
    int top_b = b->lang_slot <= 2 ? 1 : 0;
    if (top_a != top_b) return top_a > top_b ? -1 : 1;
    if (a->conf != b->conf) return a->conf > b->conf ? -1 : 1;
    if (a->witnesses != b->witnesses) return a->witnesses > b->witnesses ? -1 : 1;
    int ll = Min(a->lang_len, b->lang_len);
    int c2 = ll > 0 ? memcmp(a->language, b->language, (size_t)ll) : 0;
    if (c2 != 0) return c2;
    if (a->lang_len != b->lang_len) return a->lang_len < b->lang_len ? -1 : 1;
    int lm = Min(a->trans_len, b->trans_len);
    int c1 = lm > 0 ? memcmp(a->translation, b->translation, (size_t)lm) : 0;
    if (c1 != 0) return c1;
    return a->trans_len < b->trans_len ? -1 : (a->trans_len > b->trans_len ? 1 : 0);
}

PG_FUNCTION_INFO_V1(laplace_lexical_translations);
Datum laplace_lexical_translations(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_lexical_translations", &td);
    if (PG_ARGISNULL(0)) PG_RETURN_NULL();
    text *term_txt = PG_GETARG_TEXT_PP(0);
    int32 lim = (PG_NARGS() > 1 && !PG_ARGISNULL(1)) ? PG_GETARG_INT32(1) : 24;
    if (lim <= 0 || VARSIZE_ANY_EXHDR(term_txt) <= 0) PG_RETURN_NULL();

    lp_text *tx = lp_pg_text_context();
    lp_id tid = { { 0 } };
    if (!lp_pg_resolve_ref_id(term_txt, &tid)) {
        if (!lp_text_id(tx, VARDATA_ANY(term_txt), (size_t)VARSIZE_ANY_EXHDR(term_txt), &tid))
            PG_RETURN_NULL();
    }

    lp_id id_lex_sense = { { 0 } };
    if (!lp_text_id(tx, "lexical sense", 13, &id_lex_sense))
        PG_RETURN_NULL();

    MemoryContext xctx = AllocSetContextCreate(CurrentMemoryContext, "laplace_lexical_translations", ALLOCSET_DEFAULT_SIZES);
    RawSenseVec raw = { 0 };
    lp_idmap *sense_tuples = lp_idmap_sized(sizeof(SenseTuple3));
    lp_idmap *att_lookup = lp_idmap_new();
    lp_idmap *src_langs = lp_idmap_new();
    lp_idmap *label_map = lp_idmap_sized(sizeof(PgLabelEntry));
    PgAttrRows att_rows = { 0 };
    TgtHolderVec holders = { 0 };

    PG_TRY();
    {
        lp_pg_claims_each_direct(&tid, 1, -1, lp_pg_kind_mask(LP_KIND_CLAIM),
                                 NULL, 0, 1, &id_lex_sense, 1, 3, NULL, 0,
                                 raw_sense_claim_hit, &raw);
        if (raw.n > 0) {
            for (size_t i = 0; i < raw.n; i++) {
                lp_idmap_get(sense_tuples, &raw.v[i].sense_id, NULL);
                lp_idmap_put(att_lookup, &raw.v[i].sense_id, NULL);
                lp_idmap_put(att_lookup, &raw.v[i].claim_id, NULL);
            }
            lp_pg_lookup_paths(lp_idmap_keys(sense_tuples), lp_idmap_count(sense_tuples),
                               false, sense_tuple_visit, sense_tuples);
            lp_pg_read_attestation_pk(lp_idmap_keys(att_lookup), (int)lp_idmap_count(att_lookup),
                                      NULL, &att_rows, NULL);

            lp_idmap *max_games = lp_idmap_sized(sizeof(int64));
            lp_idmap *min_pos = lp_idmap_sized(sizeof(int32));
            for (size_t i = 0; i < att_rows.n; i++) {
                const PgAttrRow *ar = &att_rows.v[i];
                int64 g = (int64)llround(ar->games);
                bool fg = false;
                int64 *mg = lp_idmap_get(max_games, &ar->claim, &fg);
                if (fg || g > *mg) *mg = g;
                if (ar->position > 0) {
                    bool fp = false;
                    int32 *mp = lp_idmap_get(min_pos, &ar->claim, &fp);
                    if (fp || (int32)ar->position < *mp) *mp = (int32)ar->position;
                }
            }

            size_t kept = 0;
            for (size_t i = 0; i < raw.n; i++) {
                const SenseTuple3 *st = lp_idmap_lookup(sense_tuples, &raw.v[i].sense_id);
                if (!st || !st->valid) continue;
                raw.v[i].src_lemma = st->lemma;
                raw.v[i].src_lang = st->lang;
                raw.v[i].ili_id = st->ili;
                const int64 *mg = lp_idmap_lookup(max_games, &raw.v[i].sense_id);
                if (mg) raw.v[i].uses = *mg;
                const int32 *mp = lp_idmap_lookup(min_pos, &raw.v[i].claim_id);
                if (mp) raw.v[i].ord_pos = *mp;
                lp_idmap_put(src_langs, &st->lang, NULL);
                raw.v[kept++] = raw.v[i];
            }
            raw.n = kept;
            lp_idmap_free(min_pos);
            lp_idmap_free(max_games);

            /* Expand ISO 639 equivalents of source language codes */
            size_t nsl = lp_idmap_count(src_langs);
            if (nsl > 0) {
                lp_id *base_langs = MemoryContextAlloc(xctx, sizeof(lp_id) * nsl);
                memcpy(base_langs, lp_idmap_keys(src_langs), sizeof(lp_id) * nsl);
                lp_id iso_rels[4];
                int niso = 0;
                if (lp_text_id(tx, "Equivalent 639-1 identifier", 27, &iso_rels[niso])) niso++;
                if (lp_text_id(tx, "Part1", 5, &iso_rels[niso])) niso++;
                if (lp_text_id(tx, "Part2b", 6, &iso_rels[niso])) niso++;
                if (lp_text_id(tx, "Part2t", 6, &iso_rels[niso])) niso++;
                if (niso > 0) {
                    IsoEquivCollect ic = { base_langs, (int)nsl, src_langs };
                    lp_pg_claims_each_direct(base_langs, (int)nsl, -1, lp_pg_kind_mask(LP_KIND_CLAIM),
                                             NULL, 0, 0, iso_rels, niso, 0, NULL, 0,
                                             iso_equiv_hit, &ic);
                }
            }

            if (raw.n > 0) {
                lp_sort(raw.v, raw.n, sizeof(RawSenseCand), cmp_sense_cand);
                /* A later sense can be the only one with a target-language witness.
                 * Deduplicate the full set before the indexed reverse lookup. */
                lp_idmap *ilis = lp_idmap_new();
                for (size_t i = 0; i < raw.n; i++) lp_idmap_put(ilis, &raw.v[i].ili_id, NULL);
                IliHolderCollect hc = { lp_idmap_keys(ilis), (int)lp_idmap_count(ilis), src_langs, &holders };
                lp_pg_holders_direct(lp_idmap_keys(ilis), (int)lp_idmap_count(ilis), NULL, 0, true, -1, -1, 3, 0, 0,
                                     ili_trans_holder_hit, &hc);
                lp_idmap_free(ilis);

                if (holders.n > 0) {
                    lp_idmap *uniq_senses = lp_idmap_new();
                    for (size_t i = 0; i < holders.n; i++)
                        lp_idmap_put(uniq_senses, &holders.v[i].sense_id, NULL);
                    size_t nus = lp_idmap_count(uniq_senses);
                    const lp_id *us_ids = lp_idmap_keys(uniq_senses);
                    double *vconf = MemoryContextAllocZero(xctx, sizeof(double) * nus);
                    int64 *vmat = MemoryContextAllocZero(xctx, sizeof(int64) * nus);
                    bool *vok = MemoryContextAllocZero(xctx, sizeof(bool) * nus);
                    TgtSenseVerify tv = { us_ids, (int)nus, vconf, vmat, vok };
                    lp_pg_claims_each_direct(us_ids, (int)nus, -1, lp_pg_kind_mask(LP_KIND_CLAIM),
                                             NULL, 0, 2, &id_lex_sense, 1, 3, NULL, 0,
                                             tgt_sense_verify_hit, &tv);

                    lp_idmap *lbl_ids = lp_idmap_new();
                    size_t vkept = 0;
                    for (size_t i = 0; i < holders.n; i++) {
                        int64_t idx = lp_idmap_find(uniq_senses, &holders.v[i].sense_id);
                        if (idx < 0 || !vok[idx]) continue;
                        holders.v[vkept] = holders.v[i];
                        holders.v[vkept].conf = vconf[idx];
                        holders.v[vkept].matches = vmat[idx];
                        lp_idmap_put(lbl_ids, &holders.v[vkept].lemma, NULL);
                        lp_idmap_put(lbl_ids, &holders.v[vkept].lang, NULL);
                        vkept++;
                    }
                    holders.n = vkept;
                    lp_idmap_free(uniq_senses);

                    if (holders.n > 0 && lp_idmap_count(lbl_ids) > 0) {
                        lp_pg_realize_labels_map(lp_idmap_keys(lbl_ids), lp_idmap_count(lbl_ids),
                                                 256, false, xctx, label_map);
                        TransRow *trows = MemoryContextAlloc(xctx, sizeof(TransRow) * holders.n);
                        size_t ntr = 0;
                        for (size_t i = 0; i < holders.n; i++) {
                            const PgLabelEntry *lt = lp_idmap_lookup(label_map, &holders.v[i].lemma);
                            const PgLabelEntry *ll = lp_idmap_lookup(label_map, &holders.v[i].lang);
                            if (!lt || lt->is_hex || lt->len <= 0) continue;
                            if (!ll || ll->is_hex || !is_iso_lang_code(ll->text, ll->len)) continue;
                            trows[ntr++] = (TransRow){
                                .translation = lt->text,
                                .trans_len = lt->len,
                                .language = ll->text,
                                .lang_len = ll->len,
                                .conf = holders.v[i].conf,
                                .witnesses = holders.v[i].matches,
                                .sense_rank = holders.v[i].sense_rank,
                                .lang_slot = 1
                            };
                        }
                        if (ntr > 0) {
                            lp_sort(trows, ntr, sizeof(TransRow), cmp_trans_dedup);
                            size_t dedup_n = 0;
                            for (size_t i = 0; i < ntr; i++) {
                                if (dedup_n > 0 &&
                                    trows[i].trans_len == trows[dedup_n - 1].trans_len &&
                                    trows[i].lang_len == trows[dedup_n - 1].lang_len &&
                                    memcmp(trows[i].translation, trows[dedup_n - 1].translation, (size_t)trows[i].trans_len) == 0 &&
                                    memcmp(trows[i].language, trows[dedup_n - 1].language, (size_t)trows[i].lang_len) == 0)
                                    continue;
                                trows[dedup_n++] = trows[i];
                            }
                            lp_sort(trows, dedup_n, sizeof(TransRow), cmp_trans_lang_group);
                            for (size_t i = 0; i < dedup_n; i++) {
                                if (i > 0 &&
                                    trows[i].sense_rank == trows[i - 1].sense_rank &&
                                    trows[i].lang_len == trows[i - 1].lang_len &&
                                    memcmp(trows[i].language, trows[i - 1].language, (size_t)trows[i].lang_len) == 0) {
                                    trows[i].lang_slot = trows[i - 1].lang_slot + 1;
                                } else {
                                    trows[i].lang_slot = 1;
                                }
                            }
                            lp_sort(trows, dedup_n, sizeof(TransRow), cmp_trans_final);
                            size_t emit_n = Min(dedup_n, (size_t)lim);
                            for (size_t i = 0; i < emit_n; i++) {
                                text *t_tr = cstring_to_text_with_len(trows[i].translation, trows[i].trans_len);
                                text *t_lg = cstring_to_text_with_len(trows[i].language, trows[i].lang_len);
                                Datum v[4] = {
                                    PointerGetDatum(t_tr),
                                    PointerGetDatum(t_lg),
                                    Float8GetDatum(trows[i].conf),
                                    Int64GetDatum(trows[i].witnesses)
                                };
                                bool nl[4] = { false, false, false, false };
                                set_put(fcinfo, ts, td, v, nl);
                                pfree(t_tr);
                                pfree(t_lg);
                            }
                        }
                    }
                    lp_idmap_free(lbl_ids);
                }
            }
        }
    }
    PG_FINALLY();
    {
        lp_vec_free(&holders);
        lp_vec_free(&att_rows);
        lp_idmap_free(label_map);
        lp_idmap_free(src_langs);
        lp_idmap_free(att_lookup);
        lp_idmap_free(sense_tuples);
        lp_vec_free(&raw);
        MemoryContextDelete(xctx);
    }
    PG_END_TRY();
    PG_RETURN_NULL();
}
