/* GIN over the 64-bit carrier mask (fixed 8-byte bigint) and highway bank bit/slot bindings.
 * Bit position i (0..63) corresponds directly to Native's uint64 bit i (1ULL << i). */
#include "pg_core.h"
#include "access/gin.h"
#include "access/htup_details.h"
#include "access/stratnum.h"
#include "catalog/pg_type.h"
#include "nodes/pg_list.h"
#include "utils/builtins.h"
#include "utils/lsyscache.h"
#include "utils/selfuncs.h"
#include <math.h>

#define LP_STRAT_HASBIT  1        /* mask ? int2 */
#define LP_STRAT_HASALL  2        /* mask ?& int2[] */
#define LP_STRAT_HASANY  3        /* mask ?| int2[] */

static GinTernaryValue tri_all(const GinTernaryValue *check, int32 n){ GinTernaryValue r = GIN_TRUE; for (int i = 0; i < n; i++) { if (check[i] == GIN_FALSE) return GIN_FALSE; if (check[i] == GIN_MAYBE) r = GIN_MAYBE; } return r; }
static GinTernaryValue tri_any(const GinTernaryValue *check, int32 n){ GinTernaryValue r = GIN_FALSE; for (int i = 0; i < n; i++) { if (check[i] == GIN_TRUE) return GIN_TRUE; if (check[i] == GIN_MAYBE) r = GIN_MAYBE; } return r; }
static bool bool_all(const bool *check, int32 n){ for (int i = 0; i < n; i++) if (!check[i]) return false; return true; }
static bool bool_any(const bool *check, int32 n){ for (int i = 0; i < n; i++) if (check[i]) return true; return false; }

static const lp_bank *mask_bank(text *name){
    char *bank = text_to_cstring(name); const lp_bank *descriptor = lp_highway_bank(lp_pg_highway(), bank);
    if (!descriptor) ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE), errmsg("laplace: no bank \"%s\" (manifest/banks.tsv)", bank)));
    return descriptor;
}
static int64 mask_slot(const lp_bank *bank, text *value){
    if (!VARSIZE_ANY_EXHDR(value)) return -1;
    lp_ref ref = trunk_of(value, NULL, 0, NULL);
    return lp_highway_slot(lp_pg_highway(), bank->list, &ref.id);
}

lp_mask lp_pg_kind_mask(const char *role){
    const lp_bank *kind=mask_bank(cstring_to_text("kind"));
    int64 slot=mask_slot(kind,cstring_to_text(role));lp_mask mask=0;
    if(slot>=0)lp_mask_put(&mask,kind,(uint32)slot);return mask;
}

/* Frozen names are execution bindings, not per-row text to decompose. Keep
 * one binding per expression and compare the actual arguments so prepared
 * executions and row-varying names cannot reuse another argument's slot. */
typedef struct {
    const lp_bank *bank;
    char *bank_name, *value_name;
    size_t bank_bytes, value_bytes;
    int64 slot;
    bool has_value;
} MaskBinding;
static MaskBinding *mask_binding(FunctionCallInfo fcinfo, int bank_arg, int value_arg){
    MaskBinding *binding=fcinfo->flinfo->fn_extra;
    if(!binding){
        binding=MemoryContextAllocZero(fcinfo->flinfo->fn_mcxt,sizeof *binding);
        fcinfo->flinfo->fn_extra=binding;
    }
    text *name=PG_GETARG_TEXT_PP(bank_arg); size_t bytes=VARSIZE_ANY_EXHDR(name);
    if(!binding->bank || binding->bank_bytes!=bytes || memcmp(binding->bank_name,VARDATA_ANY(name),bytes)){
        const lp_bank *bank=mask_bank(name);
        char *saved=MemoryContextAlloc(fcinfo->flinfo->fn_mcxt,Max(bytes,(size_t)1));
        memcpy(saved,VARDATA_ANY(name),bytes);
        if(binding->bank_name)pfree(binding->bank_name);
        binding->bank_name=saved;binding->bank_bytes=bytes;
        binding->bank=bank;binding->has_value=false;
    }
    if(value_arg>=0){
        text *value=PG_GETARG_TEXT_PP(value_arg); bytes=VARSIZE_ANY_EXHDR(value);
        if(!binding->has_value || binding->value_bytes!=bytes || memcmp(binding->value_name,VARDATA_ANY(value),bytes)){
            int64 slot=mask_slot(binding->bank,value);
            char *saved=MemoryContextAlloc(fcinfo->flinfo->fn_mcxt,Max(bytes,(size_t)1));
            memcpy(saved,VARDATA_ANY(value),bytes);
            if(binding->value_name)pfree(binding->value_name);
            binding->value_name=saved;binding->value_bytes=bytes;
            binding->slot=slot;binding->has_value=true;
        }
    }
    return binding;
}

