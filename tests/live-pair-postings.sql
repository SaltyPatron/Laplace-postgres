-- Compare all positional fields, including signed evidence and pair lift,
-- against the original independent cursors on the populated substrate.
\set ON_ERROR_STOP on
\timing on
\if :{?oracle}
BEGIN ISOLATION LEVEL SERIALIZABLE READ ONLY;
\else
BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY;
\endif
SET LOCAL statement_timeout='8s';
SELECT current_database(),current_setting('transaction_isolation'),pg_backend_pid(),extversion,probin
FROM pg_proc p,pg_extension e WHERE e.extname='laplace' AND p.oid='laplace_highway_ready()'::regprocedure;
WITH tokens AS (
    SELECT token,ord FROM unnest(ARRAY['What',' ','is',' ','a',' ','dog','?',
         'a',' ','cat','a',' ','dog','Sherlock',' ','Holmes']) WITH ORDINALITY AS t(token,ord)
)
SELECT array_agg(laplace_text_id(token) ORDER BY ord) handles FROM tokens \gset
SET LOCAL client_min_messages=debug1;
WITH readings AS MATERIALIZED (
    SELECT * FROM laplace_prompt_salience(:'handles'::blake3[],NULL,'{}',true,
                  ARRAY[0,0,0,0,0,0,0,0,1,1,1,2,2,2,3,3,3])
)
SELECT md5(string_agg(row_to_json(r)::text,'|' ORDER BY ord)) digest,
       count(*)=17 AND count(DISTINCT ord)=17 AND count(*) FILTER (WHERE df>1000000)>=4
       AND count(*) FILTER (WHERE span_lift<>0)>=6 AS correct
FROM readings r \gset
\echo digest :digest correct :correct
\if :correct
\else
    DO $$ BEGIN RAISE EXCEPTION 'Missing prompt ordinals, dense keys or measured pairs'; END $$;
\endif
\if :{?oracle}
\else
    SELECT :'digest'=:'previous_digest' AS agrees \gset
    \if :agrees
    \else
        DO $$ BEGIN RAISE EXCEPTION 'Compressed and cursor intersections differ'; END $$;
    \endif
\endif
ROLLBACK;
