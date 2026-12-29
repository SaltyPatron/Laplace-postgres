\set ON_ERROR_STOP on
BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY;
SET LOCAL statement_timeout='8s';
SELECT current_database(),p.probin,e.extversion FROM pg_proc p JOIN pg_extension e
 ON e.extname='laplace' WHERE p.oid='laplace_highway_ready()'::regprocedure;
-- Check a stored asymmetric interval against its two independently
-- evaluated orientations. Keep frequency and neighbourhoods identical.
SELECT laplace_text_id('Sherlock') x,laplace_text_id('Holmes') y,laplace_text_id(' ') s \gset
SELECT ARRAY[:'x'::blake3,:'s'::blake3,:'y'::blake3] f,
       ARRAY[:'y'::blake3,:'s'::blake3,:'x'::blake3] r \gset
SELECT EXISTS (SELECT FROM physicality WHERE entity=laplace_compose(:'f'::blake3[]))
   AND NOT EXISTS (SELECT FROM physicality WHERE entity IN
       (laplace_compose(:'r'::blake3[]),laplace_compose(ARRAY[:'y'::blake3,:'x'::blake3]))) asymmetric \gset
\if :asymmetric
\else
DO $$ BEGIN RAISE EXCEPTION 'Required directional evidence is absent or no longer asymmetric'; END $$;
\endif
WITH forward_read AS MATERIALIZED (
    SELECT * FROM laplace_prompt_salience(:'f'::blake3[],NULL,'{}',true,ARRAY[0,0,0])
), reverse_read AS MATERIALIZED (
    SELECT * FROM laplace_prompt_salience(:'r'::blake3[],NULL,'{}',true,ARRAY[0,0,0])
), both_reads AS MATERIALIZED (
    SELECT * FROM laplace_prompt_salience(:'f'::blake3[]||:'r'::blake3[],NULL,'{}',true,ARRAY[0,0,0,1,1,1])
), split_read AS MATERIALIZED (
    SELECT * FROM laplace_prompt_salience(:'f'::blake3[],NULL,'{}',true,ARRAY[0,0,1])
), individual AS (
    SELECT ord,id,df,span_lift,loss_contrast FROM forward_read
    UNION ALL SELECT ord+3,id,df,span_lift,loss_contrast FROM reverse_read
)
SELECT count(*)=6 AND bool_and(b.id=i.id AND b.df=i.df
           AND abs(b.span_lift-i.span_lift)<1e-12 AND b.loss_contrast=i.loss_contrast)
           AND count(b.id)=6 AND count(i.id)=6 AS independent,
       (SELECT count(*)=2 AND bool_and(span_lift=0) FROM split_read WHERE ord IN (1,3)) AS no_bridge,
       array_agg(i.span_lift ORDER BY i.ord) expected,array_agg(b.span_lift ORDER BY b.ord) actual
FROM individual i FULL JOIN both_reads b USING(ord) \gset
\echo independent :independent no_bridge :no_bridge expected :expected actual :actual
ROLLBACK;
\if :independent
\else
DO $$ BEGIN RAISE EXCEPTION 'A different occurrence changed ordered evidence'; END $$;
\endif
\if :no_bridge
\else
DO $$ BEGIN RAISE EXCEPTION 'Sentence boundary joined adjacent content'; END $$;
\endif