PG_FUNCTION_INFO_V1(laplace_mask_slot);
Datum laplace_mask_slot(PG_FUNCTION_ARGS){
    MaskBinding *binding=mask_binding(fcinfo,0,1); lp_mask value = 0;
    if (binding->slot < 0 || !lp_mask_put(&value, binding->bank, (uint32)binding->slot)) PG_RETURN_NULL();
    PG_RETURN_INT64((int64)value);
}
PG_FUNCTION_INFO_V1(laplace_mask_field);
Datum laplace_mask_field(PG_FUNCTION_ARGS){ PG_RETURN_INT64((int64)lp_mask_field(mask_binding(fcinfo,0,-1)->bank)); }
PG_FUNCTION_INFO_V1(laplace_mask_value);
Datum laplace_mask_value(PG_FUNCTION_ARGS){
    PG_RETURN_INT16((int16)lp_mask_get((lp_mask)PG_GETARG_INT64(0), mask_binding(fcinfo,1,-1)->bank));
}
PG_FUNCTION_INFO_V1(laplace_mask_has_value);
Datum laplace_mask_has_value(PG_FUNCTION_ARGS){
    lp_mask value = (lp_mask)PG_GETARG_INT64(0);
    MaskBinding *binding=mask_binding(fcinfo,1,2);
    PG_RETURN_BOOL(binding->slot >= 0 && lp_mask_has(value, binding->bank, (uint32)binding->slot));
}
PG_FUNCTION_INFO_V1(laplace_mask_valid);
Datum laplace_mask_valid(PG_FUNCTION_ARGS){
    lp_mask value = (lp_mask)PG_GETARG_INT64(0), merged;
    PG_RETURN_BOOL(lp_mask_merge(lp_pg_highway(), value, 0, &merged));
}
PG_FUNCTION_INFO_V1(laplace_mask_merge);
Datum laplace_mask_merge(PG_FUNCTION_ARGS){
    lp_mask a = (lp_mask)PG_GETARG_INT64(0), b = (lp_mask)PG_GETARG_INT64(1), merged;
    if (!lp_mask_merge(lp_pg_highway(), a, b, &merged))
        ereport(ERROR, (errcode(ERRCODE_DATA_EXCEPTION), errmsg("laplace: conflicting enum values or reserved bits in carrier mask merge")));
    PG_RETURN_INT64((int64)merged);
}
PG_FUNCTION_INFO_V1(laplace_mask_extract_value);
Datum laplace_mask_extract_value(PG_FUNCTION_ARGS){
    uint64 m = (uint64)PG_GETARG_INT64(0); int32 *n = (int32 *)PG_GETARG_POINTER(1);
    Datum *k = palloc(sizeof(Datum) * (m ? LP_MASK_BITS : 1)); int c = 0;
    while (m) {
        int bit = __builtin_ctzll(m);
        k[c++] = Int16GetDatum((int16)bit);
        m &= m - 1u;
    }
    *n = c; PG_RETURN_POINTER(k);
}
PG_FUNCTION_INFO_V1(laplace_mask_extract_query);
Datum laplace_mask_extract_query(PG_FUNCTION_ARGS){
    int32 *n = (int32 *)PG_GETARG_POINTER(1); StrategyNumber st = PG_GETARG_UINT16(2); int32 *mode = (int32 *)PG_GETARG_POINTER(6);
    if (st == LP_STRAT_HASBIT) { Datum *k = palloc(sizeof(Datum)); k[0] = Int16GetDatum(PG_GETARG_INT16(0)); *n = 1; PG_RETURN_POINTER(k); }
    ArrayType *a = PG_GETARG_ARRAYTYPE_P(0); Datum *v; bool *nulls; int c; deconstruct_array(a, INT2OID, 2, true, TYPALIGN_SHORT, &v, &nulls, &c);
    for (int i = 0; i < c; i++) if (nulls[i]) ereport(ERROR, (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED), errmsg("laplace: mask bit arrays cannot contain nulls")));
    *n = c; if (c == 0) *mode = st == LP_STRAT_HASALL ? GIN_SEARCH_MODE_ALL : GIN_SEARCH_MODE_DEFAULT;
    PG_RETURN_POINTER(v);
}
PG_FUNCTION_INFO_V1(laplace_mask_consistent);
Datum laplace_mask_consistent(PG_FUNCTION_ARGS){
    bool *check = (bool *)PG_GETARG_POINTER(0); StrategyNumber st = PG_GETARG_UINT16(1); int32 n = PG_GETARG_INT32(3);
    *(bool *)PG_GETARG_POINTER(5) = false;
    PG_RETURN_BOOL(st == LP_STRAT_HASANY ? bool_any(check, n) : bool_all(check, n));
}
PG_FUNCTION_INFO_V1(laplace_mask_triconsistent);
Datum laplace_mask_triconsistent(PG_FUNCTION_ARGS){
    const GinTernaryValue *check = (const GinTernaryValue *)PG_GETARG_POINTER(0); StrategyNumber st = PG_GETARG_UINT16(1); int32 n = PG_GETARG_INT32(3);
    PG_RETURN_GIN_TERNARY_VALUE(st == LP_STRAT_HASANY ? tri_any(check, n) : tri_all(check, n));
}
static inline bool mask_bit(uint64 m, int16 i){ return i >= 0 && i < LP_MASK_BITS && ((m >> i) & 1u) != 0; }
PG_FUNCTION_INFO_V1(laplace_mask_has);
Datum laplace_mask_has(PG_FUNCTION_ARGS){ PG_RETURN_BOOL(mask_bit((uint64)PG_GETARG_INT64(0), PG_GETARG_INT16(1))); }
static bool mask_has_array(uint64 m, ArrayType *a, bool all){
    Datum *v; bool *nulls; int c; deconstruct_array(a, INT2OID, 2, true, TYPALIGN_SHORT, &v, &nulls, &c);
    for (int i = 0; i < c; i++) if (nulls[i]) ereport(ERROR, (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED), errmsg("laplace: mask bit arrays cannot contain nulls")));
    for (int i = 0; i < c; i++) {
        bool has = mask_bit(m, DatumGetInt16(v[i])); if (all && !has) return false; if (!all && has) return true;
    }
    return all;
}
PG_FUNCTION_INFO_V1(laplace_mask_has_all);
Datum laplace_mask_has_all(PG_FUNCTION_ARGS){ PG_RETURN_BOOL(mask_has_array((uint64)PG_GETARG_INT64(0), PG_GETARG_ARRAYTYPE_P(1), true)); }
PG_FUNCTION_INFO_V1(laplace_mask_has_any);
Datum laplace_mask_has_any(PG_FUNCTION_ARGS){ PG_RETURN_BOOL(mask_has_array((uint64)PG_GETARG_INT64(0), PG_GETARG_ARRAYTYPE_P(1), false)); }
/* Only flag banks have single bits. Enum callers use laplace_mask_slot and compare the entire field. */
PG_FUNCTION_INFO_V1(laplace_bank_bit);
Datum laplace_bank_bit(PG_FUNCTION_ARGS){
    const lp_bank *bank = mask_bank(PG_GETARG_TEXT_PP(0));
    if (!bank->flags) ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE), errmsg("laplace: enum banks use laplace_mask_slot, not a single bit")));
    int64 slot = mask_slot(bank, PG_GETARG_TEXT_PP(1));
    PG_RETURN_INT16(slot >= 0 && slot < bank->width ? (int16)(bank->offset + slot) : -1);
}
/* The bank a type is a value of, and its bit there, by the type's ID; no row when it is a value of no bank. */
PG_FUNCTION_INFO_V1(laplace_bank_of);
Datum laplace_bank_of(PG_FUNCTION_ARGS){
    int32_t bit; const lp_bank *b = lp_highway_bank_of(lp_pg_highway(), (const lp_id *)PG_GETARG_POINTER(0), &bit);
    TupleDesc td; if (get_call_result_type(fcinfo, NULL, &td) != TYPEFUNC_COMPOSITE) ereport(ERROR, (errmsg("laplace_bank_of: a record is returned")));
    if (!b) PG_RETURN_NULL();
    Datum v[4] = { CStringGetTextDatum(b->name), CStringGetTextDatum(b->group), CStringGetTextDatum(b->carrier), Int16GetDatum((int16)bit) }; bool nl[4] = { 0 };
    PG_RETURN_DATUM(HeapTupleGetDatum(heap_form_tuple(BlessTupleDesc(td), v, nl)));
}

