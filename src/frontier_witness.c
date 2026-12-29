#include "frontier_gin_internal.h"
#include "geo.h"
#include "laplace/highway.h"
#include <limits.h>
#include "utils/hsearch.h"

/* Repeated transfers of one physical operator can have the same parents.
 * Keep only completed membership decisions under its own immutable scope,
 * never a path, score or prefix of a still-unresolved frontier. The state
 * cannot outlive the invocation or leak to a second caller's scope. */
typedef struct { lp_id id; bool allowed; } WitnessDecision;
struct PgWitnessBatch {
    MemoryContext memory;
    const lp_id *scope;
    int nscope;
    Snapshot snapshot;
    CommandId command;
    Oid role;
    HTAB *known;
    size_t declined;
    bool complete,more;
};

PgWitnessBatch *lp_pg_witness_batch(MemoryContext owner,const lp_id *scope,int nscope)
{
    if (!scope && !nscope) return NULL;
    if (!scope || nscope<=0)
        elog(ERROR,"witness transfers require a nonempty scope or an unrestricted read");
    MemoryContext ctx=AllocSetContextCreate(owner,"Laplace witness transfers",ALLOCSET_SMALL_SIZES);
    PgWitnessBatch *batch=MemoryContextAllocZero(ctx,sizeof *batch);
    batch->memory=ctx;
    batch->scope=scope;
    batch->nscope=nscope;
    batch->snapshot=GetActiveSnapshot();
    if (!batch->snapshot) elog(ERROR,"witness transfers require an active statement snapshot");
    batch->command=batch->snapshot->curcid;
    batch->role=GetUserId();
    HASHCTL ctl={.keysize=sizeof(lp_id),.entrysize=sizeof(WitnessDecision),.hcxt=ctx};
    batch->known=hash_create("Laplace witness membership",1,&ctl,HASH_ELEM|HASH_CONTEXT|HASH_BLOBS);
    return batch;
}

void lp_pg_witness_batch_end(PgWitnessBatch *batch)
{
    if (batch) MemoryContextDelete(batch->memory);
}

static bool remember_decision(PgWitnessBatch *batch,const lp_id *id,bool allowed)
{
    if (MemoryContextMemAllocated(batch->memory,true)>=(Size)work_mem*1024) return false;
    bool found;
    WitnessDecision *decision=hash_search(batch->known,id,HASH_ENTER,&found);
    if (found && decision->allowed!=allowed)
        elog(ERROR,"conflicting scope proofs for one witness transfer");
    decision->allowed=allowed;
    return true;
}

static bool match_downward(const lp_id *entities,size_t count,const lp_id *scope,
                           int nscope,bool *allowed,PgWitnessBatch *batch)
{
    if (batch && batch->complete) {
        for (size_t i=0;i<count;i++){
            CHECK_FOR_INTERRUPTS();
            WitnessDecision *d=hash_search(batch->known,entities+i,HASH_FIND,NULL);
            allowed[i]=d && d->allowed;
        }
        return true;
    }
    if (batch && count<=batch->declined) return false;
    lp_idmap *members=lp_idmap_new();
    bool ready=false;
    PG_TRY(); {
        if (lp_pg_scope_downward_set(scope,nscope,count,members)){
            for (size_t i=0;i<count;i++) allowed[i]=lp_idmap_find(members,entities+i)>=0;
            ready=true;
            if (batch && batch->more) {
                size_t i=0;
                for (;i<lp_idmap_count(members);i++) {
                    CHECK_FOR_INTERRUPTS();
                    if (!remember_decision(batch,lp_idmap_key(members,i),true)) break;
                }
                batch->complete=i==lp_idmap_count(members);
            }
        } else if (batch) batch->declined=count;
    } PG_FINALLY(); {
        lp_idmap_free(members);
    } PG_END_TRY();
    return ready;
}

/* A witness proves a candidate directly, through an attested ancestor,
 * or through containment under the witness itself. Visit each unresolved
 * ID once. A downward walk from the witness alone cannot rule out an
 * independently attested ancestor elsewhere in the DAG. */
