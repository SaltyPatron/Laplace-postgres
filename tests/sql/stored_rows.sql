\set ECHO none
\pset format unaligned
\pset tuples_only on
SET client_min_messages=warning;
-- Request positions, exact content and access policy are shared by every
-- client of the native set reader; partition names are not part of its API.
-- The database is shared: leaves are IDs no other content holds, and every
-- statement is rolled back.
BEGIN;
-- Admit real atoms only inside this transaction. Include candidates on both
-- sides of the anchor and exclude the anchor's own stored row.
INSERT INTO entity(id,coord,hilbert)
SELECT laplace_cp_id(cp),point,laplace_hilbert4(point)
FROM generate_series(97,122) cp
CROSS JOIN LATERAL (SELECT ST_GeomFromEWKB(laplace_cp_coord_ewkb(cp)) AS point) p
ON CONFLICT (id) DO NOTHING;
DO $$ DECLARE
 anchor geometry:=ST_GeomFromEWKB(laplace_cp_coord_ewkb(109));
 h bigint:=laplace_hilbert4(anchor);
 skipped blake3:=laplace_cp_id(109);
BEGIN
 IF NOT laplace_is_atom_id(skipped) OR laplace_is_atom_id(laplace_text_id('abb')) THEN
  RAISE EXCEPTION 'atom predicate confused an atom and a composition';
 END IF;
 IF (WITH candidates AS MATERIALIZED (
       SELECT id,hilbert FROM entity WHERE laplace_is_atom_id(id)
         AND id<>skipped AND laplace_codepoint(id) IS NOT NULL
     ), expected AS (
       (SELECT * FROM candidates WHERE hilbert>=h ORDER BY hilbert,id LIMIT 3)
       UNION ALL
       (SELECT * FROM candidates WHERE hilbert<h ORDER BY hilbert DESC,id LIMIT 3)
     ), actual AS (
       SELECT id,hilbert FROM laplace_hilbert_neighbors(anchor,skipped,3,0::smallint)
     )
     SELECT (SELECT count(*) FROM actual)<3
       OR EXISTS (TABLE expected EXCEPT ALL TABLE actual)
       OR EXISTS (TABLE actual EXCEPT ALL TABLE expected)) THEN
  RAISE EXCEPTION 'tier zero Hilbert neighbors differ from visible stored atoms';
 END IF;
END $$;
ROLLBACK;

BEGIN;
CREATE FUNCTION pg_temp.leaf(n integer) RETURNS blake3 LANGUAGE sql IMMUTABLE
RETURN md5('Laplace check regression stored_rows leaf '||n)::blake3;
INSERT INTO entity(id,coord,hilbert)
SELECT laplace_compose(ARRAY[pg_temp.leaf(97),pg_temp.leaf(98),pg_temp.leaf(98)]),
       laplace_coord('abb'),laplace_hilbert('abb');
INSERT INTO physicality(entity,tier,path)
SELECT id,laplace_tier('abb'),laplace_path(ARRAY[pg_temp.leaf(97),pg_temp.leaf(98),pg_temp.leaf(98)])
FROM entity WHERE id=laplace_compose(ARRAY[pg_temp.leaf(97),pg_temp.leaf(98),pg_temp.leaf(98)]);
DO $$
DECLARE known blake3:=laplace_compose(ARRAY[pg_temp.leaf(97),pg_temp.leaf(98),pg_temp.leaf(98)]);
        missing blake3:='00000000000000000000000000000000';
        requested blake3[];
        wide mask256:='0000800000000000000000000000000180000000000000010000000000000000';
        altitude smallint:=laplace_tier('abb');
