-- Read-only snapshots, pending list handoff and writer visibility in the
-- private install. This fixture commits between checks in one backend.
\set ON_ERROR_STOP on
DO $$ BEGIN
  IF current_setting('laplace_test.cluster',true) IS DISTINCT FROM 'isolated'
     OR EXISTS(SELECT FROM physicality) OR EXISTS(SELECT FROM entity)
    THEN RAISE EXCEPTION 'requires empty isolated-install.py cluster'; END IF;
END $$;
BEGIN;
INSERT INTO entity(id,coord,hilbert)
SELECT laplace_cp_id(cp),point,laplace_hilbert4(point)
FROM generate_series(32,180) cp
CROSS JOIN LATERAL (SELECT ST_GeomFromEWKB(laplace_cp_coord_ewkb(cp)) AS point) p;
INSERT INTO entity(id,coord,hilbert)
SELECT laplace_compose(ARRAY[laplace_cp_id(i),laplace_cp_id(i+1)]),point,laplace_hilbert4(point)
FROM generate_series(97,99,2) i
CROSS JOIN LATERAL (SELECT ST_GeomFromEWKB(laplace_centroid4d_ewkb(coord)) point FROM entity
                    WHERE id IN (laplace_cp_id(i),laplace_cp_id(i+1))) p;
INSERT INTO physicality(entity,tier,path,mask)
SELECT laplace_compose(ids),1,laplace_path(ids),0::bigint
FROM (SELECT ARRAY[laplace_cp_id(97),laplace_cp_id(98)] ids) s;
CREATE FUNCTION pg_temp.expect_members(last_cp integer) RETURNS void LANGUAGE plpgsql AS $$
DECLARE
  ids blake3[]:=ARRAY(SELECT laplace_cp_id(cp) FROM generate_series(180,32,-1) cp);
  actual bigint[];
BEGIN
  SELECT array_agg(ordinal ORDER BY ordinal DESC) INTO actual
    FROM laplace_holders(ids,'{}',true,-1::smallint,-1::bigint,2::smallint);
  IF actual IS DISTINCT FROM ARRAY(SELECT (181-i)::bigint FROM generate_series(97,last_cp) i)
    THEN RAISE EXCEPTION 'stale or missing GIN members: %, expected through %',actual,last_cp; END IF;
END $$;
COMMIT;
SELECT gin_clean_pending_list(indexrelid::regclass) FROM pg_index
WHERE indrelid=(SELECT tableoid FROM physicality LIMIT 1)
 AND indexrelid IN (SELECT inhrelid FROM pg_inherits WHERE inhparent='physicality_paths'::regclass);
BEGIN READ ONLY;
SELECT pg_temp.expect_members(98);
SELECT pg_temp.expect_members(98);
COMMIT;
BEGIN;
INSERT INTO physicality(entity,tier,path,mask)
SELECT laplace_compose(ids),1,laplace_path(ids),0::bigint
FROM (SELECT ARRAY[laplace_cp_id(99),laplace_cp_id(100)] ids) s;
SELECT pg_temp.expect_members(100);
ROLLBACK;
SELECT pg_temp.expect_members(98);
INSERT INTO physicality(entity,tier,path,mask)
SELECT laplace_compose(ids),1,laplace_path(ids),0::bigint
FROM (SELECT ARRAY[laplace_cp_id(99),laplace_cp_id(100)] ids) s;
SELECT pg_temp.expect_members(100);
SELECT gin_clean_pending_list(indexrelid::regclass) FROM pg_index
WHERE indrelid=(SELECT tableoid FROM physicality LIMIT 1)
 AND indexrelid IN (SELECT inhrelid FROM pg_inherits WHERE inhparent='physicality_paths'::regclass);
SELECT pg_temp.expect_members(100);
BEGIN ISOLATION LEVEL SERIALIZABLE READ ONLY;
SELECT pg_temp.expect_members(100);
COMMIT;
BEGIN;
DELETE FROM physicality WHERE tier=1 AND entity IN (
  SELECT laplace_compose(ARRAY[laplace_cp_id(i),laplace_cp_id(i+1)]) FROM generate_series(97,99,2) i);
DELETE FROM entity WHERE id IN (
  SELECT laplace_compose(ARRAY[laplace_cp_id(i),laplace_cp_id(i+1)]) FROM generate_series(97,99,2) i
  UNION ALL SELECT laplace_cp_id(i) FROM generate_series(32,180) i);
COMMIT;
