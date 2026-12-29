\set ON_ERROR_STOP on
BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY;
SET LOCAL statement_timeout='8s';
SELECT current_database(),p.probin,e.extversion FROM pg_proc p JOIN pg_extension e
 ON e.extname='laplace' WHERE p.oid='laplace_highway_ready()'::regprocedure;
SELECT ARRAY[laplace_text_id('Sherlock'),laplace_text_id('Holmes')] seeds \gset
WITH all_parents AS MATERIALIZED (
  SELECT entity,hops,tier,ordinality, row_number() OVER(ORDER BY hops,entity) expected
  FROM laplace_above(:'seeds',2,9223372036854775807) WITH ORDINALITY
), page AS MATERIALIZED (
  SELECT * FROM laplace_above(:'seeds',2,32) WITH ORDINALITY
)
SELECT count(*) all_rows, count(*) FILTER (WHERE hops=2) second_hop,
       count(*)>32 AND bool_or(hops=2) AND bool_and(ordinality=expected) ordered,
       (SELECT count(*)=32 AND bool_and(a.entity=p.entity AND a.hops=p.hops
         AND a.tier IS NOT DISTINCT FROM p.tier) FROM page p JOIN all_parents a ON p.ordinality=a.expected) prefix
FROM all_parents \gset
\echo paths :all_rows second-hop :second_hop ordered :ordered prefix :prefix
ROLLBACK;
\if :ordered
\else
DO $$ BEGIN RAISE EXCEPTION 'Above omitted a hop or returned unordered parents'; END $$;
\endif
\if :prefix
\else
DO $$ BEGIN RAISE EXCEPTION 'Above limit changed the canonical prefix'; END $$;
\endif
