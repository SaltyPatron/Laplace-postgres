-- Run with psql -X -v probe=readiness|salience|windows|df|peers|timeout|standings|walk.
-- Separate transactions let a timed-out baseline leave the next probe usable.
\set ON_ERROR_STOP on
\timing on
BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY;
SET LOCAL statement_timeout = '8s';
SELECT current_database(), current_setting('server_version'), extversion, pg_backend_pid(),
       p.probin FROM pg_extension e JOIN pg_proc p ON p.pronamespace=e.extnamespace
WHERE e.extname='laplace' AND p.proname='laplace_highway_ready';
SELECT :'probe' = 'readiness' ready, :'probe' = 'salience' sal,
       :'probe' = 'windows' windows, :'probe' = 'df' df, :'probe' IN ('peers','timeout') peers,
       :'probe' = 'timeout' cancel, :'probe' = 'standings' standings,
       :'probe' = 'walk' walk \gset
SELECT laplace_text_id('dog') dog, laplace_text_id('animal') animal,
       ARRAY(SELECT laplace_text_id(token) FROM unnest(ARRAY['What',' ','is',' ','a',' ','dog','?'])
             WITH ORDINALITY AS t(token,ord) ORDER BY ord) occ \gset
SELECT * FROM laplace_scan_counters(true);
\if :ready
SELECT * FROM laplace_nonempty(),laplace_highway_ready();
EXPLAIN (ANALYZE,BUFFERS) SELECT * FROM laplace_nonempty();
EXPLAIN (ANALYZE,BUFFERS) SELECT * FROM laplace_highway_ready();
SELECT relname,seq_scan,idx_scan FROM pg_stat_xact_user_tables
 WHERE relname ~ '^(entity|consensus|physicality)_' AND (seq_scan > 0 OR idx_scan > 0)
 ORDER BY relname;
\elif :df
EXPLAIN (ANALYZE,BUFFERS) SELECT * FROM laplace_salience_df(:'occ'::blake3[]);
SELECT * FROM laplace_salience_df(:'occ'::blake3[]);
\elif :sal
EXPLAIN (ANALYZE,BUFFERS) SELECT * FROM laplace_prompt_salience(:'occ'::blake3[],NULL,'{}'::blake3[],true);
SELECT * FROM laplace_scan_counters(true);
EXPLAIN (ANALYZE,BUFFERS) SELECT * FROM laplace_prompt_salience(:'occ'::blake3[],NULL,'{}'::blake3[],true);
SELECT * FROM laplace_prompt_salience(:'occ'::blake3[],NULL,'{}'::blake3[],true);
\elif :windows
SELECT array_fill(0,ARRAY[cardinality(:'occ'::blake3[])]) sentences \gset
EXPLAIN (ANALYZE,BUFFERS,TIMING OFF) SELECT *
FROM laplace_prompt_salience(:'occ'::blake3[],NULL,'{}'::blake3[],true,:'sentences'::int[]);
SELECT * FROM laplace_scan_counters(true);
EXPLAIN (ANALYZE,BUFFERS,TIMING OFF) SELECT *
FROM laplace_prompt_salience(:'occ'::blake3[],NULL,'{}'::blake3[],true,:'sentences'::int[]);
SELECT * FROM laplace_prompt_salience(:'occ'::blake3[],NULL,'{}'::blake3[],true,:'sentences'::int[]);
\elif :peers
\if :cancel
SET LOCAL statement_timeout = '50ms';
\elif :{?diagnostic_timeout}
-- Separate diagnostic runs can measure the second scan after a cold timeout.
SET LOCAL statement_timeout = :'diagnostic_timeout';
\endif
EXPLAIN (ANALYZE,BUFFERS) SELECT * FROM laplace_entity_cooccurrence(decode(:'dog','hex'),24,160);
SELECT * FROM laplace_scan_counters(true);
EXPLAIN (ANALYZE,BUFFERS) SELECT * FROM laplace_entity_cooccurrence(decode(:'dog','hex'),24,160);
SELECT * FROM laplace_entity_cooccurrence(decode(:'dog','hex'),24,160);
\elif :standings
EXPLAIN (ANALYZE,BUFFERS) SELECT * FROM laplace_leaderboard(NULL,5,0,1,160);
SELECT count(*) FROM laplace_leaderboard(NULL,5,0,1,160);
\elif :walk
EXPLAIN (ANALYZE,BUFFERS) SELECT * FROM laplace_converse_intent('astar',decode(:'dog','hex'),
    decode(:'animal','hex'),depth=>2,breadth=>8,use_geometry=>true);
SELECT shape, r.* FROM (VALUES(false),(true)) q(shape)
CROSS JOIN LATERAL laplace_converse_intent('astar',decode(:'dog','hex'),decode(:'animal','hex'),
                                          depth=>2,breadth=>8,use_geometry=>shape) r;
\else
DO $$ BEGIN RAISE EXCEPTION 'Unknown operator probe'; END $$;
\endif
SELECT * FROM laplace_scan_counters();
ROLLBACK;
