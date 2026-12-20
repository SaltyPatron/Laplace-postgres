/* Transfer the directed argument order of an attested UD predicate.
 * Syntax licenses a reading for review. It never licenses a new witness.
 * Predicate, subject dependency and object dependency must share one
 * source record. Keep the input spans byte exact, including separators. */
#include "pg_core.h"
#include "utils/builtins.h"
#include "catalog/pg_type_d.h"
#include "unicode/uchar.h"
#include "unicode/utf8.h"

enum Tag { NOUN, PROPER, PRONOUN, DET, ADJECTIVE, VERB, AUXILIARY, ADVERB,
           ADPOSITION, PARTICLE, SUBORD, COORDINATOR, NUMBER, INTERJ, OTHER, SYMBOL,
           PUNCTUATION, ROOT_TAG, NSUBJ, OBJ, TAG_COUNT };
static const char *const labels[]={
    "NOUN","PROPN","PRON","DET","ADJ","VERB","AUX","ADV","ADP","PART",
    "SCONJ","CCONJ","NUM","INTJ","X","SYM","PUNCT","root","nsubj","obj"
};
typedef struct { lp_id form, tag, root, modifier, lemma, form_claim; int start,end,role; bool terminal,nonassertive,declared,name_start; } Word;
typedef struct { int first,limit,start,end,verb; const char *reason; } Sentence;
typedef struct { lp_id *id; int n; } Parts;
typedef struct { lp_id root; Parts record; } Example;
typedef struct {
    lp_id tags[TAG_COUNT];
    lp_idmap *scope,*roles,*examples,*forms,*roots;
    const char *text;
    Word *words;
    int n;
    MemoryContext owner;
} Parse;
typedef struct { int order; lp_id context,subject,object,left_tag,right_tag; } Frame;
static lp_id pair(lp_id a,lp_id b){
    lp_id id,ids[]={a,b}; lp_id_compose(ids,2,&id); return id;
}
static lp_id triple(lp_id a,lp_id b,lp_id c){
    lp_id id,ids[]={a,b,c}; lp_id_compose(ids,3,&id); return id;
}

static void collect(void *ctx,size_t off,size_t length,const lp_ref *ref){
    Parse *p=ctx;
    const uint8_t *s=(const uint8_t *)p->text+off;
    bool blank=true;
    UChar32 cp=-1;
    for(int32 i=0;i<(int32)length;){
        U8_NEXT(s,i,(int32)length,cp);
        if(!u_isUWhiteSpace(cp)) blank=false;
    }
    if(blank)return;
    Word *w=p->words+p->n++;
    w->form=ref->id;w->start=(int)off;w->end=(int)(off+length);
    w->role=-1;
    w->terminal=u_getIntPropertyValue(cp,UCHAR_SENTENCE_BREAK)==U_SB_ATERM ||
                cp==0x3002 || cp==0x0964;
}
static lp_id named(const char *name){
    lp_id id;
    if(!lp_text_id(lp_pg_text_context(),name,strlen(name),&id))
        ereport(ERROR,(errmsg("Unavailable UD label")));
    return id;
}
static double standing(Parse *p,lp_id id){
    const lp_standing *r=lp_idmap_lookup(p->roles,&id);
    return r ? r->rating : LP_GLICKO_RATING;
}
static bool positive(Parse *p,lp_id id){
    const lp_standing *r=lp_idmap_lookup(p->roles,&id);
    return r && r->rating>LP_GLICKO_RATING;
}
static void read_roles(Parse *p,const lp_id *source,Oid arr){
    lp_id neg=pair(named("PronType"),named("Neg"));
    lp_id question=pair(named("PronType"),named("Int"));
    lp_id polarity=pair(named("Polarity"),named("Neg"));
    lp_id article=pair(named("PronType"),named("Art"));
    const int width=ROOT_TAG+5;
    int n=0;
    lp_id *claims=palloc_array(lp_id,(size_t)p->n*width);
    for(int i=0;i<p->n;i++){
        Word *w=p->words+i;
        for(int k=0;k<=ROOT_TAG;k++)claims[n++]=pair(w->form,p->tags[k]);
        claims[n++]=pair(w->form,neg);
        claims[n++]=pair(w->form,question);
        claims[n++]=pair(w->form,polarity);
        claims[n++]=pair(w->form,article);
    }
    lp_pg_solve_scoped_standings(claims,n,arr,source,1,p->roles);
    for(int i=0;i<p->n;i++){
        Word *w=p->words+i;
        double best=LP_GLICKO_RATING;
        for(int k=0;k<=ROOT_TAG;k++){
            lp_id claim=claims[i*width+k];
            const lp_standing *r=lp_idmap_lookup(p->roles,&claim);
            if(!r || r->rating<=LP_GLICKO_RATING)continue;
            if(k==ROOT_TAG){ w->root=claim; continue; }
            if(r->rating==best){w->role=-1;continue;}
            if(r->rating>best){best=r->rating;w->role=k;w->tag=claim;}
        }
        double art=standing(p,pair(w->form,article));
        double negative=Max(standing(p,pair(w->form,neg)),standing(p,pair(w->form,polarity)));
        w->nonassertive=(w->role==PRONOUN && positive(p,pair(w->form,question))) ||
            (negative>LP_GLICKO_RATING && negative>=art);
        if(art>LP_GLICKO_RATING && art>negative && art>standing(p,pair(w->form,question)) &&
           positive(p,pair(w->form,p->tags[DET])) && w->role!=DET){
            w->role=DET;
            w->tag=pair(w->form,p->tags[DET]);
            w->modifier=pair(w->form,article);
        }
    }
    pfree(claims);
}
/* Names belong to the manuscript, not to the UD source. Only complete
 * spans between actual ICU segment boundaries can match. Preserve the
 * author's surface and report exactly which bindings the reading used. */
