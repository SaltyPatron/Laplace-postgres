/* Upward DAG container walks to holding files and generic upward closure
 * (lp_pg_held_files_direct, laplace_held_files, laplace_held_closure). */
#include "frontier_gin_internal.h"

/* laplace_held_files(keys, trunk, cap, max_nodes): up the container index from keys to the files that hold them, in
 * one call. A node holds the keys below it (bit k: keys[k], k < 64), propagated up as they arrive, through every path
 * that holds a node as content; never through the OS record of a file, and a holder whose first vertex is that record
 * is a file, where the walk stops. Level zero is the capped GIN nomination of laplace_holders: a key held directly by
 * more than cap paths of a kind is a hub, its bit is set in hubs, and it is not walked. Every later level is one
 * direct-container frontier. trunk, when given, keeps the files under it (read down its spine by ID). Each file comes
 * with its unit, the lowest node of its content that holds every key the file holds (their common ancestor, never a key
 * itself), that node's path length (its constituents, runs counted) and tier (its height: a file's path is only its
 * record and its content, so the tier is what tells a whole file from a line), and how many times each key stands
 * below it (the walked DAG's multiplicity). One row a file; a walk that reaches none returns one row with a null file, so hubs, levels
 * and cut are always answered. */
typedef struct { uint64 keys; uint32 first,ordinal; bool file,counting; } HeldNode;
typedef struct { uint64 epoch,held[2]; } HeldKey;
typedef struct { lp_id holder,key; Datum path; } HeldFirst;
typedef struct { uint64 times,visit; } HeldEdgeTimes;
typedef struct {
    lp_idmap *nodes,*front,*next,*keys;lp_strmap *edges;AttrNumber id,path,mask;int64 cap;uint64 epoch,saturated,visit;
    lp_vec(HeldFirst) first;lp_vec(lp_vertex) vertices;size_t max_nodes;bool cut;MemoryContext owner;
    lp_idmap *headers;
} HeldWalk;
static HeldNode *held_node(HeldWalk *walk,const lp_id *id,bool *fresh)
{
    HeldNode *node=lp_idmap_get(walk->nodes,id,fresh);
    if(*fresh)*node=(HeldNode){0};
    return node;
}
/* One holder of the front: it takes the keys of every front node it holds as content, and each such child is an edge
 * of the walk with the times the holder says it (its runs, summed over the vertices that name it). */
static void held_holder(HeldWalk *walk,const lp_id *holder,Datum value)
{
    ScopedGeo geometry=geo_of(value);size_t count=geometry.p.n;if(!count)return;
    lp_vec_reserve(&walk->vertices,count);lp_vertex *v=walk->vertices.v;
    if(lp_path_decode(geometry.p,v,count)!=count)
        ereport(ERROR,(errcode(ERRCODE_DATA_EXCEPTION),errmsg("laplace_held_files: invalid stored path")));
    bool file=v[0].said==LP_SAID_METADATA,held=false;uint64 gained=0;
    if(file && walk->headers && lp_idmap_find(walk->front,&v[0].id)>=0)
        lp_idmap_put(walk->headers,holder,NULL);
    for(size_t k=0;k<count;k++){
        if(v[k].said==LP_SAID_METADATA)continue;
        if(lp_idmap_find(walk->front,&v[k].id)<0)continue;
        HeldNode *child=lp_idmap_lookup(walk->nodes,&v[k].id);
        if(child){gained|=child->keys;held=true;}
    }
    if(!held)return;
    if(lp_idmap_find(walk->nodes,holder)<0 && lp_idmap_count(walk->nodes)>=walk->max_nodes){walk->cut=true;return;}
    bool fresh;HeldNode *node=held_node(walk,holder,&fresh);
    uint64 before=node->keys;node->keys|=gained;node->file|=file;
    uint32 parent=(uint32)lp_idmap_find(walk->nodes,holder);walk->visit++;
    for(size_t k=0;k<count;k++){
        if(v[k].said==LP_SAID_METADATA || lp_idmap_find(walk->front,&v[k].id)<0)continue;
        int64 child=lp_idmap_find(walk->nodes,&v[k].id);if(child<0)continue;
        /* The same parent can be visited from several different levels.
         * Preserve path order independently of scan or hash-table order. */
        if(!node->ordinal || k+1<node->ordinal){
            node->first=(uint32)child;
            node->ordinal=(uint32)(k+1);
        }
        uint32 pair[2]={parent,(uint32)child};bool added;
        HeldEdgeTimes *edge=lp_strmap_get(walk->edges,pair,sizeof pair,&added);
        if(added || edge->visit!=walk->visit){edge->times=0;edge->visit=walk->visit;}
        edge->times+=v[k].run?v[k].run:1;
    }
    if(!file && (fresh || node->keys!=before))lp_idmap_put(walk->next,holder,NULL);
}
static void held_level(const lp_id *id,Datum path,Datum mask,void *context){(void)mask;held_holder(context,id,path);}
/* Level zero: each key with its direct holders through the capped nomination; a hub is dropped once the scan ends. */
static bool held_first(TupleTableSlot *slot,void *context)
{
    HeldWalk *walk=context;bool missing;
    Datum mask=slot_getattr(slot,walk->mask,&missing);
    if(missing)ereport(ERROR,(errmsg("Native holder mask is null")));
    int kind=(lp_pg_phys_mask_w0(mask)&UINT64_C(1))?1:0;
    Datum id=slot_getattr(slot,walk->id,&missing);
    if(missing)ereport(ERROR,(errmsg("Native holder ID is null")));
    Datum path=slot_getattr(slot,walk->path,&missing);
    if(missing)ereport(ERROR,(errmsg("Native holder path is null")));
    ScopedGeo geometry=geo_of(path);
    if(++walk->epoch==0){
        for(size_t i=0;i<lp_idmap_count(walk->keys);i++)((HeldKey *)lp_idmap_at(walk->keys,i))->epoch=0;
        walk->epoch=1;
    }
    for(size_t i=0;i<geometry.p.n;i++){
        lp_id child=lp_path_id(geometry.p,i);int64 at=lp_idmap_find(walk->keys,&child);if(at<0)continue;
        HeldKey *key=lp_idmap_at(walk->keys,(size_t)at);
        if(key->epoch==walk->epoch)continue;key->epoch=walk->epoch;
        if(walk->cap>=0){
            if(key->held[kind]>(uint64)walk->cap)continue;
            if(++key->held[kind]>(uint64)walk->cap){walk->saturated++;continue;}
        }
        MemoryContext previous=MemoryContextSwitchTo(walk->owner);
        HeldFirst first={*(const lp_id *)DatumGetPointer(id),child,PointerGetDatum(PG_DETOAST_DATUM_COPY(path))};
        lp_push(&walk->first,first);MemoryContextSwitchTo(previous);
    }
    return walk->cap<0 || walk->saturated<2*lp_idmap_count(walk->keys);
}
/* The files under a trunk: down its spine by ID, never through a record (the trunk has its source record first as a
 * file has its OS record), to the nodes whose first vertex is such a record. The trunk itself is always read down. */
