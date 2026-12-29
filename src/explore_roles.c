/* A pull image supplies selectors. The database supplies the actual
 * subject, ordered positions and masks. Never infer a role from a label. */
#include "pg_core.h"
#include "geo.h"
#include "utils/guc.h"
#include "utils/builtins.h"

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
    const lp_section *local,*only,*internal,*refused,*riv_prom,*riv_excl;
    const lp_section *tax_eq,*tax_ant,*tax_isa,*tax_sub,*weights;
    lp_id image;
    lp_idmap *pending,*heads;
    size_t count;
    int nbands;
    const lp_section *bands[PG_BAND_CAP];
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
    r->riv_prom=lp_perfcache_section(cache,"riv_prom");
    r->riv_excl=lp_perfcache_section(cache,"riv_excl");
    r->tax_eq=lp_perfcache_section(cache,"tax_eq");
    r->tax_ant=lp_perfcache_section(cache,"tax_ant");
    r->tax_isa=lp_perfcache_section(cache,"tax_isa");
    r->tax_sub=lp_perfcache_section(cache,"tax_sub");
    r->weights=lp_perfcache_section(cache,"weights");
    if (!r->local || !r->only || !r->internal || !r->refused) ereport(ERROR,(errmsg("incomplete pull route image")));
    for (size_t i=0;i<cache->nsections;i++) {
        const lp_section *s=cache->section+i;
        if (s->kind!=LP_PERFCACHE_PAIRS) ereport(ERROR,(errmsg("invalid pull selector section")));
        if (s==r->local || s==r->only || s==r->internal || s==r->refused ||
            s==r->riv_prom || s==r->riv_excl ||
            s==r->tax_eq || s==r->tax_ant || s==r->tax_isa || s==r->tax_sub ||
            s==r->weights || s==binding) continue;
        if (!strncmp(s->name,"s/",2)) {
            if (!s->name[2] || !s->count)
                ereport(ERROR,(errmsg("empty reader section %s",s->name)));
            continue;
        }
        if (!strncmp(s->name,"g/",2)) {
            char *tail;
            unsigned long band=strtoul(s->name+2,&tail,10);
            if (*tail!='/' || !tail[1] || !s->count || band!=(unsigned long)r->nbands+1 || band>PG_BAND_CAP)
                ereport(ERROR,(errmsg("invalid governed band %s",s->name)));
            r->bands[r->nbands++]=s;
            continue;
        }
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

/* Read the compiler's exact identifiers. The projection is already sorted
 * and deduplicated per section. No backend segmentation or text hashing. */
static const lp_pair *reader_projection(PgRoutes *r,const lp_section *s)
{
    const lp_pair *p=r->cache->pair+s->first;
    for (uint32 k=0;k<s->count;k++)
        if (!lp_id_eq(&p[k].b,&r->image) || !lp_id_eq(&p[k].a,&p[k].c))
            ereport(ERROR,(errmsg("invalid firmware projection for %s",s->name)));
    return p;
}

const PgGovernedBandDef *lp_pg_governed_bands(int *out_count)
{
    PgRoutes *r=lp_pg_routes();
    if (!r->nbands) ereport(ERROR,(errmsg("no governed bands in the selected pull firmware")));
    PgGovernedBandDef *defs=palloc_array(PgGovernedBandDef,r->nbands);
    for (int i=0;i<r->nbands;i++) {
        const lp_section *s=r->bands[i];
        const lp_pair *p=reader_projection(r,s);
        lp_id *ids=palloc_array(lp_id,s->count);
        for (uint32 k=0;k<s->count;k++) ids[k]=p[k].a;
        defs[i]=(PgGovernedBandDef){i+1,strchr(s->name+2,'/')+1,ids,(int)s->count};
    }
    *out_count=r->nbands;
    lp_pg_routes_free(r);
    return defs;
}

void lp_pg_reader_predicates(const char *key,lp_idmap *into)
{
    PgRoutes *r=lp_pg_routes();
    const lp_section *s=lp_perfcache_section(r->cache,key);
    if (!s || strncmp(key,"s/",2)) ereport(ERROR,(errmsg("missing reader selector %s",key)));
    const lp_pair *p=reader_projection(r,s);
    for (uint32 i=0;i<s->count;i++) lp_idmap_put(into,&p[i].a,NULL);
    lp_pg_routes_free(r);
}

lp_id lp_pg_locale_predicate(void)
{
    PgRoutes *r=lp_pg_routes();
    const lp_section *s=lp_perfcache_section(r->cache,"s/locale");
    if (!s || s->count!=1) ereport(ERROR,(errmsg("expected one locale predicate in pull firmware")));
    lp_id id=reader_projection(r,s)->a;
    lp_pg_routes_free(r);
    return id;
}

/* Verify what this backend actually mapped after binding the highway
 * and T0. An on-disk hash alone cannot detect a retained older mapping. */
PG_FUNCTION_INFO_V1(laplace_routes_fingerprint);
Datum laplace_routes_fingerprint(PG_FUNCTION_ARGS)
{
    PgRoutes *r=lp_pg_routes();
    uint8 fp[32];
    char hex[65];
    lp_perfcache_fingerprint(r->cache,fp);
    lp_pg_routes_free(r);
    lp_hex(fp,sizeof fp,hex);
    PG_RETURN_TEXT_P(cstring_to_text(hex));
}

PgRoutes *lp_pg_routes_optional(void)
{
    const char *file=GetConfigOption("laplace.routes",true,false);
    if (!file || !*file) return NULL;
    const lp_perfcache *cache=lp_perfcache_map(file);
    const lp_tier0_record *t0=lp_pg_tier0();
    const lp_highway *hw=lp_pg_highway();
    if (!cache || !t0 || !hw || strcmp(cache->module,"pull-routes-v2") || !lp_perfcache_bound(cache,t0))
        return NULL;
    const lp_section *binding=lp_perfcache_section(cache,"binding");
    if (!binding || binding->count!=1 || binding->kind!=LP_PERFCACHE_PAIRS) return NULL;
    const lp_pair *identity=cache->pair+binding->first;
    uint8 fp[32];
    lp_highway_fingerprint(hw,fp);
    if (memcmp(fp,identity->a.b,16) || memcmp(fp+16,identity->b.b,16)) return NULL;
    return lp_pg_routes();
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
    ScopedGeo g=geo_of(path);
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
    if (!r) return false;
    const bool *value=lp_idmap_lookup(r->heads,id);
    return value && *value;
}

void lp_pg_routes_queue_predicate(PgRoutes *r, const lp_id *rel)
{
    if (!r || !rel || !r->internal->count || lp_tier0_codepoint(r->t0, rel) >= 0) return;
    bool fresh = false;
    bool *head = lp_idmap_get(r->heads, rel, &fresh);
    if (fresh) {
        *head = false;
        lp_idmap_put(r->pending, rel, NULL);
    }
}

bool lp_pg_path_is_packaging(lp_path path)
{
    for (size_t i = 0; i < path.n; i++) {
        unsigned s = lp_path_said(path, i);
        if (s == LP_SAID_METADATA || s == LP_SAID_HOLDS || s == LP_SAID_DEPENDENCE)
            return true;
    }
    return false;
}

static bool highway_is_concept_not_bank(const lp_highway *hw, const lp_id *id)
{
    if (!hw || !id || !lp_highway_contains(hw, id)) return false;
    int32_t slot = -1;
    if (lp_highway_bank_of(hw, id, &slot) != NULL) return false;
    const lp_list *lang_list = lp_highway_list(hw, "language");
    if (lang_list && lp_highway_slot(hw, lang_list, id) >= 0) return false;
    return true;
}

typedef struct {
    const lp_highway *hw;
    lp_idmap *packaging;
    lp_idmap *feat_tuple;
} TargetClassifyCtx;

static void classify_target_visit(const lp_id *id, Datum path, Datum mask, void *context)
{
    TargetClassifyCtx *ctx = (TargetClassifyCtx *)context;
    if (!path) return;
    ScopedGeo g = geo_of(path);
    if (ctx->packaging && lp_pg_path_is_packaging(g.p)) {
        lp_idmap_put(ctx->packaging, id, NULL);
    }
    if (ctx->feat_tuple && mask) {
        lp_mask m0 = lp_pg_phys_mask_w0(mask);
        if ((m0 & lp_pg_kind_mask(LP_KIND_TUPLE)) != 0) {
            bool has_concept = false;
            for (size_t i = 0; i < g.p.n && !has_concept; i++) {
                lp_id cid = lp_path_id(g.p, i);
                if (highway_is_concept_not_bank(ctx->hw, &cid)) has_concept = true;
            }
            if (!has_concept) lp_idmap_put(ctx->feat_tuple, id, NULL);
        }
    }
    geo_free(&g);
}

void lp_pg_classify_claim_targets(const lp_highway *hw, const lp_id *ids, size_t count,
                                  lp_idmap *packaging_out, lp_idmap *feat_tuple_out)
{
    if (!ids || !count || (!packaging_out && !feat_tuple_out)) return;
    TargetClassifyCtx ctx = { .hw = hw, .packaging = packaging_out, .feat_tuple = feat_tuple_out };
    lp_pg_lookup_paths(ids, count, feat_tuple_out != NULL, classify_target_visit, &ctx);
}

bool lp_pg_is_structural_claim(PgRoutes *r, const lp_highway *hw,
                               const lp_claim_parts *c, lp_mask mask, lp_path path)
{
    if (!c || lp_pg_path_is_packaging(path)) return true;
    int32_t slot = -1;
    if (c->arity == 2) {
        if (path.n > 0 && lp_path_said(path, path.n - 1) == LP_SAID_TUPLE) return true;
        if (hw && lp_highway_bank_of(hw, &c->obj, &slot) != NULL) return true;
        if (r && lp_pg_local_step(r, c, mask, path, true)) return true;
        return false;
    }
    if (c->arity >= 3 && c->has_relation) {
        if (hw && lp_highway_bank_of(hw, &c->rel, &slot) != NULL) return true;
        if (r) {
            if (selected(r, r->refused, &c->rel) ||
                selected(r, r->internal, &c->rel) ||
                lp_pg_internal_head(r, &c->rel))
                return true;
        }
    }
    return false;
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

int32 lp_pg_rivalry_slot_mode(const PgRoutes *r, const lp_highway *hw,
                              const lp_claim_parts *c)
{
    if (!c || c->arity != 3 || !c->has_relation || lp_id_eq(&c->subj, &c->obj))
        return LP_RIVALRY_NONE;
    if (r && r->riv_excl && selected(r, r->riv_excl, &c->rel))
        return LP_RIVALRY_EXCLUSIVE;
    if (r && r->riv_prom && selected(r, r->riv_prom, &c->rel))
        return LP_RIVALRY_PROMINENCE;
    if (hw) {
        const lp_list *lang_list = lp_highway_list(hw, "language");
        if (lang_list && lp_highway_slot(hw, lang_list, &c->rel) >= 0)
            return LP_RIVALRY_PROMINENCE;
    }
    return LP_RIVALRY_NONE;
}

bool lp_pg_rivalry_slot_classify(const PgRoutes *r, const lp_highway *hw,
                                 const lp_claim_parts *c,
                                 int32 *mode_out, uint8 *key_out, uint32 *side_out,
                                 lp_id *probe_id_out, int16 *probe_endpoint_out)
{
    if (!c || c->arity != 3 || !c->has_relation || lp_id_eq(&c->subj, &c->obj))
        return false;

    if (r) {
        int cmp = memcmp(c->subj.b, c->obj.b, 16);
        const lp_id *lo = cmp < 0 ? &c->subj : &c->obj;
        const lp_id *hi = cmp < 0 ? &c->obj : &c->subj;
        uint32 side = 0;
        lp_id probe = c->subj;
        if (r->tax_ant && selected(r, r->tax_ant, &c->rel)) {
            side = 2u;
        } else if (r->tax_isa && selected(r, r->tax_isa, &c->rel)) {
            side = cmp < 0 ? 3u : 4u;
            probe = c->subj; /* specific child in [child, hypernym, parent] */
        } else if (r->tax_sub && selected(r, r->tax_sub, &c->rel)) {
            side = cmp < 0 ? 4u : 3u;
            probe = c->obj;  /* specific child in [parent, hyponym, child] */
        } else if (r->tax_eq && selected(r, r->tax_eq, &c->rel)) {
            side = 1u;
        }
        if (side != 0) {
            *mode_out = LP_RIVALRY_EXCLUSIVE;
            key_out[0] = 0xFFu;
            memcpy(key_out + 1, lo->b, 16);
            memcpy(key_out + 17, hi->b, 16);
            *side_out = side;
            if (probe_id_out) *probe_id_out = probe;
            if (probe_endpoint_out) *probe_endpoint_out = 3;
            return true;
        }
    }

    int32 smode = lp_pg_rivalry_slot_mode(r, hw, c);
    if (smode != LP_RIVALRY_NONE) {
        *mode_out = smode;
        key_out[0] = (uint8)smode;
        memcpy(key_out + 1, c->subj.b, 16);
        memcpy(key_out + 17, c->rel.b, 16);
        *side_out = 0u;
        if (probe_id_out) *probe_id_out = c->subj;
        if (probe_endpoint_out) *probe_endpoint_out = 1;
        return true;
    }
    return false;
}

double lp_pg_route_weight(const PgRoutes *r, const lp_id *rel)
{
    if (!r || !r->weights || !rel) return 1.0;
    const lp_pair *p = lp_perfcache_pair(r->cache, r->weights, rel, &r->image);
    if (!p) return 1.0;
    uint32 bp = (uint32)p->c.b[0] | ((uint32)p->c.b[1] << 8) |
                ((uint32)p->c.b[2] << 16) | ((uint32)p->c.b[3] << 24);
    if (bp > 10000u) bp = 10000u;
    return (double)bp / 10000.0;
}

double lp_pg_claim_priority_weight(const PgRoutes *r, const lp_highway *hw,
                                   const lp_claim_parts *c)
{
    if (!c) return 1.0;
    double wr = (c->has_relation && c->arity >= 3) ? lp_pg_route_weight(r, &c->rel) : 1.0;
    if (!hw) return wr;
    int32 ss = lp_highway_id_stratum(hw, &c->subj);
    int32 so = lp_highway_id_stratum(hw, &c->obj);
    double ws = lp_highway_stratum_weight(ss);
    double wo = lp_highway_stratum_weight(so);
    double endpoint_factor = 0.5 * (ws + wo);
    double norm = endpoint_factor / 0.85;
    if (norm > 1.0) norm = 0.92 + 0.08 * ((endpoint_factor - 0.85) / 0.15);
    double out = wr * norm;
    return out > 1.0 ? 1.0 : (out < 0.0 ? 0.0 : out);
}
