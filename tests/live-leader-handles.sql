\set ON_ERROR_STOP on
-- Baseline and binary-reader checks use the same populated snapshot.
-- No provisional functions, staging tables or test witnesses are installed.
BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY;
SET LOCAL statement_timeout='8s';
SELECT current_database(),extversion,probin FROM pg_extension e,pg_proc p
 WHERE e.extname='laplace' AND p.oid='laplace_highway_ready()'::regprocedure;
SELECT to_regprocedure('laplace_leaderboard(blake3[],mask256,smallint,bigint,integer,integer,boolean)')
       IS NOT NULL AS binary_reader \gset
SELECT laplace_text_id('meronym') sparse \gset
WITH candidates AS MATERIALIZED (
    SELECT entity,tier,laplace_parts(path) parts FROM physicality
    WHERE laplace_mask256_has(mask,0::smallint) AND laplace_path_length(path)>=3
      AND laplace_claim_predicate(path)=:'sparse'::blake3
), visible AS (
    SELECT c.*,s.matches,laplace_confidence(s.rating,s.deviation,2::float8) confidence
    FROM candidates c JOIN laplace_standings(ARRAY(SELECT entity FROM candidates)) s
        ON s.claim=c.entity AND s.matches>0
)
SELECT array_agg(ROW(entity,parts[2],parts[1],parts[cardinality(parts)],tier,matches)::text
                 ORDER BY confidence DESC,matches DESC,entity) AS small,
       count(*) AS nsmall FROM visible \gset
-- Only use a ranked prefix to derive a *complete* page when the twentieth
-- qualifying row was reached, in exact consensus_standing order.
WITH ranking AS MATERIALIZED (
    SELECT claim,laplace_confidence(rating,deviation,2::float8) confidence,matches
    FROM consensus WHERE matches>0
    ORDER BY laplace_confidence(rating,deviation,2::float8) DESC,matches DESC,claim LIMIT 256
), paths AS MATERIALIZED (
    SELECT p.entity,p.tier,laplace_parts(p.path) parts,
           laplace_claim_predicate(p.path) pred,s.confidence,s.matches
    FROM laplace_physicalities(ARRAY(SELECT claim FROM ranking)) p JOIN ranking s ON s.claim=p.entity
    WHERE laplace_mask256_has(p.mask::mask256,0::smallint)
), winner AS (
    SELECT pred,tier FROM paths WHERE pred IS NOT NULL GROUP BY pred,tier
    HAVING count(*)>=20 ORDER BY count(*) DESC,pred,tier LIMIT 1
)
SELECT w.pred dense,w.tier high,
       (array_agg(ROW(p.entity,p.pred,p.parts[1],p.parts[cardinality(p.parts)],p.tier,p.matches)::text
        ORDER BY p.confidence DESC,p.matches DESC,p.entity))[1:20] AS large
FROM winner w JOIN paths p ON w.pred=p.pred AND w.tier=p.tier GROUP BY w.pred,w.tier \gset
SELECT :nsmall BETWEEN 2 AND 20 AND cardinality(:'large'::text[])=20 AS populated,
       md5(:'small') small_digest,md5(:'large') large_digest \gset
\echo sparse :sparse eligible :nsmall digest :small_digest dense :dense tier :high digest :large_digest
\if :populated
\else
DO $$ BEGIN RAISE EXCEPTION 'Missing sparse or ranked standing inputs'; END $$;
\endif
\if :binary_reader
WITH sparse AS (
    SELECT * FROM laplace_leaderboard(ARRAY[:'sparse'::blake3,:'sparse'::blake3],NULL,NULL,1,20,0,false)
    WITH ORDINALITY
), page AS (
    SELECT * FROM laplace_leaderboard(ARRAY[:'dense'::blake3],1::bigint::mask256,
                                      :high::smallint,1,7,13,false) WITH ORDINALITY
), checks AS (
    SELECT (SELECT array_agg(ROW(claim_id,predicate_id,subject_id,object_id,tier,matches)::text
                              ORDER BY ordinality) FROM sparse)=:'small'::text[] AS exact,
           (SELECT array_agg(ROW(claim_id,predicate_id,subject_id,object_id,tier,matches)::text
                              ORDER BY ordinality) FROM page)=(:'large'::text[])[14:20] AS paged,
           NOT EXISTS(SELECT FROM laplace_leaderboard('{}'::blake3[],NULL,NULL,1,20,0,false)) AS empty,
           NOT EXISTS(SELECT FROM laplace_leaderboard(ARRAY[:'sparse'::blake3],NULL,NULL,
                                                       1,20,:nsmall,true)) AS exhausted
)
SELECT coalesce(exact AND paged AND empty AND exhausted,false) AS identical FROM checks \gset
\if :identical
\echo binary claim, predicate, subject, object, tier, matches and offset agree
\else
DO $$ BEGIN RAISE EXCEPTION 'Binary leaderboard disagrees with visible paths'; END $$;
\endif
\else
\if :{?baseline}
\echo baseline only
\else
DO $$ BEGIN RAISE EXCEPTION 'Missing binary leaderboard overload'; END $$;
\endif
\endif
ROLLBACK;