BEGIN
 requested:=ARRAY[known,missing,known];
 UPDATE physicality SET mask=wide WHERE entity=known;
 IF (SELECT array_agg(ordinal ORDER BY ordinal)
       FROM laplace_path_masks(ARRAY[known,known,missing,known],
                               ARRAY[altitude,(altitude+1)::smallint,altitude,altitude])
       WHERE tier=altitude AND mask256_send(mask)=mask256_send(wide))
      IS DISTINCT FROM ARRAY[1,4]::bigint[]
 OR (SELECT count(*) FROM laplace_path_masks(ARRAY[known,known],ARRAY[altitude,(altitude+1)::smallint]))<>1
 OR (SELECT count(*) FROM laplace_physicalities(requested)
       WHERE mask256_send(mask)=mask256_send(wide))<>2 THEN
   RAISE EXCEPTION 'path mask lost an upper word, tier or duplicate ordinal';
 END IF;
 BEGIN
   PERFORM * FROM laplace_path_masks(requested,ARRAY[altitude]);
   RAISE EXCEPTION 'tier vector length mismatch accepted';
 EXCEPTION WHEN invalid_parameter_value THEN NULL; END;
 IF EXISTS (
   SELECT FROM laplace_posting_stats(requested,true,true) s
   FULL JOIN laplace_salience_df(requested) d USING(ord)
   LEFT JOIN entity e ON e.id=requested[d.ord]
   WHERE d.ord IS NULL OR s.ord IS NULL OR s.mask IS DISTINCT FROM e.mask
     OR s.df IS DISTINCT FROM d.df OR s.total IS DISTINCT FROM d.total
     OR s.info_bits IS DISTINCT FROM d.info_bits)
 OR (SELECT array_agg(ord ORDER BY ord) FROM laplace_posting_stats(requested,true,false))
      IS DISTINCT FROM ARRAY[1,2,3]
 OR EXISTS(SELECT FROM laplace_posting_stats(requested,false,true) WHERE mask IS NOT NULL)
 OR EXISTS(SELECT FROM laplace_posting_stats(requested,true,false)
            WHERE df IS NOT NULL OR total IS NOT NULL OR info_bits IS NOT NULL)
 OR EXISTS(SELECT FROM laplace_posting_stats('{}'::blake3[],true,true)) THEN
   RAISE EXCEPTION 'posting projection changed evidence, missing keys or request positions';
 END IF;
 IF laplace_present_mask(requested) IS DISTINCT FROM ARRAY[true,false,true]
 OR (SELECT array_agg(ordinal ORDER BY ordinal) FROM laplace_known_files(requested))
     IS DISTINCT FROM ARRAY[1,3]::bigint[] THEN
   RAISE EXCEPTION 'index-only presence dropped duplicates or reported a missing row';
 END IF;
 IF laplace_id('abb') IS DISTINCT FROM laplace_compose(ARRAY[laplace_cp_id(97),laplace_cp_id(98),laplace_cp_id(98)]) THEN
  RAISE EXCEPTION 'stored-row fixture is not canonical';
 END IF;
 IF (SELECT array_agg(ordinal ORDER BY ordinal) FROM laplace_entities(requested))
    IS DISTINCT FROM ARRAY[1,3]::bigint[]
 OR (SELECT array_agg(ordinal ORDER BY ordinal) FROM laplace_physicalities(requested))
    IS DISTINCT FROM ARRAY[1,3]::bigint[] THEN
  RAISE EXCEPTION 'stored-row request positions or absent IDs changed';
 END IF;
 IF (SELECT array_agg(ordinal ORDER BY ordinal) FROM laplace_entity_points(requested))
    IS DISTINCT FROM ARRAY[1,3]::bigint[]
 OR EXISTS (SELECT FROM laplace_entity_points(requested) p
            FULL JOIN laplace_entity_coords(requested) c USING (ordinal)
            WHERE (p.id,p.x,p.y,p.z,p.m) IS DISTINCT FROM (c.id,c.x,c.y,c.z,c.m))
 OR EXISTS (SELECT FROM laplace_entity_points(ARRAY[]::blake3[]))
 OR EXISTS (SELECT FROM laplace_entity_points(NULL)) THEN
  RAISE EXCEPTION 'point-only lookup changed form or input positions';
 END IF;
 IF EXISTS(SELECT FROM laplace_entities(requested) r JOIN entity e ON e.id=r.id
           LEFT JOIN LATERAL (SELECT max(tier) AS tier FROM physicality WHERE entity=e.id) ph ON true
           WHERE r.tier<>ph.tier OR r.hilbert<>e.hilbert OR r.mask<>e.mask
              OR ST_AsEWKB(r.coord)<>ST_AsEWKB(e.coord))
 OR EXISTS(SELECT FROM laplace_physicalities(requested) r JOIN physicality p ON p.entity=r.entity
           WHERE r.tier<>p.tier OR mask256_send(r.mask) IS DISTINCT FROM mask256_send(p.mask)
              OR ST_AsEWKB(r.path)<>ST_AsEWKB(p.path)) THEN
  RAISE EXCEPTION 'stored-row carrier differs from PostgreSQL';
 END IF;
 IF EXISTS(SELECT FROM laplace_entities(ARRAY[]::blake3[]))
 OR EXISTS(SELECT FROM laplace_physicalities(ARRAY[]::blake3[]))
 OR EXISTS(SELECT FROM laplace_entities(NULL)) THEN
  RAISE EXCEPTION 'empty stored-row request has rows';
 END IF;
 -- The leaves have no entity rows. Their missing rows must not turn the
 -- parent's tier predicate into NULL and hide the whole frontier.
 IF (SELECT count(*) FROM laplace_containers(ARRAY[pg_temp.leaf(97),pg_temp.leaf(98)],'{}'::smallint[]))<>1
 OR (SELECT count(*) FROM laplace_containers(ARRAY[pg_temp.leaf(97),pg_temp.leaf(97),pg_temp.leaf(98)],'{}'::smallint[]))<>1
 OR EXISTS(SELECT FROM laplace_containers(ARRAY[pg_temp.leaf(97),pg_temp.leaf(99)],'{}'::smallint[]))
 OR EXISTS(SELECT FROM laplace_containers(ARRAY[]::blake3[],'{}'::smallint[]))
 OR EXISTS(SELECT FROM laplace_containers(ARRAY[pg_temp.leaf(97)],ARRAY[laplace_bank_bit('kind','claim')])) THEN
  RAISE EXCEPTION 'Native all-key containment lost the virtual floor, duplicates or mask restriction';
 END IF;
 UPDATE physicality SET mask=laplace_mask_slot('kind','claim') WHERE entity=known;
 IF (SELECT count(*) FROM laplace_containers(ARRAY[pg_temp.leaf(97)],ARRAY[laplace_bank_bit('kind','claim')]))<>1 THEN
  RAISE EXCEPTION 'Native container carrier mask was not applied';
 END IF;
 UPDATE physicality SET mask=laplace_mask_slot('kind','file') WHERE entity=known;
 IF NOT EXISTS (
   SELECT FROM laplace_library_page(
     (SELECT entity FROM physicality WHERE laplace_mask256_has(mask,3::smallint)
       AND entity < known ORDER BY entity DESC LIMIT 1), 1) r
   JOIN physicality p ON p.entity=r.entity AND p.tier=r.tier
   WHERE r.entity=known AND r.mask=laplace_mask_slot('kind','file')::mask256 AND ST_AsEWKB(r.path)=ST_AsEWKB(p.path))
 OR EXISTS (SELECT FROM laplace_library_page(known,1) WHERE entity<=known) THEN
   RAISE EXCEPTION 'library file mask, path, or exclusive page boundary changed';
 END IF;
 UPDATE physicality SET mask=laplace_mask_slot('kind','claim') WHERE entity=known;
