\set ON_ERROR_STOP on
-- Baseline on the populated desktop with -v before=1. After the coordinated
-- upgrade, compare the legacy route to that digest and inspect each original
-- winning path, direction, parent, standing and distinct source count.
\timing on
BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY;
SET LOCAL statement_timeout='30s';
SELECT current_database(),current_setting('server_version'),extversion,probin
FROM pg_extension e,pg_proc p WHERE e.extname='laplace' AND p.oid='laplace_highway_ready()'::regprocedure;
SELECT laplace_text_id('dog') seed \gset
WITH a AS MATERIALIZED (SELECT * FROM laplace_graph_walk(:'seed'::blake3,1,8,48)),
     b AS MATERIALIZED (SELECT * FROM laplace_graph_walk(:'seed'::blake3,1,8,48,NULL,NULL,NULL,NULL)),
     diff AS ((TABLE a EXCEPT ALL TABLE b) UNION ALL (TABLE b EXCEPT ALL TABLE a))
SELECT count(*) edges,count(*)>0 AND NOT EXISTS(TABLE diff) same FROM a \gset
\echo graph :edges same :same
\if :same
\else
DO $$BEGIN RAISE EXCEPTION 'Graph overloads disagree or no observed edges'; END$$;
\endif
WITH legacy AS MATERIALIZED (
   SELECT * FROM laplace_walk_trace(NULL::text,:'seed'::text,NULL::text,2,8,20) WITH ORDINALITY
)
SELECT count(*) n,md5(string_agg(array_to_string(path_hex,',')||'/'||array_to_string(claim_hex,',')||'/'||
  confidence::text||'/'||cost::text,'|' ORDER BY ordinality)) digest,
  count(*)>0 AND bool_and(cardinality(path_hex)=hops+1 AND cardinality(claim_hex)=hops AND
  path_hex[1]=:'seed' AND path_hex[hops+1]=encode(entity_id,'hex')) valid FROM legacy \gset
\echo walk :n digest :digest valid :valid
\if :valid
\else
DO $$BEGIN RAISE EXCEPTION 'Expected a connected populated walk'; END$$;
\endif
SELECT count(*) web_n, count(*)>0 AND bool_and(hop=1 AND source_id=decode(:'seed','hex')) valid_web
FROM laplace_entity_web(decode(:'seed','hex'),1,8,48) \gset
\echo web :web_n valid :valid_web
\if :valid_web
\else
DO $$BEGIN RAISE EXCEPTION 'Missing entity web or wrong source'; END$$;
\endif
\if :{?before}
\else
WITH RECURSIVE walked AS MATERIALIZED (
    SELECT * FROM laplace_walk_trace(:'seed'::blake3,NULL::blake3[],2,8,20,false,0.25) WITH ORDINALITY
), chains AS (
    SELECT entity_id,ordinality,ARRAY[predecessor,entity_id] nodes,ARRAY[claim_id] claims FROM walked
    WHERE hops=1 AND predecessor=:'seed'::blake3
    UNION ALL
    SELECT w.entity_id,w.ordinality,c.nodes||w.entity_id,c.claims||w.claim_id
    FROM walked w JOIN chains c ON c.entity_id=w.predecessor AND c.ordinality<w.ordinality
    WHERE w.hops=cardinality(c.nodes)
), legacy AS MATERIALIZED (
    SELECT * FROM laplace_walk_trace(NULL::text,:'seed'::text,NULL::text,2,8,20) WITH ORDINALITY
), physical AS MATERIALIZED (
    SELECT * FROM laplace_physicalities(ARRAY(SELECT claim_id FROM walked ORDER BY ordinality))
), counts AS (
    SELECT claim,count(DISTINCT witness) n FROM attestation WHERE claim=ANY(ARRAY(SELECT claim_id FROM walked))
    AND witness<>claim GROUP BY claim
), checked AS (
    SELECT w.*,c.nodes,c.claims,p.entity,p.path original,p.mask bits,
           laplace_parts(p.path) parts,coalesce(t.n,0) n
    FROM walked w LEFT JOIN chains c USING(ordinality)
    LEFT JOIN physical p ON p.ordinal=w.ordinality LEFT JOIN counts t ON t.claim=w.claim_id
)
SELECT :'digest'=:'previous_digest' AND count(*)>=:n AND bool_and((
  cardinality(nodes)=w.hops+1 AND entity=w.claim_id AND ST_AsEWKB(w.path)=ST_AsEWKB(original) AND mask256_send(w.mask)=mask256_send(bits)
  AND w.witnesses=w.n AND w.matches>=0
  AND parts[1]=CASE WHEN forward_edge THEN predecessor ELSE w.entity_id END
  AND parts[cardinality(parts)]=CASE WHEN forward_edge THEN w.entity_id ELSE predecessor END
  AND relation_id IS NOT DISTINCT FROM CASE WHEN cardinality(parts)>=3 THEN parts[2] END
  AND (w.ordinality>:n OR (w.confidence=l.confidence AND w.cost=l.cost AND
       w.nodes=l.path_hex::blake3[] AND w.claims=l.claim_hex::blake3[]))) IS TRUE)
  AND count(w.nodes)=count(*) AND count(w.entity)=count(*) AS proven
FROM checked w LEFT JOIN legacy l USING(ordinality) \gset
\if :proven
\else
DO $$BEGIN RAISE EXCEPTION 'Walk proof, visibility, predecessor or path changed'; END$$;
\endif
WITH web AS MATERIALIZED (
    SELECT * FROM laplace_entity_web(:'seed'::blake3,1,8,48,laplace_text_id('member'),laplace_text_id('trajectory'),0.25)
), counts AS (
    SELECT claim,count(DISTINCT witness) n FROM attestation WHERE claim=ANY(ARRAY(SELECT claim_id FROM web))
    AND witness<>claim GROUP BY claim
)
SELECT count(*)>=:web_n AND count(DISTINCT object_id)=count(*) AND bool_and((source_id=:'seed'::blake3
   AND hop=1 AND witnesses=coalesce(n,0) AND mask IS NOT NULL AND path IS NOT NULL
   AND source_id=ANY(laplace_parts(path)) AND (claim_id=object_id OR object_id=ANY(laplace_parts(path)))) IS TRUE)
   AND NOT EXISTS(SELECT FROM laplace_walk_trace(:'seed'::blake3,'{}'::blake3[],2,8,20,false,0.25))
   AS linked FROM web LEFT JOIN counts ON claim=claim_id \gset
\if :linked
\else
DO $$BEGIN RAISE EXCEPTION 'Web membership or empty predicate filter mismatch'; END$$;
\endif
\endif
ROLLBACK;