static int mask_sel_array_len(Node *other, bool *is_null_const)
{
    *is_null_const = false;
    if (!other) return 2;
    if (IsA(other, Const)) {
        Const *c = (Const *)other;
        if (c->constisnull) { *is_null_const = true; return 0; }
        if (!c->constbyval && get_element_type(c->consttype) != InvalidOid) {
            ArrayType *a = DatumGetArrayTypeP(c->constvalue);
            int n = ArrayGetNItems(ARR_NDIM(a), ARR_DIMS(a));
            return (n >= 0 && n <= 1000) ? n : 2;
        }
        return 1;
    }
    if (IsA(other, ArrayExpr)) {
        int n = list_length(((ArrayExpr *)other)->elements);
        return (n >= 0 && n <= 1000) ? n : 2;
    }
    return 2;
}

static inline float8 clamp_mask_sel(float8 v, float8 lo, float8 hi)
{
    if (v < lo) v = lo;
    if (v > hi) v = hi;
    CLAMP_PROBABILITY(v);
    return v;
}

PG_FUNCTION_INFO_V1(laplace_mask_sel);
Datum laplace_mask_sel(PG_FUNCTION_ARGS)
{
    PlannerInfo *root = (PlannerInfo *)PG_GETARG_POINTER(0);
    Oid operatorid = PG_GETARG_OID(1);
    List *args = (List *)PG_GETARG_POINTER(2);
    int varRelid = PG_GETARG_INT32(3);

    VariableStatData vardata;
    Node *other = NULL;
    bool varonleft = true;
    bool has_var = get_restriction_variable(root, args, varRelid, &vardata, &other, &varonleft);
    bool is_null = false;
    int k = mask_sel_array_len(other, &is_null);
    if (has_var) ReleaseVariableStats(vardata);
    if (is_null) PG_RETURN_FLOAT8(0.0);

    char *opname = get_opname(operatorid);
    float8 sel = 0.02;
    if (opname) {
        if (strcmp(opname, "?") == 0) {
            sel = 0.02;
        } else if (strcmp(opname, "?&") == 0) {
            int kk = Min(Max(k, 1), 6);
            sel = clamp_mask_sel(pow(0.1, (double)kk) * 0.05, 5e-4, 0.02);
        } else if (strcmp(opname, "?|") == 0) {
            int kk = Max(k, 1);
            sel = clamp_mask_sel(0.02 * (double)kk, 0.005, 0.30);
        }
        pfree(opname);
    }
    PG_RETURN_FLOAT8(sel);
}

