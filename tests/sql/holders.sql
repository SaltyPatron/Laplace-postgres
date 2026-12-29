\set ECHO none
\pset format unaligned
\pset tuples_only on
SET client_min_messages=warning;
-- The same complete containment sets serve CLI, MCP and managed consumers.
-- The database is shared: leaves are IDs no other content holds, and every
-- statement is rolled back.
BEGIN;
CREATE FUNCTION pg_temp.leaf(n integer) RETURNS blake3 LANGUAGE sql IMMUTABLE
RETURN md5('Laplace check regression holders leaf '||n)::blake3;
CREATE TEMP TABLE holder_fixture(label text,id blake3,claim boolean);
INSERT INTO holder_fixture SELECT value,laplace_compose(ARRAY[pg_temp.leaf(ascii(substr(value,1,1))),pg_temp.leaf(ascii(substr(value,2,1)))]),claim
FROM (VALUES('ab',true),('ac',true),('ad',false),('bb',false),('bc',true)) v(value,claim);
INSERT INTO entity(id,coord,hilbert)
SELECT id,laplace_coord(label),laplace_hilbert(label) FROM holder_fixture;
INSERT INTO physicality(entity,tier,path,mask)
SELECT f.id,laplace_tier(f.label),laplace_path(ARRAY[
 pg_temp.leaf(ascii(substr(f.label,1,1))),pg_temp.leaf(ascii(substr(f.label,2,1)))]),
 CASE WHEN f.label='ab' THEN
      laplace_mask256_merge(laplace_mask256_slot('kind','claim'),
      laplace_mask256_merge(laplace_mask256_slot('chess_phase','opening'),
      laplace_mask256_merge(laplace_mask256_slot('chess_black','b_material_ahead'),
      laplace_mask256_merge(laplace_mask256_slot('chess_variant','standard'),
      laplace_mask256_merge(laplace_mask256_slot('math_form','linear'),
                            laplace_mask256_slot('math_domain','computability'))))))
      WHEN f.claim THEN laplace_mask256_slot('kind','claim') ELSE 0::bigint::mask256 END
FROM holder_fixture f;
INSERT INTO consensus SELECT id,1550,60,0.06,7 FROM holder_fixture WHERE claim;
DO $$
DECLARE a blake3:=pg_temp.leaf(97); b blake3:=pg_temp.leaf(98); c blake3:=pg_temp.leaf(99);
        ab blake3:=(SELECT id FROM holder_fixture WHERE label='ab');
        keys blake3[]; before_scans bigint; after_scans bigint;
        required_bits smallint[]:=ARRAY[0,64,127,128,192,239,64]::smallint[];
