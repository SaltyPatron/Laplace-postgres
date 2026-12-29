-- Supply -v w=... with an active registered witness handle.
\set ON_ERROR_STOP on
\timing on
BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY;
SET LOCAL statement_timeout='50s';
SELECT current_database(), extversion, obj_description(e.oid,'pg_extension') FROM pg_extension e WHERE extname='laplace';
SELECT count(*) AS trees,count(*) FILTER(WHERE x.isleaf) AS leaves,
       count(*)=17 AND count(*) FILTER(WHERE x.isleaf)=16 AND
       bool_and(i.indnkeyatts=2 AND i.indisvalid AND i.indisready AND i.indislive AND
        pg_get_indexdef(i.indexrelid,1,true)='witness' AND pg_get_indexdef(i.indexrelid,2,true)='claim' AND
        pg_get_expr(i.indpred,i.indrelid)='(games > 0)') AS valid
FROM pg_partition_tree('attestation_testimony_by_witness') x
JOIN pg_index i ON i.indexrelid=x.relid \gset
\echo parent_and_children :trees leaves :leaves valid :valid
\if :valid
\else
DO $$ BEGIN RAISE EXCEPTION 'The live partial witness index is not fully covering'; END $$;
\endif
SELECT pg_get_indexdef('attestation_testimony_by_witness'::regclass);
SELECT count(*) AS functions, count(DISTINCT p.probin) AS module_count,
       min(p.probin) AS module
 FROM pg_proc p JOIN pg_depend d ON d.classid='pg_proc'::regclass AND d.objid=p.oid AND d.deptype='e'
 JOIN pg_extension e ON d.refclassid='pg_extension'::regclass AND d.refobjid=e.oid
 WHERE e.extname='laplace' AND p.prolang=(SELECT oid FROM pg_language WHERE lanname='c');
SELECT proname,pronargs,pg_get_function_result(oid) FROM pg_proc
 WHERE proname IN ('laplace_graph_walk','laplace_physicalities','laplace_response_field','laplace_code_symbols','laplace_search_code')
 ORDER BY proname,pronargs;
EXPLAIN (ANALYZE, BUFFERS, TIMING OFF, COSTS OFF)
 SELECT claim FROM attestation WHERE witness=:'w'::blake3 AND games>0;
SELECT laplace_attestation_count(:'w'::blake3) AS measured \gset
SELECT count(*) AS expected,count(*)= :measured AND count(*)>0 AS correct
 FROM attestation WHERE witness=:'w'::blake3 AND games>0 \gset
\echo indexed :measured expected :expected correct :correct
\if :correct
\else
DO $$ BEGIN RAISE EXCEPTION 'Witness count differs from visible testimony'; END $$;
\endif
WITH old AS MATERIALIZED (
  SELECT subject_id,object_id,observations,ordinality
  FROM laplace_source_roster(blake3_send(:'w'::blake3),20) WITH ORDINALITY
), handles AS MATERIALIZED (
  SELECT claim_id, blake3_send(subject_id) AS subject_id, blake3_send(object_id) AS object_id, observations,ordinality
  FROM laplace_source_roster_handles(:'w'::blake3,20) WITH ORDINALITY
)
SELECT count(*) AS roster, count(*)>0 AND bool_and(h.claim_id IS NOT NULL AND o.ordinality IS NOT NULL
       AND (h.subject_id,h.object_id,h.observations) IS NOT DISTINCT FROM (o.subject_id,o.object_id,o.observations))
       AS same_roster FROM handles h FULL JOIN old o USING (ordinality) \gset
\echo roster :roster matching_records :same_roster
\if :same_roster
\else
DO $ BEGIN RAISE EXCEPTION 'Source roster IDs, order or observations changed'; END $;
\endif
ROLLBACK;