PG_FUNCTION_INFO_V1(laplace_mask_joinsel);
Datum laplace_mask_joinsel(PG_FUNCTION_ARGS)
{
    (void)fcinfo;
    PG_RETURN_FLOAT8(0.01);
}

/* ---------------------------------------------------------------- Fixed-width 256-bit inline mask256 (STORAGE = plain, 32 bytes) */
static int hex_nibble(char c){
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static lp_mask256 *mask256_alloc(const lp_mask256 *src){
    lp_mask256 *out = (lp_mask256 *)palloc(sizeof(lp_mask256));
    if (src) *out = *src;
    else lp_mask256_zero(out);
    return out;
}

PG_FUNCTION_INFO_V1(mask256_in);
Datum mask256_in(PG_FUNCTION_ARGS){
    const char *s = PG_GETARG_CSTRING(0);
    while (*s == ' ' || *s == '\t') s++;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) s += 2;
    size_t len = strlen(s);
    while (len > 0 && (s[len - 1] == ' ' || s[len - 1] == '\t')) len--;
    if (len == 0 || len > 64)
        ereport(ERROR, (errcode(ERRCODE_INVALID_TEXT_REPRESENTATION),
                        errmsg("invalid input syntax for type mask256: \"%s\"", PG_GETARG_CSTRING(0))));
    lp_mask256 *m = mask256_alloc(NULL);
    for (size_t i = 0; i < len; i++) {
        int nib = hex_nibble(s[len - 1 - i]);
        if (nib < 0)
            ereport(ERROR, (errcode(ERRCODE_INVALID_TEXT_REPRESENTATION),
                            errmsg("invalid hex character in mask256: \"%s\"", PG_GETARG_CSTRING(0))));
        uint32 bit = (uint32)(i * 4u);
        m->w[bit >> 6] |= ((uint64)nib) << (bit & 63u);
    }
    PG_RETURN_POINTER(m);
}

