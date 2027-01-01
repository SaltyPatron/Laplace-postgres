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
SELECT count(*)=3 AND min(df)=1 AND min(loss_contrast)=0.5 AND bool_and(loss_present) AS repeated
  FROM laplace_salience_evidence(:'ids'::blake3[],NULL) \gset
SELECT heap_visited=0 AS reused FROM laplace_scan_counters(true) \gset
-- The same stored path is visible as exact inline intervals, but its
-- reverse and a restricted empty scope have no outcome evidence.
WITH ordered AS (
  SELECT * FROM laplace_salience_evidence(:'ids'::blake3[],NULL,'{}',false,ARRAY[0,0,0],true)
), reversed AS (
  SELECT * FROM laplace_salience_evidence(array_reverse(:'ids'::blake3[]),NULL,'{}',false,ARRAY[0,0,0],true)
), denied AS (
  SELECT * FROM laplace_salience_evidence(:'ids'::blake3[],'{}','{}',false,ARRAY[0,0,0],true)
)
SELECT (SELECT count(*)=3 AND bool_and(loss_present AND loss_contrast=0.5) FROM ordered)
   AND (SELECT count(*)=3 AND bool_and(NOT loss_present AND loss_contrast=0) FROM reversed)
   AND (SELECT count(*)=3 AND bool_and(NOT loss_present AND loss_contrast=0) FROM denied)
   AS windows_ok \gset
\if :windows_ok
\else
  DO $$ BEGIN RAISE EXCEPTION 'Ordered evidence presence changed across position or scope'; END $$;
\endif
SELECT :'measured'::boolean AND :'scanned'::boolean AND :'repeated'::boolean AND :'reused'::boolean AS pass \gset
\if :pass
\else
  \echo initial=:measured scanned=:scanned repeated=:repeated reused=:reused
  DO $$ BEGIN RAISE EXCEPTION 'posting reuse did not preserve measured evidence or rescanned the heap'; END $$;
\endif
COMMIT;
SELECT jsonb_agg(to_jsonb(s) ORDER BY ord)::text AS salience_before
  FROM laplace_salience(:'ids'::blake3[]) s \gset
ANALYZE physicality;
SELECT jsonb_agg(to_jsonb(s) ORDER BY ord) = :'salience_before'::jsonb
       AND min(total) = (SELECT count(*) FROM physicality) AS stable_total
  FROM laplace_salience(:'ids'::blake3[]) s \gset
\if :stable_total
\else
  DO $$ BEGIN RAISE EXCEPTION 'ANALYZE changed salience or total disagrees with physicality'; END $$;
\endif
DELETE FROM physicality WHERE entity=:'key';
SELECT bool_and(df=0 AND loss_contrast=0 AND NOT loss_present) AS expired
  FROM laplace_salience_evidence(:'ids'::blake3[],NULL) \gset
\if :expired
\else
  DO $$ BEGIN RAISE EXCEPTION 'committed deletion left stale statistics'; END $$;
\endif
DELETE FROM entity WHERE id=:'key';

-- Re-paging may reuse complete peer measurements, never the selected page.
SELECT ARRAY[laplace_text_id('ab'),laplace_text_id('cd'),laplace_text_id('ef')] AS peers \gset
SELECT laplace_compose(:'peers'::blake3[]) AS container,
       decode((:'peers'::blake3[])[1]::text,'hex') AS anchor \gset
BEGIN;
INSERT INTO entity(id,coord,hilbert)
  VALUES (:'container',laplace_coord('abcdef'),laplace_hilbert('abcdef'));
INSERT INTO physicality(entity,tier,path)
  VALUES (:'container',2,laplace_path(:'peers'::blake3[]));
COMMIT;
BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY;
SELECT * FROM laplace_scan_counters(true);
SELECT count(*)=1 AS first_page FROM laplace_entity_cooccurrence(:'anchor',1) \gset
SELECT heap_visited>0 AS measured FROM laplace_scan_counters(true) \gset
SELECT count(*)=2 AND sum(co_paths)=2 AS full_page
  FROM laplace_entity_cooccurrence(:'anchor',2,45) \gset
SELECT heap_visited=0 AS reused FROM laplace_scan_counters(true) \gset
SELECT count(*)=1 AND bool_and(peer_id=decode((:'peers'::blake3[])[2]::text,'hex')) AS nearby
  FROM laplace_entity_cooccurrence(:'anchor',2,45,4::smallint,1) \gset
SELECT count(*)=0 AS below FROM laplace_entity_cooccurrence(:'anchor',2,45,1::smallint,1) \gset
SELECT count(*)=2 AS restored FROM laplace_entity_cooccurrence(:'anchor',2) \gset
COMMIT;
-- The chosen content must survive a change of heap order, page size
-- and snapshot. Compare to the actual least identity, not a first run.
SELECT ARRAY[(:'peers'::blake3[])[1],(:'peers'::blake3[])[3]] AS other_parts \gset
SELECT laplace_compose(:'other_parts'::blake3[]) AS other \gset
INSERT INTO entity(id,coord,hilbert) VALUES (:'other',laplace_coord('abef'),laplace_hilbert('abef'));
INSERT INTO physicality(entity,tier,path) VALUES (:'other',2,laplace_path(:'other_parts'::blake3[]));
BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY;
SELECT count(*)=CASE WHEN :'other'::blake3<:'container'::blake3 THEN 1 ELSE 2 END
       AND bool_and(paths_examined=1 AND paths_total=2 AND truncated AND radius_clipped=0 AND co_paths=1)
       AS bounded FROM laplace_entity_cooccurrence_page(:'anchor',5,45,1) \gset
SELECT count(*)=2 AND sum(co_paths)=3 AND bool_and(paths_examined=paths_total AND NOT truncated)
       AS extended FROM laplace_entity_cooccurrence_page(:'anchor',5,45) \gset
COMMIT;
DELETE FROM physicality WHERE entity=:'container';
INSERT INTO physicality(entity,tier,path) VALUES (:'container',2,laplace_path(:'peers'::blake3[]));
SELECT count(*)=CASE WHEN :'other'::blake3<:'container'::blake3 THEN 1 ELSE 2 END
       AND bool_and(truncated AND co_paths=1) AS reordered
       FROM laplace_entity_cooccurrence_page(:'anchor',2,45,1) \gset
DELETE FROM physicality WHERE entity=:'other';
DELETE FROM entity WHERE id=:'other';
DELETE FROM physicality WHERE entity=:'container';
SELECT count(*)=0 AS expired FROM laplace_entity_cooccurrence(:'anchor',2) \gset
SELECT :'bounded'::boolean AND :'extended'::boolean AND :'reordered'::boolean
       AND count(*)=1 AND bool_and(peer_id IS NULL AND paths_examined=0 AND paths_total=0 AND NOT truncated)
       AS metadata FROM laplace_entity_cooccurrence_page(:'anchor',5,45) \gset
\if :metadata
\else
  DO $$ BEGIN RAISE EXCEPTION 'cooccurrence budget, content order or coverage metadata mismatch'; END $$;
\endif
DELETE FROM entity WHERE id=:'container';
SELECT :'first_page'::boolean AND :'measured'::boolean AND :'full_page'::boolean AND :'reused'::boolean AND :'nearby'::boolean AND :'below'::boolean AND :'restored'::boolean AND :'expired'::boolean AS pass \gset
\if :pass
\else
  \echo page=:first_page measured=:measured full=:full_page reused=:reused near=:nearby tier=:below restored=:restored expired=:expired
  DO $$ BEGIN RAISE EXCEPTION 'peer measurement reused a stale page, tier, radius or snapshot'; END $$;
\endif
