/* Recomposition and path realization: entities back to their text, display
 * labels, claim previews, reference resolution, and constituent outputs. */
#include "realize_internal.h"
#include "witness_record.h"

size_t lp_pg_realize_tnode(lp_idmap *t, const lp_id *id){
    bool fresh; size_t i = lp_idmap_put(t, id, &fresh);
    if (fresh) *(TNode *)lp_idmap_at(t,i) = (TNode){ .have=lp_tier0_codepoint(lp_pg_tier0(),id)>=0 };
    return i;
}
#define tnode lp_pg_realize_tnode

typedef struct { lp_idmap *nodes; const lp_idmap *inspect; MemoryContext keep; bool labels; int32 max_text; lp_mask tuple,opaque,claim,file; size_t found; } TextFrontier;
static void text_frontier_row(const lp_id *id,Datum path,Datum mask,void *context){
    TextFrontier *front=context;front->found++;
    lp_mask carrier=front->labels?lp_pg_phys_mask_w0(mask):0;
    bool tuple=(carrier&front->tuple)!=0,opaque=!tuple && (carrier&front->opaque)!=0;
    bool claim=(carrier&front->claim)!=0,file=(carrier&front->file)!=0;
    bool inspect=claim && front->inspect && lp_idmap_find(front->inspect,id)>=0;
    ScopedGeo geometry=geo_of(path);lp_path p=geometry.p;
    /* A row role is not an exclusive modality. The same scalar composition
     * can also have been used as a record, claim, or tuple (for example, "en" or "01").
     * Its actual Unicode surface remains readable in every containing path. */
    bool scalar_text=p.n>0;
    for(size_t i=0;i<p.n;i++){
        lp_id child=lp_path_id(p,i);
        if(lp_tier0_codepoint(lp_pg_tier0(),&child)<0){scalar_text=false;break;}
    }
    if(opaque && scalar_text)opaque=false;
    if(front->labels && !scalar_text && !tuple && !opaque){
        bool has_opaque_said=false,all_tuple_said=(p.n>=2);
        for(size_t i=0;i<p.n;i++){
            uint32 s=lp_path_said(p,i);
            if(s==LP_SAID_HOLDS || s==LP_SAID_RECORD || s==LP_SAID_METADATA){has_opaque_said=true;break;}
            if(s!=LP_SAID_TUPLE)all_tuple_said=false;
        }
        if(has_opaque_said)opaque=true;
        else if(all_tuple_said)tuple=true;
        else if(p.n>=2){
            const lp_highway *hw=lp_pg_highway();
            if(hw){
                /* Only treat an un-masked path as a highway tuple when its leading children
                 * are all multi-codepoint highway codes (run == 1). Single codepoints like 'r'
                 * paired with ISO-639 morphemes like 'ing' ("ringing" = [r, ing x 2]) are
                 * ordinary text surfaces, never highway tuples. */
                bool all_hw=true;
                size_t check=p.n<4?p.n:4;
                for(size_t i=0;i<check;i++){
                    lp_id ci=lp_path_id(p,i);
                    if(lp_path_run(p,i)>1 || lp_tier0_codepoint(lp_pg_tier0(),&ci)>=0 || !lp_highway_contains(hw,&ci)){
                        all_hw=false;
                        break;
                    }
                }
                if(all_hw){
                    if(p.n>16)opaque=true;
                    else tuple=true;
                }
            }
        }
    }
    /* A non-scalar composite with more children than a bounded label preview (e.g. a 1,086-row
     * image raster or multi-thousand-token binary/document block) cannot be a short display label;
     * mark opaque in O(1) so label previews never traverse multi-million-vertex media DAGs. */
    if(front->labels && front->max_text>0 && !scalar_text && !inspect && p.n>(size_t)front->max_text){
        TNode *me=lp_idmap_at(front->nodes,tnode(front->nodes,id));me->have=true;me->opaque=true;return;
    }
    if(opaque && !inspect && (file || p.n==0 || p.n>64)){
        TNode *me=lp_idmap_at(front->nodes,tnode(front->nodes,id));me->have=true;me->opaque=true;return;
    }
    lp_realize_child *kid=MemoryContextAlloc(front->keep,sizeof(lp_realize_child)*(p.n?p.n:1));
    for(size_t i=0;i<p.n;i++){
        kid[i]=(lp_realize_child){lp_path_id(p,i),lp_path_run(p,i),lp_path_said(p,i)};
        tnode(front->nodes,&kid[i].id);
    }
    TNode *me=lp_idmap_at(front->nodes,tnode(front->nodes,id));
    me->kid=kid;me->nkid=p.n;me->have=true;me->tuple=tuple;me->opaque=opaque;me->claim=claim;me->scalar=scalar_text;
}