PG_FUNCTION_INFO_V1(mask256_out);
Datum mask256_out(PG_FUNCTION_ARGS){
    const lp_mask256 *m = (const lp_mask256 *)PG_GETARG_POINTER(0);
    char *out = (char *)palloc(65);
    snprintf(out, 65, "%016llx%016llx%016llx%016llx",
             (unsigned long long)m->w[3], (unsigned long long)m->w[2],
             (unsigned long long)m->w[1], (unsigned long long)m->w[0]);
    PG_RETURN_CSTRING(out);
}

PG_FUNCTION_INFO_V1(mask256_recv);
Datum mask256_recv(PG_FUNCTION_ARGS){
    StringInfo buf = (StringInfo)PG_GETARG_POINTER(0);
    lp_mask256 *m = mask256_alloc(NULL);
    if (buf->len - buf->cursor != 32)
        ereport(ERROR, (errcode(ERRCODE_INVALID_BINARY_REPRESENTATION),
                        errmsg("mask256_recv: expected 32 bytes")));
    memcpy(m->w, buf->data + buf->cursor, 32);
    buf->cursor += 32;
    PG_RETURN_POINTER(m);
}

PG_FUNCTION_INFO_V1(mask256_send);
Datum mask256_send(PG_FUNCTION_ARGS){
    const lp_mask256 *m = (const lp_mask256 *)PG_GETARG_POINTER(0);
    bytea *b = bytes_datum((const uint8 *)m->w, 32);
    PG_RETURN_BYTEA_P(b);
}

PG_FUNCTION_INFO_V1(mask256_from_int8);
Datum mask256_from_int8(PG_FUNCTION_ARGS){
    lp_mask256 *m = mask256_alloc(NULL);
    lp_mask256_from64((lp_mask)PG_GETARG_INT64(0), m);
    PG_RETURN_POINTER(m);
}

