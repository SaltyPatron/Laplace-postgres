/* Witness-scoped pattern transfer. Walking the registered timeline makes
 * each occurrence distinct, including repeated patterns in different cuts.
 * The editorial source snapshot and the client's readings are never read. */
#include "pg_core.h"
#include "utils/builtins.h"

typedef struct { int n; lp_id *ids; } Path;
typedef struct Link {
    lp_id term, example, lesson;
    struct Link *next;
} Link;
typedef struct { Link *links; bool conflicting; } Cell;
typedef struct { Path audience, terms; } Account;
enum Key { CONTAINS, CUTS, CUT, TIMELINE, STORY_ORDER, UNDATED, SCENE, BEATS,
    SHOWS, SAYS, PRESENTS, DEMONSTRATES, DELIVERY, PERFORMER, FEELS, SEES, HEARS,
    UNDERSTANDS, COMMUNICATES, SPEAKS, DENIES, RETELLS, PENDING, PRESENT, WHOLE_ROOM, LIMITED,
    YEAR, BORN, STAGE, AGE_FROM, SENSES, DECODES, PRODUCES, LANGUAGES, KNOWS, LANGUAGE, LOCAL_LANGUAGE,
    DIALOGUE, LYRIC, NOTE, THOUGHT, WORDS, HEARING, SIGHT, TOUCH,
    SPEECH, PRINT, VISUAL_SIGN, TACTILE_SIGN, FINGERS, RAISED, BRAILLE, VISUAL, SOUND, CONTACT,
    KEY_COUNT };
static const char *const names[]={"contains","cuts","cut","timeline","story chronology","undated","scene","beats",
    "Shows","Says","presents","demonstrates","delivery","performer","Feels","Sees","Hears",
    "Understands","Communicates","Speaks","Denies","Retells","pending claim","present","room","limited to",
    "story year","birth year","life stage","from age","senses","decodes","produces","languages","understands",
    "language","story language","Dialogue","Lyric","Note","Thought","text","Hearing","Sight","Touch",
    "Speech","Print","Visual signing","Tactile signing","Fingerspelling in hand","Raised print","Braille",
    "Visual event","Sound","Physical contact"};
StaticAssertDecl(lengthof(names)==KEY_COUNT, "Missing perception label");
typedef struct {
    MemoryContext owner;
    FunctionCallInfo call;
    Tuplestorestate *rows;
    TupleDesc desc;
    lp_id keys[KEY_COUNT];
    lp_idmap *scope,*paths,*testimony,*prior,*bindings;
    PgAttrRows claims;
    lp_idmap *numbers;
    bool trace;
} Recall;

static void get_path(const lp_id *id,Datum path,Datum mask,void *ctx){
    Recall *r=ctx;
    Path *p=lp_idmap_lookup(r->paths,id);
    MemoryContext old=MemoryContextSwitchTo(r->owner);
    p->ids=lp_pg_ordered_parts(path,&p->n);
    MemoryContextSwitchTo(old);
}
/* Only navigate children of a selected container. A leaf has no children. */
static void fetch(Recall *r,const lp_id *ids,int n){
    if(n<1)return;
    lp_id *needed=palloc_array(lp_id,n);
    size_t count=0;
    for(int i=0;i<n;i++){
        bool fresh=false;
        Path *p=lp_idmap_get(r->paths,ids+i,&fresh);
        if(fresh){
            *p=(Path){0};
            needed[count++]=ids[i];
        }
    }
    if(count)lp_pg_lookup_paths(needed,count,false,get_path,r);
    pfree(needed);
}
static Path parts(Recall *r,lp_id id){
    Path *p=lp_idmap_lookup(r->paths,&id);
    if(!p){fetch(r,&id,1);p=lp_idmap_lookup(r->paths,&id);}
    return *p;
}
static bool has_key(Recall *r,Path p,int k){
    return p.n>0 && lp_id_eq(p.ids,&r->keys[k]);
}
static Path field(Recall *r,Path p,int k){
    if(p.n>1)fetch(r,p.ids+1,p.n-1);
    Path found={0};
    for(int i=1;i<p.n;i++){
        Path v=parts(r,p.ids[i]);
        if(has_key(r,v,k)){
            if(found.n)return (Path){0};
            found=v;
        }
    }
    return found;
}
static void testimony(Recall *r,const lp_id *ids,int n){
    if(n<1)return;
    r->claims.n=0;
    lp_pg_read_attestation_rows(ids,n,r->scope,&r->claims,NULL);
    for(size_t i=0;i<r->claims.n;i++){
        PgAttrRow *t=r->claims.v+i;
        if(t->trust>0 && t->games>0 && t->score==t->games)lp_idmap_put(r->testimony,&t->claim,NULL);
    }
}
/* The delivery node's first argument specifies the medium. Never use the
 * subsequent editor labels as proof that somebody could receive it. */