typedef struct { bool nested,header; } ScopeRoot;
typedef struct { lp_idmap *files,*next,*roots; } HeldScope;
static void held_scope_row(const lp_id *id,Datum value,Datum mask,void *context)
{
    (void)mask;HeldScope *scope=context;ScopedGeo geometry=geo_of(value);
    size_t count=geometry.p.n;if(!count){geo_free(&geometry);return;}
    lp_vertex *v=palloc(sizeof(lp_vertex)*count);
    if(lp_path_decode(geometry.p,v,count)!=count)
        ereport(ERROR,(errcode(ERRCODE_DATA_EXCEPTION),errmsg("laplace_held_files: invalid stored path")));
    ScopeRoot *root=lp_idmap_lookup(scope->roots,id);
    if (root) root->header=v[0].said==LP_SAID_METADATA;
    if(v[0].said==LP_SAID_METADATA && !root) lp_idmap_put(scope->files,id,NULL);
    else for(size_t i=0;i<count;i++)if(v[i].said!=LP_SAID_METADATA) {
        ScopeRoot *child=lp_idmap_lookup(scope->roots,&v[i].id);
        if(child) child->nested=true;
        lp_idmap_put(scope->next,&v[i].id,NULL);
    }
    geo_free(&geometry);
    pfree(v);
}
/* The walk read down: each node's children among the walked nodes, with the times each is said. */
typedef struct { uint32 node,edge; } HeldFrame;
typedef struct {
    uint32 *head,*next,*child;uint64 *times;size_t keys,all;lp_idmap *memo;
    lp_vec(HeldFrame) stack;
} HeldDown;

/* Iterative postorder over the admitted DAG. Complete a shared subtree
 * once, then multiply by each incoming edge's actual multiplicity. Never
 * cache a partial count because of the depth at which it was first seen. */
static const uint64 *held_counts(HeldWalk *walk,HeldDown *down,uint32 root)
{
    const lp_id *root_id=lp_idmap_key(walk->nodes,root);
    const uint64 *memo=lp_idmap_lookup(down->memo,root_id);
    if(memo)return memo;
    HeldFrame start={root,down->head[root]};
    lp_push(&down->stack,start);
    while(down->stack.n){
        CHECK_FOR_INTERRUPTS();
        HeldFrame *frame=&down->stack.v[down->stack.n-1];
        uint32 node=frame->node;
        HeldNode *current=lp_idmap_at(walk->nodes,node);
        current->counting=true;
        if(frame->edge!=UINT32_MAX){
            uint32 edge=frame->edge,child=down->child[edge];
            frame->edge=down->next[edge];
            if(lp_idmap_find(down->memo,lp_idmap_key(walk->nodes,child))>=0)continue;
            if(((const HeldNode *)lp_idmap_at(walk->nodes,child))->counting)
                ereport(ERROR,(errcode(ERRCODE_DATA_EXCEPTION),errmsg("laplace_held_files: cycle in content paths")));
            HeldFrame next={child,down->head[child]};
            lp_push(&down->stack,next);
            continue;
        }
        bool fresh;
        uint64 *counts=lp_idmap_get(down->memo,lp_idmap_key(walk->nodes,node),&fresh);
        memset(counts,0,sizeof(uint64)*down->keys);
        if(node<down->keys)counts[node]=1;
        for(uint32 e=down->head[node];e!=UINT32_MAX;e=down->next[e]){
            const uint64 *below=lp_idmap_lookup(down->memo,lp_idmap_key(walk->nodes,down->child[e]));
            for(size_t k=0;k<down->keys;k++){
                uint64 add=below[k]*down->times[e];
                if(below[k] && (add/below[k]!=down->times[e] || counts[k]+add<counts[k]))counts[k]=UINT64_MAX;
                else counts[k]+=add;
            }
        }
        current->counting=false;
        down->stack.n--;
    }
    return lp_idmap_lookup(down->memo,root_id);
}
/* Descend only through a unique occurrence containing all matches. When
 * two branches hold a key (a declaration and a use, for instance), the
 * current parent preserves both. Hash-table visitation order has no vote. */