END $$;
DO $$ DECLARE reader text:='laplace_check_stored_reader_'||pg_backend_pid(); denied boolean:=false;
  known blake3:=laplace_compose(ARRAY[pg_temp.leaf(97),pg_temp.leaf(98),pg_temp.leaf(98)]);
  a blake3:=pg_temp.leaf(97);
BEGIN
 EXECUTE format('CREATE ROLE %I',reader);
 EXECUTE format('GRANT USAGE ON SCHEMA public TO %I',reader);
 EXECUTE format('GRANT SELECT(id,coord,hilbert,mask) ON entity TO %I',reader);
 EXECUTE format('GRANT SELECT(entity,tier,path,mask) ON physicality TO %I',reader);
 EXECUTE format('SET LOCAL ROLE %I',reader);
 IF (SELECT count(*) FROM laplace_entities(ARRAY[known]))<>1
 OR (SELECT count(*) FROM laplace_physicalities(ARRAY[known]))<>1
 OR (SELECT count(*) FROM laplace_containers(ARRAY[a],'{}'::smallint[]))<>1 THEN
  RAISE EXCEPTION 'column-authorized reader lost stored rows';
 END IF;
 RESET ROLE;
 EXECUTE format('REVOKE SELECT(coord) ON entity FROM %I',reader);
 EXECUTE format('SET LOCAL ROLE %I',reader);
 IF (SELECT mask FROM laplace_posting_stats(ARRAY[known],true,false)) IS NULL THEN
   RAISE EXCEPTION 'mask lookup requires unrelated coordinate access';
 END IF;
 BEGIN
  PERFORM laplace_entities(ARRAY[known]);
 EXCEPTION WHEN insufficient_privilege THEN denied:=true;
 END;
 RESET ROLE;
 IF NOT denied THEN RAISE EXCEPTION 'stored-row reader bypassed column ACL'; END IF;
 denied:=false;
 EXECUTE format('REVOKE SELECT(mask) ON entity FROM %I',reader);
 EXECUTE format('SET LOCAL ROLE %I',reader);
 BEGIN
  PERFORM laplace_posting_stats(ARRAY[known],true,false);
 EXCEPTION WHEN insufficient_privilege THEN denied:=true;
 END;
 RESET ROLE;
 IF NOT denied THEN RAISE EXCEPTION 'posting projection bypassed mask ACL'; END IF;
