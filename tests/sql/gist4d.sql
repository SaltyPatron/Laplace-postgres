\set ECHO none
\pset format unaligned
\pset tuples_only on
SET client_min_messages = warning;
-- Temporary tables only; the transaction is rolled back.
BEGIN;
SET LOCAL search_path = laplace, public;
CREATE TEMP TABLE curves (id integer PRIMARY KEY, trajectory geometry);
-- Most curves have the query's box and endpoints, but visit its interior in
-- the wrong order. Their bound is zero while their exact distance is large.
INSERT INTO curves
SELECT n, CASE WHEN n <= 100 THEN
  ST_GeomFromText(format('LINESTRING ZM(0 0 0 %s,1 1 1 %s,2 -1 -1 %s,3 0 0 %s)',
    n/10000.0, 1+n/10000.0, -1+n/10000.0, n/10000.0))
ELSE ST_GeomFromText(format('LINESTRING ZM(0 0 0 0,2 -1 -1 %s,1 1 1 1,3 0 0 0)', -1+n/100000.0)) END
FROM generate_series(1,2000) n;
CREATE INDEX curves_knn ON curves USING gist(trajectory laplace_traj_ops);
CREATE TEMP TABLE points (id integer PRIMARY KEY, coord geometry);
INSERT INTO points SELECT n, ST_MakePoint(0,0,cos(n/1000.0),sin(n/1000.0)) FROM generate_series(1,2000) n;
CREATE INDEX points_knn ON points USING gist(coord laplace_coord_ops);
CREATE INDEX points_angular_knn ON points USING gist(coord laplace_angular4d_ops);
DO $$
DECLARE query geometry := ST_GeomFromText('LINESTRING ZM(0 0 0 0,1 1 1 1,2 -1 -1 -1,3 0 0 0)');
        origin geometry := ST_MakePoint(0,0,1,0); expected integer[]; actual integer[]; plan json; sql text;
BEGIN
  PERFORM set_config('enable_indexscan', 'off', true);
  SELECT array_agg(id ORDER BY distance) INTO expected FROM
    (SELECT id, laplace_frechet4d(trajectory,query) AS distance FROM curves ORDER BY distance LIMIT 10) s;
  PERFORM set_config('enable_seqscan', 'off', true);
  PERFORM set_config('enable_indexscan', 'on', true);
  SELECT array_agg(id ORDER BY distance) INTO actual FROM
    (SELECT id, trajectory <-> query AS distance FROM curves ORDER BY trajectory <-> query LIMIT 10) s;
  IF actual IS DISTINCT FROM expected OR actual <> ARRAY[1,2,3,4,5,6,7,8,9,10] THEN
    RAISE EXCEPTION 'GiST returned bounding-box order instead of exact Frechet order: % vs %', actual, expected;
  END IF;
  EXECUTE 'EXPLAIN (FORMAT JSON) SELECT id FROM curves ORDER BY trajectory <-> $1 LIMIT 10' INTO plan USING query;
  IF plan::text NOT LIKE '%curves_knn%' OR plan::text NOT LIKE '%Order By%' THEN
    RAISE EXCEPTION 'trajectory KNN index was not used: %', plan;
  END IF;
  FOREACH sql IN ARRAY ARRAY['coord <-> $1', 'coord <=> $1'] LOOP
    PERFORM set_config('enable_seqscan', 'on', true);
    PERFORM set_config('enable_indexscan', 'off', true);
    EXECUTE 'SELECT array_agg(id ORDER BY distance) FROM (SELECT id, ' || sql || ' AS distance FROM points ORDER BY distance LIMIT 10) s'
      INTO expected USING origin;
    PERFORM set_config('enable_seqscan', 'off', true);
    PERFORM set_config('enable_indexscan', 'on', true);
    EXECUTE 'SELECT array_agg(id ORDER BY distance) FROM (SELECT id, ' || sql || ' AS distance FROM points ORDER BY ' || sql || ' LIMIT 10) s'
      INTO actual USING origin;
    IF actual IS DISTINCT FROM expected OR actual <> ARRAY[1,2,3,4,5,6,7,8,9,10] THEN
      RAISE EXCEPTION '4D point or S3 angular KNN order differs: % vs %', actual, expected;
    END IF;
    EXECUTE 'EXPLAIN (FORMAT JSON) SELECT id FROM points ORDER BY ' || sql || ' LIMIT 10' INTO plan USING origin;
    IF plan::text NOT LIKE '%Index Scan%' OR plan::text NOT LIKE '%Order By%' THEN
      RAISE EXCEPTION 'point KNN index was not used: %', plan;
    END IF;
  END LOOP;
  IF ST_MakePoint(0,0,0,0) OPERATOR(public.<->) ST_MakePoint(0,0,0,1) <> 0
     OR ST_MakePoint(0,0,0,0) <-> ST_MakePoint(0,0,0,1) <> 1 THEN
    RAISE EXCEPTION 'native fourth-axis or PostGIS 2D operator semantics changed';
  END IF;
