-- psql -v candidate=/absolute/path/to/module -f this-file
-- The page sizes here force different access paths, never different inputs.
\set ON_ERROR_STOP on
BEGIN ISOLATION LEVEL REPEATABLE READ;
SET LOCAL statement_timeout='15s';
SET LOCAL lock_timeout='500ms';
SET LOCAL max_parallel_workers_per_gather=0;
CREATE FUNCTION pg_temp.scoped(blake3[],bigint,smallint[],blake3[],smallint,blake3[],bigint,blake3[],blake3[],OUT i bigint,OUT entity blake3,OUT path geometry,OUT rating float8,OUT deviation float8,OUT volatility float8,OUT matches bigint) RETURNS SETOF record AS :'candidate','laplace_claims_each' LANGUAGE C STABLE;
CREATE TEMP TABLE inputs ON COMMIT DROP AS WITH roots AS (SELECT array_agg(laplace_text_id(x)) keys FROM unnest(ARRAY['FR','Paris','DE','Berlin']) x),
claims AS MATERIALIZED (SELECT laplace_parts(path) parts FROM roots CROSS JOIN LATERAL laplace_claims_each(keys,NULL,ARRAY[0::smallint],'{}',3::smallint,NULL,0,NULL,ARRAY['a882637fabdf35596adae85b13875c16'::blake3])),
operands AS (SELECT DISTINCT case when parts[1]=ANY(keys) then parts[cardinality(parts)] else parts[1] end id FROM claims,roots),
wave AS (SELECT array_agg(id order by id) ids FROM operands) SELECT ids||ids[1] ids FROM wave;

SET LOCAL work_mem='79MB';
CREATE TEMP TABLE candidate_rows ON COMMIT DROP AS SELECT f.i,f.entity,ST_AsEWKB(f.path) packed,f.rating,f.deviation,f.volatility,f.matches FROM inputs CROSS JOIN LATERAL pg_temp.scoped(ids,NULL,ARRAY[0::smallint],'{}',3::smallint,NULL,0,NULL,ARRAY['a882637fabdf35596adae85b13875c16'::blake3]) f;
SET LOCAL work_mem='64kB';
CREATE TEMP TABLE reference_rows ON COMMIT DROP AS SELECT f.i,f.entity,ST_AsEWKB(f.path) packed,f.rating,f.deviation,f.volatility,f.matches FROM inputs CROSS JOIN LATERAL pg_temp.scoped(ids,NULL,ARRAY[0::smallint],'{}',3::smallint,NULL,0,NULL,ARRAY['a882637fabdf35596adae85b13875c16'::blake3]) f;
DO $$
BEGIN
 IF NOT EXISTS (SELECT FROM candidate_rows) OR EXISTS (
   (TABLE candidate_rows EXCEPT ALL TABLE reference_rows) UNION ALL
   (TABLE reference_rows EXCEPT ALL TABLE candidate_rows)
 ) THEN RAISE EXCEPTION 'scoped claim rows or ordinals differ across access paths'; END IF;
END $$;
SELECT count(*) AS edges,count(distinct entity) AS claims FROM candidate_rows;
ROLLBACK;