END $$;
-- A claim vertex is nominated through the assertion index.
DO $$ DECLARE known blake3:=laplace_compose(ARRAY[pg_temp.leaf(97),pg_temp.leaf(98),pg_temp.leaf(98)]); BEGIN
 UPDATE physicality SET path=ST_SetPoint(path,0,
   ST_MakePoint(ST_X(ST_PointN(path,1)),ST_Y(ST_PointN(path,1)),ST_Z(ST_PointN(path,1)),1073741825))
 WHERE entity=known;
 IF (SELECT count(*) FROM laplace_attested(ARRAY[pg_temp.leaf(97)]))<>1 THEN
  RAISE EXCEPTION 'Native assertion index lost a claim vertex';
 END IF;
END $$;
ROLLBACK;

BEGIN;
SET LOCAL work_mem='64kB';
CREATE FUNCTION pg_temp.leaf(n integer) RETURNS blake3 LANGUAGE sql IMMUTABLE
RETURN md5('Laplace check regression stored_rows leaf '||n)::blake3;
-- One wide composition spans multiple input windows. Every chunk's GIN
-- nominations must still be checked against the complete constituent set.
CREATE TEMP TABLE wide_container AS
SELECT array_agg(pg_temp.leaf(i) ORDER BY i) ids FROM generate_series(10000,11999) i;
INSERT INTO entity(id,coord,hilbert)
SELECT laplace_compose(ids),coord,laplace_hilbert4(coord)
FROM wide_container CROSS JOIN LATERAL (
 SELECT ST_GeomFromEWKB(laplace_centroid4d_ewkb(ST_GeomFromEWKB(laplace_cp_coord_ewkb(i)))) coord
 FROM generate_series(10000,11999) i
) c;
INSERT INTO physicality(entity,tier,path)
SELECT laplace_compose(w.ids),1::smallint,laplace_path(w.ids)
FROM wide_container w JOIN entity e ON e.id=laplace_compose(w.ids);
DO $$ DECLARE ids blake3[]:=(SELECT w.ids FROM wide_container w); BEGIN
 IF (SELECT count(*) FROM laplace_containers(ids,'{}'::smallint[]))<>1
 OR (SELECT count(*) FROM laplace_holders(ids))<>1
 OR (SELECT count(*) FROM laplace_holders(ids,'{}',true))<>cardinality(ids)
 OR EXISTS(SELECT FROM laplace_containers(ids||ARRAY[pg_temp.leaf(12000)],'{}'::smallint[])) THEN
  RAISE EXCEPTION 'windowed all-key containment lost a complete match or admitted a partial match';
 END IF;
 IF (SELECT count(*) FROM laplace_entity_cooccurrence(decode(ids[1]::text,'hex'),cardinality(ids)))<>cardinality(ids)-1 THEN
  RAISE EXCEPTION 'cooccurrence discarded the wide path or restricted the peer set before scoring';
 END IF;