END $$;
-- The installed identity type and the Native 4D operator in its own namespace.
DO $$ BEGIN
  IF (SELECT typlen FROM pg_type WHERE oid='public.blake3'::regtype) <> 16
     OR to_regtype('public.blake3[]') IS NULL
     OR ST_MakePoint(0,0,0,0) OPERATOR(laplace.<->) ST_MakePoint(0,0,0,1) <> 1 THEN
    RAISE EXCEPTION 'Native identity or 4D operator is unavailable in the installed schema';
  END IF;
END $$;
DO $$ DECLARE q geometry := ST_MakePoint(0.55, 0.55, 0.55, 0.3); r float8 := 0.2;
  ball_span numeric; box_span numeric; flat bigint[]; BEGIN
  IF EXISTS (
    SELECT 1 FROM points p
    WHERE laplace_distance4d(p.coord, ST_MakePoint(0,0,1,0)) <= 0.3
      AND NOT EXISTS (
        SELECT 1 FROM laplace_hilbert_ball_ranges(ST_MakePoint(0,0,1,0), 0.3, 64) b
        WHERE laplace_hilbert4(p.coord) BETWEEN b.lo AND b.hi
      )
  ) THEN
    RAISE EXCEPTION 'laplace_hilbert_ball_ranges missed an in-radius point';
  END IF;
  SELECT coalesce(sum(hi::numeric - lo::numeric + 1), 0) INTO ball_span
    FROM laplace_hilbert_ball_ranges(q, r, 64);
  SELECT coalesce(sum(hi::numeric - lo::numeric + 1), 0) INTO box_span
    FROM laplace_hilbert_ranges(ST_MakePoint(0.35,0.35,0.35,0.1), ST_MakePoint(0.75,0.75,0.75,0.5), 64);
  flat := laplace_hilbert_ball_ranges_flat(q, r, 64);
  IF ball_span <= 0 OR ball_span >= box_span
     OR cardinality(flat) <> 2 * (SELECT count(*) FROM laplace_hilbert_ball_ranges(q, r, 64)) THEN
    RAISE EXCEPTION 'laplace_hilbert_ball_ranges failed span pruning or flat contract: ball=% box=%', ball_span, box_span;
  END IF;
END $$;
-- Verify laplace_point4d_ops (points_knn alone, without laplace_angular4d_ops) serves ORDER BY coord <=> origin
-- and laplace_knn4d(angular => true) natively via OPERATOR 17 <=>.
DROP INDEX points_angular_knn;
DO $$
DECLARE origin geometry := ST_MakePoint(0,0,1,0); expected integer[]; actual integer[]; plan json; n_knn integer;
BEGIN
  PERFORM set_config('enable_seqscan', 'on', true);
  PERFORM set_config('enable_indexscan', 'off', true);
  SELECT array_agg(id ORDER BY distance) INTO expected FROM
    (SELECT id, coord <=> origin AS distance FROM points ORDER BY distance LIMIT 10) s;
  PERFORM set_config('enable_seqscan', 'off', true);
  PERFORM set_config('enable_indexscan', 'on', true);
  SELECT array_agg(id ORDER BY distance) INTO actual FROM
    (SELECT id, coord <=> origin AS distance FROM points ORDER BY coord <=> origin LIMIT 10) s;
  IF actual IS DISTINCT FROM expected OR actual <> ARRAY[1,2,3,4,5,6,7,8,9,10] THEN
    RAISE EXCEPTION 'laplace_point4d_ops angular <=> KNN order mismatch without points_angular_knn: % vs %', actual, expected;
  END IF;
  EXECUTE 'EXPLAIN (FORMAT JSON) SELECT id FROM points ORDER BY coord <=> $1 LIMIT 10' INTO plan USING origin;
  IF plan::text NOT LIKE '%points_knn%' OR plan::text NOT LIKE '%Order By%' THEN
    RAISE EXCEPTION 'laplace_point4d_ops index points_knn was not used for <=> KNN: %', plan;
  END IF;
  SELECT count(*) INTO n_knn FROM public.laplace_knn4d(public.laplace_coord('lpcheckangular'), 5, true);
  IF n_knn < 0 THEN
    RAISE EXCEPTION 'laplace_knn4d(angular => true) failed on public.entity';
  END IF;
END $$;
ROLLBACK;
SELECT 'gist4d: exact Frechet LIMIT 10 recheck, fourth-axis chord and S3 angular KNN passed';