typedef struct { size_t child, next; } WitnessLink;
typedef struct { size_t parent, next; } ProofParent;
typedef struct {
    size_t first, parents, demand;
    bool allowed,settled,scheduled,checked,expanded;
} ProofNode;
typedef struct {
    lp_idmap *scope, *nodes, *front, *registered;
    PgWitnessBatch *batch;
    size_t reused, seeds, retired, resumed;
    lp_vec(size_t) pending;
    lp_vec(WitnessLink) links;
    lp_vec(ProofParent) up;
    lp_vec(size_t) changes;
    lp_vec(size_t) queue;
    PgAttrRows att;
} WitnessProof;

static size_t proof_node(WitnessProof *wf, const lp_id *id)
{
    bool fresh;
    size_t at = lp_idmap_put(wf->nodes, id, &fresh);
    if (fresh) {
        ProofNode *n = lp_idmap_at(wf->nodes, at);
        *n = (ProofNode){ .first = SIZE_MAX, .parents = SIZE_MAX, .allowed = wf->scope && lp_idmap_find(wf->scope, id) >= 0 };
        if (wf->batch) {
            WitnessDecision *d=hash_search(wf->batch->known,id,HASH_FIND,NULL);
            if (d) { n->allowed=d->allowed; n->settled=true; wf->reused++; }
        }
    }
    return at;
}

/* Only membership proofs are existential. The source inspector below still
 * needs every parent for distance and trust comparisons. An unexpanded
 * shared parent can acquire a new child in a later wave. Reschedule it
 * then, even if all its former children have already been proved. */
static void request_parent(WitnessProof *wf, size_t p)
{
    ProofNode *node=lp_idmap_at(wf->nodes,p);
    if (node->allowed || node->settled || node->scheduled || node->expanded) return;
    node->scheduled=true;
    lp_push(&wf->pending,p);
}

/* Each unresolved input requests one proof. A live child keeps one
 * request per edge on its parents, independent of how many seeds need
 * that child. When a sibling proves the last interested input, withdraw
 * the request through the already expanded chain. A new incoming edge
 * may reactivate it later without another read of an expanded path.
 * These links live only for this scope and this statement. */
static void proof_demand(WitnessProof *wf,size_t start,bool add)
{
    wf->changes.n=0;
    lp_push(&wf->changes,start);
    for (size_t i=0;i<wf->changes.n;i++) {
        CHECK_FOR_INTERRUPTS();
        size_t at=wf->changes.v[i];
        ProofNode *node=lp_idmap_at(wf->nodes,at);
        if (node->allowed || node->settled) continue;
        if (add) {
            if (node->demand++!=0) continue;
            if (node->expanded) wf->resumed++;
            request_parent(wf,at);
        } else {
            if (!node->demand) elog(ERROR,"unbalanced witness proof demand");
            if (--node->demand) continue;
            wf->retired++;
        }
        for (size_t j=node->parents;j!=SIZE_MAX;j=wf->up.v[j].next)
            lp_push(&wf->changes,wf->up.v[j].parent);
    }
}

static void accept_proof(WitnessProof *wf, size_t i)
{
    ProofNode *node=lp_idmap_at(wf->nodes,i);
    if (node->allowed) return;
    if (node->settled) elog(ERROR,"inconsistent inherited witness proof");
    node->allowed=true;
    if (node->demand)
        for (size_t j=node->parents;j!=SIZE_MAX;j=wf->up.v[j].next)
            proof_demand(wf,wf->up.v[j].parent,false);
    lp_push(&wf->queue,i);
}

static void propagate_proofs(WitnessProof *wf)
{
    for (size_t i=0;i<wf->queue.n;i++) {
        CHECK_FOR_INTERRUPTS();
        ProofNode *p=lp_idmap_at(wf->nodes,wf->queue.v[i]);
        for (size_t j=p->first;j!=SIZE_MAX;j=wf->links.v[j].next)
            accept_proof(wf,wf->links.v[j].child);
    }
    wf->queue.n=0;
}