static bool includes(Path members,lp_id id){
    for(int i=1;i<members.n;i++)if(lp_id_eq(members.ids+i,&id))return true;
    return false;
}
static bool number(Recall *r,Path pair,int64 *value){
    if(pair.n!=2)return false;
    const lp_id *id=pair.ids+1;
    const PgLabelEntry *e=lp_idmap_lookup(r->numbers,id);
    if(!e){
        lp_pg_realize_text_map(id,1,32,r->owner,r->numbers);
        e=lp_idmap_lookup(r->numbers,id);
    }
    if(!e || !e->text || !e->len || e->len>17)return false;
    const bool negative=e->text[0]=='-';
    if(negative && e->len==1)return false;
    int64 n=0;
    for(size_t i=negative;i<(size_t)e->len;i++){
        if(e->text[i]<'0' || e->text[i]>'9')return false;
        n=n*10+(e->text[i]-'0');
    }
    *value=negative?-n:n;
    return true;
}
typedef struct {
    const char *status;
    int route;
    bool aged,understood;
    int64 age;
    lp_id stage;
} Perception;
static int medium(Recall *r,Path event){
    Path d=field(r,event,DELIVERY);
    if(d.n){
        if(d.n>=2)for(int i=SPEECH;i<=CONTACT;i++)if(lp_id_eq(d.ids+1,r->keys+i))return i;
        return -1;
    }
    if(has_key(r,event,DIALOGUE) || has_key(r,event,LYRIC))return SPEECH;
    return has_key(r,event,SOUND)?SOUND:VISUAL;
}
static Perception perceive(Recall *r,Path event,lp_id reader,Path profile){
    const int route=medium(r,event);
    Perception p={.status="Private",.route=route};
    Path performer=field(r,event,PERFORMER);
    bool self=performer.n>=2 && lp_id_eq(performer.ids+1,&reader);
    int64 birth,year;
    Path born=field(r,profile,BORN),date=field(r,event,YEAR);
    if(number(r,born,&birth) && number(r,date,&year)){
        p.aged=true;p.age=year-birth;
    }
    if(has_key(r,event,NOTE) || has_key(r,event,THOUGHT) ||
       !includes(field(r,event,PRESENT),reader))return p;
    if(!self && !field(r,event,WHOLE_ROOM).n && !includes(field(r,event,LIMITED),reader))return p;
    p.status="Outside life stage";
    if((p.aged && p.age<0) || (born.n && date.n && !p.aged))return p;
    int64 since=-1;
    Path stage={0};
    bool staged=false;
    for(int i=2;i<profile.n;i++){
        Path candidate=parts(r,profile.ids[i]);
        if(!has_key(r,candidate,STAGE))continue;
        staged=true;
        int64 at;
        if(!p.aged || !number(r,field(r,candidate,AGE_FROM),&at) || at<0)return p;
        if(at<=p.age && at>since){
            stage=candidate;since=at;p.stage=profile.ids[i];
        }
    }
    if(staged && !stage.n)return p;
    p.status="Inaccessible";
    if(route<0)return p;
    int sense=route==SPEECH || route==SOUND ? HEARING :
        route==PRINT || route==VISUAL_SIGN || route==VISUAL ? SIGHT : TOUCH;
    if(!self && staged && !includes(field(r,stage,SENSES),r->keys[sense]))return p;
    if(route<=BRAILLE){
        Path languages=staged?field(r,stage,KNOWS):field(r,profile,LANGUAGES);
        bool decodes=staged?includes(field(r,stage,self?PRODUCES:DECODES),r->keys[route]):
            route==SPEECH || route==PRINT;
        for(int i=1;i<event.n;i++){
            Path part=parts(r,event.ids[i]);
            if((has_key(r,part,LANGUAGE) || has_key(r,part,LOCAL_LANGUAGE)) &&
               !includes(languages,event.ids[i]))decodes=false;
        }
        if(!decodes){p.status=route==SPEECH?"Hears only":"Cannot decode";return p;}
        p.status=self?(route==SPEECH?"Speaks":"Communicates"):"Understands";
    }else p.status=sense==HEARING?"Hears":sense==TOUCH?"Feels":"Sees";
    p.understood=true;
    return p;
}
static bool informed(Recall *r,Path event,const lp_id *person){
    return perceive(r,event,*person,parts(r,*person)).understood;
}
static void reset_history(Recall *r){
    lp_idmap_free(r->prior);lp_idmap_free(r->bindings);
    r->prior=lp_idmap_sized(sizeof(Account));
    r->bindings=lp_idmap_sized(sizeof(Cell));
}
static lp_id binding_key(lp_id reader,lp_id system,lp_id mark){
    lp_id key,ids[]={reader,system,mark};
    lp_id_compose(ids,3,&key);
    return key;
}
static void learn(Recall *r,lp_id reader,lp_id system,Path marks,Path pattern,lp_id lesson){
    if(pattern.n!=2)return;
    Account *a=lp_idmap_lookup(r->prior,&pattern.ids[1]);
    if(!a || a->terms.n!=marks.n || !informed(r,a->audience,&reader))return;
    for(int i=0;i<marks.n;i++){
        lp_id key=binding_key(reader,system,marks.ids[i]);
        bool fresh=false;
        Cell *cell=lp_idmap_get(r->bindings,&key,&fresh);
        if(fresh)*cell=(Cell){0};
        Link *v=palloc(sizeof(*v));
        *v=(Link){a->terms.ids[i],pattern.ids[1],lesson,cell->links};
        if(cell->links && !lp_id_eq(&cell->links->term,&v->term))cell->conflicting=true;
        cell->links=v;
    }
}
typedef struct { lp_id cut,scene,account; int beat; } Occurrence;
static void read_marks(Recall *r,Occurrence o,lp_id reader,lp_id label,lp_id system,Path marks){
    lp_id *terms=palloc_array(lp_id,marks.n);
    Cell **cells=palloc_array(Cell *,marks.n);
    bool known=true;
    for(int i=0;i<marks.n;i++){
        lp_id key=binding_key(reader,system,marks.ids[i]);
        cells[i]=lp_idmap_lookup(r->bindings,&key);
        if(!cells[i] || cells[i]->conflicting)known=false;
        else terms[i]=cells[i]->links->term;
    }
    lp_id result={{0}};
    if(known)lp_id_compose(terms,marks.n,&result);
    for(int i=0;i<marks.n;i++){
        Cell *cell=cells[i];
        Link *v=cell?cell->links:NULL;
        do{
            Datum row[]={id_datum(&o.cut),id_datum(&o.scene),Int32GetDatum(o.beat),id_datum(&o.account),
                id_datum(&reader),id_datum(&label),Int32GetDatum(i+1),id_datum(marks.ids+i),
                v?id_datum(&v->term):0,v?id_datum(&v->example):0,v?id_datum(&v->lesson):0,
                BoolGetDatum(cell && cell->conflicting),known?id_datum(&result):0};
            bool nulls[lengthof(row)]={0};
            nulls[8]=nulls[9]=nulls[10]=!v;nulls[12]=!known;
            set_put(r->call,r->rows,r->desc,row,nulls);
            if(v)v=v->next;
        }while(v);
    }
    pfree(terms);pfree(cells);
}

