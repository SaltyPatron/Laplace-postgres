\set ON_ERROR_STOP on
-- Read complete observed trajectories from the populated T2 index. Compare
-- every occurrence to the independent serializable posting cursors. Use
-- -v oracle=1 to capture the input and result digests before a change.
-- Empty testimony scope isolates posting arithmetic. The signed, scoped
-- checks live in live-pair-postings.sql and live-inline-windows.sql.
\timing on
\if :{?oracle}
BEGIN ISOLATION LEVEL SERIALIZABLE READ ONLY;
\else
BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY;
\endif
SET LOCAL statement_timeout='35s';
SELECT current_database(),current_setting('transaction_isolation'),extversion,probin
FROM pg_extension e,pg_proc p WHERE e.extname='laplace' AND p.oid='laplace_highway_ready()'::regprocedure;
WITH sample AS MATERIALIZED (
    SELECT entity,laplace_parts(path) parts FROM laplace_ordered_holders(
      ARRAY[laplace_cp_id(97),laplace_cp_id(32),laplace_text_id('dog')],3,1::smallint,NULL)
    WHERE tier=2 AND cardinality(laplace_parts(path)) BETWEEN 7 AND 24
    ORDER BY entity LIMIT 16
), sentences AS (
    SELECT row_number() OVER (ORDER BY entity)::int AS sentence,parts FROM sample
), parts AS (
    SELECT sentence,ordinality AS pos,id FROM sentences,unnest(parts) WITH ORDINALITY u(id,ordinality)
)
SELECT array_agg(id ORDER BY sentence,pos) AS ids,array_agg(sentence ORDER BY sentence,pos) AS bounds,
       count(*) AS occurrences,count(DISTINCT sentence) AS n,
       md5(string_agg(id::text||'/'||sentence,',' ORDER BY sentence,pos)) AS source
FROM parts \gset
\echo T2 :n occurrences :occurrences source :source
SET LOCAL client_min_messages=debug1;
WITH readings AS MATERIALIZED (
    SELECT * FROM laplace_prompt_salience(:'ids'::blake3[],'{}','{}',true,:'bounds'::integer[],true)
)
SELECT md5(string_agg(row_to_json(r)::text,'|' ORDER BY ord)) AS digest,
       :n=16 AND count(*)=:occurrences AND count(DISTINCT ord)=:occurrences AND
       bool_and(id=(:'ids'::blake3[])[ord]) AND count(*) FILTER (WHERE df>1000000)>=16 AND
       count(*) FILTER (WHERE span_lift<>0)>=16 AS valid
FROM readings r \gset
\echo observed :digest valid :valid
\if :valid
\else
DO $$BEGIN RAISE EXCEPTION 'Incomplete ordered T2 posting coverage'; END$$;
\endif
\if :{?oracle}
\else
SELECT :'source'=:'previous_source' AND :'digest'=:'previous_digest' AS agrees \gset
\if :agrees
\else
DO $$BEGIN RAISE EXCEPTION 'Input trajectories or a posting result changed'; END$$;
\endif
\endif
ROLLBACK;