static uint32 held_unit(HeldWalk *walk,HeldDown *down,uint32 file)
{
    uint64 want=((const HeldNode *)lp_idmap_at(walk->nodes,file))->keys;uint32 at=file;
    size_t remaining=lp_idmap_count(walk->nodes);
    for(;;){
        if(!remaining--)
            ereport(ERROR,(errcode(ERRCODE_DATA_EXCEPTION),errmsg("laplace_held_files: cycle in unit path")));
        uint32 next=UINT32_MAX;
        for(uint32 e=down->head[at];e!=UINT32_MAX;e=down->next[e]){
            uint32 child=down->child[e];
            uint64 keys=((const HeldNode *)lp_idmap_at(walk->nodes,child))->keys;
            if(!keys)continue;
            if(child<down->all || keys!=want || next!=UINT32_MAX || down->times[e]!=1)return at;
            next=child;
        }
        if(next==UINT32_MAX)break;
        at=next;
    }
    return at;
}
/* The lowest shared unit may be a class or an entire file. Use a matching
 * expression for the preview, retaining that shared unit for identity, counts
 * and ranking. A query key's parent is the smallest context for that hit. */
static uint32 held_excerpt(const HeldWalk *walk,const HeldDown *down,uint32 unit)
{
    for(size_t remaining=lp_idmap_count(walk->nodes);remaining;remaining--){
        const HeldNode *n=lp_idmap_at(walk->nodes,unit);
        if(!n->ordinal || n->first<down->all)return unit;
        unit=n->first;
    }
    ereport(ERROR,(errcode(ERRCODE_DATA_EXCEPTION),errmsg("laplace_held_files: cycle in excerpt path")));
    pg_unreachable();
}

typedef struct { lp_idmap *length; } HeldLength;
static void held_length_row(const lp_id *id,Datum value,Datum mask,void *context)
{
    (void)mask;HeldLength *read=context;ScopedGeo geometry=geo_of(value);bool fresh;
    *(int64 *)lp_idmap_get(read->length,id,&fresh)=(int64)lp_path_len(geometry.p);
}
/* File metadata is never general search content. Only a retained source
 * that the walk reached independently can provide a code hit. Connect the
 * file to that exact path without passing through names or annotations. */
static void held_originals(HeldWalk *walk)
{
    size_t n=lp_idmap_count(walk->headers);
    if(!n)return;
    if(n>INT_MAX)ereport(ERROR,(errmsg("file count exceeds metadata reader range")));
    PgFileMetadata *meta=palloc0_array(PgFileMetadata,n);
    lp_pg_file_originals(lp_idmap_keys(walk->headers),(int)n,meta);
    for(size_t i=0;i<n;i++){
        if(!meta[i].has_original)continue;
        int64 root=lp_idmap_find(walk->nodes,&meta[i].original);
        if(root<0)continue;
        const lp_id *file=lp_idmap_key(walk->headers,i);
        uint64 keys=((const HeldNode *)lp_idmap_at(walk->nodes,root))->keys;
        if(!keys || lp_id_eq(file,&meta[i].original))continue;
        bool fresh;
        HeldNode *node=held_node(walk,file,&fresh);
        node->file=true;
        node->keys|=keys;
        node->first=(uint32)root;
        node->ordinal=1;
        uint32 pair[2]={(uint32)lp_idmap_find(walk->nodes,file),(uint32)root};
        HeldEdgeTimes *edge=lp_strmap_get(walk->edges,pair,sizeof pair,&fresh);
        if(fresh)*edge=(HeldEdgeTimes){.times=1};
    }
    pfree(meta);
}

