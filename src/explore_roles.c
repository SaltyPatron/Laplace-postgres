/* A pull image supplies selectors. The database supplies the actual
 * subject, ordered positions and masks. Never infer a role from a label. */
#include "pg_core.h"
#include "geo.h"
#include "utils/guc.h"

typedef struct {
    const lp_section *section;
    const lp_list *subjects;
    size_t position;
    char kind;
} Property;

struct PgRoutes {
    const lp_highway *hw;
    const lp_tier0_record *t0;
    const lp_perfcache *cache;
    const lp_section *local,*only,*internal,*refused;
    lp_id image;
    lp_idmap *pending,*heads;
    size_t count;
    Property properties[FLEXIBLE_ARRAY_MEMBER];
};

PgRoutes *lp_pg_routes(void)
{
    const char *file=GetConfigOption("laplace.routes",false,false);
    const lp_perfcache *cache=lp_perfcache_map(file);
    const lp_tier0_record *t0=lp_pg_tier0();
    const lp_highway *hw=lp_pg_highway();
    if (!cache || strcmp(cache->module,"pull-routes-v2") || !lp_perfcache_bound(cache,t0))
        ereport(ERROR,(errmsg("missing, invalid or stale laplace.routes at %s",file),
                       errhint("Compile the pull image with laplace firmware --routes FILE.")));
    const lp_section *binding=lp_perfcache_section(cache,"binding");
    static const lp_highway *verified_hw;
    static const lp_perfcache *verified_cache;
    if (!binding || binding->count!=1 || binding->kind!=LP_PERFCACHE_PAIRS)
        ereport(ERROR,(errmsg("invalid pull firmware binding")));
    const lp_pair *identity=cache->pair+binding->first;
    if (verified_cache!=cache || verified_hw!=hw) {
        uint8 fp[32];
        lp_highway_fingerprint(hw,fp);
        if (memcmp(fp,identity->a.b,16) || memcmp(fp+16,identity->b.b,16))
            ereport(ERROR,(errmsg("pull firmware and highway fingerprints disagree")));
        verified_hw=hw;
        verified_cache=cache;
    }
    PgRoutes *r=palloc0(offsetof(PgRoutes,properties)+cache->nsections*sizeof(Property));
    r->hw=hw; r->t0=t0; r->cache=cache; r->image=identity->c;
    r->local=lp_perfcache_section(cache,"local");
    r->only=lp_perfcache_section(cache,"only");
    r->internal=lp_perfcache_section(cache,"internal");
    r->refused=lp_perfcache_section(cache,"refused");
    if (!r->local || !r->only || !r->internal || !r->refused) ereport(ERROR,(errmsg("incomplete pull route image")));
    for (size_t i=0;i<cache->nsections;i++) {
        const lp_section *s=cache->section+i;
        if (s->kind!=LP_PERFCACHE_PAIRS) ereport(ERROR,(errmsg("invalid pull selector section")));
        if (s==r->local || s==r->only || s==r->internal || s==r->refused || s==binding) continue;
        char *end;
        size_t position=strtoul(s->name+2,&end,10);
        if (s->name[1]!='/' || !strchr("apb",s->name[0]) || end==s->name+2 || *end!='/' ||
            (s->name[0]=='a')!=(position>0))
            ereport(ERROR,(errmsg("invalid property selector %s",s->name)));
        const lp_list *domain=NULL;
        if (strcmp(end+1,"*") && !(domain=lp_highway_list(hw,end+1)))
            ereport(ERROR,(errmsg("missing property domain %s",end+1)));
        r->properties[r->count++]=(Property){s,domain,position,s->name[0]};
    }
    r->pending=lp_idmap_new();
    r->heads=lp_idmap_sized(sizeof(bool));
    return r;
}

void lp_pg_routes_free(PgRoutes *r)
{
    if (!r) return;
    lp_idmap_free(r->heads);
    lp_idmap_free(r->pending);
    pfree(r);
}