static void name_spans(Parse *p,Sentence *s,size_t count,ArrayType *scope){
    Datum *names; bool *missing; int nn;
    deconstruct_array(scope,TEXTOID,-1,false,TYPALIGN_INT,&names,&missing,&nn);
    if(nn>2048)ereport(ERROR,(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),errmsg("Too many manuscript names")));
    text **labels=palloc_array(text *,Max(nn,1));
    for(int k=0;k<nn;k++){
        if(missing[k])ereport(ERROR,(errmsg("A manuscript name cannot be null")));
        labels[k]=DatumGetTextPP(names[k]);
        if(!VARSIZE_ANY_EXHDR(labels[k]))ereport(ERROR,(errmsg("A manuscript name cannot be empty")));
    }
    for(size_t i=0;i<count;i++){
        Sentence *sentence=s+i;
        for(int j=sentence->first;j<sentence->limit;j++){
            Word *w=p->words+j;
            if(w->terminal)continue;
            int best=j-1;
            for(int k=0;k<nn;k++){
                size_t n=VARSIZE_ANY_EXHDR(labels[k]);
                if(n>(size_t)(sentence->end-w->start) ||
                   memcmp(p->text+w->start,VARDATA_ANY(labels[k]),n))continue;
                int end=w->start+(int)n;
                int z=j;
                while(z<sentence->limit && p->words[z].end<end)z++;
                if(z<sentence->limit && p->words[z].end==end && !p->words[z].terminal && z>best)best=z;
            }
            if(best<j)continue;
            w->name_start=true;
            for(int z=j;z<=best;z++){
                p->words[z].role=PROPER;
                p->words[z].nonassertive=false;
                p->words[z].declared=true;
            }
            j=best;
        }
    }
}
/* A witnessed modifier/head edge can disambiguate a multilingual
 * determiner or adjective. Never use that to remove an operator. */