void lp_pg_held_files_direct(const lp_id *ids, int count, const lp_id *trunk, int ntrunks,
                             int64 cap, int64 most, bool search_original,
                             uint64 *out_hubs, int32 *out_levels, bool *out_cut,
                             lp_pg_held_file_visit visit, void *context)
{
    if(count>64)
        ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                       errmsg("file search: a bigint match mask represents at most 64 distinct keys")));
    HeldWalk walk={.nodes=lp_idmap_sized(sizeof(HeldNode)),.front=lp_idmap_new(),.next=lp_idmap_new(),
        .keys=lp_idmap_sized(sizeof(HeldKey)),.edges=lp_strmap_sized(sizeof(HeldEdgeTimes)),.cap=cap,.max_nodes=(size_t)most,
        .owner=CurrentMemoryContext,.headers=search_original?lp_idmap_new():NULL};
    lp_idmap *scope=NULL;uint64 hubs=0;int levels=0;
    HeldDown down={.keys=(size_t)Min(count,64),.all=(size_t)Max(count,0),.memo=lp_idmap_sized(sizeof(uint64)*(size_t)Max(Min(count,64),1))};
    HeldLength lengths={lp_idmap_sized(sizeof(int64))};
    PG_TRY();{
        for(int i=0;i<count;i++){
            bool fresh;HeldKey *key=lp_idmap_get(walk.keys,ids+i,&fresh);if(fresh)*key=(HeldKey){0};
            HeldNode *node=held_node(&walk,ids+i,&fresh);if(i<64)node->keys|=UINT64_C(1)<<i;
        }
        if(count){
            const char *selected[]={"entity","path","tier","mask"},*column;Oid target=lp_pg_relation("physicality");
            Relation parent=lp_pg_read_parent(target,&column,selected,lengthof(selected));
            walk.id=get_attnum(target,"entity");walk.path=get_attnum(target,"path");walk.mask=get_attnum(target,"mask");
            /* The top four bits carry GIN kind flags. A larger cap must take
             * the exact scan, never wrap into a smaller posting count.
             * Never prune by entity tier here: nested witness trunks may carry
             * independent tier metadata and must not hide provenance. */
            uint64 h_cap=cap>=0 && (uint64)cap<((UINT64_C(1)<<60)-1)?((UINT64_C(3)<<60)|((uint64)cap+1)):0;
            lp_pg_gin_scan_container_rows(parent,column,walk.keys,3,NULL,false,0,NULL,(lp_mask256){0},false,h_cap,-1,-1,held_first,&walk);
            table_close(parent,NoLock);
            for(int i=0;i<count && i<64;i++){
                HeldKey *key=lp_idmap_lookup(walk.keys,ids+i);
                if(cap>=0 && (key->held[0]>(uint64)cap || key->held[1]>(uint64)cap))hubs|=UINT64_C(1)<<i;
            }
            /* level zero: each holder takes the keys it holds that are not hubs */
            for(size_t i=0;i<walk.first.n;i++){
                const HeldFirst *first=walk.first.v+i;
                HeldKey *key=lp_idmap_lookup(walk.keys,&first->key);
                if(cap>=0 && (key->held[0]>(uint64)cap || key->held[1]>(uint64)cap))continue;
                lp_idmap_clear(walk.front);lp_idmap_put(walk.front,&first->key,NULL);
                held_holder(&walk,&first->holder,first->path);
            }
            levels=1;
            while(lp_idmap_count(walk.next) && !walk.cut){
                CHECK_FOR_INTERRUPTS();
                lp_idmap_free(walk.front);walk.front=walk.next;walk.next=lp_idmap_new();
                lp_pg_lookup_containers(lp_idmap_keys(walk.front),lp_idmap_count(walk.front),false,false,held_level,&walk);
                levels++;
            }
        }
        if(walk.headers)held_originals(&walk);
        if(trunk){
            HeldScope scan={lp_idmap_new(),lp_idmap_new(),lp_idmap_sized(sizeof(ScopeRoot))};
            lp_idmap *front=lp_idmap_new();
            for(int i=0;i<ntrunks;i++) {
                lp_idmap_put(front,trunk+i,NULL);
                *(ScopeRoot *)lp_idmap_get(scan.roots,trunk+i,NULL)=(ScopeRoot){0};
            }
            lp_idmap *visited=lp_idmap_new();
            while(lp_idmap_count(front)){
                CHECK_FOR_INTERRUPTS();
                for(size_t i=0;i<lp_idmap_count(front);i++)lp_idmap_put(visited,lp_idmap_key(front,i),NULL);
                lp_pg_lookup_paths(lp_idmap_keys(front),lp_idmap_count(front),false,held_scope_row,&scan);
                lp_idmap_clear(front);
                for(size_t i=0;i<lp_idmap_count(scan.next);i++){
                    const lp_id *child=lp_idmap_key(scan.next,i);
                    if(lp_idmap_find(visited,child)<0)lp_idmap_put(front,child,NULL);
                }
                lp_idmap_clear(scan.next);
            }
            /* A requested trunk can itself be a file under another
             * requested trunk. Visit its body once in either order. */
            for(size_t i=0;i<lp_idmap_count(scan.roots);i++) {
                ScopeRoot *r=lp_idmap_at(scan.roots,i);
                if(r->nested && r->header) lp_idmap_put(scan.files,lp_idmap_key(scan.roots,i),NULL);
            }
            lp_idmap_free(scan.roots);
            lp_idmap_free(visited);lp_idmap_free(front);lp_idmap_free(scan.next);scope=scan.files;
        }
        /* the walk read down: children by parent, with their times */
        size_t nodes=lp_idmap_count(walk.nodes),edges=lp_strmap_count(walk.edges);
        down.head=palloc_extended(sizeof(uint32)*Max(nodes,1),MCXT_ALLOC_HUGE);
        down.next=palloc_extended(sizeof(uint32)*Max(edges,1),MCXT_ALLOC_HUGE);
        down.child=palloc_extended(sizeof(uint32)*Max(edges,1),MCXT_ALLOC_HUGE);
        down.times=palloc_extended(sizeof(uint64)*Max(edges,1),MCXT_ALLOC_HUGE);
        for(size_t i=0;i<nodes;i++)down.head[i]=UINT32_MAX;
        for(size_t e=0;e<edges;e++){
            size_t length;const uint32 *pair=(const uint32 *)lp_strmap_key(walk.edges,e,&length);
            down.child[e]=pair[1];down.times[e]=((const HeldEdgeTimes *)lp_strmap_at(walk.edges,e))->times;
            down.next[e]=down.head[pair[0]];down.head[pair[0]]=(uint32)e;
        }
        /* each file of the scope that holds a key, and its unit; the units' lengths in one read by ID */
        lp_vec(uint32) files={0},units={0};lp_vec(lp_id) unit_ids={0};
        for(size_t i=0;i<nodes;i++){
            const HeldNode *node=lp_idmap_at(walk.nodes,i);const lp_id *id=lp_idmap_key(walk.nodes,i);
            if(!node->file || !node->keys || (scope && lp_idmap_find(scope,id)<0))continue;
            /* When syntax covers all keys, count its occurrences only.
             * The extracted claims can repeat the very same source spans. */
            uint32 root=(uint32)i;
            if(walk.headers && node->ordinal==1 &&
               ((const HeldNode *)lp_idmap_at(walk.nodes,node->first))->keys==node->keys)
                root=node->first;
            uint32 unit=held_unit(&walk,&down,root);
            lp_push(&files,(uint32)i);lp_push(&units,unit);lp_push(&unit_ids,*lp_idmap_key(walk.nodes,unit));
        }
        int16 *tiers=palloc0(sizeof(int16)*Max(unit_ids.n,1));
        if(unit_ids.n){
            lp_pg_lookup_paths(unit_ids.v,unit_ids.n,false,held_length_row,&lengths);
            lp_pg_lookup_entity_tiers(unit_ids.v,unit_ids.n,tiers);
            for(size_t i=0;i<unit_ids.n;i++)if(tiers[i]<0)tiers[i]=0;
        }
        if(out_hubs)*out_hubs=hubs;
        if(out_levels)*out_levels=levels;
        if(out_cut)*out_cut=walk.cut;
        for(size_t f=0;f<files.n;f++){
            CHECK_FOR_INTERRUPTS();
            const HeldNode *node=lp_idmap_at(walk.nodes,files.v[f]);
            const uint64 *counts=held_counts(&walk,&down,units.v[f]);
            int64 total_hits=0;
            for(size_t k=0;k<down.keys;k++){
                int64 ck=counts[k]>(uint64)PG_INT64_MAX?PG_INT64_MAX:(int64)counts[k];
                if(total_hits<=PG_INT64_MAX-ck)total_hits+=ck;else total_hits=PG_INT64_MAX;
            }
            int64 *length=lp_idmap_lookup(lengths.length,&unit_ids.v[f]);
            PgHeldFileHit hit={
                .file=*lp_idmap_key(walk.nodes,files.v[f]),
                .keys=node->keys,.hubs=hubs,.levels=levels,.cut=walk.cut,
                .unit=unit_ids.v[f],.unit_length=length?*length:0,
                .excerpt=*lp_idmap_key(walk.nodes,held_excerpt(&walk,&down,units.v[f])),
                .total_hits=total_hits,.counts=counts,.ncounts=down.keys,.unit_tier=tiers[f]
            };
            visit(&hit,context);
        }
        lp_vec_free(&files);lp_vec_free(&units);lp_vec_free(&unit_ids);
    }PG_FINALLY();{
        if(walk.headers)lp_idmap_free(walk.headers);
        lp_idmap_free(walk.nodes);lp_idmap_free(walk.front);lp_idmap_free(walk.next);lp_idmap_free(walk.keys);
        lp_strmap_free(walk.edges);lp_vec_free(&down.stack);lp_idmap_free(down.memo);lp_idmap_free(lengths.length);
        lp_vec_free(&walk.vertices);lp_vec_free(&walk.first);if(scope)lp_idmap_free(scope);
    }PG_END_TRY();
}