static void read_levels_bounded(lp_idmap *t, MemoryContext keep, bool labels, const lp_idmap *inspect, int32 max_text){
    TextFrontier front={.nodes=t,.inspect=inspect,.keep=keep,.labels=labels,.max_text=max_text};
    if(labels){
        front.tuple=lp_pg_kind_mask(LP_KIND_TUPLE);
        front.file=lp_pg_kind_mask(LP_KIND_FILE);
        front.claim=lp_pg_kind_mask(LP_KIND_CLAIM);
        front.opaque=front.file | front.claim | lp_pg_kind_mask(LP_KIND_RECORD);
    }
    size_t begin=0,end=lp_idmap_count(t),window=frontier_window_ids();
    while(begin<end){
      /* Only newly discovered nodes form the next frontier. Shared descendants
       * of every requested root are read once in this Native context. */
      for(size_t at=begin;at<end;){
        size_t stop=at+Min(window,end-at),nwant=0;
        lp_id *want=palloc((stop-at)*sizeof(lp_id));
        for(;at<stop;at++)if(!((TNode *)lp_idmap_at(t,at))->have)want[nwant++]=*lp_idmap_key(t,at);
        if(!nwant){pfree(want);continue;}
        front.found=0;lp_pg_lookup_paths(want,nwant,labels,text_frontier_row,&front);
        if(!labels && front.found!=nwant)for(size_t i=0;i<nwant;i++){
          const TNode *me=lp_idmap_lookup(t,want+i);
          if(!me || !me->have){
            char hex[33]; lp_id_hex(want+i,hex);
            ereport(ERROR,(errmsg("laplace_text: no physicality for entity %s",hex)));
          }
        }
        if(labels)for(size_t i=0;i<nwant;i++){
          TNode *me=lp_idmap_at(t,(size_t)lp_idmap_find(t,want+i));
          if(!me->have){me->have=true;me->opaque=true;}
        }
        pfree(want);
      }
      begin=end;end=lp_idmap_count(t);
    }
}

void lp_pg_realize_read_levels(lp_idmap *t, MemoryContext keep, bool labels, const lp_idmap *inspect){
    read_levels_bounded(t, keep, labels, inspect, 0);
}

/* The walk itself is Native's (lp_realize): exact text and display labels,
 * runs, what is no part of text, and the cycle check. This file owns the
 * fetch: one frontier a DAG level, read before anything is rendered. */
typedef struct { lp_idmap *nodes; StringInfo out; size_t limit; } TextSink;
static int text_node(void *context,const lp_id *id,lp_realize_node *out){
    CHECK_FOR_INTERRUPTS();
    lp_idmap *nodes=((TextSink *)context)->nodes;int64 at=lp_idmap_find(nodes,id);
    if(at<0)return LP_REALIZE_ABSENT;
    TNode *node=lp_idmap_at(nodes,(size_t)at);
    if(!node->have)return LP_REALIZE_ABSENT;
    out->child=node->kid;out->n=node->nkid;
    out->flags=(node->tuple?LP_REALIZE_TUPLE:0)|(node->opaque?LP_REALIZE_OPAQUE:0)|(node->scalar?LP_REALIZE_SCALAR:0);
    return LP_REALIZE_KNOWN;
}
static int text_bytes(void *context,const uint8_t *bytes,size_t n){
    TextSink *s=(TextSink *)context;
    appendBinaryStringInfo(s->out,(const char *)bytes,(int)n);
    return s->limit && (size_t)s->out->len>=s->limit;
}
static void render_mode(lp_realizer *walk,lp_idmap *t,const lp_id *id,StringInfo out,uint32 mode,size_t limit){
    TextSink sink={t,out,limit};lp_realize_result result;
    if(!lp_realize(walk,lp_pg_tier0(),id,mode,text_node,text_bytes,&sink,&result))
        ereport(ERROR,(errcode(ERRCODE_DATA_EXCEPTION),
            errmsg(mode==LP_REALIZE_LABELS?"laplace_labels: cyclic composition":"laplace_text: cyclic composition")));
}
#define read_levels lp_pg_realize_read_levels
void lp_pg_realize_render(lp_realizer *walk,lp_idmap *t,const lp_id *id,StringInfo out){render_mode(walk,t,id,out,LP_REALIZE_TEXT,0);}
#define render lp_pg_realize_render
static void render_label(lp_realizer *walk,lp_idmap *t,const lp_id *id,StringInfo out){render_mode(walk,t,id,out,LP_REALIZE_LABELS,0);}
static void render_label_bounded(lp_realizer *walk,lp_idmap *t,const lp_id *id,StringInfo out,size_t limit){render_mode(walk,t,id,out,LP_REALIZE_LABELS,limit);}

static int utf8_truncate_bytes(const char *s, int len, int32 max_bytes)
{
    if (max_bytes <= 0 || len <= max_bytes) return len;
    return (int)lp_utf8_truncate(s, (size_t)len, (size_t)max_bytes);
}