static void witness_filter_visit(const lp_id *parent, Datum path, Datum mask, void *context)
{
    WitnessProof *wf = context;
    (void)mask;
    ScopedGeo g = geo_of(path);
    if (!g.p.n) { geo_free(&g); return; }
    size_t p = SIZE_MAX;
    for (size_t k = 0; k < g.p.n; k++) {
        CHECK_FOR_INTERRUPTS();
        /* Scope proofs exclude metadata. The container inspector also follows
         * structural links to registered record IDs. */
        if (wf->scope) {
            uint32 said=lp_path_said(g.p,k);
            if (said==LP_SAID_METADATA || said==LP_SAID_DEPENDENCE) continue;
        }
        lp_id id=lp_path_id(g.p,k);
        const size_t *child = lp_idmap_lookup(wf->front, &id);
        if (!child) continue;
        if (p == SIZE_MAX) p = proof_node(wf, parent);
        ProofNode *node = lp_idmap_at(wf->nodes, p);
        if (wf->scope) {
            if (node->allowed) { accept_proof(wf,*child); continue; }
            if (node->settled) continue;
            ProofNode *from=lp_idmap_at(wf->nodes,*child);
            if (from->allowed || from->settled) continue;
            ProofParent up={.parent=p,.next=from->parents};
            from->parents=wf->up.n;
            lp_push(&wf->up,up);
            if (from->demand) proof_demand(wf,p,true);
        }
        WitnessLink link = { .child = *child, .next = node->first };
        node->first = wf->links.n;
        lp_push(&wf->links, link);
    }
    geo_free(&g);
}

static void proof_unresolved(WitnessProof *wf, size_t begin, size_t end)
{
    lp_idmap_clear(wf->front);
    for (size_t i = begin; i < end; i++) {
        ProofNode *node = lp_idmap_at(wf->nodes, i);
        if (!node->allowed && !node->settled)
            *(size_t *)lp_idmap_get(wf->front, lp_idmap_key(wf->nodes, i), NULL) = i;
    }
}

/* Recheck demand after the direct proofs in this wave. Skip a parent
 * only when no input still needs it through a known child. This makes no
 * assumption about the structural altitude of an independent trunk. */
static void proof_frontier(WitnessProof *wf, bool expand)
{
    lp_idmap_clear(wf->front);
    for (size_t k=0;k<wf->pending.n;k++) {
        CHECK_FOR_INTERRUPTS();
        size_t i=wf->pending.v[k];
        ProofNode *node=lp_idmap_at(wf->nodes,i);
        if (expand) node->scheduled=false;
        if (node->allowed || (!expand && node->checked)) continue;
        if (!node->demand) continue;
        *(size_t *)lp_idmap_get(wf->front,lp_idmap_key(wf->nodes,i),NULL)=i;
        if (expand) node->expanded=true;
        else node->checked=true;
    }
    if (expand) wf->pending.n=0;
}

static void witness_prove_frontier(WitnessProof *wf)
{
    proof_frontier(wf,false);
    size_t n = lp_idmap_count(wf->front);
    if (!n) return;
    for (size_t base = 0; base < n; ) {
        int count = (int)Min(n - base, (size_t)INT_MAX);
        if (!wf->registered) {
            wf->registered = lp_idmap_sized(sizeof(PgSeriesWitness));
            lp_pg_lookup_witnesses(lp_idmap_keys(wf->scope), lp_idmap_count(wf->scope),
                                   true, lp_pg_witness_metadata, wf->registered);
        }
        bool *allowed = palloc0_array(bool, count);
        lp_pg_attestation_proofs(lp_idmap_keys(wf->front)+base,count,wf->scope,wf->registered,allowed);
        for (int i=0; i<count; i++) if (allowed[i]) {
            size_t index = *(size_t *)lp_idmap_at(wf->front,base+i);
            accept_proof(wf,index);
        }
        pfree(allowed);
        base += count;
    }
    propagate_proofs(wf);
}