typedef struct { FunctionCallInfo fcinfo; Tuplestorestate *output; TupleDesc descriptor; size_t emitted; } HeldFileEmitCtx;
static void held_file_emit(const PgHeldFileHit *hit, void *context){
    HeldFileEmitCtx *e = context;
    Datum *cells = palloc(sizeof(Datum) * Max(hit->ncounts, 1));
    for (size_t k = 0; k < hit->ncounts; k++)
        cells[k] = Int64GetDatum(hit->counts[k] > (uint64)PG_INT64_MAX ? PG_INT64_MAX : (int64)hit->counts[k]);
    ArrayType *array = construct_array(cells, (int)hit->ncounts, INT8OID, 8, FLOAT8PASSBYVAL, TYPALIGN_DOUBLE);
    Datum values[] = {
        id_datum(&hit->file), Int64GetDatum((int64)hit->keys), Int64GetDatum((int64)hit->hubs),
        Int32GetDatum(hit->levels), BoolGetDatum(hit->cut), id_datum(&hit->unit),
        Int64GetDatum(hit->unit_length), PointerGetDatum(array), Int16GetDatum(hit->unit_tier)
    };
    bool nulls[lengthof(values)] = { false };
    set_put(e->fcinfo, e->output, e->descriptor, values, nulls);
    pfree(cells);
    e->emitted++;
}