static void modifiers(Parse *p,Sentence *s,size_t count,Oid arr,const lp_id *source){
    lp_id det=named("det"),adj=named("amod");
    lp_id *claims=palloc_array(lp_id,(size_t)p->n*2);
    int n=0;
    for(int pass=0;pass<2;pass++){
        for(size_t i=0;i<count;i++){
            int end=s[i].limit;
            if(end>s[i].first && p->words[end-1].terminal)end--;
            Word *head=NULL;
            for(int j=end-1;j>=s[i].first;j--){
                Word *w=&p->words[j];
                if(w->role==VERB || w->nonassertive || w->declared){head=NULL;continue;}
                if(!head){
                    if(w->role==NOUN || w->role==PROPER || positive(p,pair(w->form,p->tags[NOUN])))head=w;
                    continue;
                }
                lp_id d=triple(w->form,det,head->form),a=triple(w->form,adj,head->form);
                bool isdet=positive(p,pair(w->form,p->tags[DET]));
                bool isadj=positive(p,pair(w->form,p->tags[ADJECTIVE]));
                if(!pass){
                    if(isdet)claims[n++]=d;
                    if(isadj)claims[n++]=a;
                    continue;
                }
                isdet=isdet && positive(p,d);
                isadj=isadj && positive(p,a);
                if(isdet!=isadj){
                    w->role=isdet?DET:ADJECTIVE;
                    w->tag=pair(w->form,p->tags[w->role]);w->modifier=isdet?d:a;
                    if(head->role!=PROPER){
                        head->role=NOUN;head->tag=pair(head->form,p->tags[NOUN]);
                    }
                }
            }
        }
        if(!pass && n)lp_pg_solve_scoped_standings(claims,n,arr,source,1,p->roles);
    }
    pfree(claims);
}
static bool nominal(const Word *w,int a,int b){
    int heads=0;
    for(int i=a;i<b;i++){
        switch(w[i].role){
            case PROPER: if(i==a || w[i].name_start || w[i-1].role!=PROPER) heads++; break;
            case NOUN: heads++;break;
            case PRONOUN: return b==a+1;
            case DET: if(i!=a)return false;break;
            case ADJECTIVE: case NUMBER:break;
            default:return false;
        }
    }
    return heads==1;
}
static void nominate(Parse *p,Sentence *s){
    Word *w=p->words;
    s->verb=-1;
    if(s->limit>s->first && w[s->limit-1].terminal)s->limit--;
    for(int i=s->first;i<s->limit;i++){
        if(w[i].nonassertive){s->reason="Interrogative or negative operator";return;}
        if(w[i].role<0){s->reason="Unknown or ambiguous grammatical role";return;}
        if(w[i].role==VERB){
            if(s->verb>=0){s->reason="Multiple predicates need separate readings";return;}
            s->verb=i;
        }
    }
    /* A surface can be an adposition in one language and a verb in
     * another. Require both an observed VERB reading and a rooted
     * dependency frame, and a unique complete argument partition. */
    if(s->verb<0){
        for(int i=s->first+1;i+1<s->limit;i++){
            if(w[i].declared || lp_id_eq(&w[i].root,&(lp_id){{0}}) ||
                !positive(p,pair(w[i].form,p->tags[VERB])) ||
                !nominal(w,s->first,i) || !nominal(w,i+1,s->limit))continue;
            if(s->verb>=0){s->reason="Competing predicate readings";return;}
            s->verb=i;
        }
        if(s->verb>=0){
            Word *predicate=w+s->verb;
            predicate->role=VERB;predicate->tag=pair(predicate->form,p->tags[VERB]);
            predicate->modifier=(lp_id){{0}};
        }
    }
    int v=s->verb;
    if(v<0 || lp_id_eq(&w[v].root,&(lp_id){{0}})){s->reason="No witnessed verbal root";return;}
    if(!nominal(w,s->first,v) || !nominal(w,v+1,s->limit)){
        s->reason="Unresolved arguments or additional operators";return;
    }
    lp_idmap_put(p->roots,&w[v].root,NULL);
}
static void example_hit(const lp_id *claim,const lp_id *record,void *ctx){
    Parse *p=ctx;
    if(lp_idmap_find(p->roots,claim)<0)return;
    Example *x=lp_idmap_get(p->examples,record,NULL);
    x->root=*claim;
}
static void record_path(const lp_id *id,Datum path,Datum mask,void *ctx){
    Parse *p=ctx;
    Example *x=lp_idmap_lookup(p->examples,id);
    MemoryContext previous=MemoryContextSwitchTo(p->owner);
    x->record.id=lp_pg_ordered_parts(path,&x->record.n);
    if(x->record.n>=3)lp_idmap_put(p->forms,x->record.id+1,NULL);
    MemoryContextSwitchTo(previous);
}
static void form_path(const lp_id *id,Datum path,Datum mask,void *ctx){
    Parse *p=ctx;
    Parts *x=lp_idmap_lookup(p->forms,id);
    MemoryContext previous=MemoryContextSwitchTo(p->owner);
    x->id=lp_pg_ordered_parts(path,&x->n);
    MemoryContextSwitchTo(previous);
}
static bool contains(Parts r,lp_id id){
    for(int i=3;i<r.n;i++)if(lp_id_eq(&r.id[i],&id))return true;
    return false;
}
/* Where both argument orders occur, compare the grammatical heads
 * in the same example. Pronouns must agree in form too: subject and
 * object pronouns frequently share a UPOS. No vote by frequency. */