static void prove_witness_scope(const lp_id *entities, size_t count, const lp_id *witnesses,
                                int nwitnesses, bool direct_checked, bool *allowed, PgWitnessBatch *batch)
{
    if (!entities || !allowed || !count) return;
    memset(allowed, 0, count * sizeof *allowed);
    if (!witnesses || nwitnesses <= 0) return;
    if (match_downward(entities, count, witnesses, nwitnesses, allowed,batch)) return;
    MemoryContext caller = CurrentMemoryContext;
    MemoryContext work = AllocSetContextCreate(caller, "Witness reachability", ALLOCSET_DEFAULT_SIZES);
    MemoryContextSwitchTo(work);
    WitnessProof *wf = palloc0(sizeof(*wf));
    wf->batch=batch;
    wf->scope = lp_idmap_new();
    wf->nodes = lp_idmap_sized(sizeof(ProofNode));
    wf->front = lp_idmap_sized(sizeof(size_t));
    PG_TRY(); {
        for (int i = 0; i < nwitnesses; i++) lp_idmap_put(wf->scope, witnesses+i, NULL);
        for (size_t i = 0; i < count; i++) proof_node(wf, entities+i);
        wf->seeds=lp_idmap_count(wf->nodes);
        for (size_t i=0;i<wf->seeds;i++) {
            ProofNode *seed=lp_idmap_at(wf->nodes,i);
            seed->checked=direct_checked;
            proof_demand(wf,i,true);
        }
        size_t expanded=0;
        while (wf->pending.n) {
            CHECK_FOR_INTERRUPTS();
            witness_prove_frontier(wf);
            proof_frontier(wf,true);
            if (!lp_idmap_count(wf->front)) break;
            expanded+=lp_idmap_count(wf->front);
            lp_pg_lookup_containers(lp_idmap_keys(wf->front), lp_idmap_count(wf->front),
                                    false, false, witness_filter_visit, wf);
            propagate_proofs(wf);
        }
        elog(DEBUG1,"Laplace witness search: %zu inputs, %zu nodes, %zu expanded",
             count,lp_idmap_count(wf->nodes),expanded);
        elog(DEBUG1,"Laplace witness demand: %zu retired, %zu expanded ancestors reused",
             wf->retired,wf->resumed);
        for (size_t i = 0; i < count; i++)
            allowed[i] = ((ProofNode *)lp_idmap_lookup(wf->nodes, entities+i))->allowed;
        if (batch) {
            if (wf->reused)
                elog(DEBUG1,"Laplace witness reuse: %zu inputs, %zu nodes, %zu proofs reused",
                     count,lp_idmap_count(wf->nodes),wf->reused);
            /* Retain shared ancestors first. Reaching the memory budget
             * only changes reuse; a missing entry always gets a full proof. */
            if (batch->more) for (size_t i=lp_idmap_count(wf->nodes);i>0;i--){
                CHECK_FOR_INTERRUPTS();
                ProofNode *node=lp_idmap_at(wf->nodes,i-1);
                /* A skipped branch can leave an ancestor unresolved. Only
                 * requested seeds have a complete negative decision. */
                if (!node->allowed && i>wf->seeds) continue;
                if (!node->settled && !remember_decision(batch,lp_idmap_key(wf->nodes,i-1),node->allowed)) break;
            }
        }
    } PG_FINALLY(); {
        if (wf->registered) lp_idmap_free(wf->registered);
        lp_idmap_free(wf->scope);
        lp_idmap_free(wf->nodes);
        lp_idmap_free(wf->front);
        lp_vec_free(&wf->att);
        lp_vec_free(&wf->links);
        lp_vec_free(&wf->pending);
        lp_vec_free(&wf->up);
        lp_vec_free(&wf->changes);
        lp_vec_free(&wf->queue);
        MemoryContextSwitchTo(caller);
        MemoryContextDelete(work);
    } PG_END_TRY();
}

/* Direct registration wins over inherited testimony. Within a class keep
 * higher trust, the nearest occurrence and finally the stable witness ID. */
