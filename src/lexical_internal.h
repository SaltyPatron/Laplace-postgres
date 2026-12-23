#ifndef LAPLACE_LEXICAL_INTERNAL_H
#define LAPLACE_LEXICAL_INTERNAL_H
#include "pg_core.h"
#include "geo.h"
#include "read_ops_internal.h"
#include "catalog/pg_type.h"
#include "utils/builtins.h"
#include <math.h>
#include <string.h>

static inline double lex_confidence(double rating, double deviation)
{
    lp_rating r = { rating, deviation, 0.06 };
    return lp_confidence(&r, 2.0);
}

static inline Datum lex_id_bytea(const lp_id *id)
{
    return PointerGetDatum(bytes_datum(id->b, sizeof(lp_id)));
}

typedef struct {
    lp_id bridge_id;
    lp_id via_claim;
    double confidence;
    int64 matches;
} BridgeAnchor;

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

typedef struct {
    RfPrefLang language;
    lp_idmap *descriptions, *lexical;
    lp_id language_id;
    bool has_language;
} LexScope;

void lp_pg_lex_parse_bytea_id(bytea *b, const char *fn_name, const char *arg_name, lp_id *out);
lp_id *lp_pg_lex_parse_relation_names(ArrayType *arr, const char *fn_name, const char *arg_name, int *out_n);
text *lp_pg_lex_label_text_or_hex(lp_idmap *label_map, const lp_id *id);
int lp_pg_lex_utf8_trunc(const char *s, int len, int32 max_bytes);
void lp_pg_lex_bridges(LexBatch *batch, bool include_binary, LexScope *scope);
void lp_pg_lex_discover_sense_bridges(const lp_id *term, bool include_binary, lp_idmap *bridges);

#endif