BEGIN
 keys:=ARRAY[a,b,a,'00000000000000000000000000000000'::blake3];
 IF (SELECT array_agg(entity) FROM laplace_holders_with_standings(keys,'{}',false,-1::smallint,-1,
       3::smallint,NULL,0::smallint,NULL,2)) IS DISTINCT FROM ARRAY[ab]
 OR EXISTS (SELECT FROM laplace_holders_with_standings(ARRAY[b,b],'{}',false,-1::smallint,-1,
       3::smallint,NULL,0::smallint,NULL,2))
 OR EXISTS (SELECT FROM laplace_holders_with_standings(keys,'{}',false,-1::smallint,-1,
       3::smallint,NULL,0::smallint,'{}'::blake3[],2))
 OR (SELECT count(*) FROM laplace_holders_with_standings(ARRAY[a,b,c,a],'{}',false,-1::smallint,-1,
       1::smallint,NULL,0::smallint,NULL,2) WHERE rating=1550 AND matches=7)<>3
 OR (SELECT array_agg(entity) FROM laplace_holders_with_standings(
       ARRAY[a] || ARRAY(SELECT pg_temp.leaf(i) FROM generate_series(1000,2024) i) || ARRAY[b],
       '{}',false,-1::smallint,-1,3::smallint,NULL,0::smallint,NULL,2)) IS DISTINCT FROM ARRAY[ab]
 OR EXISTS (SELECT FROM laplace_holders_with_standings(ARRAY[a,b,c,a],'{}',false,-1::smallint,-1,
       3::smallint,NULL,0::smallint,NULL,3))
 THEN RAISE EXCEPTION 'joint holder projection lost scope, multiplicity or standings'; END IF;
 -- The two keys share one claim and each has its own other claim.
 -- Both occurrences of a must survive the batched standing lookup.
 IF EXISTS (
   WITH expected(i,entity) AS (
     SELECT k.i,f.id FROM unnest(keys) WITH ORDINALITY k(key,i)
     CROSS JOIN holder_fixture f WHERE f.claim AND
       ((k.key=a AND f.label IN ('ab','ac')) OR (k.key=b AND f.label IN ('ab','bc')))),
   got AS (SELECT i,entity FROM laplace_claims_each(keys,2::bigint,'{}','{}',0::smallint))
   (SELECT * FROM expected EXCEPT ALL SELECT * FROM got)
   UNION ALL (SELECT * FROM got EXCEPT ALL SELECT * FROM expected)
 ) THEN RAISE EXCEPTION 'batched claim frontier lost membership or duplicate ordinals'; END IF;
 SELECT coalesce(sum(seq_scan),0) INTO before_scans FROM pg_stat_xact_all_tables
 WHERE relid IN(SELECT inhrelid FROM pg_inherits WHERE inhparent='physicality'::regclass);
 -- Governed slots across all four words. Repeated bit
 -- requirements are idempotent, repeated request positions are independent.
 IF (SELECT array_agg(entity) FROM laplace_containers(ARRAY[a],required_bits)) IS DISTINCT FROM ARRAY[ab]
 OR (SELECT array_agg(ordinal ORDER BY ordinal) FROM laplace_holders(keys,'{}',true,-1::smallint,-1,1::smallint,required_bits,3::smallint)
     WHERE entity=ab AND NOT hub) IS DISTINCT FROM ARRAY[1,2,3]::bigint[]
 OR (SELECT count(*) FROM laplace_holders_with_standings(keys,'{}',true,-1::smallint,-1,1::smallint,required_bits,3::smallint)
     WHERE entity=ab AND rating=1550 AND matches=7)<>3
 OR (SELECT sum(claims) FROM laplace_holder_counts(keys,-1::smallint,1::smallint,required_bits,3::smallint)) IS DISTINCT FROM 3::numeric
 OR (SELECT array_agg(i ORDER BY i) FROM laplace_claims_each(keys,NULL,required_bits,'{}',3::smallint))
    IS DISTINCT FROM ARRAY[1,2,3]::bigint[]
 OR EXISTS(SELECT FROM laplace_claims_each(keys,NULL,array_append(required_bits,238::smallint),'{}',3::smallint))
 OR EXISTS(SELECT FROM laplace_containers(ARRAY[a],ARRAY[255]::smallint[])) THEN
  RAISE EXCEPTION 'physicality GIN lost a mask word, an ordinal, or a standing';
 END IF;
 BEGIN
  PERFORM laplace_containers(ARRAY[a],ARRAY[256]::smallint[]);
  RAISE EXCEPTION 'out-of-range physicality bit was treated as no results';
 EXCEPTION WHEN invalid_parameter_value THEN NULL;
 END;
 IF (SELECT count(*) FROM laplace_holders(keys))<>5
 OR EXISTS(SELECT FROM laplace_holders(keys) WHERE ordinal<>0 OR hub)
 OR (SELECT count(*) FROM laplace_holders(keys,ARRAY[c]))<>2
 OR (SELECT count(*) FROM laplace_holders(keys,'{}',true))<>9
 OR (SELECT count(*) FROM laplace_holders(keys,'{}',false,laplace_tier('ab')::smallint))<>0 THEN
  RAISE EXCEPTION 'Native union/per-part/required/floor containment changed';
 END IF;
 -- Equality at the boundary is complete. Overflow emits a hub marker for
 -- that kind and key only, with no arbitrary subset of its carriers.
 IF (SELECT count(*) FROM laplace_holders(keys,'{}',true,-1::smallint,2))<>9
 OR EXISTS(SELECT FROM laplace_holders(keys,'{}',true,-1::smallint,2) WHERE hub)
 OR (SELECT count(*) FROM laplace_holders(keys,'{}',true,-1::smallint,1) WHERE hub AND kind=1)<>3
 OR (SELECT count(*) FROM laplace_holders(keys,'{}',true,-1::smallint,1) WHERE NOT hub AND kind=0)<>3
 OR EXISTS(SELECT FROM laplace_holders(keys,'{}',true,-1::smallint,1) WHERE NOT hub AND kind=1)
 OR EXISTS(SELECT FROM laplace_holders(keys,'{}',true,-1::smallint,1) WHERE hub AND (entity IS NOT NULL OR path IS NOT NULL OR tier IS NOT NULL OR mask IS NOT NULL))
 OR (SELECT count(*) FROM laplace_holders(keys,'{}',true,-1::smallint,0))<>6
 OR (SELECT count(*) FROM laplace_holders(keys,'{}',true,-1::smallint,0,1::smallint))<>3 THEN
  RAISE EXCEPTION 'Native cap lost exact key/kind boundary or duplicate request positions';
 END IF;
 IF EXISTS(SELECT FROM laplace_holders('{}'::blake3[]))
 OR EXISTS(SELECT FROM laplace_holders(keys,ARRAY[c,a,b]))
 OR (SELECT count(*) FROM laplace_holders(ARRAY[b,b],ARRAY[c],true))<>2 THEN
  RAISE EXCEPTION 'Native empty or required-key selection changed';
 END IF;
 -- laplace_holder_counts must return claims (kind=1) in claims and observations (kind=0) in observations.
 IF EXISTS(SELECT FROM laplace_holder_counts(ARRAY[a,c]) WHERE (id=a AND (claims<>2 OR observations<>1)) OR (id=c AND (claims<>2 OR observations<>0))) THEN
  RAISE EXCEPTION 'Native holder_counts swapped or miscounted claims vs observations';
 END IF;
 IF (SELECT array_agg(ordinal ORDER BY ordinal) FROM laplace_standings(
    ARRAY[ab,'00000000000000000000000000000000'::blake3,ab])) IS DISTINCT FROM ARRAY[1,3]::bigint[]
 OR EXISTS(SELECT FROM laplace_standings(ARRAY[ab]) WHERE rating<>1550 OR deviation<>60 OR volatility<>0.06 OR matches<>7) THEN
  RAISE EXCEPTION 'Native standing read lost typed values, absent IDs or duplicate positions';
 END IF;
 SELECT coalesce(sum(seq_scan),0) INTO after_scans FROM pg_stat_xact_all_tables
 WHERE relid IN(SELECT inhrelid FROM pg_inherits WHERE inhparent='physicality'::regclass);
 IF after_scans<>before_scans THEN RAISE EXCEPTION 'Native holders used a sequential table scan'; END IF;
