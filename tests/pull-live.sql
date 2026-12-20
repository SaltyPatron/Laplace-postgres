-- psql -X -v ON_ERROR_STOP=1 -f tests/pull-live.sql
-- Use the session's pg_temp.laplace_pull if testing a private build,
-- otherwise compare the installed operator with the complete endpoint read.
-- The 256 claim sample controls only the scope of this diagnostic.
\if :{?candidate_schema}
\else
\set candidate_schema public
\endif
-- Sample by identity before inspecting costs. This is a reproducible slice,
-- not a population estimate. Each distinct sampled key contributes at most once.
WITH seeds AS MATERIALIZED (
 SELECT DISTINCT (laplace_vertex_ids(p.path))[1] AS s
 FROM (SELECT claim FROM consensus ORDER BY claim LIMIT 256) c
 CROSS JOIN LATERAL (SELECT path FROM physicality WHERE entity=c.claim
                     AND laplace_path_length(path)=3 OFFSET 0) p
), edges AS MATERIALIZED (
 SELECT s, c.entity, c.rating, c.deviation,
        peer
 FROM seeds CROSS JOIN LATERAL laplace_claims_each(ARRAY[s], NULL,
      ARRAY[laplace_bank_bit('kind','claim')]::smallint[], '{}', 3::smallint, NULL, 3) c
 -- vertex_ids yields DISTINCT INDEX KEYS, not an ordered path. Test both
 -- endpoints against the stored geometry, including compressed repetitions.
 CROSS JOIN LATERAL unnest(laplace_vertex_ids(c.path)) AS q(peer)
 WHERE (laplace_path_starts(c.path,s) AND laplace_path_ends(c.path,peer))
    OR (laplace_path_ends(c.path,s) AND laplace_path_starts(c.path,peer))
), best AS MATERIALIZED (
 SELECT s, count(distinct peer) AS degree,
        min(-ln(laplace_confidence(rating,deviation,2))+0.05) AS expected
 FROM edges WHERE peer<>s GROUP BY s
), answers AS MATERIALIZED (
 SELECT s, b.degree,b.expected, old.cost AS installed, revised.cost AS narrow, wide.cost AS broad,
        revised.id AS n_id, wide.id AS b_id
 FROM seeds LEFT JOIN best b USING(s)
 LEFT JOIN LATERAL (SELECT cost FROM public.laplace_pull(ARRAY[s],NULL,1,1,2)
                    WHERE hops=1 ORDER BY ordinal LIMIT 1) old ON true
 LEFT JOIN LATERAL (SELECT id,cost FROM :"candidate_schema".laplace_pull(ARRAY[s],NULL,1,1,2)
                    WHERE hops=1 ORDER BY ordinal LIMIT 1) revised ON true
 LEFT JOIN LATERAL (SELECT id,cost FROM :"candidate_schema".laplace_pull(ARRAY[s],NULL,1,64,2)
                    WHERE hops=1 ORDER BY ordinal LIMIT 1) wide ON true
)
SELECT (SELECT count(*) FROM seeds) AS seeds, count(expected) AS supported,
       count(*) FILTER(WHERE degree>1) AS branching, max(degree) AS max_degree,
       count(*) FILTER(WHERE installed IS NULL AND expected IS NOT NULL) AS missing,
       count(*) FILTER(WHERE installed-expected>1e-12) AS higher_cost,
       count(*) FILTER(WHERE expected-installed>1e-12) AS lower_cost,
       count(*) FILTER(WHERE (narrow IS NULL) <> (expected IS NULL) OR abs(narrow-expected)>1e-12) AS candidate_errors,
       count(*) FILTER(WHERE n_id IS DISTINCT FROM b_id OR narrow IS DISTINCT FROM broad) AS first_choice_differences
FROM answers;