void lp_pg_realize_labels_map(const lp_id *ids, size_t count, int32 max_text,
                              bool exact_text, MemoryContext ctx, lp_idmap *out_map)
{
    if (!count || !out_map) return;
    MemoryContext keep = AllocSetContextCreate(CurrentMemoryContext, "lp_pg_realize_labels_map", ALLOCSET_DEFAULT_SIZES);
    lp_idmap *t = lp_idmap_sized(sizeof(TNode));
    lp_realizer *walk = lp_realizer_new();
    PG_TRY();
    {
        for (size_t i = 0; i < count; i++) {
            if (lp_idmap_find(out_map, &ids[i]) < 0) tnode(t, &ids[i]);
        }
        if (lp_idmap_count(t) > 0) {
            read_levels_bounded(t, keep, !exact_text, NULL, exact_text ? 0 : max_text);
            size_t sink_limit = max_text > 0 ? (size_t)max_text + 8u : 0u;
            for (size_t i = 0; i < count; i++) {
                bool fresh = false;
                PgLabelEntry *ent = lp_idmap_get(out_map, &ids[i], &fresh);
                if (!fresh) continue;
                StringInfoData out;
                initStringInfo(&out);
                if (exact_text) render_mode(walk, t, &ids[i], &out, LP_REALIZE_TEXT, sink_limit);
                else render_label_bounded(walk, t, &ids[i], &out, sink_limit);
                bool is_hex = false;
                if (out.len == 32) {
                    char hex[33];
                    lp_id_hex(&ids[i], hex);
                    if (memcmp(out.data, hex, 32) == 0) is_hex = true;
                }
                int cut = utf8_truncate_bytes(out.data, out.len, max_text);
                char *copy = MemoryContextAlloc(ctx, (Size)cut + 1);
                if (cut > 0) memcpy(copy, out.data, (size_t)cut);
                copy[cut] = '\0';
                ent->text = copy;
                ent->len = cut;
                ent->is_hex = is_hex;
                pfree(out.data);
            }
        }
    }
    PG_FINALLY();
    {
        lp_idmap_free(t);
        lp_realizer_free(walk);
        MemoryContextDelete(keep);
    }
    PG_END_TRY();
}

static void read_levels_text_safe(lp_idmap *t, MemoryContext keep)
{
    TextFrontier front = { .nodes = t, .inspect = NULL, .keep = keep, .labels = false, .max_text = 0 };
    size_t begin = 0, end = lp_idmap_count(t), window = frontier_window_ids();
    while (begin < end) {
        for (size_t at = begin; at < end;) {
            size_t stop = at + Min(window, end - at), nwant = 0;
            lp_id *want = palloc((stop - at) * sizeof(lp_id));
            for (; at < stop; at++)
                if (!((TNode *)lp_idmap_at(t, at))->have) want[nwant++] = *lp_idmap_key(t, at);
            if (!nwant) { pfree(want); continue; }
            front.found = 0;
            lp_pg_lookup_paths(want, nwant, false, text_frontier_row, &front);
            if (front.found != nwant) {
                for (size_t i = 0; i < nwant; i++) {
                    TNode *me = lp_idmap_at(t, (size_t)lp_idmap_find(t, want + i));
                    if (!me->have) { me->have = true; me->opaque = true; }
                }
            }
            pfree(want);
        }
        begin = end;
        end = lp_idmap_count(t);
    }
}

void lp_pg_realize_text_map(const lp_id *ids, size_t count, int32 max_text,
                            MemoryContext ctx, lp_idmap *out_map)
{
    if (!count || !out_map) return;
    MemoryContext keep = AllocSetContextCreate(CurrentMemoryContext, "lp_pg_realize_text_map", ALLOCSET_DEFAULT_SIZES);
    lp_idmap *t = lp_idmap_sized(sizeof(TNode));
    lp_realizer *walk = lp_realizer_new();
    PG_TRY();
    {
        for (size_t i = 0; i < count; i++) {
            if (lp_idmap_find(out_map, &ids[i]) < 0) tnode(t, &ids[i]);
        }
        if (lp_idmap_count(t) > 0) {
            read_levels_text_safe(t, keep);
            for (size_t i = 0; i < count; i++) {
                bool fresh = false;
                PgLabelEntry *ent = lp_idmap_get(out_map, &ids[i], &fresh);
                if (!fresh) continue;
                int64 at = lp_idmap_find(t, &ids[i]);
                TNode *node = at >= 0 ? (TNode *)lp_idmap_at(t, (size_t)at) : NULL;
                if (node && node->opaque && node->nkid == 0 && lp_tier0_codepoint(lp_pg_tier0(), &ids[i]) < 0) {
                    ent->text = NULL;
                    ent->len = 0;
                    ent->is_hex = true;
                    continue;
                }
                StringInfoData out;
                initStringInfo(&out);
                render(walk, t, &ids[i], &out);
                int cut = utf8_truncate_bytes(out.data, out.len, max_text);
                char *copy = MemoryContextAlloc(ctx, (Size)cut + 1);
                if (cut > 0) memcpy(copy, out.data, (size_t)cut);
                copy[cut] = '\0';
                ent->text = copy;
                ent->len = cut;
                ent->is_hex = false;
                pfree(out.data);
            }
        }
    }
    PG_FINALLY();
    {
        lp_idmap_free(t);
        lp_realizer_free(walk);
        MemoryContextDelete(keep);
    }
    PG_END_TRY();
}