END $$;
-- One key exceeds the claim cap only. Another exceeds the observation
-- cap only. The last has a single distinct holder at two altitudes.
CREATE TEMP TABLE split_holders AS
SELECT k, n, n<=claims AS claim, ARRAY[pg_temp.leaf(k),pg_temp.leaf(4000+n)] parts
FROM (VALUES (3001,5,1),(3002,1,3),(3003,0,1)) v(k,claims,observations)
CROSS JOIN LATERAL generate_series(1,claims+observations) n;
INSERT INTO entity(id,coord,hilbert)
 SELECT laplace_compose(parts),laplace_coord('xy'),laplace_hilbert('xy') FROM split_holders;
INSERT INTO physicality(entity,tier,path,mask)
 SELECT laplace_compose(parts),t,laplace_path(parts),
        CASE WHEN claim THEN laplace_mask_slot('kind','claim') ELSE 0 END
 FROM split_holders CROSS JOIN LATERAL generate_series(1,CASE WHEN k=3003 THEN 2 ELSE 1 END) t;
INSERT INTO consensus SELECT laplace_compose(parts),1550,60,0.06,7 FROM split_holders WHERE claim;
DO $$ DECLARE keys blake3[]:=ARRAY[pg_temp.leaf(3001),pg_temp.leaf(3002),pg_temp.leaf(3003),pg_temp.leaf(3001)];
BEGIN
 IF EXISTS (
  WITH actual AS (
    SELECT ordinal,kind,hub FROM laplace_holders_with_standings(keys,'{}',true,-1::smallint,1,
      3::smallint,NULL,0::smallint,NULL,NULL::smallint,NULL::smallint[])
  ), expected AS (VALUES (1,1,true),(1,0,false),(2,1,false),(2,0,true),(3,0,false),(4,1,true),(4,0,false))
  (TABLE actual EXCEPT ALL TABLE expected) UNION ALL (TABLE expected EXCEPT ALL TABLE actual)
 ) THEN RAISE EXCEPTION 'partial claim counts or repeated tiers retired a visible observation'; END IF;
END $$;
DO $$ DECLARE reader text:='laplace_check_holder_reader_'||pg_backend_pid(); denied boolean:=false;
  a blake3:=pg_temp.leaf(97); ab blake3:=(SELECT id FROM holder_fixture WHERE label='ab');
BEGIN
 EXECUTE format('CREATE ROLE %I',reader);
 EXECUTE format('GRANT USAGE ON SCHEMA public TO %I',reader);
 EXECUTE format('GRANT SELECT(entity,path,tier,mask) ON physicality TO %I',reader);
 EXECUTE format('GRANT SELECT(claim,rating,deviation,volatility,matches) ON consensus TO %I',reader);
 EXECUTE format('SET LOCAL ROLE %I',reader);
 IF (SELECT count(*) FROM laplace_holders(ARRAY[a]))<>3
 OR (SELECT count(*) FROM laplace_standings(ARRAY[ab]))<>1 THEN
  RAISE EXCEPTION 'column-authorized Native holder or standing reader lost rows';
 END IF;
 RESET ROLE;
 EXECUTE format('REVOKE SELECT(path) ON physicality FROM %I',reader);
 EXECUTE format('SET LOCAL ROLE %I',reader);
 BEGIN PERFORM laplace_holders(ARRAY[a]);
 EXCEPTION WHEN insufficient_privilege THEN denied:=true; END;
 RESET ROLE;
 IF NOT denied THEN RAISE EXCEPTION 'Native holder reader bypassed path ACL'; END IF;
 EXECUTE format('GRANT SELECT(path) ON physicality TO %I',reader);
 EXECUTE format('REVOKE SELECT(rating) ON consensus FROM %I',reader);
 EXECUTE format('SET LOCAL ROLE %I',reader);denied:=false;
 BEGIN PERFORM laplace_standings(ARRAY[ab]);
 EXCEPTION WHEN insufficient_privilege THEN denied:=true; END;
 RESET ROLE;
 IF NOT denied THEN RAISE EXCEPTION 'Native standing reader bypassed rating ACL'; END IF;
END $$;
ROLLBACK;