static Datum held_files(FunctionCallInfo fcinfo,bool many)
{
    TupleDesc descriptor;Tuplestorestate *output=set_begin(fcinfo,many?"laplace_held_files_scoped":"laplace_held_files",&descriptor);
    if(PG_ARGISNULL(0))PG_RETURN_NULL();
    int count;lp_id *ids=ids_of(PG_GETARG_ARRAYTYPE_P(0),&count);
    int64 cap=PG_ARGISNULL(2)?-1:PG_GETARG_INT64(2),most=PG_ARGISNULL(3)?PG_INT64_MAX:PG_GETARG_INT64(3);
    if(cap<-1 || most<1)
        ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),errmsg("laplace_held_files: cap is -1 or more, max_nodes 1 or more")));
    if(count>64)
        ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),errmsg("laplace_held_files: at most 64 keys fit in a bigint mask")));
    for(int i=0;i<count;i++)for(int j=0;j<i;j++)if(!memcmp(ids[i].b,ids[j].b,16))
        ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),errmsg("laplace_held_files: keys are distinct")));
    int ntrunks=0;
    lp_id *trunk=NULL;
    if (!PG_ARGISNULL(1)) {
        if (many) {
            trunk=ids_of(PG_GETARG_ARRAYTYPE_P(1),&ntrunks);
            if (!ntrunks) { pfree(ids);pfree(trunk);return (Datum)0; }
        } else {
            trunk=(lp_id *)DatumGetPointer(PG_GETARG_DATUM(1));
            ntrunks=1;
        }
    }
    uint64 hubs = 0; int32 levels = 0; bool cut = false;
    HeldFileEmitCtx ectx = { fcinfo, output, descriptor, 0 };
    lp_pg_held_files_direct(ids, count, trunk, ntrunks, cap, most, false, &hubs, &levels, &cut, held_file_emit, &ectx);
    if(many && trunk) pfree(trunk);
    if(!ectx.emitted){
        Datum values[]={(Datum)0,Int64GetDatum(0),Int64GetDatum((int64)hubs),Int32GetDatum(levels),BoolGetDatum(cut),(Datum)0,(Datum)0,(Datum)0,(Datum)0};
        bool nulls[lengthof(values)]={true,false,false,false,false,true,true,true,true};set_put(fcinfo,output,descriptor,values,nulls);
    }
    pfree(ids);PG_RETURN_NULL();
}

PG_FUNCTION_INFO_V1(laplace_held_files);
Datum laplace_held_files(PG_FUNCTION_ARGS){return held_files(fcinfo,false);}
PG_FUNCTION_INFO_V1(laplace_held_files_scoped);
Datum laplace_held_files_scoped(PG_FUNCTION_ARGS){return held_files(fcinfo,true);}

/* ---------------------------------------------------------------- generic batched upward closure (held_up in DB) */
typedef struct {
    lp_id entity;
    int16 tier;
    uint64 keys_mask;
    bool is_file, is_metadata, is_hub, expanded;
    int32 level;
    lp_vec(int32) child_idxs;
    lp_vec(int16) child_saids;
    lp_vec(int32) child_runs;
    lp_vec(int32) child_ordinals;
} HeldClosureNode;

typedef struct {
    int16 mode; /* 0 = content (skip metadata, stop at file), 1 = name (only file metadata, stop at file), 2 = all */
    size_t max_nodes;
    bool cut;
    MemoryContext ctx;
    lp_idmap *by_id; /* lp_id -> int32 node_idx */
    lp_vec(HeldClosureNode) nodes;
    lp_idmap *front_map; /* lp_id -> int32 node_idx (front in current level) */
    lp_idmap *next_map;
    lp_idmap *level_seen;
    const lp_id *front_ids;
    size_t front_n;
    int32 level;
    lp_vec(lp_vertex) vbuf;
} HeldClosureWalk;

static int32 held_closure_ensure(HeldClosureWalk *w, const lp_id *id, int32 level, bool *fresh_out){
    bool fresh;
    int32 *pidx = lp_idmap_get(w->by_id, id, &fresh);
    if (fresh) {
        *pidx = (int32)w->nodes.n;
        HeldClosureNode n = { .entity = *id, .tier = -1, .level = level };
        lp_push(&w->nodes, n);
    }
    if (fresh_out) *fresh_out = fresh;
    return *pidx;
}

static void held_closure_seed_path(const lp_id *id, Datum path, Datum mask, void *context){
    (void)mask;
    HeldClosureWalk *w = context;
    int32 *pidx = lp_idmap_lookup(w->by_id, id);
    if (!pidx) return;
    ScopedGeo g = geo_of(path);
    if (g.p.n == 0) return;
    lp_vec_reserve(&w->vbuf, g.p.n);
    if (lp_path_decode(g.p, w->vbuf.v, g.p.n) != g.p.n) return;
    HeldClosureNode *n = &w->nodes.v[*pidx];
    if (w->vbuf.v[0].said == LP_SAID_METADATA) {
        n->is_metadata = true;
        if (g.p.n >= 2) n->is_file = true;
    }
}