static Word *head_word(Parse *p,int start,int end){
    for(int i=end-1;i>=start;i--){
        Word *w=p->words+i;
        if(w->role==NOUN || w->role==PROPER || w->role==PRONOUN)return w;
    }
    return NULL;
}
static bool matches(Parse *p,Word *head,lp_id form,Parts record,lp_id *tag){
    if(!head || (head->role==PRONOUN && !lp_id_eq(&form,&head->form)))return false;
    *tag=pair(form,p->tags[head->role]);
    return contains(record,*tag);
}
static void incorporate(Frame *f,bool *dispute,Frame candidate){
    if(f->order && f->order!=candidate.order)*dispute=true;
    if(!f->order || lp_id_cmp(&candidate.context,&f->context)<0)*f=candidate;
}
static Frame resolve_frame(Parse *p,Word *verb,Sentence *sentence){
    Frame f={0},specific={0};
    Word *left=head_word(p,sentence->first,sentence->verb);
    Word *right=head_word(p,sentence->verb+1,sentence->limit);
    bool mixed=false,unclear=false;
    for(size_t k=0;k<lp_idmap_count(p->examples);k++){
        Example *ex=lp_idmap_at(p->examples,k);
        Parts r=ex->record;
        if(r.n<3 || !lp_id_eq(&ex->root,&verb->root) || !contains(r,verb->tag))continue;
        Parts *seq=lp_idmap_lookup(p->forms,r.id+1);
        if(!seq || seq->n<3)continue;
        int a=-1,b=-1,v=-1;
        lp_id sub={{0}},obj={{0}};
        bool ambiguous=false;
        for(int i=0;i<seq->n;i++){
            lp_id word=seq->id[i];
            if(lp_id_eq(&word,&verb->form)){if(v!=-1)ambiguous=true;v=i;}
            lp_id l=triple(word,p->tags[NSUBJ],verb->form);
            lp_id h=triple(word,p->tags[OBJ],verb->form);
            if(contains(r,l)){if(a!=-1)ambiguous=true;a=i;sub=l;}
            if(contains(r,h)){if(b!=-1)ambiguous=true;b=i;obj=h;}
        }
        if(ambiguous || a<0 || b<0 || v<0)continue;
        int order=a<v && v<b ? 1 : b<v && v<a ? -1 : 0;
        if(!order)continue;
        Frame candidate={.order=order,.context=*lp_idmap_key(p->examples,k),.subject=sub,.object=obj};
        incorporate(&f,&mixed,candidate);
        if(matches(p,left,seq->id[Min(a,b)],r,&candidate.left_tag) &&
           matches(p,right,seq->id[Max(a,b)],r,&candidate.right_tag))
            incorporate(&specific,&unclear,candidate);
    }
    if(!mixed)return f;
    if(specific.order && !unclear)return specific;
    f.order=0;
    return f;
}

