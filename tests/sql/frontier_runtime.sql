\set ECHO none
\pset format unaligned
\pset tuples_only on
SET client_min_messages = warning;
BEGIN;
-- Exercise the complete Native traversal across the real partition layout,
-- rather than timing only one geometry predicate. The deployed database holds
-- real content, so every stored word here is a canonical composition of
-- leaves unique to this case: a shared first leaf and one leaf of its own.
-- The missing IDs are lookup keys, not entities.
CREATE FUNCTION pg_temp.leaf(n integer) RETURNS blake3 LANGUAGE sql IMMUTABLE
RETURN md5('Laplace check regression frontier_runtime leaf '||n)::blake3;
CREATE TEMP TABLE frontier_words AS
SELECT content,laplace_compose(ARRAY[pg_temp.leaf(0),pg_temp.leaf(i+1)]) AS id,
       laplace_path(ARRAY[pg_temp.leaf(0),pg_temp.leaf(i+1)]) AS path
FROM (SELECT i,'lpcheckfrontier' || chr(97 + i % 26) || chr(97 + (i / 26) % 26) || chr(97 + (i / 676) % 26) AS content
      FROM generate_series(0,16999) i) w;
INSERT INTO public.entity(id,coord,hilbert)
SELECT id,laplace_coord(content),laplace_hilbert(content) FROM frontier_words;
INSERT INTO public.physicality(entity,tier,path)
SELECT id,1,path FROM frontier_words;
SET LOCAL work_mem='16MB';
DO $$
DECLARE found bigint;
BEGIN
  SELECT count(*) INTO found FROM laplace_attribution(
    ARRAY(SELECT md5(i::text)::blake3 FROM generate_series(100001,220000) i));
  IF found <> 0 THEN RAISE EXCEPTION 'missing frontier acquired witness evidence'; END IF;
END $$;
-- Mix true and absent IDs across several index arrays. Duplicate requests
-- return a single path per identity. Exclude a portion of each heap page to
-- exercise the identity recheck when work_mem forces lossy bitmaps.
SET LOCAL work_mem='64kB';
DO $$
DECLARE delta bigint;
BEGIN
 WITH expected AS MATERIALIZED (
   SELECT id,ST_AsEWKB(path) AS bytes FROM frontier_words
   WHERE get_byte(decode(id::text,'hex'),0) % 2 = 0
 ), actual AS MATERIALIZED (
   SELECT entity,ST_AsEWKB(path) AS bytes FROM laplace_paths(
     ARRAY(SELECT id FROM expected UNION ALL SELECT id FROM expected
           UNION ALL SELECT md5(i::text)::blake3 FROM generate_series(100001,235000) i))
 ), diff AS (
   (TABLE actual EXCEPT ALL TABLE expected) UNION ALL
   (TABLE expected EXCEPT ALL TABLE actual)
 )
 SELECT count(*) INTO delta FROM diff;
 IF delta <> 0 THEN RAISE EXCEPTION 'multi-array path set differs by % rows',delta; END IF;
END $$;
-- A dense frontier must also retain genuine matches across multiple transfer
-- windows. Annotate each fixture word's first leaf as an assertion.
UPDATE public.physicality p SET path=ST_SetPoint(p.path,0,ST_MakePoint(
 ST_X(ST_PointN(p.path,1)),ST_Y(ST_PointN(p.path,1)),ST_Z(ST_PointN(p.path,1)),
 ST_M(ST_PointN(p.path,1))+1073741824))
FROM frontier_words w WHERE p.entity=w.id;
SET LOCAL work_mem='64kB';
DO $$ DECLARE found bigint; BEGIN
 SELECT count(*) INTO found FROM laplace_attested(
  ARRAY[pg_temp.leaf(0)] || ARRAY(SELECT md5(i::text)::blake3 FROM generate_series(100001,105000) i));
 IF found<>17000 THEN RAISE EXCEPTION 'dense frontier lost true matches or repeated a transfer window: %',found; END IF;