static void held_closure_hit(const PgHolderHit *hit, void *context){
    HeldClosureWalk *w = context;
    if (w->cut) return;
    if (hit->hub) {
        int64 ord = hit->ordinal - 1;
        if (ord >= 0 && (size_t)ord < w->front_n) {
            int32 *pidx = lp_idmap_lookup(w->by_id, &w->front_ids[ord]);
            if (pidx) w->nodes.v[*pidx].is_hub = true;
        }
        return;
    }
    if (!hit->path) return;
    bool fresh_level;
    lp_idmap_get(w->level_seen, &hit->entity, &fresh_level);
    if (!fresh_level) return;

    ScopedGeo g = geo_of(hit->path);
    size_t nv = g.p.n;
    if (nv == 0) return;
    lp_vec_reserve(&w->vbuf, nv);
    lp_vertex *v = w->vbuf.v;
    if (lp_path_decode(g.p, v, nv) != nv)
        ereport(ERROR, (errcode(ERRCODE_DATA_EXCEPTION), errmsg("laplace_held_closure: invalid stored path")));

    bool meta = (v[0].said == LP_SAID_METADATA);
    bool file = (nv >= 2 && meta);
    bool matched = false;
    uint64 gained = 0;

    for (size_t k = 0; k < nv; k++) {
        if (w->mode == 0 && v[k].said == LP_SAID_METADATA) continue;
        if (w->mode == 1 && file && k > 0) continue;
        int32 *cidx = lp_idmap_lookup(w->front_map, &v[k].id);
        if (!cidx) continue;
        gained |= w->nodes.v[*cidx].keys_mask;
        matched = true;
    }
    if (!matched) return;

    if (lp_idmap_find(w->by_id, &hit->entity) < 0 && w->nodes.n >= w->max_nodes) {
        w->cut = true;
        return;
    }
    bool fresh;
    int32 pidx = held_closure_ensure(w, &hit->entity, w->level, &fresh);
    HeldClosureNode *p = &w->nodes.v[pidx];
    uint64 before = p->keys_mask;
    p->keys_mask |= gained;
    p->is_metadata |= meta;
    p->is_file |= file;
    p->tier = hit->tier;

    for (size_t k = 0; k < nv; k++) {
        if (w->mode == 0 && v[k].said == LP_SAID_METADATA) continue;
        if (w->mode == 1 && file && k > 0) continue;
        int32 *cidx = lp_idmap_lookup(w->front_map, &v[k].id);
        if (!cidx) continue;
        lp_push(&p->child_idxs, *cidx);
        lp_push(&p->child_saids, (int16)v[k].said);
        lp_push(&p->child_runs, (int32)(v[k].run ? v[k].run : 1));
        lp_push(&p->child_ordinals, (int32)k);
    }

    bool should_push = (w->mode == 2) ? fresh : (!file && (fresh || p->keys_mask != before));
    if (should_push)
        lp_idmap_put(w->next_map, &hit->entity, NULL);
}