PG_FUNCTION_INFO_V1(laplace_text);
Datum laplace_text(PG_FUNCTION_ARGS){
    StringInfoData out; initStringInfo(&out); MemoryContext keep = CurrentMemoryContext;
    const lp_id *id = (const lp_id *)PG_GETARG_POINTER(0);
    lp_idmap *t = lp_idmap_sized(sizeof(TNode)); lp_realizer *walk = lp_realizer_new(); tnode(t, id);
    PG_TRY();{
      read_levels(t,keep,false,NULL);
      render(walk,t,id,&out);
    }PG_FINALLY();{lp_idmap_free(t);lp_realizer_free(walk);}PG_END_TRY();
    PG_RETURN_TEXT_P(cstring_to_text_with_len(out.data, out.len));
}

static Datum realize_batch(FunctionCallInfo fcinfo,bool labels){
    TupleDesc td;Tuplestorestate *ts=set_begin(fcinfo,labels ? "laplace_labels" : "laplace_text_batch",&td);
    MemoryContext keep=CurrentMemoryContext;
    int n;lp_id *ids=ids_of(PG_GETARG_ARRAYTYPE_P(0),&n);
    lp_idmap *t=lp_idmap_sized(sizeof(TNode));lp_realizer *walk=lp_realizer_new();
    PG_TRY();{
      for(int i=0;i<n;i++)tnode(t,ids+i);
      read_levels(t,keep,labels,NULL);
      for(int i=0;i<n;i++){
        StringInfoData out;initStringInfo(&out);
        if(labels)render_label(walk,t,ids+i,&out);else render(walk,t,ids+i,&out);
        text *content=cstring_to_text_with_len(out.data,out.len);
        Datum values[]={Int64GetDatum((int64)i+1),PointerGetDatum(ids+i),PointerGetDatum(content)};
        bool nulls[]={false,false,false};set_put(fcinfo,ts,td,values,nulls);
        pfree(content);pfree(out.data);
      }
    }PG_FINALLY();{lp_idmap_free(t);lp_realizer_free(walk);}PG_END_TRY();
    pfree(ids);PG_RETURN_NULL();
}

PG_FUNCTION_INFO_V1(laplace_text_batch);
Datum laplace_text_batch(PG_FUNCTION_ARGS){return realize_batch(fcinfo,false);}
PG_FUNCTION_INFO_V1(laplace_labels);
Datum laplace_labels(PG_FUNCTION_ARGS){return realize_batch(fcinfo,true);}

/* Single-ID display label directly on the Native DAG (NULL when input is NULL,
 * or when null_if_hex is requested and the ID has no realized label). */
PG_FUNCTION_INFO_V1(laplace_label_text);
Datum laplace_label_text(PG_FUNCTION_ARGS)
{
    if (PG_ARGISNULL(0)) PG_RETURN_NULL();
    bytea *b = PG_GETARG_BYTEA_PP(0);
    if (VARSIZE_ANY_EXHDR(b) != sizeof(lp_id))
        ereport(ERROR, (errcode(ERRCODE_INVALID_BINARY_REPRESENTATION),
                        errmsg("a blake3 ID is 16 bytes (got %zu)", (size_t)VARSIZE_ANY_EXHDR(b))));
    bool null_if_hex = (PG_NARGS() > 1 && !PG_ARGISNULL(1)) ? PG_GETARG_BOOL(1) : false;
    lp_id id;
    memcpy(id.b, VARDATA_ANY(b), sizeof(lp_id));

    MemoryContext keep = CurrentMemoryContext;
    lp_idmap *t = lp_idmap_sized(sizeof(TNode));
    lp_realizer *walk = lp_realizer_new();
    StringInfoData out;
    initStringInfo(&out);
    text *res = NULL;
    PG_TRY();
    {
        tnode(t, &id);
        read_levels(t, keep, true, NULL);
        render_label(walk, t, &id, &out);
        bool suppress = false;
        if (null_if_hex && out.len == 32) {
            char hex[33];
            lp_id_hex(&id, hex);
            if (memcmp(out.data, hex, 32) == 0) suppress = true;
        }
        if (!suppress) res = cstring_to_text_with_len(out.data, out.len);
    }
    PG_FINALLY();
    {
        lp_idmap_free(t);
        lp_realizer_free(walk);
        pfree(out.data);
    }
    PG_END_TRY();
    if (!res) PG_RETURN_NULL();
    PG_RETURN_TEXT_P(res);
}

