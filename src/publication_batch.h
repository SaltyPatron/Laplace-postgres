#ifndef LP_PG_PUBLICATION_BATCH_H
#define LP_PG_PUBLICATION_BATCH_H

#include "executor/tuptable.h"

/* Each argument contains zero or more complete binary COPY rows without
 * stream framing. The receiver chooses the column types, never the client. */
typedef struct LpBatchReader LpBatchReader;
typedef struct {
    int64 entities, paths, updated, admitted, standings;
} LpBatchResult;

LpBatchReader *lp_batch_open(bytea *payload, int n, const Oid *types);
TupleTableSlot *lp_batch_slot(LpBatchReader *reader);
bool lp_batch_next(LpBatchReader *reader);
void lp_batch_close(LpBatchReader *reader);
void lp_batch_merge(bytea *entities, bytea *paths, LpBatchResult *result);
void lp_batch_witnesses(bytea *witnesses);
void lp_batch_testimony(bytea *observations, LpBatchResult *result);

#endif