static void prefer_source(PgSourcePick *dst, PgSourcePick src)
{
    if (!src.found) return;
    if (!dst->found || src.trust > dst->trust ||
        (src.trust == dst->trust && (src.distance < dst->distance ||
         (src.distance == dst->distance && memcmp(src.witness.b, dst->witness.b, sizeof(lp_id)) < 0))))
        *dst = src;
}

/* Complete each shared parent once before sending its evidence down. A
 * parent can be reachable at different depths from different page rows. */
static void propagate_sources(WitnessProof *wf, PgSourcePick *best, size_t n)
{
    size_t *pending = palloc0_array(size_t, n);
    wf->queue.n = 0;
    for (size_t i = 0; i < wf->links.n; i++) pending[wf->links.v[i].child]++;
    for (size_t i = 0; i < n; i++) if (!pending[i]) lp_push(&wf->queue, i);
    for (size_t k = 0; k < wf->queue.n; k++) {
        CHECK_FOR_INTERRUPTS();
        size_t p = wf->queue.v[k];
        ProofNode *node = lp_idmap_at(wf->nodes, p);
        PgSourcePick src = best[p];
        src.distance++;
        for (size_t j = node->first; j != SIZE_MAX; j = wf->links.v[j].next) {
            size_t child = wf->links.v[j].child;
            prefer_source(best + child, src);
            if (!--pending[child]) lp_push(&wf->queue, child);
        }
    }
    if (wf->queue.n != n) ereport(ERROR, (errmsg("cycle in container source paths")));
    pfree(pending);
}

void lp_pg_container_sources(const lp_id *ids, size_t count, PgSourcePick *picks,
                             lp_idmap *by_witness)
{
    if (!count) return;
    WitnessProof *wf = palloc0_object(WitnessProof);
    wf->nodes = lp_idmap_sized(sizeof(ProofNode));
    wf->front = lp_idmap_sized(sizeof(size_t));
    lp_idmap *records = lp_idmap_sized(sizeof(PgWitnessNameEntry));
    lp_idmap *wanted = lp_idmap_new();
    PG_TRY(); {
        for (size_t i = 0; i < count; i++) proof_node(wf, ids + i);
        size_t waves = 0;
        for (size_t begin = 0; begin < lp_idmap_count(wf->nodes); ) {
            CHECK_FOR_INTERRUPTS();
            size_t end = lp_idmap_count(wf->nodes);
            proof_unresolved(wf, begin, end);
            lp_pg_lookup_containers(lp_idmap_keys(wf->front), lp_idmap_count(wf->front),
                                    false, false, witness_filter_visit, wf);
            begin = end;
            waves++;
        }
        size_t n = lp_idmap_count(wf->nodes);
        lp_pg_witness_entries(NULL, by_witness, records);
        PgSourcePick *best = palloc0_array(PgSourcePick, n);
        for (size_t i = 0; i < n; i++) {
            const lp_id *id = lp_idmap_key(wf->nodes, i);
            const PgWitnessNameEntry *w = lp_idmap_lookup(by_witness, id);
            if (!w) w = lp_idmap_lookup(records, id);
            if (w) best[i] = (PgSourcePick){w->witness, w->trust, 0, true};
        }
        propagate_sources(wf, best, n);
        /* The reverse topological order lets us mark only ancestors of
         * unresolved results. No witnessed item pays for a fallback scan. */
        bool *need = palloc0_array(bool, n);
        for (size_t i = 0; i < count; i++) {
            size_t at = lp_idmap_find(wf->nodes, ids + i);
            picks[i] = best[at];
            if (!best[at].found) need[at] = true;
        }
        lp_idmap_clear(wf->front);
        for (size_t k = n; k > 0; k--) {
            size_t p = wf->queue.v[k - 1];
            ProofNode *node = lp_idmap_at(wf->nodes, p);
            for (size_t j = node->first; j != SIZE_MAX && !need[p]; j = wf->links.v[j].next)
                need[p] = need[wf->links.v[j].child];
            if (need[p]) lp_idmap_put(wf->front, lp_idmap_key(wf->nodes, p), NULL);
        }
        pfree(need);
        size_t unresolved = lp_idmap_count(wf->front);
        if (unresolved) {
            for (size_t base = 0; base < unresolved; ) {
                int batch = (int)Min((size_t)INT_MAX, unresolved - base);
                wf->att.n = 0;
                lp_pg_read_attestation_pk(lp_idmap_keys(wf->front) + base, batch, NULL, &wf->att, NULL);
                for (size_t i = 0; i < wf->att.n; i++) {
                    const PgAttrRow *a = wf->att.v + i;
                    const PgWitnessNameEntry *w = lp_idmap_lookup(by_witness, &a->trunk);
                    int64 at = lp_idmap_find(wf->nodes, &a->claim);
                    if (at < 0) ereport(ERROR, (errmsg("unexpected source claim outside frontier")));
                    prefer_source(best + at, (PgSourcePick){a->trunk, w ? w->trust : a->trust, 0, true});
                }
                base += batch;
            }
            propagate_sources(wf, best, n);
        }
        for (size_t i = 0; i < count; i++) {
            if (!picks[i].found)
                picks[i] = best[lp_idmap_find(wf->nodes, ids + i)];
            if (picks[i].found) lp_idmap_put(wanted, &picks[i].witness, NULL);
        }
        lp_pg_witness_labels(CurrentMemoryContext, wanted, by_witness);
        elog(DEBUG1, "Laplace container provenance: %zu inputs, %zu nodes, %zu GIN waves, %zu testimony keys",
             count, n, waves, unresolved);
        pfree(best);
    } PG_FINALLY(); {
        lp_idmap_free(records);
        lp_idmap_free(wanted);
        lp_idmap_free(wf->nodes);
        lp_idmap_free(wf->front);
        lp_vec_free(&wf->att);
        lp_vec_free(&wf->links);
        lp_vec_free(&wf->queue);
        pfree(wf);
    } PG_END_TRY();
}

