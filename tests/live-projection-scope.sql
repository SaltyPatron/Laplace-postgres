-- Populated read-only contract. The prefix and both board identities come from
-- an actual rated game. No game, registration or standing is inserted here.
\set ON_ERROR_STOP on
\timing on
BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY;
SET LOCAL statement_timeout='55s';
SELECT current_database(),e.extversion,p.probin FROM pg_extension e,pg_proc p
 WHERE e.extname='laplace' AND p.oid='laplace_highway_ready()'::regprocedure;
SELECT laplace_text_id('dog') AS seed, laplace_text_id('Chess960') AS tag \gset
WITH binary_page AS MATERIALIZED (
 SELECT blake3_send(peer_id),co_paths,salience,paths_examined,paths_total,radius_clipped,truncated,ordinality
 FROM laplace_cooccurrence_handles(:'seed',16,128) WITH ORDINALITY
), labelled AS MATERIALIZED (
 SELECT peer_id,co_paths,salience,paths_examined,paths_total,radius_clipped,truncated,ordinality
 FROM laplace_entity_cooccurrence_page(decode(:'seed','hex'),16,160,128) WITH ORDINALITY
), delta AS (
 (TABLE labelled EXCEPT ALL TABLE binary_page) UNION ALL (TABLE binary_page EXCEPT ALL TABLE labelled)
)
SELECT count(*)=16 AND min(paths_examined)=128 AND bool_and(truncated)
  AND NOT EXISTS(SELECT FROM delta) AS peer_ok FROM binary_page \gset
\if :peer_ok
\else
 DO $$ BEGIN RAISE EXCEPTION 'Ranked peer scope/order does not match the populated label projection'; END $$;
\endif
SELECT (laplace_parts(p.path))[2] AS p0, (laplace_parts(p.path))[3] AS p1
 FROM physicality p JOIN consensus c ON c.claim=p.entity
 WHERE p.path @> ARRAY[:'tag'::blake3] AND p.tier BETWEEN 4 AND 6
 AND laplace_mask256_has_all(p.mask,ARRAY[0]::smallint[]) AND c.matches>0
 AND (laplace_parts(p.path))[1]=:'tag'::blake3 AND (laplace_parts(p.path))[3] IS NOT NULL
 ORDER BY p.entity LIMIT 1 \gset
WITH actual AS MATERIALIZED (
 SELECT p.entity,(laplace_parts(p.path))[1] AS prefix,c.matches
 FROM physicality p JOIN consensus c ON c.claim=p.entity
 WHERE p.path @> ARRAY[:'p0'::blake3,:'p1'::blake3] AND p.tier BETWEEN 4 AND 6
 AND laplace_mask256_has_all(p.mask,ARRAY[0]::smallint[]) AND c.matches>0
 AND EXISTS(SELECT FROM unnest(laplace_parts(p.path)) WITH ORDINALITY u(id,n)
  WHERE u.id=:'p0'::blake3 AND (laplace_parts(p.path))[u.n+1]=:'p1'::blake3)
), included AS (
 SELECT * FROM laplace_chess_continuations(decode(:'p0','hex'),ARRAY[decode(:'p1','hex')],200000,'{}',:'tag')
), excluded AS (
 SELECT * FROM laplace_chess_continuations(decode(:'p0','hex'),ARRAY[decode(:'p1','hex')],200000,ARRAY[:'tag'::blake3],NULL)
), curves AS (
 SELECT * FROM laplace_chess_continuation_curves(decode(:'p0','hex'),ARRAY[decode(:'p1','hex')],200000,24,'{}',:'tag')
)
SELECT coalesce((SELECT games FROM included)=(SELECT sum(matches) FROM actual WHERE prefix=:'tag'),false)
 AND coalesce((SELECT games FROM excluded),0)=coalesce((SELECT sum(matches) FROM actual WHERE prefix<>:'tag'),0)
 AND coalesce((SELECT bool_and((laplace_parts(c.path))[1]=:'tag' AND s.games=c.games AND s.rating=c.rating
     AND s.deviation=c.deviation AND c.child_pos=decode(:'p1','hex') AND c.ordinal=1)
     FROM curves c CROSS JOIN included s),false) AS scope_ok,
 (SELECT games FROM included) AS games,(SELECT count(*) FROM curves) AS lines \gset
\if :scope_ok
 \echo scoped transition :p0 :p1 games :games selected :lines
\else
 DO $$ BEGIN RAISE EXCEPTION 'Trajectory scope, ordinal, aggregate or elected curve mismatch'; END $$;
\endif
ROLLBACK;
