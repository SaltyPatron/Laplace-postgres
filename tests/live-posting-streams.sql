-- Compare the deployed traversal with the standard per-key GIN cursor.
-- Each execution starts on a fresh backend. SERIALIZABLE disables both
-- snapshot reuse and batched deserialization. Pass its digest to the
-- repeatable-read invocation against the same registered corpus.
\set ON_ERROR_STOP on
\timing on
\if :{?oracle}
BEGIN ISOLATION LEVEL SERIALIZABLE READ ONLY;
\else
BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY;
\endif
SET LOCAL statement_timeout='8s';
SELECT current_database(),current_setting('transaction_isolation'),pg_backend_pid(),extversion,probin
FROM pg_proc p,pg_extension e WHERE e.extname='laplace' AND p.oid='laplace_posting_stats(blake3[],boolean,boolean)'::regprocedure;
WITH words AS (
    SELECT unnest(ARRAY['What','is','a','dog','?','the','and','to','is','for','of','a','in',
                        'that','2010','Sherlock','Holmes','Watson','犬','de','la','cat','a dog']) AS word
)
SELECT array_agg(laplace_text_id(word) ORDER BY word COLLATE "C") handles FROM words \gset
SET LOCAL client_min_messages=debug1;
WITH readings AS MATERIALIZED (
    SELECT * FROM laplace_posting_stats(:'handles'::blake3[],false,true)
)
SELECT md5(string_agg(concat_ws('|',ord,df,total,info_bits),',' ORDER BY ord)) digest,
       count(*)=cardinality(:'handles'::blake3[]) AND count(*)=count(DISTINCT ord)
       AND bool_and(df BETWEEN 0 AND total) AND max(df)>1000000 AND min(df)<10000 AS correct
FROM readings \gset
\echo digest :digest correct :correct
\if :correct
\else
    DO $$ BEGIN RAISE EXCEPTION 'Missing posting ordinals or insufficient posting coverage'; END $$;
\endif
\if :{?oracle}
\else
    SELECT :'digest'=:'previous_digest' AS agrees \gset
    \if :agrees
    \else
        DO $$ BEGIN RAISE EXCEPTION 'Batch and per-key counts differ'; END $$;
    \endif
\endif
ROLLBACK;