/* Return raw words only for a decipherable event. A scoped account is a
 * statement by its source, regardless of whether that statement is true. */
static void trace_event(Recall *r,Occurrence o){
    Path raw=parts(r,o.account);
    if(raw.n<2)return;
    bool linked=raw.n==3 && (lp_id_eq(raw.ids+1,r->keys+SHOWS) || lp_id_eq(raw.ids+1,r->keys+SAYS) ||
        lp_id_eq(raw.ids+1,r->keys+DENIES) || lp_id_eq(raw.ids+1,r->keys+RETELLS));
    bool pending=raw.n==4 && lp_id_eq(raw.ids+1,r->keys+PENDING);
    bool witnessed=linked && lp_idmap_find(r->testimony,&o.account)>=0;
    Path event=(linked || pending)?parts(r,raw.ids[0]):raw;
    Path present=field(r,event,PRESENT),words=field(r,event,WORDS);
    for(int i=1;i<present.n;i++){
        lp_id reader=present.ids[i];
        Path profile=parts(r,reader);
        if(profile.n<2 || !has_key(r,profile,PERFORMER))continue;
        Perception p=perceive(r,event,reader,profile);
        const bool expose_text=p.understood && words.n==2;
        const bool account=p.understood && witnessed;
        Datum row[]={id_datum(&o.cut),id_datum(&o.scene),Int32GetDatum(o.beat),id_datum(&o.account),
            id_datum(&reader),id_datum(profile.ids+1),Int64GetDatum(p.age),
            p.route<0?0:CStringGetTextDatum(names[p.route]),CStringGetTextDatum(p.status),
            expose_text?id_datum(words.ids+1):0,account?id_datum(raw.ids+1):0,
            account?id_datum(raw.ids+2):0,id_datum(&p.stage)};
        bool nulls[lengthof(row)]={0};
        nulls[6]=!p.aged;nulls[7]=p.route<0;nulls[9]=!expose_text;nulls[10]=nulls[11]=!account;
        nulls[12]=lp_id_eq(&p.stage,&(lp_id){{0}});
        set_put(r->call,r->rows,r->desc,row,nulls);
    }
}
static void observe(Recall *r,Occurrence o){
    if(r->trace){trace_event(r,o);return;}
    if(lp_idmap_find(r->testimony,&o.account)<0)return;
    Path a=parts(r,o.account);
    if(a.n!=3)return;
    bool shows=lp_id_eq(&a.ids[1],&r->keys[SHOWS]);
    if(!shows && !lp_id_eq(&a.ids[1],&r->keys[SAYS]))return;
    Path event=parts(r,a.ids[0]),relation=parts(r,a.ids[2]);
    Path receipt=field(r,event,DELIVERY);
    if(relation.n!=3 || receipt.n<3)return;
    fetch(r,receipt.ids+2,receipt.n-2);
    if(!shows || !lp_id_eq(&relation.ids[1],&r->keys[PRESENTS])){
        Account *entry=lp_idmap_get(r->prior,&o.account,NULL);
        *entry=(Account){event,relation};
        return;
    }
    Path system=parts(r,relation.ids[0]),marks=parts(r,relation.ids[2]);
    if(system.n!=2 || marks.n!=3 || !lp_id_eq(&system.ids[0],&receipt.ids[1]))return;
    Path example=field(r,event,DEMONSTRATES);
    Path cast=field(r,event,PRESENT);
    for(int i=1;i<cast.n;i++){
        lp_id reader=cast.ids[i];
        if(!informed(r,event,&reader))continue;
        Path profile=parts(r,reader);
        if(profile.n<2 || !has_key(r,profile,PERFORMER))continue;
        learn(r,reader,relation.ids[0],marks,example,o.account);
        read_marks(r,o,reader,profile.ids[1],relation.ids[0],marks);
    }
}
static void read_cut(Recall *r,Path cut){
    if(!has_key(r,cut,CUT) || cut.n<3)return;
    Path timeline=parts(r,cut.ids[2]);
    if(!has_key(r,timeline,TIMELINE))return;
    Path order=field(r,cut,STORY_ORDER);
    if(!order.n)order=timeline;
    if(order.n!=timeline.n)return;
    reset_history(r);
    if(order.n>1)fetch(r,order.ids+1,order.n-1);
    for(int j=1;j<order.n;j++){
        CHECK_FOR_INTERRUPTS();
        lp_id scene_id=order.ids[j];
        Path scene=parts(r,scene_id);
        bool isolated=has_key(r,scene,UNDATED);
        if(isolated && scene.n==2){
            reset_history(r);
            scene_id=scene.ids[1];
            scene=parts(r,scene_id);
        }
        if(!has_key(r,scene,SCENE) || scene.n<3)continue;
        bool member=false;
        for(int k=1;k<timeline.n;k++)if(lp_id_eq(timeline.ids+k,&scene_id)){member=true;break;}
        if(!member)continue;
        Path beats=parts(r,scene.ids[scene.n-1]);
        if(!has_key(r,beats,BEATS) || beats.n<2)continue;
        testimony(r,beats.ids+1,beats.n-1);
        fetch(r,beats.ids+1,beats.n-1);
        for(int k=1;k<beats.n;k++)
            observe(r,(Occurrence){cut.ids[1],scene.ids[1],beats.ids[k],k});
        if(isolated)reset_history(r);
    }
}
static Datum walk_edition(FunctionCallInfo fcinfo,bool trace){
    Recall r={.owner=CurrentMemoryContext,.call=fcinfo,.trace=trace};
    r.rows=set_begin(fcinfo,trace?"laplace_perceptions":"laplace_aligned_readings",&r.desc);
    r.numbers=lp_idmap_sized(sizeof(PgLabelEntry));
    const lp_id *root=(const lp_id *)PG_GETARG_POINTER(0);
    const lp_id *source=(const lp_id *)PG_GETARG_POINTER(1);
    for(int k=0;k<KEY_COUNT;k++)
        if(!lp_text_id(lp_pg_text_context(),names[k],strlen(names[k]),r.keys+k))
            ereport(ERROR,(errmsg("Unable to resolve a manuscript field")));
    r.scope=lp_idmap_new();r.testimony=lp_idmap_new();r.paths=lp_idmap_sized(sizeof(Path));
    PG_TRY();{
        lp_idmap_put(r.scope,source,NULL);
        testimony(&r,root,1);
        if(lp_idmap_find(r.testimony,root)>=0){
            Path edition=parts(&r,*root);
            if(edition.n==3 && lp_id_eq(&edition.ids[1],&r.keys[CONTAINS])){
                Path cuts=parts(&r,edition.ids[2]);
                if(has_key(&r,cuts,CUTS))
                    for(int i=1;i<cuts.n;i++)read_cut(&r,parts(&r,cuts.ids[i]));
            }
        }
    }PG_FINALLY();{
        lp_vec_free(&r.claims);
        lp_idmap_free(r.numbers);
        lp_idmap_free(r.scope);lp_idmap_free(r.paths);lp_idmap_free(r.testimony);
        lp_idmap_free(r.prior);lp_idmap_free(r.bindings);
    }PG_END_TRY();
    PG_RETURN_NULL();
}
PG_FUNCTION_INFO_V1(laplace_aligned_readings);
Datum laplace_aligned_readings(PG_FUNCTION_ARGS){return walk_edition(fcinfo,false);}
PG_FUNCTION_INFO_V1(laplace_perceptions);
Datum laplace_perceptions(PG_FUNCTION_ARGS){return walk_edition(fcinfo,true);}