PG_FUNCTION_INFO_V1(mask256_to_int8);
Datum mask256_to_int8(PG_FUNCTION_ARGS){
    const lp_mask256 *m = (const lp_mask256 *)PG_GETARG_POINTER(0);
    PG_RETURN_INT64((int64)m->w[0]);
}

PG_FUNCTION_INFO_V1(mask256_eq);
Datum mask256_eq(PG_FUNCTION_ARGS){
    const lp_mask256 *a = (const lp_mask256 *)PG_GETARG_POINTER(0);
    const lp_mask256 *b = (const lp_mask256 *)PG_GETARG_POINTER(1);
    PG_RETURN_BOOL(memcmp(a->w, b->w, 32) == 0);
}

PG_FUNCTION_INFO_V1(mask256_ne);
Datum mask256_ne(PG_FUNCTION_ARGS){
    const lp_mask256 *a = (const lp_mask256 *)PG_GETARG_POINTER(0);
    const lp_mask256 *b = (const lp_mask256 *)PG_GETARG_POINTER(1);
    PG_RETURN_BOOL(memcmp(a->w, b->w, 32) != 0);
}

PG_FUNCTION_INFO_V1(laplace_mask256_slot);
Datum laplace_mask256_slot(PG_FUNCTION_ARGS){
    MaskBinding *binding = mask_binding(fcinfo, 0, 1);
    lp_mask256 value; lp_mask256_zero(&value);
    if (binding->slot < 0 || !lp_mask256_put(&value, binding->bank, (uint32)binding->slot)) PG_RETURN_NULL();
    PG_RETURN_POINTER(mask256_alloc(&value));
}

PG_FUNCTION_INFO_V1(laplace_mask256_field);
Datum laplace_mask256_field(PG_FUNCTION_ARGS){
    const lp_bank *bank = mask_binding(fcinfo, 0, -1)->bank;
    lp_mask256 value; lp_mask256_zero(&value);
    uint32 w = lp_bank_word(bank);
    if (w < LP_MASK256_WORDS) value.w[w] = lp_bank_word_field(bank);
    PG_RETURN_POINTER(mask256_alloc(&value));
}

PG_FUNCTION_INFO_V1(laplace_mask256_value);
Datum laplace_mask256_value(PG_FUNCTION_ARGS){
    const lp_mask256 *m = (const lp_mask256 *)PG_GETARG_POINTER(0);
    PG_RETURN_INT16((int16)lp_mask256_get(m, mask_binding(fcinfo, 1, -1)->bank));
}

PG_FUNCTION_INFO_V1(laplace_mask256_has_value);
Datum laplace_mask256_has_value(PG_FUNCTION_ARGS){
    const lp_mask256 *m = (const lp_mask256 *)PG_GETARG_POINTER(0);
    MaskBinding *binding = mask_binding(fcinfo, 1, 2);
    PG_RETURN_BOOL(binding->slot >= 0 && lp_mask256_has(m, binding->bank, (uint32)binding->slot));
}

PG_FUNCTION_INFO_V1(laplace_mask256_valid);
Datum laplace_mask256_valid(PG_FUNCTION_ARGS){
    const lp_mask256 *m = (const lp_mask256 *)PG_GETARG_POINTER(0);
    lp_mask256 z, merged; lp_mask256_zero(&z);
    PG_RETURN_BOOL(lp_mask256_merge(lp_pg_highway(), m, &z, &merged));
}

PG_FUNCTION_INFO_V1(laplace_mask256_merge);
Datum laplace_mask256_merge(PG_FUNCTION_ARGS){
    const lp_mask256 *a = (const lp_mask256 *)PG_GETARG_POINTER(0);
    const lp_mask256 *b = (const lp_mask256 *)PG_GETARG_POINTER(1);
    lp_mask256 merged;
    if (!lp_mask256_merge(lp_pg_highway(), a, b, &merged))
        ereport(ERROR, (errcode(ERRCODE_DATA_EXCEPTION),
                        errmsg("laplace: conflicting enum values or reserved bits in mask256 merge")));
    PG_RETURN_POINTER(mask256_alloc(&merged));
}