/* Batch display realization preserving exact input ordinals and NULL slots. */
PG_FUNCTION_INFO_V1(laplace_label_array);
Datum laplace_label_array(PG_FUNCTION_ARGS)
{
    if (PG_ARGISNULL(0)) PG_RETURN_ARRAYTYPE_P(construct_empty_array(TEXTOID));
    ArrayType *arr = PG_GETARG_ARRAYTYPE_P(0);
    if (ARR_NDIM(arr) > 1)
        ereport(ERROR, (errcode(ERRCODE_ARRAY_SUBSCRIPT_ERROR), errmsg("laplace_label_array: expected 1-D bytea[]")));
    bool null_if_hex = (PG_NARGS() > 1 && !PG_ARGISNULL(1)) ? PG_GETARG_BOOL(1) : false;

    Datum *elems = NULL;
    bool *nulls = NULL;
    int count = 0;
    deconstruct_array(arr, BYTEAOID, -1, false, TYPALIGN_INT, &elems, &nulls, &count);
    if (count <= 0) {
        if (elems) pfree(elems);
        if (nulls) pfree(nulls);
        PG_RETURN_ARRAYTYPE_P(construct_empty_array(TEXTOID));
    }

    MemoryContext keep = CurrentMemoryContext;
    lp_id *ids = palloc0(sizeof(lp_id) * (Size)count);
    bool *valid = palloc0(sizeof(bool) * (Size)count);
    Datum *out_elems = palloc0(sizeof(Datum) * (Size)count);
    bool *out_nulls = palloc0(sizeof(bool) * (Size)count);
    lp_idmap *t = lp_idmap_sized(sizeof(TNode));
    lp_idmap *cache = lp_idmap_sized(sizeof(Datum));
    lp_realizer *walk = lp_realizer_new();

    PG_TRY();
    {
        for (int i = 0; i < count; i++) {
            if (nulls[i]) { out_nulls[i] = true; continue; }
            bytea *b = DatumGetByteaPP(elems[i]);
            if (VARSIZE_ANY_EXHDR(b) != sizeof(lp_id))
                ereport(ERROR, (errcode(ERRCODE_INVALID_BINARY_REPRESENTATION),
                                errmsg("a blake3 ID is 16 bytes (got %zu)", (size_t)VARSIZE_ANY_EXHDR(b))));
            memcpy(ids[i].b, VARDATA_ANY(b), sizeof(lp_id));
            valid[i] = true;
            tnode(t, &ids[i]);
        }
        read_levels(t, keep, true, NULL);
        for (int i = 0; i < count; i++) {
            if (!valid[i]) continue;
            bool fresh = false;
            Datum *cached = lp_idmap_get(cache, &ids[i], &fresh);
            if (fresh) {
                StringInfoData out;
                initStringInfo(&out);
                render_label(walk, t, &ids[i], &out);
                bool suppress = false;
                if (null_if_hex && out.len == 32) {
                    char hex[33];
                    lp_id_hex(&ids[i], hex);
                    if (memcmp(out.data, hex, 32) == 0) suppress = true;
                }
                *cached = suppress ? (Datum)0 : PointerGetDatum(cstring_to_text_with_len(out.data, out.len));
                pfree(out.data);
            }
            if (*cached == (Datum)0) {
                out_nulls[i] = true;
            } else {
                out_elems[i] = *cached;
                out_nulls[i] = false;
            }
        }
    }
    PG_FINALLY();
    {
        lp_idmap_free(cache);
        lp_idmap_free(t);
        lp_realizer_free(walk);
    }
    PG_END_TRY();

    int dims[1] = { count }, lbs[1] = { 1 };
    ArrayType *res = construct_md_array(out_elems, out_nulls, 1, dims, lbs, TEXTOID, -1, false, TYPALIGN_INT);
    pfree(ids); pfree(valid); pfree(out_elems); pfree(out_nulls);
    pfree(elems); pfree(nulls);
    PG_RETURN_ARRAYTYPE_P(res);
}

/* Reference preparation is one Native operation: preserve client ID/surface
 * positions, probe the complete identity set, then materialize only missing
 * labels for present identities. Text is never used to elect another entity. */
PG_FUNCTION_INFO_V1(laplace_resolve_refs);
Datum laplace_resolve_refs(PG_FUNCTION_ARGS){
    TupleDesc descriptor;Tuplestorestate *rows=set_begin(fcinfo,"laplace_resolve_refs",&descriptor);
    if(PG_ARGISNULL(0) && PG_ARGISNULL(1))PG_RETURN_NULL();
    if(PG_ARGISNULL(0) || PG_ARGISNULL(1))
        ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),errmsg("reference identities and surfaces must retain the same non-NULL ID positions")));
    ArrayType *identities=PG_GETARG_ARRAYTYPE_P(0),*labels=PG_GETARG_ARRAYTYPE_P(1);
    Datum *values,*surfaces;bool *missing,*unlabeled;int count,nlabels;
    deconstruct_array(identities,BYTEAOID,-1,false,TYPALIGN_INT,&values,&missing,&count);
    deconstruct_array(labels,TEXTOID,-1,false,TYPALIGN_INT,&surfaces,&unlabeled,&nlabels);
    if(count!=nlabels || ARR_NDIM(identities)>1 || ARR_NDIM(labels)>1)
        ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),errmsg("reference identities and surfaces must retain the same non-NULL ID positions")));
    lp_id *ids=palloc(sizeof(*ids)*Max(count,1));bool *present=palloc0(sizeof(*present)*Max(count,1));
    for(int i=0;i<count;i++){
        if(missing[i])ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),errmsg("reference identities and surfaces must retain the same non-NULL ID positions")));
        bytea *value=DatumGetByteaPP(values[i]);
        if(VARSIZE_ANY_EXHDR(value)!=sizeof(lp_id))ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),errmsg("Native reference ID must contain exactly 16 bytes")));
        memcpy(ids[i].b,VARDATA_ANY(value),sizeof(lp_id));
        present[i]=lp_tier0_codepoint(lp_pg_tier0(),ids+i)>=0;
    }
    lp_pg_present(ids,(size_t)count,present);
    lp_idmap *tree=lp_idmap_sized(sizeof(TNode));MemoryContext keep=CurrentMemoryContext;lp_realizer *walk=lp_realizer_new();
    PG_TRY();{
        for(int i=0;i<count;i++){
            if(present[i] && unlabeled[i])tnode(tree,ids+i);
        }
        read_levels(tree,keep,true,NULL);
        for(int i=0;i<count;i++){
            Datum label=surfaces[i];StringInfoData text;bool rendered=false;
            if(unlabeled[i]){
                initStringInfo(&text);rendered=true;
                if(present[i])render_label(walk,tree,ids+i,&text);
                else{char hex[33];lp_id_hex(ids+i,hex);appendStringInfoString(&text,hex);}
                label=PointerGetDatum(cstring_to_text_with_len(text.data,text.len));
            }
            Datum output[]={Int64GetDatum((int64)i+1),values[i],label,BoolGetDatum(present[i])};bool nulls[]={false,false,false,false};
            set_put(fcinfo,rows,descriptor,output,nulls);
            if(rendered){pfree(DatumGetPointer(label));pfree(text.data);}
        }
    }PG_FINALLY();{lp_idmap_free(tree);lp_realizer_free(walk);}PG_END_TRY();
    pfree(ids);pfree(present);pfree(values);pfree(surfaces);pfree(missing);pfree(unlabeled);PG_RETURN_NULL();
}

