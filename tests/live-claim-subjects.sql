-- Derive the full expected set from the populated database before checking
-- a page. Run with -v baseline=1 to capture the pre-upgrade result alone.
\set ON_ERROR_STOP on
\timing on
BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY;
SET LOCAL statement_timeout='180s';
SELECT current_database(), e.extversion, p.probin FROM pg_extension e, pg_proc p
 WHERE e.extname='laplace' AND p.oid='laplace_highway_ready()'::regprocedure;
SELECT ARRAY[laplace_text_id('dog'),laplace_text_id('PersonX')] members,
       ARRAY(SELECT laplace_text_id(w) FROM unnest(ARRAY['xNeed','xIntent','xWant','oWant',
       'xEffect','oEffect','xReact','oReact','xAttr','HinderedBy','isBefore','isAfter','Causes']) w) relations,
       ARRAY[laplace_text_id('none')] excluded
\gset
WITH args AS (SELECT :'members'::blake3[] m),
holders AS MATERIALIZED (
  SELECT entity,tier,row_number() OVER (ORDER BY tier,entity) ord
  FROM args,laplace_holders(ARRAY[m[1]],ARRAY[m[2]],false,-1::smallint,-1,3::smallint)
  WHERE entity IS NOT NULL
), proof AS MATERIALIZED (
  SELECT * FROM laplace_entity_claims(
    ARRAY(SELECT blake3_send(entity) FROM holders ORDER BY ord),1::smallint,1,true,false,1,
    ARRAY(SELECT blake3_send(k) FROM unnest(:'relations'::blake3[]) k),
    ARRAY(SELECT blake3_send(k) FROM unnest(:'excluded'::blake3[]) k))
)
SELECT count(*) AS nominees, count(claim_id) AS eligible,
       count(claim_id) FILTER (WHERE ord<=16) AS first16,
       min(ord) FILTER (WHERE ord>16 AND claim_id IS NOT NULL) AS next_eligible,
       md5(string_agg(entity::text,',' ORDER BY ord) FILTER (WHERE claim_id IS NOT NULL)) AS digest,
       array_agg(ROW(blake3_send(entity),tier,claim_id,relation_id,object_id,confidence,matches)::text
                 ORDER BY ord) FILTER (WHERE claim_id IS NOT NULL) expected,
       bool_and(subject_id=blake3_send(entity)) AS exact
FROM holders LEFT JOIN proof ON ord=ordinal
\gset
\echo holders :nominees eligible :eligible first16 :first16 next_eligible :next_eligible digest :digest exact :exact
SELECT :eligible>16 AND :first16<16 AND :nominees>1024 AND :'exact'::boolean AS covers_boundary
\gset
\if :covers_boundary
\else
  DO $$ BEGIN RAISE EXCEPTION 'This substrate no longer exercises both Writer boundaries'; END $$;
\endif
\if :{?baseline}
  \echo Reference data only. Binary query not exercised.
\else
  -- The first page is the actual Writer width. Change widths thereafter
  -- to exercise unrelated page, claim proof batch and GIN boundaries.
  WITH pages AS (
    SELECT 0 AS off,16 AS lim
    UNION ALL SELECT n,127 FROM generate_series(16,:eligible,127) n
    UNION ALL SELECT :eligible,16
  ), actual AS (
    SELECT off+ordinality pos, ROW(blake3_send(subject_id),tier,blake3_send(claim_id),
        blake3_send(relation_id),blake3_send(object_id),confidence,matches)::text result
    FROM pages, laplace_claim_subjects(:'members'::blake3[],:'relations'::blake3[],
                                     :'excluded'::blake3[],lim,off) WITH ORDINALITY
  ), delta AS (
    (TABLE actual EXCEPT ALL SELECT ordinality,v FROM unnest(:'expected'::text[]) WITH ORDINALITY x(v))
    UNION ALL
    (SELECT ordinality,v FROM unnest(:'expected'::text[]) WITH ORDINALITY x(v) EXCEPT ALL TABLE actual)
  )
  SELECT count(*) AS differences, count(*)=0 AND NOT EXISTS
    (SELECT FROM laplace_claim_subjects(:'members'::blake3[],ARRAY[]::blake3[],NULL,16,0)) AS correct
  FROM delta
  \gset
  \echo ordered proof differences :differences correct :correct
  \if :correct
  \else
    DO $$ BEGIN RAISE EXCEPTION 'Subject proof, order, exclusion or pagination mismatch'; END $$;
  \endif
\endif
ROLLBACK;