static bool selected(const PgRoutes *r,const lp_section *s,const lp_id *id)
{
    return lp_perfcache_pair(r->cache,s,id,&r->image)!=NULL;
}

int lp_pg_route_refusals(const PgRoutes *r,lp_id **ids)
{
    const lp_section *s=r->refused;
    size_t n=(size_t)s->count+r->internal->count;
    if (n>MaxAllocSize/sizeof(lp_id)) ereport(ERROR,(errmsg("too many refused predicates")));
    *ids=n ? palloc_array(lp_id,n) : NULL;
    for (uint32 i=0;i<s->count;i++) (*ids)[i]=r->cache->pair[s->first+i].a;
    for (uint32 i=0;i<r->internal->count;i++) (*ids)[s->count+i]=r->cache->pair[r->internal->first+i].a;
    return (int)n;
}

bool lp_pg_route_lateral(const PgRoutes *r,const lp_id *id)
{
    return selected(r,r->local,id);
}

/* The same ordered subtypes as COUPLE's lp_index_internal_heads. Resolve
 * each distinct non-scalar predicate once, including negative lookups. */
static void typed_head(const lp_id *id,Datum path,Datum mask,void *context)
{
    PgRoutes *r=context;
    Geo g=geo_of(path);
    lp_id parts[4];
    size_t n=lp_path_expand(g.p,parts,lengthof(parts));
    if ((n==2 || (n==3 && lp_tier0_codepoint(r->t0,parts+1)==':')) &&
        selected(r,r->internal,parts))
        *(bool *)lp_idmap_lookup(r->heads,id)=true;
    geo_free(&g);
}

void lp_pg_routes_resolve(PgRoutes *r)
{
    size_t n=lp_idmap_count(r->pending);
    if (n) lp_pg_lookup_paths(lp_idmap_keys(r->pending),n,false,typed_head,r);
    lp_idmap_clear(r->pending);
}

bool lp_pg_internal_head(const PgRoutes *r,const lp_id *id)
{
    const bool *value=lp_idmap_lookup(r->heads,id);
    return value && *value;
}

bool lp_pg_local_step(PgRoutes *r,const lp_claim_parts *c,lp_mask mask,lp_path path,bool outbound)
{
    if (c->arity==2) {
        if (!outbound) return false;
        if (lp_path_said(path,path.n-1)==LP_SAID_TUPLE) return true;
        int32_t slot;
        const lp_bank *bank=lp_highway_bank_of(r->hw,&c->obj,&slot);
        if (bank && slot>=0 && lp_mask_has(mask,bank,(uint32)slot) &&
            (!strcmp(bank->carrier,"entity") || selected(r,r->internal,&c->obj))) return true;
    } else if (c->arity==3) {
        if (selected(r,r->refused,&c->rel) || selected(r,r->local,&c->rel) || selected(r,r->internal,&c->rel) ||
            (r->only->count && !selected(r,r->only,&c->rel))) return true;
        if (r->internal->count && lp_tier0_codepoint(r->t0,&c->rel)<0) {
            bool fresh;
            bool *head=lp_idmap_get(r->heads,&c->rel,&fresh);
            if (fresh) { *head=false; lp_idmap_put(r->pending,&c->rel,NULL); }
            if (*head) return true;
        }
    } else return false;
    if (!outbound) return false;
    for (size_t i=0;i<r->count;i++) {
        const Property *p=r->properties+i;
        const lp_id *key;
        if (p->kind=='p' && c->arity==3) key=&c->rel;
        else if (p->kind=='b' && c->arity==2) key=&c->obj;
        else if (p->kind=='a' && p->position<=c->arity)
            key=p->position==1?&c->subj:p->position==c->arity?&c->obj:&c->rel;
        else continue;
        if (selected(r,p->section,key) && (!p->subjects || lp_highway_slot(r->hw,p->subjects,&c->subj)>=0))
            return true;
    }
    return false;
}