bool lp_pg_resolve_ref_id(text *input, lp_id *out){
    lp_id id; bool present = false;
    if (VARSIZE_ANY_EXHDR(input) == 32) {
        char hex[33]; memcpy(hex, VARDATA_ANY(input), 32); hex[32] = 0;
        if (!lp_id_unhex(hex, &id)) id = trunk_of(input, NULL, 0, NULL).id;
    } else {
        if (!VARSIZE_ANY_EXHDR(input)) return false;
        id = trunk_of(input, NULL, 0, NULL).id;
    }
    present = lp_tier0_codepoint(lp_pg_tier0(), &id) >= 0;
    lp_pg_present(&id, 1, &present);
    if (!present) return false;
    *out = id;
    return true;
}

PG_FUNCTION_INFO_V1(laplace_resolve_ref);
Datum laplace_resolve_ref(PG_FUNCTION_ARGS){
    lp_id id;
    if (!lp_pg_resolve_ref_id(PG_GETARG_TEXT_PP(0), &id)) PG_RETURN_NULL();
    PG_RETURN_BYTEA_P(bytes_datum(id.b, sizeof id));
}

/* Selected claims use the same path frontier and display reader as labels.
 * Only elected claim roots are opened; structural descendants retain their
 * existing label policy. Runs remain compressed throughout inspection. */
PG_FUNCTION_INFO_V1(laplace_claim_preview);
Datum laplace_claim_preview(PG_FUNCTION_ARGS){
    TupleDesc descriptor;Tuplestorestate *rows=set_begin(fcinfo,"laplace_claim_preview",&descriptor);
    int count;lp_id *ids=ids_of(PG_GETARG_ARRAYTYPE_P(0),&count);
    lp_idmap *tree=lp_idmap_sized(sizeof(TNode)),*selected=lp_idmap_new();lp_realizer *walk=lp_realizer_new();
    PG_TRY();{
        for(int i=0;i<count;i++){tnode(tree,ids+i);lp_idmap_put(selected,ids+i,NULL);}
        read_levels(tree,CurrentMemoryContext,true,selected);
        for(int i=0;i<count;i++){
            CHECK_FOR_INTERRUPTS();TNode *node=lp_idmap_at(tree,(size_t)lp_idmap_find(tree,ids+i));
            if(!node->claim || !node->nkid)continue;
            uint64 arity=0;for(size_t k=0;k<node->nkid;k++)arity+=node->kid[k].run;
            const lp_id *last=&node->kid[node->nkid-1].id;
            const lp_id *predicate=arity==3?&node->kid[node->kid[0].run>=2?0:1].id:NULL;
            StringInfoData type,fact;initStringInfo(&type);initStringInfo(&fact);
            if(predicate)render_label(walk,tree,predicate,&type);
            if(arity<=3)render_label(walk,tree,last,&fact);
            else for(size_t k=0;k<node->nkid;k++){
                if(k)appendStringInfoString(&fact," · ");
                render_label(walk,tree,&node->kid[k].id,&fact);
                if(node->kid[k].run>1)appendStringInfo(&fact," × %u",node->kid[k].run);
            }
            text *type_text=cstring_to_text_with_len(type.data,type.len),*fact_text=cstring_to_text_with_len(fact.data,fact.len);
            Datum values[]={Int64GetDatum((int64)i+1),PointerGetDatum(ids+i),
                predicate?PointerGetDatum(predicate):(Datum)0,
                PointerGetDatum(arity<=3?last:ids+i),PointerGetDatum(type_text),PointerGetDatum(fact_text)};
            bool nulls[]={false,false,predicate==NULL,false,false,false};set_put(fcinfo,rows,descriptor,values,nulls);
            pfree(type_text);pfree(fact_text);pfree(type.data);pfree(fact.data);
        }
    }PG_FINALLY();{lp_idmap_free(tree);lp_idmap_free(selected);lp_realizer_free(walk);}PG_END_TRY();
    pfree(ids);PG_RETURN_NULL();
}