END $$;

-- The same two adjacent keys occur on every distinct path. The result
-- requests one peer, but its evidence must include every holder.
CREATE TEMP TABLE neighbors AS
 SELECT ARRAY[pg_temp.leaf(21000),pg_temp.leaf(21001),pg_temp.leaf(i)] AS parts
 FROM generate_series(30001,31025) i;
INSERT INTO entity(id,coord,hilbert)
 SELECT laplace_compose(parts),laplace_coord('abc'),laplace_hilbert('abc') FROM neighbors;
INSERT INTO physicality(entity,tier,path)
 SELECT laplace_compose(parts),1::smallint,laplace_path(parts) FROM neighbors;
DO $$ DECLARE anchor bytea:=decode(pg_temp.leaf(21000)::text,'hex');
              peer bytea:=decode(pg_temp.leaf(21001)::text,'hex');
BEGIN
 IF (SELECT paths FROM laplace_entity_adjacency(anchor,1) WHERE peer_id=peer) IS DISTINCT FROM 1025::bigint
 OR (SELECT co_paths FROM laplace_entity_cooccurrence(anchor,1026) WHERE peer_id=peer) IS DISTINCT FROM 1025::bigint THEN
  RAISE EXCEPTION 'limited output lost eligible path evidence';
 END IF;
END $$;

-- The explicit radius is independent of the page size. Count overlapping
-- windows and repeated occurrences only once per path. Trunks require opt-in.
CREATE TEMP TABLE scoped_containers AS
 SELECT tier, ARRAY[pg_temp.leaf(40000),pg_temp.leaf(40001),pg_temp.leaf(40002),
                    pg_temp.leaf(40001),pg_temp.leaf(40002),pg_temp.leaf(40003),
                    pg_temp.leaf(40004+tier)] parts FROM generate_series(1,8) x(tier);
INSERT INTO entity(id,coord,hilbert)
 SELECT laplace_compose(parts),laplace_coord('abcdefg'),laplace_hilbert('abcdefg') FROM scoped_containers;
INSERT INTO physicality(entity,tier,path)
 SELECT laplace_compose(parts),tier,laplace_path(parts) FROM scoped_containers;
DO $$ DECLARE anchor bytea:=decode(pg_temp.leaf(40002)::text,'hex');
BEGIN
 IF (SELECT sum(co_paths) FROM laplace_entity_cooccurrence(anchor,10)) IS DISTINCT FROM 16::numeric
 OR (SELECT sum(co_paths) FROM laplace_entity_cooccurrence(anchor,10,160,1::smallint,2048)) IS DISTINCT FROM 4::numeric
 OR (SELECT sum(co_paths) FROM laplace_entity_cooccurrence(anchor,10,160,6::smallint,2048)) IS DISTINCT FROM 24::numeric
 OR EXISTS (SELECT 1 FROM laplace_entity_cooccurrence(anchor,10)
            WHERE peer_id IN (decode(pg_temp.leaf(40009)::text,'hex'),decode(pg_temp.leaf(40010)::text,'hex')))
 OR (SELECT count(*) FROM laplace_entity_cooccurrence(anchor,10,160,8::smallint,1)
     WHERE co_paths=8 AND peer_id IN (decode(pg_temp.leaf(40001)::text,'hex'),
                                      decode(pg_temp.leaf(40003)::text,'hex')))<>2
 OR (SELECT count(*) FROM laplace_entity_cooccurrence(anchor,10,160,8::smallint,1))<>2 THEN
  RAISE EXCEPTION 'cooccurrence tier, radius or within-path multiplicity mismatch';
 END IF;
 BEGIN
  PERFORM * FROM laplace_entity_cooccurrence(anchor,10,160,8::smallint,0);
  RAISE EXCEPTION 'invalid cooccurrence radius accepted';
 EXCEPTION WHEN invalid_parameter_value THEN NULL;
 END;
END $$;
ROLLBACK;
