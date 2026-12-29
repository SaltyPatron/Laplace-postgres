\set ON_ERROR_STOP on
-- Keep both observations on the same snapshot. Query memory includes executor
-- allocations, not the backend's mapped shared buffers or working set.
BEGIN TRANSACTION ISOLATION LEVEL REPEATABLE READ READ ONLY;
SET LOCAL statement_timeout = '8s';
SELECT current_database(), pg_backend_pid(), extversion,
       pg_get_functiondef('laplace_measure_attestations(blake3[])'::regprocedure)
FROM pg_extension WHERE extname='laplace';
SELECT * FROM laplace_scan_counters(true);
EXPLAIN (ANALYZE, BUFFERS)
SELECT count(*) FROM laplace_witness_trust(NULL);
SELECT * FROM laplace_scan_counters(true);
SELECT count(*) AS witnesses FROM laplace_witness_trust(NULL);
SELECT has_table_privilege('pg_backend_memory_contexts','SELECT') AS memory_stats \gset
\if :memory_stats
SELECT sum(used_bytes) AS bytes_before FROM pg_backend_memory_contexts;
\endif
EXPLAIN (ANALYZE, BUFFERS)
SELECT sum(laplace_path_length(path)), count(laplace_claim_predicate(path))
FROM (SELECT path FROM physicality_t1 ORDER BY entity,tier LIMIT 100000) sample;
SELECT * FROM laplace_scan_counters(true);
SELECT count(*) AS paths, sum(laplace_path_length(path)) AS logical_vertices,
       count(laplace_claim_predicate(path)) AS predicate_positions,
       count(*) FILTER (WHERE laplace_path_length(path) >= 3) AS expected_positions,
       count(*) FILTER (WHERE laplace_claim_predicate(path) IS DISTINCT FROM
          CASE WHEN laplace_path_length(path) >= 3 THEN (laplace_parts(path))[2] END) AS mismatches
FROM (SELECT path FROM physicality_t1 ORDER BY entity,tier LIMIT 100000) sample;
\if :memory_stats
SELECT sum(used_bytes) AS bytes_after FROM pg_backend_memory_contexts;
\endif
ROLLBACK;