static text *span(Parse *p,int start,int end){
    return cstring_to_text_with_len(p->text+p->words[start].start,
        p->words[end-1].end-p->words[start].start);
}
static lp_id identity(text *t){
    lp_id id;
    if(!lp_text_id(lp_pg_text_context(),VARDATA_ANY(t),VARSIZE_ANY_EXHDR(t),&id))
        ereport(ERROR,(errmsg("Unable to decompose argument span")));
    return id;
}
typedef struct { lp_id form,claim; bool ambiguous; } Lemma;
typedef struct { lp_idmap *forms; lp_id relation; } LemmaLookup;
static void find_lemma(const PgClaimHit *hit,void *ctx){
    LemmaLookup *lookup=ctx;
    if(hit->rating<=LP_GLICKO_RATING || !hit->path || hit->i<1 ||
       (size_t)hit->i>lp_idmap_count(lookup->forms))return;
    size_t at=(size_t)hit->i-1;
    Lemma *l=lp_idmap_at(lookup->forms,at);
    int n;
    lp_id *ids=lp_pg_ordered_parts(hit->path,&n);
    if(n==3 && lp_id_eq(ids,lp_idmap_key(lookup->forms,at)) && lp_id_eq(ids+1,&lookup->relation)){
        if(!lp_id_eq(&l->claim,&(lp_id){{0}}) && !lp_id_eq(ids+2,&l->form))l->ambiguous=true;
        l->form=ids[2];l->claim=hit->entity;
    }
    pfree(ids);
}
static void load_frames(Parse *p,lp_idmap *roots){
    if(!lp_idmap_count(roots))return;
    size_t records=lp_idmap_count(p->examples),forms=lp_idmap_count(p->forms);
    lp_pg_positive_contexts(lp_idmap_keys(roots),(int)lp_idmap_count(roots),p->scope,example_hit,p);
    if(lp_idmap_count(p->examples)>records)
        lp_pg_lookup_paths(lp_idmap_keys(p->examples)+records,lp_idmap_count(p->examples)-records,false,record_path,p);
    if(lp_idmap_count(p->forms)>forms)
        lp_pg_lookup_paths(lp_idmap_keys(p->forms)+forms,lp_idmap_count(p->forms)-forms,false,form_path,p);
}

/* Resolve the whole passage before emission. Each distinct unresolved
 * predicate joins one lemma probe, one standing set and one set of new
 * example roots. Retain the sentence-specific argument analysis. */