/* laplace_paths(ids): the paths of a set of entities: one DAG level per call. */
typedef struct { FunctionCallInfo call; Tuplestorestate *rows; TupleDesc descriptor; } PathOutput;
static void path_output_row(const lp_id *id,Datum path,Datum mask,void *context){
    PathOutput *output=context;Datum values[]={id_datum(id),path};bool nulls[]={false,false};
    set_put(output->call,output->rows,output->descriptor,values,nulls);
}
PG_FUNCTION_INFO_V1(laplace_paths);
Datum laplace_paths(PG_FUNCTION_ARGS){
    TupleDesc descriptor;Tuplestorestate *rows=set_begin(fcinfo,"laplace_paths",&descriptor);
    int count;lp_id *ids=ids_of(PG_GETARG_ARRAYTYPE_P(0),&count);lp_idmap *unique=lp_idmap_new();
    PG_TRY();{
        for(int i=0;i<count;i++)lp_idmap_put(unique,ids+i,NULL);
        PathOutput output={fcinfo,rows,descriptor};
        lp_pg_lookup_paths(lp_idmap_keys(unique),lp_idmap_count(unique),false,path_output_row,&output);
    }PG_FINALLY();{lp_idmap_free(unique);}PG_END_TRY();
    pfree(ids);PG_RETURN_NULL();
}

/* Ordered packed constituents of a set, decoded by the owner of the Native
 * carrier. Generic PostGIS/legacy mantissa decoders do not share this layout. */
typedef struct { PathOutput output; int32 depth; lp_idmap *expanded; lp_vec(lp_id) next; } BelowOutput;
static void constituent_rows(PathOutput *output,const lp_id *id,Datum path,Datum mask,BelowOutput *below){
    ScopedGeo geometry=geo_of(path);lp_path p=geometry.p;
    bool is_tuple=(lp_pg_phys_mask_w0(mask)&lp_pg_kind_mask(LP_KIND_TUPLE))!=0;
    if(p.n>PG_INT32_MAX)ereport(ERROR,(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),errmsg("too many packed constituents")));
    for(size_t i=0;i<p.n;i++){
        CHECK_FOR_INTERRUPTS();lp_id child=lp_path_id(p,i);double m;
        memcpy(&m,p.v+i*4*sizeof(double)+3*sizeof(double),sizeof m);
        uint64 bits=lp_m_bits(m);
        if(is_tuple && !lp_m_said(m))bits|=(uint64)LP_SAID_TUPLE<<LP_M_RUN_BITS;
        Datum values[]={id_datum(id),Int32GetDatum((int32)i+1),id_datum(&child),
            Int32GetDatum((int32)lp_path_run(p,i)),Int64GetDatum((int64)bits),Int32GetDatum(below?below->depth:0)};
        bool nulls[]={false,false,false,false,false,false};
        set_put(output->call,output->rows,output->descriptor,values,nulls);
        if(below){bool fresh;lp_idmap_put(below->expanded,&child,&fresh);if(fresh)lp_push(&below->next,child);}
    }
}
static void constituent_output_row(const lp_id *id,Datum path,Datum mask,void *context){constituent_rows(context,id,path,mask,NULL);}
static void below_output_row(const lp_id *id,Datum path,Datum mask,void *context){
    BelowOutput *below=context;constituent_rows(&below->output,id,path,mask,below);
}
PG_FUNCTION_INFO_V1(laplace_constituents);
Datum laplace_constituents(PG_FUNCTION_ARGS){
    TupleDesc descriptor;Tuplestorestate *rows=set_begin(fcinfo,"laplace_constituents",&descriptor);
    int count;lp_id *ids=ids_of(PG_GETARG_ARRAYTYPE_P(0),&count);lp_idmap *unique=lp_idmap_new();
    PG_TRY();{
        for(int i=0;i<count;i++)lp_idmap_put(unique,ids+i,NULL);
        PathOutput output={fcinfo,rows,descriptor};
        lp_pg_lookup_paths(lp_idmap_keys(unique),lp_idmap_count(unique),true,constituent_output_row,&output);
    }PG_FINALLY();{lp_idmap_free(unique);}PG_END_TRY();
    pfree(ids);PG_RETURN_NULL();
}

/* laplace_below(ids, depth): the downward closure of laplace_constituents. Depth 1 is each input's constituents, each
 * later depth the constituents of the children not yet expanded; every parent expanded once, one path read a depth. */
