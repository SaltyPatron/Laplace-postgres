-- Run only in the private empty cluster owned by isolated-install.py.
\set ON_ERROR_STOP on
DO $$ BEGIN
  IF current_setting('laplace_test.cluster',true) IS DISTINCT FROM 'isolated'
    THEN RAISE EXCEPTION 'requires isolated-install.py'; END IF;
END $$;
-- Exercise actual fast_multi insertion, then force the predicate expression
-- index as the observation path. Logical arity counts runs, not vertices.
BEGIN;
SET LOCAL enable_seqscan = off;
CREATE UNLOGGED TABLE stage.predicate_entities (LIKE stage.entity INCLUDING DEFAULTS);
CREATE UNLOGGED TABLE stage.predicate_paths (LIKE stage.physicality INCLUDING DEFAULTS);
CREATE TEMP TABLE predicate_inputs AS
  SELECT word, laplace_id(word) AS id, CASE WHEN word='abc' THEN 0::bigint
    ELSE laplace_mask_slot('kind','claim') END AS flags
  FROM (VALUES ('aa'), ('aaa'), ('aab'), ('abb'), ('abc')) words(word);
INSERT INTO stage.predicate_entities(id,coord,hilbert,mask)
  SELECT id,laplace_coord(word),laplace_hilbert(word),flags FROM predicate_inputs;
INSERT INTO stage.predicate_paths(entity,tier,path,mask)
  SELECT id,laplace_tier(word),laplace_path(ARRAY(
    SELECT laplace_cp_id(ascii(c)) FROM regexp_split_to_table(word,'') c)),flags
  FROM predicate_inputs;
SELECT laplace_merge_stage('stage.predicate_entities','stage.predicate_paths');
DO $$
DECLARE
  plan json;
  index_name text;
  got blake3[];
  probe text := 'SELECT entity FROM public.physicality_t1
    WHERE laplace_mask256_has(mask,0::smallint) AND laplace_path_length(path)>=3
      AND laplace_claim_predicate(path) IN (laplace_cp_id(97),laplace_cp_id(98))';
BEGIN
  SELECT c.relname INTO STRICT index_name FROM pg_inherits h JOIN pg_class c ON c.oid=h.inhrelid
    JOIN pg_index i ON i.indexrelid=c.oid
    WHERE h.inhparent='physicality_predicates'::regclass AND i.indrelid='physicality_t1'::regclass;
  EXECUTE 'EXPLAIN (FORMAT JSON) ' || probe INTO plan;
  IF strpos(plan::text,index_name)=0 THEN RAISE EXCEPTION 'predicate index was not exercised: %',plan; END IF;
  EXECUTE 'SELECT array_agg(entity ORDER BY entity) FROM (' || probe || ') q' INTO got;
  IF got IS DISTINCT FROM (SELECT array_agg(id ORDER BY id) FROM predicate_inputs
                           WHERE word IN ('aaa','aab','abb')) THEN
    RAISE EXCEPTION 'staged predicate index lost run-length positions or admitted ineligible carriers';
  END IF;
END $$;
ROLLBACK;

-- Two fresh roots share a claim. Leave one path missing to force a failure
-- after the first complete root commits. Then restore the path and retry.
DO $$ BEGIN
  IF EXISTS (SELECT FROM attestation) THEN RAISE EXCEPTION 'requires an empty cluster'; END IF;
END $$;
CREATE TABLE retry_paths (LIKE physicality);
DO $$
DECLARE
  claim_parts blake3[] := ARRAY[laplace_cp_id(97),laplace_cp_id(98),laplace_cp_id(99)];
  fact blake3 := laplace_compose(claim_parts);
  parts blake3[]; root blake3; p geometry; first_point geometry; c geometry;
BEGIN
  INSERT INTO entity(id,coord,hilbert) VALUES(fact,laplace_coord('abc'),laplace_hilbert('abc'));
  INSERT INTO physicality(entity,tier,path,mask)
    VALUES(fact,1,laplace_path(claim_parts),laplace_mask_slot('kind','claim'));
  FOR cp IN 100..101 LOOP
    parts := ARRAY[fact,laplace_cp_id(cp)];
    root := laplace_compose(parts);
    SELECT ST_GeomFromEWKB(laplace_centroid4d_ewkb(coord)) INTO c
      FROM (VALUES(laplace_coord('abc')),(laplace_coord(chr(cp)))) points(coord);
    p := laplace_path(parts);
    first_point := ST_PointN(p,1);
    p := ST_SetPoint(p,0,ST_MakePoint(ST_X(first_point), ST_Y(first_point),
                                     ST_Z(first_point), ST_M(first_point)+2147483648));
    INSERT INTO entity(id,coord,hilbert) VALUES(root,c,laplace_hilbert4(c));
    INSERT INTO physicality(entity,tier,path,mask)
      VALUES(root,2,p,laplace_mask_slot('kind','record'));
    INSERT INTO attestation(claim,witness,games,tokens,score,trust) VALUES(root,root,0,0,0,0.85);
  END LOOP;
END $$;
WITH absent AS (
  DELETE FROM physicality WHERE entity=(
    SELECT witnesses[1] FROM laplace_measurement_batches(NULL) WITH ORDINALITY
    ORDER BY ordinality DESC LIMIT 1)
  RETURNING *
)
INSERT INTO retry_paths SELECT * FROM absent;

-- Retry
\set ON_ERROR_STOP on
DO $$ BEGIN
  IF current_setting('laplace_test.cluster',true) IS DISTINCT FROM 'isolated'
    THEN RAISE EXCEPTION 'requires isolated-install.py'; END IF;
  IF (SELECT count(*) FROM attestation WHERE games=1) <> 1
    THEN RAISE EXCEPTION 'a failed later batch lost previously committed testimony'; END IF;
END $$;
INSERT INTO physicality SELECT * FROM retry_paths;
CALL laplace_measure_attestations();
VACUUM attestation;
CALL laplace_measure_attestations();
DO $$ BEGIN
  IF (SELECT count(*) FROM attestation WHERE games=1) <> 2
     OR (SELECT count(*) FROM laplace_measurement_batches(NULL)
         WHERE cardinality(witnesses)=2 AND stored_rows=2) <> 1
    THEN RAISE EXCEPTION 'recovery or replay changed measurement cardinality'; END IF;
END $$;