void lp_pg_filter_witness_batch(PgWitnessBatch *batch,const lp_id *entities,
                                size_t count,bool *allowed,bool more)
{
    if (!batch || GetActiveSnapshot()!=batch->snapshot ||
        batch->snapshot->curcid!=batch->command || GetUserId()!=batch->role)
        elog(ERROR,"witness transfers require a single scope and statement snapshot");
    batch->more=more;
    prove_witness_scope(entities,count,batch->scope,batch->nscope,false,allowed,batch);
}

void lp_pg_filter_witness_entities(const lp_id *entities, size_t count,
                                   const lp_id *witnesses, int nwitnesses, bool *allowed)
{
    prove_witness_scope(entities, count, witnesses, nwitnesses, false, allowed,NULL);
}

PG_FUNCTION_INFO_V1(laplace_testified_entities);
Datum laplace_testified_entities(PG_FUNCTION_ARGS)
{
    TupleDesc td;
    Tuplestorestate *result=set_begin(fcinfo,"laplace_testified_entities",&td);
    int n=0, ns=0;
    lp_id *ids=ids_of(PG_GETARG_ARRAYTYPE_P(0),&n);
    lp_id *scope=ids_of(PG_GETARG_ARRAYTYPE_P(1),&ns);
    if (n && ns) {
        bool *allowed=palloc0_array(bool,n);
        lp_pg_filter_witness_entities(ids,n,scope,ns,allowed);
        for (int i=0;i<n;i++) {
            CHECK_FOR_INTERRUPTS();
            if (!allowed[i]) continue;
            Datum row[]={Int64GetDatum((int64)i+1),id_datum(ids+i)};
            bool missing[2]={false};
            set_put(fcinfo,result,td,row,missing);
            pfree(DatumGetPointer(row[1]));
        }
        pfree(allowed);
    }
    pfree(ids);
    pfree(scope);
    return (Datum)0;
}

/* Caller already read the complete scoped claim set for the seed IDs. */
void lp_pg_filter_witness_ancestors(const lp_id *entities, size_t count,
                                    const lp_id *witnesses, int nwitnesses, bool *allowed)
{
    prove_witness_scope(entities, count, witnesses, nwitnesses, true, allowed,NULL);
}