PG_FUNCTION_INFO_V1(laplace_mask256_and);
Datum laplace_mask256_and(PG_FUNCTION_ARGS){
    const lp_mask256 *a = (const lp_mask256 *)PG_GETARG_POINTER(0);
    const lp_mask256 *b = (const lp_mask256 *)PG_GETARG_POINTER(1);
    lp_mask256 *out = mask256_alloc(NULL);
    for (int i = 0; i < LP_MASK256_WORDS; i++) out->w[i] = a->w[i] & b->w[i];
    PG_RETURN_POINTER(out);
}

PG_FUNCTION_INFO_V1(laplace_mask256_or);
Datum laplace_mask256_or(PG_FUNCTION_ARGS){
    const lp_mask256 *a = (const lp_mask256 *)PG_GETARG_POINTER(0);
    const lp_mask256 *b = (const lp_mask256 *)PG_GETARG_POINTER(1);
    lp_mask256 *out = mask256_alloc(NULL);
    for (int i = 0; i < LP_MASK256_WORDS; i++) out->w[i] = a->w[i] | b->w[i];
    PG_RETURN_POINTER(out);
}

PG_FUNCTION_INFO_V1(laplace_mask256_extract_value);
Datum laplace_mask256_extract_value(PG_FUNCTION_ARGS){
    const lp_mask256 *m = (const lp_mask256 *)PG_GETARG_POINTER(0);
    int32 *n = (int32 *)PG_GETARG_POINTER(1);
    int total = 0;
    for (int w = 0; w < LP_MASK256_WORDS; w++) total += __builtin_popcountll(m->w[w]);
    Datum *k = palloc(sizeof(Datum) * (total ? total : 1));
    int c = 0;
    for (int w = 0; w < LP_MASK256_WORDS; w++) {
        uint64 v = m->w[w];
        while (v) {
            int bit = __builtin_ctzll(v);
            k[c++] = Int16GetDatum((int16)(w * 64 + bit));
            v &= v - 1u;
        }
    }
    *n = c;
    PG_RETURN_POINTER(k);
}

PG_FUNCTION_INFO_V1(laplace_mask256_has);
Datum laplace_mask256_has(PG_FUNCTION_ARGS){
    const lp_mask256 *m = (const lp_mask256 *)PG_GETARG_POINTER(0);
    int16 bit = PG_GETARG_INT16(1);
    PG_RETURN_BOOL(bit >= 0 && lp_mask256_has_bit(m, (uint32)bit));
}

static bool mask256_has_array(const lp_mask256 *m, ArrayType *a, bool all){
    Datum *v; bool *nulls; int c;
    deconstruct_array(a, INT2OID, 2, true, TYPALIGN_SHORT, &v, &nulls, &c);
    for (int i = 0; i < c; i++)
        if (nulls[i]) ereport(ERROR, (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED), errmsg("laplace: mask bit arrays cannot contain nulls")));
    for (int i = 0; i < c; i++) {
        int16 bit = DatumGetInt16(v[i]);
        bool has = (bit >= 0 && lp_mask256_has_bit(m, (uint32)bit));
        if (all && !has) return false;
        if (!all && has) return true;
    }
    return all;
}

PG_FUNCTION_INFO_V1(laplace_mask256_has_all);
Datum laplace_mask256_has_all(PG_FUNCTION_ARGS){
    PG_RETURN_BOOL(mask256_has_array((const lp_mask256 *)PG_GETARG_POINTER(0), PG_GETARG_ARRAYTYPE_P(1), true));
}

PG_FUNCTION_INFO_V1(laplace_mask256_has_any);
Datum laplace_mask256_has_any(PG_FUNCTION_ARGS){
    PG_RETURN_BOOL(mask256_has_array((const lp_mask256 *)PG_GETARG_POINTER(0), PG_GETARG_ARRAYTYPE_P(1), false));
}