PG_FUNCTION_INFO_V1(laplace_below);
Datum laplace_below(PG_FUNCTION_ARGS){
    TupleDesc descriptor;Tuplestorestate *rows=set_begin(fcinfo,"laplace_below",&descriptor);
    int32 depth=PG_GETARG_INT32(1);
    if(depth<0)ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),errmsg("laplace_below: depth must not be negative")));
    int count;lp_id *ids=ids_of(PG_GETARG_ARRAYTYPE_P(0),&count);
    BelowOutput below={{fcinfo,rows,descriptor},0,lp_idmap_new(),{0}};lp_vec(lp_id) frontier={0};
    PG_TRY();{
        for(int i=0;i<count;i++){bool fresh;lp_idmap_put(below.expanded,ids+i,&fresh);if(fresh)lp_push(&frontier,ids[i]);}
        for(int32 d=1;d<=depth && frontier.n;d++){
            CHECK_FOR_INTERRUPTS();below.depth=d;below.next.n=0;
            lp_pg_lookup_paths(frontier.v,frontier.n,true,below_output_row,&below);
            frontier.n=0;for(size_t i=0;i<below.next.n;i++)lp_push(&frontier,below.next.v[i]);
        }
    } PG_FINALLY();{lp_idmap_free(below.expanded);lp_vec_free(&below.next);lp_vec_free(&frontier);}PG_END_TRY();
    pfree(ids);PG_RETURN_NULL();
}

/* ---------------------------------------------------------------- batched witnesses with realized source names */
typedef struct {
    lp_id witness, lineage, record_id;
    double trust;
    int64 parts;
    bool has_lin, has_record;
} WitnessNamedRow;

typedef struct {
    lp_vec(WitnessNamedRow) rows;
    lp_vec(lp_id) wids;
    lp_idmap *by_w;
    lp_idmap *rec_counts;
} WitnessNamedCollect;

static void witness_named_visit(const lp_id *id, const lp_id *lineage, double trust, void *context){
    WitnessNamedCollect *c = context;
    size_t idx = c->rows.n;
    WitnessNamedRow r = { .witness = *id, .trust = trust, .has_lin = (lineage != NULL) };
    if (lineage) r.lineage = *lineage;
    lp_push(&c->rows, r);
    lp_push(&c->wids, *id);
    *(size_t *)lp_idmap_get(c->by_w, id, NULL) = idx;
}

static void witness_trunk_path(const lp_id *id, Datum path, Datum mask, void *context){
    (void)mask;
    WitnessNamedCollect *c = context;
    size_t *pidx = lp_idmap_lookup(c->by_w, id);
    if (!pidx) return;
    ScopedGeo g = geo_of(path);
    if (g.p.n == 0) return;
    WitnessNamedRow *r = &c->rows.v[*pidx];
    size_t plen = lp_path_len(g.p);
    r->parts = plen > PG_INT64_MAX ? PG_INT64_MAX : (int64)plen;
    if (!lp_pg_witness_record(g.p, &r->record_id)) return;
    r->has_record = true;
    (*(int64 *)lp_idmap_get(c->rec_counts, &r->record_id, NULL))++;
}

PG_FUNCTION_INFO_V1(laplace_witnesses_named);
Datum laplace_witnesses_named(PG_FUNCTION_ARGS){
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_witnesses_named", &td);
    WitnessNamedCollect c = { .by_w = lp_idmap_sized(sizeof(size_t)), .rec_counts = lp_idmap_sized(sizeof(int64)) };
    lp_idmap *t = lp_idmap_sized(sizeof(TNode));
    lp_realizer *walk = lp_realizer_new();
    PG_TRY(); {
        lp_pg_scan_all_witnesses(witness_named_visit, &c);
        if (c.wids.n > 0) {
            lp_pg_lookup_paths_tiers(c.wids.v, c.wids.n, false, 1, -1, witness_trunk_path, &c);
            for (size_t i = 0; i < c.rows.n; i++)
                if (c.rows.v[i].has_record) tnode(t, &c.rows.v[i].record_id);
            read_levels(t, CurrentMemoryContext, true, NULL);
        }
        for (size_t i = 0; i < c.rows.n; i++) {
            const WitnessNamedRow *r = &c.rows.v[i];
            StringInfoData out; initStringInfo(&out);
            if (r->has_record) render_label(walk, t, &r->record_id, &out);
            text *name_t = cstring_to_text_with_len(out.data, out.len);
            int64 readings = 0;
            if (r->has_record) {
                int64 *cnt = lp_idmap_lookup(c.rec_counts, &r->record_id);
                if (cnt) readings = *cnt;
            }
            Datum v[7] = {
                id_datum(&r->witness),
                Float8GetDatum(r->trust),
                r->has_lin ? id_datum(&r->lineage) : (Datum)0,
                r->has_record ? id_datum(&r->record_id) : (Datum)0,
                PointerGetDatum(name_t),
                Int64GetDatum(r->parts),
                Int64GetDatum(readings)
            };
            bool nl[7] = { false, false, !r->has_lin, !r->has_record, false, false, false };
            set_put(fcinfo, ts, td, v, nl);
            pfree(DatumGetPointer(v[0]));
            if (r->has_lin) pfree(DatumGetPointer(v[2]));
            if (r->has_record) pfree(DatumGetPointer(v[3]));
            pfree(name_t); pfree(out.data);
        }
    } PG_FINALLY(); {
        lp_idmap_free(t); lp_realizer_free(walk);
        lp_idmap_free(c.by_w); lp_idmap_free(c.rec_counts);
        lp_vec_free(&c.rows); lp_vec_free(&c.wids);
    } PG_END_TRY();
    return (Datum)0;
}

