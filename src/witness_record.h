#ifndef LAPLACE_PG_WITNESS_RECORD_H
#define LAPLACE_PG_WITNESS_RECORD_H

#include "geo.h"

/* Only the metadata occurrence on a registered trunk names a source.
 * A witness may also be a bare file or claim, addressed by its ID. */
static inline bool lp_pg_witness_record(lp_path path, lp_id *record)
{
    if (path.n < 2 || lp_path_said(path, 0) != LP_SAID_METADATA) return false;
    *record = lp_path_id(path, 0);
    return true;
}

#endif