static void resolve_passage(Parse *p,Sentence *s,size_t count,Oid arr,Frame *frames){
    lp_idmap *forms=lp_idmap_sized(sizeof(Lemma)),*claims=lp_idmap_new(),*extra=lp_idmap_new();
    PG_TRY();{
        for(size_t i=0;i<count;i++)if(!s[i].reason){
            Word *w=p->words+s[i].verb;
            frames[i]=resolve_frame(p,w,s+i);
            if(!frames[i].order && lp_id_eq(&frames[i].context,&(lp_id){{0}}))
                lp_idmap_put(forms,&w->form,NULL);
        }
        const lp_id *source=lp_idmap_keys(p->scope);
        if(lp_idmap_count(forms)){
            LemmaLookup lookup={forms,named("lemma")};
            lp_pg_claims_each_scoped_direct(lp_idmap_keys(forms),(int)lp_idmap_count(forms),-1,0,
                NULL,0,1,&lookup.relation,1,3,NULL,0,true,source,1,arr,find_lemma,&lookup);
        }
        for(size_t k=0;k<lp_idmap_count(forms);k++){
            const Lemma *l=lp_idmap_at(forms,k);
            if(l->ambiguous || lp_id_eq(&l->claim,&(lp_id){{0}}) ||
               lp_id_eq(lp_idmap_key(forms,k),&l->form))continue;
            lp_id tag=pair(l->form,p->tags[VERB]),root=pair(l->form,p->tags[ROOT_TAG]);
            lp_idmap_put(claims,&tag,NULL);
            lp_idmap_put(claims,&root,NULL);
        }
        if(lp_idmap_count(claims))
            lp_pg_solve_scoped_standings(lp_idmap_keys(claims),(int)lp_idmap_count(claims),arr,source,1,p->roles);
        for(size_t i=0;i<count;i++)if(!s[i].reason && !frames[i].order &&
                lp_id_eq(&frames[i].context,&(lp_id){{0}})){
            Word *w=p->words+s[i].verb;
            const Lemma *l=lp_idmap_lookup(forms,&w->form);
            if(!l || l->ambiguous || lp_id_eq(&l->claim,&(lp_id){{0}}) || lp_id_eq(&l->form,&w->form))continue;
            lp_id tag=pair(l->form,p->tags[VERB]),root=pair(l->form,p->tags[ROOT_TAG]);
            if(!positive(p,tag) || !positive(p,root))continue;
            w->form_claim=l->claim;w->lemma=l->form;
            bool fresh;
            lp_idmap_put(p->roots,&root,&fresh);
            if(fresh)lp_idmap_put(extra,&root,NULL);
        }
        load_frames(p,extra);
        for(size_t i=0;i<count;i++)if(!s[i].reason){
            const Word *w=p->words+s[i].verb;
            if(lp_id_eq(&w->form_claim,&(lp_id){{0}}))continue;
            Word lemma={.form=w->lemma,.tag=pair(w->lemma,p->tags[VERB]),.root=pair(w->lemma,p->tags[ROOT_TAG])};
            frames[i]=resolve_frame(p,&lemma,s+i);
        }
    }PG_FINALLY();{
        lp_idmap_free(forms);lp_idmap_free(claims);lp_idmap_free(extra);
    }PG_END_TRY();
}
static void emit_sentence(FunctionCallInfo fcinfo,Tuplestorestate *rows,TupleDesc td,
                          Parse *p,Sentence *s,int number,Oid el,Frame f){
    Datum values[10]={0};bool nulls[10]={false};
    Datum *names=palloc_array(Datum,s->limit-s->first+1);
    int named_count=0;
    values[0]=Int32GetDatum(number);
    values[1]=PointerGetDatum(cstring_to_text_with_len(p->text+s->start,s->end-s->start));
    if(!s->reason){
        Word *verb=p->words+s->verb;
        if(!f.order)s->reason="No unambiguous subject and object in one witnessed frame";
        else{
            text *left=span(p,s->first,s->verb),*right=span(p,s->verb+1,s->limit);
            text *a=f.order>0?left:right,*b=f.order>0?right:left;
            lp_id composition=triple(identity(a),verb->form,identity(b));
            int n=0;
            lp_id *proof=palloc_array(lp_id,2*(s->limit-s->first)+8);
            for(int k=s->first;k<s->limit;k++){
                if(p->words[k].declared){
                    int start=k;
                    while(k+1<s->limit && p->words[k+1].declared && !p->words[k+1].name_start)k++;
                    names[named_count++]=PointerGetDatum(span(p,start,k+1));
                    continue;
                }
                proof[n++]=p->words[k].tag;
                if(!lp_id_eq(&p->words[k].modifier,&(lp_id){{0}}))proof[n++]=p->words[k].modifier;
            }
            proof[n++]=verb->root;
            if(!lp_id_eq(&verb->form_claim,&(lp_id){{0}})){
                proof[n++]=verb->form_claim;
                proof[n++]=pair(verb->lemma,p->tags[VERB]);proof[n++]=pair(verb->lemma,p->tags[ROOT_TAG]);
            }
            if(!lp_id_eq(&f.left_tag,&(lp_id){{0}})){
                proof[n++]=f.left_tag;proof[n++]=f.right_tag;
            }
            proof[n++]=f.subject;proof[n++]=f.object;
            values[2]=PointerGetDatum(a);
            values[3]=PointerGetDatum(span(p,s->verb,s->verb+1));
            values[4]=PointerGetDatum(b);
            values[5]=id_datum(&composition);
            values[6]=id_datum(&f.context);
            values[7]=PointerGetDatum(id_array_of(el,proof,n));
        }
    }
    if(s->reason)for(int i=2;i<=7;i++)nulls[i]=true;
    values[8]=CStringGetTextDatum(s->reason?s->reason:"Candidate");
    if(td->natts==10)
        values[9]=PointerGetDatum(construct_array(names,named_count,TEXTOID,-1,false,TYPALIGN_INT));
    set_put(fcinfo,rows,td,values,nulls);
}
static Datum analyze_passage(FunctionCallInfo fcinfo,ArrayType *scope){
    TupleDesc td;
    Tuplestorestate *rows=set_begin(fcinfo,"laplace_predications",&td);
    text *t=PG_GETARG_TEXT_PP(0);
    const lp_id *source=(const lp_id *)PG_GETARG_POINTER(1);
    Oid el=get_fn_expr_argtype(fcinfo->flinfo,1);
    size_t len=VARSIZE_ANY_EXHDR(t);
    if(!len)PG_RETURN_NULL();
    if(len>65536)ereport(ERROR,(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),errmsg("Review at most 65536 UTF-8 bytes per passage")));
    Parse p={.text=VARDATA_ANY(t),.words=palloc0_array(Word,len),.owner=CurrentMemoryContext};
    for(int i=0;i<TAG_COUNT;i++)
        if(!lp_text_id(lp_pg_text_context(),labels[i],strlen(labels[i]),&p.tags[i]))
            ereport(ERROR,(errmsg("Unavailable UD tag identity")));
    lp_text_segments(lp_pg_text_context(),(const uint8_t *)p.text,len,collect,&p);
    size_t *ends=palloc_array(size_t,len);
    size_t count=lp_text_sentence_ends(lp_pg_text_context(),ends,len);
    if(!p.n)PG_RETURN_NULL();
    if(!count || count>len || ends[count-1]!=len)
        ereport(ERROR,(errmsg("Sentence coverage mismatch")));
    Sentence *s=palloc0_array(Sentence,count);
    p.scope=lp_idmap_new();p.roles=lp_idmap_sized(sizeof(lp_standing));
    p.examples=lp_idmap_sized(sizeof(Example));p.forms=lp_idmap_sized(sizeof(Parts));p.roots=lp_idmap_new();
    PG_TRY();{
        lp_idmap_put(p.scope,source,NULL);
        read_roles(&p,source,get_array_type(el));
        int j=0;
        for(size_t i=0;i<count;i++){
            s[i].start=i?(int)ends[i-1]:0;s[i].end=(int)ends[i];
            s[i].first=j;
            while(j<p.n && p.words[j].start<s[i].end)j++;
            s[i].limit=j;
        }
        if(scope)name_spans(&p,s,count,scope);
        modifiers(&p,s,count,get_array_type(el),source);
        for(size_t i=0;i<count;i++)nominate(&p,s+i);
        load_frames(&p,p.roots);
        Frame *frames=palloc0_array(Frame,count);
        resolve_passage(&p,s,count,get_array_type(el),frames);
        for(size_t i=0;i<count;i++){
            CHECK_FOR_INTERRUPTS();
            emit_sentence(fcinfo,rows,td,&p,s+i,(int)i+1,el,frames[i]);
        }
    }PG_FINALLY();{
        lp_idmap_free(p.scope);lp_idmap_free(p.roles);lp_idmap_free(p.examples);
        lp_idmap_free(p.forms);lp_idmap_free(p.roots);
    }PG_END_TRY();
    PG_RETURN_NULL();
}
PG_FUNCTION_INFO_V1(laplace_predications);
Datum laplace_predications(PG_FUNCTION_ARGS){
    return analyze_passage(fcinfo,NULL);
}
PG_FUNCTION_INFO_V1(laplace_named_predications);
Datum laplace_named_predications(PG_FUNCTION_ARGS){
    return analyze_passage(fcinfo,PG_GETARG_ARRAYTYPE_P(2));
}
