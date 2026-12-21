\set ON_ERROR_STOP 1
-- Compare two nine-argument laplace_claims_each bindings on a populated
-- substrate in a single snapshot. The caller supplies :before_fn, :after_fn,
-- :test_ids (blake3[] text), :side (0/1/2/3) and :fan (NULL or requested width).
-- Use 0 to exercise ordinary membership as a control. For side 3 the SQL
-- operator ranks each direction independently before merging duplicate hits.
-- Output columns are origins, side, fan, original rows, candidate rows, differences.
-- Include ordinality so an exchange of equally rated rows is visible too.
WITH original AS MATERIALIZED (
    SELECT ordinality, i, entity, ST_AsEWKB(path) AS path, float8send(rating) AS rating,
           float8send(deviation) AS deviation, float8send(volatility) AS volatility, matches
    FROM :before_fn(:'test_ids'::blake3[], :fan::bigint, ARRAY[0]::smallint[],
        '{}'::blake3[], :side::smallint, NULL::blake3[], 0::bigint, NULL::blake3[], NULL::blake3[])
        WITH ORDINALITY
), candidate AS MATERIALIZED (
    SELECT ordinality, i, entity, ST_AsEWKB(path) AS path, float8send(rating) AS rating,
           float8send(deviation) AS deviation, float8send(volatility) AS volatility, matches
    FROM :after_fn(:'test_ids'::blake3[], :fan::bigint, ARRAY[0]::smallint[],
        '{}'::blake3[], :side::smallint, NULL::blake3[], 0::bigint, NULL::blake3[], NULL::blake3[])
        WITH ORDINALITY
), differences AS (
    (TABLE original EXCEPT ALL TABLE candidate)
    UNION ALL
    (TABLE candidate EXCEPT ALL TABLE original)
)
SELECT cardinality(:'test_ids'::blake3[]) AS origins, :side AS side, :fan AS fan,
       (SELECT count(*) FROM original) AS before_rows,
       (SELECT count(*) FROM candidate) AS after_rows, count(*) AS differences,
       count(*) = 0 AS identical
FROM differences
\gset parity_
\echo :parity_origins :parity_side :fan :parity_before_rows :parity_after_rows :parity_differences
\if :parity_identical
\else
    DO $check$ BEGIN RAISE EXCEPTION 'Ordered endpoint rows differ'; END $check$;
\endif
