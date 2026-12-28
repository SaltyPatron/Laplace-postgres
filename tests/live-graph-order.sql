-- Supply a populated subject with several destinations, e.g. -v subject=i46242.
-- Audit graph order against complete, independently grouped claim rows.
\set ON_ERROR_STOP on
BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY;
SET LOCAL statement_timeout='30s';
WITH seed AS (
    SELECT laplace_id(:'subject') id
), claims AS MATERIALIZED (
    SELECT id,entity,laplace_parts(path) p,rating,deviation
    FROM seed CROSS JOIN LATERAL laplace_claims_each(ARRAY[id],NULL,
        ARRAY[laplace_bank_bit('kind','claim')]::smallint[],'{}')
), targets AS (
    SELECT *, CASE WHEN cardinality(p)>3 THEN entity
                   WHEN p[1]=id THEN p[cardinality(p)]
                   WHEN p[cardinality(p)]=id THEN p[1] END target
    FROM claims
), valid AS MATERIALIZED (
    SELECT *,row_number() OVER(ORDER BY entity) n FROM targets WHERE target<>id
), freq AS MATERIALIZED (
    SELECT * FROM laplace_posting_stats(ARRAY(SELECT target FROM valid ORDER BY n),false,true)
), scored AS (
    SELECT target,entity,-ln(laplace_confidence(rating,deviation,2))
        +ln(df::float8+2)/ln(2::float8) cost
    FROM valid JOIN freq ON freq.ord=n
), best AS (
    SELECT DISTINCT ON (target) target,entity,cost FROM scored ORDER BY target,cost,entity
), expected AS (
    SELECT blake3_send(target) obj,row_number() OVER (ORDER BY cost,entity) ord
    FROM best ORDER BY cost,entity LIMIT 3
), actual AS (
    SELECT object_id obj,ordinality ord
    FROM seed CROSS JOIN LATERAL laplace_entity_web(blake3_send(id),1,3,4) WITH ORDINALITY
)
SELECT (SELECT count(*) FROM claims) AS claims, (SELECT count(*) FROM best) AS destinations,
       count(*)=3 AND bool_and(expected.obj IS NOT DISTINCT FROM actual.obj) AS matched
FROM expected FULL JOIN actual USING(ord) \gset
\echo :claims claims, :destinations destinations, top three match = :matched
\if :matched
\else
    DO $$ BEGIN RAISE EXCEPTION 'eligible graph order mismatch or insufficient live destinations'; END $$;
\endif
ROLLBACK;