END $$;
-- One real parent introduces a large member dictionary. Sparse exact seeks
-- must union matches across every transfer window and emit this parent once.
-- Build its ID, coordinate and Hilbert key through the Native composition API.
DO $$
DECLARE ids blake3[]; coords geometry[]; parent blake3; path geometry;
        projection record; child_tier smallint; index_id oid; found bigint; memory text; endpoint smallint;
BEGIN
 SELECT array_agg(e.id ORDER BY e.id),array_agg(e.coord ORDER BY e.id),1::smallint
 INTO ids,coords,child_tier FROM frontier_words w JOIN public.entity e ON e.id=w.id;
 parent:=laplace_compose(ids); path:=laplace_path(ids);
 path:=ST_SetPoint(path,0,ST_MakePoint(ST_X(ST_PointN(path,1)),ST_Y(ST_PointN(path,1)),
   ST_Z(ST_PointN(path,1)),ST_M(ST_PointN(path,1))+1073741824));
 SELECT * INTO projection FROM laplace_project_path(parent,path,ids,coords);
 INSERT INTO public.entity(id,coord,hilbert)
 VALUES(parent,ST_GeomFromEWKB(projection.coord_ewkb),projection.hilbert);
 INSERT INTO public.physicality(entity,tier,path,mask)
 VALUES(parent,child_tier+1,path,laplace_mask_slot('kind','claim'));
 INSERT INTO public.consensus
 SELECT parent,s.rating,s.deviation,s.volatility,s.matches FROM laplace_series(
   ARRAY[laplace_cp_id(102)],ARRAY[1::bigint],ARRAY[1::float8],ARRAY[1::float8]) s;
 FOR index_id IN SELECT i.indexrelid FROM pg_catalog.pg_index i
   JOIN pg_catalog.pg_class c ON c.oid=i.indexrelid
   JOIN pg_catalog.pg_am a ON a.oid=c.relam
   WHERE i.indrelid=(SELECT tableoid FROM public.physicality WHERE entity=parent) AND a.amname='gin'
 LOOP PERFORM public.laplace_clean_pending_list(index_id::regclass); END LOOP;
 FOREACH memory IN ARRAY ARRAY['64kB','16MB'] LOOP
   PERFORM set_config('work_mem',memory,true);
   SELECT count(*) INTO found FROM public.laplace_holders(
     ids[1:513] || ARRAY(SELECT md5(i::text)::blake3 FROM generate_series(100001,100487) i)) h
   WHERE h.entity=parent;
   IF found<>1 THEN RAISE EXCEPTION 'sparse frontier lost or repeated its canonical parent under %: %',memory,found; END IF;
   FOR endpoint IN 1..3 LOOP
     SELECT count(*) INTO found FROM public.laplace_claims_each(
       ids[1:513] || ids[17000:17000] || ARRAY(SELECT md5(i::text)::blake3 FROM generate_series(100001,100487) i),
       NULL::bigint,'{}'::smallint[],'{}'::blake3[],endpoint::smallint) c WHERE c.entity=parent;
     IF found<>(CASE WHEN endpoint=3 THEN 2 ELSE 1 END) THEN
       RAISE EXCEPTION 'endpoint set changed input ordinals under %, direction %: %',memory,endpoint,found;
     END IF;
   END LOOP;
   FOR endpoint IN 1..2 LOOP
     SELECT count(*) INTO found FROM public.laplace_claims_each(
       ids[1:513] || ids[17000:17000] || ARRAY(SELECT md5(i::text)::blake3 FROM generate_series(100001,100487) i),
       NULL::bigint,'{}'::smallint[],'{}'::blake3[],endpoint::smallint,NULL::blake3[],NULL::bigint,
       ARRAY(SELECT md5(i::text)::blake3 FROM generate_series(110001,111000) i) ||
       CASE WHEN endpoint=1 THEN ids[17000:17000] ELSE ids[1:1] END) c WHERE c.entity=parent;
     IF found<>1 THEN
       RAISE EXCEPTION 'opposite endpoint intersection lost complete transfer windows or RLE under %, direction %: %',memory,endpoint,found;
     END IF;
   END LOOP;
 END LOOP;
END $$;
ROLLBACK;
SELECT 'frontier runtime: complete traversal over 17000 canonical paths passed';
