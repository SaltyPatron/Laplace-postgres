-- Committed rows in the disposable cluster test snapshot boundaries,
-- including stale GIN postings after a delete. No trajectory survives.
\set ON_ERROR_STOP on
DO $$ BEGIN
  IF current_setting('laplace_test.cluster',true) IS DISTINCT FROM 'isolated'
    THEN RAISE EXCEPTION 'requires isolated-install.py'; END IF;
END $$;
SELECT ARRAY[laplace_cp_id(40960),laplace_cp_id(40961),laplace_cp_id(40962)]::blake3[] ids \gset
SELECT laplace_compose(:'ids'::blake3[]) AS key \gset
BEGIN;
INSERT INTO entity(id,coord,hilbert)
SELECT :'key',point,laplace_hilbert4(point)
FROM (SELECT ST_GeomFromEWKB(laplace_centroid4d_ewkb(
        ST_GeomFromEWKB(laplace_cp_coord_ewkb(i)))) point FROM generate_series(40960,40962)i) g;
INSERT INTO physicality(entity,tier,path,mask)
SELECT :'key',1,ST_SetPoint(path,0,ST_MakePoint(ST_X(p),ST_Y(p),ST_Z(p),
       ((2::bigint<<33)|(2::bigint<<30)|1)::float8)),laplace_mask_slot('kind','claim')::mask256
FROM (SELECT path,ST_PointN(path,1) p FROM (SELECT laplace_path(:'ids'::blake3[]) path) s) t;
COMMIT;
BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY;
SELECT * FROM laplace_scan_counters(true);
SELECT count(*)=3 AND min(df)=1 AND min(loss_contrast)=0.5 AS measured
  FROM laplace_salience(:'ids'::blake3[]) \gset
SELECT heap_visited>0 AS scanned FROM laplace_scan_counters(true) \gset
SELECT count(*)=3 AND min(df)=1 AND min(loss_contrast)=0.5 AS repeated
  FROM laplace_salience(:'ids'::blake3[]) \gset
SELECT heap_visited=0 AS reused FROM laplace_scan_counters(true) \gset
SELECT :'measured'::boolean AND :'scanned'::boolean AND :'repeated'::boolean AND :'reused'::boolean AS pass \gset
\if :pass
\else
  \echo initial=:measured scanned=:scanned repeated=:repeated reused=:reused
  DO $$ BEGIN RAISE EXCEPTION 'posting reuse did not preserve measured evidence or rescanned the heap'; END $$;
\endif
COMMIT;
DELETE FROM physicality WHERE entity=:'key';
SELECT bool_and(df=0 AND loss_contrast=0) AS expired FROM laplace_salience(:'ids'::blake3[]) \gset
\if :expired
\else
  DO $$ BEGIN RAISE EXCEPTION 'committed deletion left stale statistics'; END $$;
\endif
DELETE FROM entity WHERE id=:'key';