PG_FUNCTION_INFO_V1(laplace_held_closure);
Datum laplace_held_closure(PG_FUNCTION_ARGS){
    TupleDesc td;
    Tuplestorestate *ts = set_begin(fcinfo, "laplace_held_closure", &td);
    if (PG_ARGISNULL(0)) return (Datum)0;
    int count = 0;
    lp_id *ids = ids_of(PG_GETARG_ARRAYTYPE_P(0), &count);
    int16 mode = (!PG_ARGISNULL(1)) ? PG_GETARG_INT16(1) : 0;
    int64 cap = (!PG_ARGISNULL(2)) ? PG_GETARG_INT64(2) : -1;
    /* The wire type for level and node_idx is int4. Omitted bounds
     * stop at the fixed point, subject only to representability. */
    int32 max_levels = (!PG_ARGISNULL(3)) ? PG_GETARG_INT32(3) : PG_INT32_MAX;
    int32 max_nodes = (!PG_ARGISNULL(4)) ? PG_GETARG_INT32(4) : PG_INT32_MAX;
    if (mode < 0 || mode > 2 || cap < -1 || max_levels < 0 || max_nodes < 1)
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE), errmsg("laplace_held_closure: invalid parameters")));
    if (count <= 0) { pfree(ids); return (Datum)0; }

    if ((size_t)count > sizeof(uint64)*CHAR_BIT)
        ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
            errmsg("laplace_held_closure: keys_mask needs one bigint bit per input position")));
    HeldClosureWalk w = {
        .mode = mode,
        .max_nodes = (size_t)max_nodes,
        .ctx = CurrentMemoryContext,
        .by_id = lp_idmap_sized(sizeof(int32)),
        .front_map = lp_idmap_sized(sizeof(int32)),
        .next_map = lp_idmap_new(),
        .level_seen = lp_idmap_new()
    };

    PG_TRY(); {
        for (int i = 0; i < count; i++) {
            int32 idx = held_closure_ensure(&w, ids + i, 0, NULL);
            if (w.nodes.n > w.max_nodes)
                ereport(ERROR,(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                    errmsg("laplace_held_closure: max_nodes excludes a requested seed")));
            w.nodes.v[idx].keys_mask |= (UINT64_C(1) << i);
            *(int32 *)lp_idmap_get(w.front_map, ids + i, NULL) = idx;
        }
        lp_pg_lookup_paths(lp_idmap_keys(w.front_map), lp_idmap_count(w.front_map), false, held_closure_seed_path, &w);

        int32 levels = 0;
        while (lp_idmap_count(w.front_map) > 0 && levels < max_levels && !w.cut) {
            CHECK_FOR_INTERRUPTS();
            levels++;
            w.level = levels;
            lp_idmap_clear(w.next_map);
            lp_idmap_clear(w.level_seen);
            w.front_ids = lp_idmap_keys(w.front_map);
            w.front_n = lp_idmap_count(w.front_map);
            lp_pg_holders_direct(w.front_ids, (int)w.front_n, NULL, 0, (levels == 1 && cap >= 0), -1, (levels == 1 ? cap : -1), 3, 0, 0, held_closure_hit, &w);
            for (size_t i = 0; i < w.front_n; i++) {
                int32 *idx = lp_idmap_lookup(w.front_map, &w.front_ids[i]);
                if (idx) w.nodes.v[*idx].expanded = true;
            }
            lp_idmap_clear(w.front_map);
            const lp_id *nx = lp_idmap_keys(w.next_map);
            size_t nxn = lp_idmap_count(w.next_map);
            for (size_t i = 0; i < nxn; i++) {
                int32 *idx = lp_idmap_lookup(w.by_id, &nx[i]);
                if (idx) *(int32 *)lp_idmap_get(w.front_map, &nx[i], NULL) = *idx;
            }
        }

        /* A nonempty frontier at the depth boundary has not been
         * examined. A posting overflow likewise leaves work unproved. */
        if (lp_idmap_count(w.front_map)) w.cut = true;
        for (size_t i=0; i<w.nodes.n; i++) if (w.nodes.v[i].is_hub) w.cut=true;
        if (w.nodes.n > 0) {
            lp_id *all_ids = palloc(sizeof(lp_id) * w.nodes.n);
            int16 *tiers = palloc(sizeof(int16) * w.nodes.n);
            for (size_t i = 0; i < w.nodes.n; i++) all_ids[i] = w.nodes.v[i].entity;
            lp_pg_lookup_entity_tiers(all_ids, w.nodes.n, tiers);
            for (size_t i = 0; i < w.nodes.n; i++)
                if (w.nodes.v[i].tier < 0 && tiers[i] >= 0) w.nodes.v[i].tier = tiers[i];
            pfree(all_ids); pfree(tiers);
        }

        for (size_t i = 0; i < w.nodes.n; i++) {
            CHECK_FOR_INTERRUPTS();
            const HeldClosureNode *n = &w.nodes.v[i];
            int nec = (int)n->child_idxs.n;
            Datum *d_c = nec ? palloc(sizeof(Datum) * (size_t)nec) : NULL;
            Datum *d_s = nec ? palloc(sizeof(Datum) * (size_t)nec) : NULL;
            Datum *d_r = nec ? palloc(sizeof(Datum) * (size_t)nec) : NULL;
            Datum *d_o = nec ? palloc(sizeof(Datum) * (size_t)nec) : NULL;
            for (int k = 0; k < nec; k++) {
                d_c[k] = Int32GetDatum(n->child_idxs.v[k]);
                d_s[k] = Int16GetDatum(n->child_saids.v[k]);
                d_r[k] = Int32GetDatum(n->child_runs.v[k]);
                d_o[k] = Int32GetDatum(n->child_ordinals.v[k]);
            }
            ArrayType *a_c = construct_array(d_c, nec, INT4OID, 4, true, TYPALIGN_INT);
            ArrayType *a_s = construct_array(d_s, nec, INT2OID, 2, true, TYPALIGN_SHORT);
            ArrayType *a_r = construct_array(d_r, nec, INT4OID, 4, true, TYPALIGN_INT);
            ArrayType *a_o = construct_array(d_o, nec, INT4OID, 4, true, TYPALIGN_INT);
            if (d_c) { pfree(d_c); pfree(d_s); pfree(d_r); pfree(d_o); }

            Datum vals[15] = {
                Int32GetDatum((int32)i),
                id_datum(&n->entity),
                Int16GetDatum(n->tier),
                Int64GetDatum((int64)n->keys_mask),
                BoolGetDatum(n->is_file),
                BoolGetDatum(n->is_metadata),
                BoolGetDatum(n->is_hub),
                BoolGetDatum(n->expanded),
                Int32GetDatum(n->level),
                PointerGetDatum(a_c),
                PointerGetDatum(a_s),
                PointerGetDatum(a_r),
                PointerGetDatum(a_o),
                BoolGetDatum(w.cut),
                Int32GetDatum(levels)
            };
            bool nl[15] = { false };
            set_put(fcinfo, ts, td, vals, nl);
            pfree(DatumGetPointer(vals[1]));
            pfree(a_c); pfree(a_s); pfree(a_r); pfree(a_o);
        }
    } PG_FINALLY(); {
        for (size_t i = 0; i < w.nodes.n; i++) {
            lp_vec_free(&w.nodes.v[i].child_idxs);
            lp_vec_free(&w.nodes.v[i].child_saids);
            lp_vec_free(&w.nodes.v[i].child_runs);
            lp_vec_free(&w.nodes.v[i].child_ordinals);
        }
        lp_vec_free(&w.nodes); lp_vec_free(&w.vbuf);
        lp_idmap_free(w.by_id); lp_idmap_free(w.front_map);
        lp_idmap_free(w.next_map); lp_idmap_free(w.level_seen);
        pfree(ids);
    } PG_END_TRY();
    return (Datum)0;
}
