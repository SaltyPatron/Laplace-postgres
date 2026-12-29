-- Run before and after an extension update on an unchanged substrate.
-- Supply -v previous_digest=... on replay. All sampled handles are live.
\set ON_ERROR_STOP on
\timing on
BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY;
SET LOCAL statement_timeout = '8s';
SELECT current_database(), pg_backend_pid(), extversion, probin
 FROM pg_extension e JOIN pg_proc p ON p.pronamespace=e.extnamespace
 WHERE e.extname='laplace' AND p.proname='laplace_posting_stats';
WITH surfaces AS (SELECT entity FROM physicality_t1 ORDER BY entity LIMIT 2049),
     parents AS (SELECT entity FROM physicality_t3 ORDER BY entity LIMIT 2049)
SELECT array_agg(entity ORDER BY entity DESC) ||
       ARRAY[laplace_text_id('dog'),laplace_text_id('What'),laplace_text_id('is'),
             laplace_text_id('a'),laplace_text_id('dog')] AS keys
 FROM (TABLE surfaces UNION ALL TABLE parents) s \gset
SET LOCAL client_min_messages=debug1;
WITH input AS (SELECT * FROM unnest(:'keys'::blake3[]) WITH ORDINALITY k(id,i)),
     actual AS MATERIALIZED (SELECT * FROM laplace_posting_stats(:'keys'::blake3[],false,true)),
     samples AS MATERIALIZED (
       SELECT DISTINCT id FROM input WHERE i IN (1,2,1024,1025,2048,2049,2050,4097,4098,4099)
     ), expected AS MATERIALIZED (
       SELECT s.id,(SELECT count(*) FROM physicality p WHERE p.path @> ARRAY[s.id]) AS df
       FROM samples s
     )
SELECT count(*) AS occurrences,
       md5(string_agg(concat_ws('|',i,id,a.df,a.total,a.info_bits),',' ORDER BY i)) AS digest,
       count(*)=4103 AND count(DISTINCT a.ord)=4103 AND count(DISTINCT i)=4103 AND
       count(*) FILTER (WHERE e.id IS NOT NULL)>=10 AND
       bool_and(a.df>=0 AND a.total>=a.df AND a.info_bits IS NOT NULL AND
                 (e.id IS NULL OR a.df=e.df)) AS correct
 FROM input FULL OUTER JOIN actual a ON a.ord=i LEFT JOIN expected e USING(id) \gset
\echo occurrences :occurrences digest :digest exact :correct
\if :correct
\else
  DO $$ BEGIN RAISE EXCEPTION 'Missing ordinal or posting count disagreement'; END $$;
\endif
\if :{?previous_digest}
  SELECT :'previous_digest'=:'digest' AS unchanged \gset
  \if :unchanged
  \else
    DO $$ BEGIN RAISE EXCEPTION 'Membership digest changed'; END $$;
  \endif
\endif
ROLLBACK;
