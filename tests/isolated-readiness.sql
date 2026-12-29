-- Run on an empty private install with isolated-install.py --probe.
-- Populate posting statistics as a read-only backend. Later statements in
-- the same connection must see their own updates, then the rollback.
DO $$
BEGIN
 IF EXISTS (SELECT FROM laplace_salience(ARRAY[laplace_cp_id(97),laplace_cp_id(98)]) WHERE df<>0)
 OR EXISTS (SELECT FROM laplace_salience(ARRAY[laplace_cp_id(98),laplace_cp_id(97),laplace_cp_id(99)]) WHERE df<>0)
 THEN RAISE EXCEPTION 'unexpected initial membership'; END IF;
END $$;
BEGIN;
CREATE FUNCTION pg_temp.check_presence(e boolean,c boolean,m boolean) RETURNS void
LANGUAGE plpgsql AS $$
DECLARE actual record;
BEGIN
 SELECT * INTO STRICT actual FROM laplace_nonempty(), laplace_highway_ready();
 IF (actual.has_entities,actual.has_standings,actual.registry_ready,actual.has_matching_mask)
    IS DISTINCT FROM (e,c,true,m) THEN
  RAISE EXCEPTION 'readiness mismatch: % (expected %,%,true,%)',actual,e,c,m;
 END IF;
END $$;
SELECT pg_temp.check_presence(false,false,false);
INSERT INTO entity(id,coord,hilbert)
SELECT laplace_cp_id(cp),point,laplace_hilbert4(point)
FROM generate_series(32,4200) cp
CROSS JOIN LATERAL (SELECT ST_GeomFromEWKB(laplace_cp_coord_ewkb(cp)) AS point) p;
SELECT pg_temp.check_presence(true,false,false);
UPDATE entity SET mask=1 WHERE id=laplace_cp_id(4200);
SELECT pg_temp.check_presence(true,false,true);
UPDATE entity SET mask=0 WHERE id=laplace_cp_id(4200);
SELECT pg_temp.check_presence(true,false,false);
INSERT INTO entity(id,coord,hilbert)
SELECT laplace_compose(ARRAY[laplace_cp_id(97),laplace_cp_id(98)]),point,laplace_hilbert4(point)
FROM (SELECT ST_GeomFromEWKB(laplace_centroid4d_ewkb(coord)) point FROM entity
      WHERE id IN (laplace_cp_id(97),laplace_cp_id(98))) p;
INSERT INTO physicality(entity,tier,path,mask)
SELECT laplace_compose(ids),1,laplace_path(ids),
       '1000000000000000000000000000000000000000000000000'::mask256
FROM (SELECT ARRAY[laplace_cp_id(97),laplace_cp_id(98)] ids) s;
DO $$
BEGIN
 IF (SELECT array_agg(df ORDER BY ord) FROM laplace_salience(
     ARRAY[laplace_cp_id(98),laplace_cp_id(97),laplace_cp_id(99)])) IS DISTINCT FROM ARRAY[1,1,0]::bigint[]
 THEN RAISE EXCEPTION 'posting cache hid transaction-local insert'; END IF;
END $$;
SELECT pg_temp.check_presence(true,false,true);
SELECT gin_clean_pending_list(indexrelid::regclass)
FROM pg_index WHERE indrelid=(SELECT tableoid FROM physicality LIMIT 1)
 AND indexrelid IN (SELECT inhrelid FROM pg_inherits WHERE inhparent='physicality_paths'::regclass);
SELECT pg_temp.check_presence(true,false,true);
DELETE FROM physicality;
SELECT pg_temp.check_presence(true,false,false);
INSERT INTO consensus VALUES(laplace_cp_id(4200),1500,350,0.06,1);
SELECT pg_temp.check_presence(true,true,false);
DO $$
BEGIN
 IF (SELECT count(*) FROM laplace_leaderboard(NULL,1,0,1,160))<>1 THEN
  RAISE EXCEPTION 'confidence stream missed a positive match';
 END IF;
 BEGIN
  PERFORM * FROM laplace_leaderboard(NULL,1,0,0,160);
  RAISE EXCEPTION 'unindexed zero-match confidence scan accepted';
 EXCEPTION WHEN invalid_parameter_value THEN NULL;
 END;
END $$;
DELETE FROM consensus;
DELETE FROM entity;
SELECT pg_temp.check_presence(false,false,false);
ROLLBACK;
DO $$
BEGIN
 IF EXISTS (SELECT FROM laplace_salience(ARRAY[laplace_cp_id(98),laplace_cp_id(97)]) WHERE df<>0)
 THEN RAISE EXCEPTION 'transaction-local insert survived rollback'; END IF;
END $$;
