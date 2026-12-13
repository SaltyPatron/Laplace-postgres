\set ECHO none
\pset format unaligned
\pset tuples_only on
SET client_min_messages=warning;
-- Selected claims share Native set access, including qualification before fan.
-- The database is shared: leaves are IDs no other content holds, and every
-- statement is rolled back.
BEGIN;
CREATE FUNCTION pg_temp.leaf(n integer) RETURNS blake3 LANGUAGE sql IMMUTABLE
RETURN md5('Laplace check regression claims leaf '||n)::blake3;
CREATE TEMP TABLE selected_claim_fixture AS
SELECT label,ids,laplace_compose(ids) id FROM
 (VALUES('ab',ARRAY[97,98]),('acb',ARRAY[97,99,98]),('adb',ARRAY[97,100,98]),
        ('abb',ARRAY[97,98,98]),('af',ARRAY[97,102])) v(label,codepoints)
CROSS JOIN LATERAL (SELECT array_agg(pg_temp.leaf(cp) ORDER BY ordinal) ids
 FROM unnest(codepoints) WITH ORDINALITY u(cp,ordinal)) p;
INSERT INTO entity(id,coord,hilbert)
SELECT id,laplace_coord(label),laplace_hilbert(label) FROM selected_claim_fixture;
INSERT INTO physicality(entity,tier,path,mask)
SELECT f.id,laplace_tier(f.label),laplace_path(f.ids),laplace_mask_slot('kind','claim')
FROM selected_claim_fixture f;
-- An unscored claim exists but cannot consume a scored responder's place.
INSERT INTO consensus SELECT id,1550,60,0.06,5000000001 FROM selected_claim_fixture WHERE label<>'af';
DO $$
DECLARE a blake3:=pg_temp.leaf(97); b blake3:=pg_temp.leaf(98); c blake3:=pg_temp.leaf(99);
        keys blake3[];bits smallint[]:=ARRAY[laplace_bank_bit('kind','claim')];expected blake3;
BEGIN
 keys:=ARRAY[a,'00000000000000000000000000000000'::blake3,a,b];
 IF (SELECT count(*) FROM laplace_claims(ARRAY[a,b],NULL,bits,'{}'))<>4
 OR (SELECT count(*) FROM laplace_claims_each(keys,NULL,bits,'{}'))<>12
 OR (SELECT count(*) FROM laplace_claims_each(keys,2,bits,'{}'))<>6
 OR EXISTS(SELECT FROM laplace_claims_each(keys,NULL,bits,'{}') WHERE i=2 OR matches<>5000000001 OR rating<>1550 OR deviation<>60 OR volatility<>0.06)
 OR EXISTS(SELECT FROM laplace_claims_each(keys,0,bits,'{}')) THEN
  RAISE EXCEPTION 'Native scored claim selection lost complete sets, ordinals, fan or typed standings';
 END IF;
 SELECT id INTO expected FROM selected_claim_fixture WHERE label<>'af' ORDER BY id LIMIT 1;
 IF (SELECT entity FROM laplace_claims(ARRAY[a,b],1,bits,'{}')) IS DISTINCT FROM expected
 OR EXISTS(SELECT FROM laplace_claims_each(keys,1,bits,'{}') WHERE entity<>expected) THEN
  RAISE EXCEPTION 'Native bounded claims depend on heap order or count an unscored row';
 END IF;
 SELECT id INTO expected FROM selected_claim_fixture WHERE label NOT IN('af','acb') ORDER BY id LIMIT 1;
 IF (SELECT count(*) FROM laplace_claims_each(keys,NULL,bits,ARRAY[c]))<>9
 OR EXISTS(SELECT FROM laplace_claims_each(keys,1,bits,ARRAY[c]) WHERE entity<>expected)
 OR (SELECT count(*) FROM laplace_claims(ARRAY[a,b],NULL,bits,ARRAY[b]))<>3
 OR EXISTS(SELECT FROM laplace_claims(ARRAY[a,b],NULL,ARRAY[63::smallint],'{}')) THEN
  RAISE EXCEPTION 'Native middle/RLE refusal or mask qualification occurred after fan';
 END IF;
 -- Directed readers must qualify each input endpoint, not merely the parent
 -- nominated for a different input or a middle occurrence.
 IF (SELECT count(*) FROM laplace_claims_each(keys,NULL,bits,'{}',1::smallint))<>8
 OR EXISTS(SELECT FROM laplace_claims_each(keys,NULL,bits,'{}',1::smallint) WHERE i NOT IN(1,3))
 OR (SELECT count(*) FROM laplace_claims_each(keys,NULL,bits,'{}',2::smallint))<>4
 OR EXISTS(SELECT FROM laplace_claims_each(keys,NULL,bits,'{}',2::smallint) WHERE i<>4)
 OR (SELECT count(*) FROM laplace_claims_each(keys,NULL,bits,'{}',3::smallint))<>12
 OR (SELECT count(*) FROM laplace_claims_each(keys,1,bits,'{}',1::smallint))<>2
 OR EXISTS(SELECT FROM laplace_claims_each(ARRAY[c],NULL,bits,'{}',3::smallint))
 OR (SELECT count(*) FROM laplace_claims_each(ARRAY[c],NULL,bits,'{}',0::smallint))<>1
 OR EXISTS(SELECT FROM laplace_claims_each(keys,NULL,bits,'{}',NULL::smallint)) THEN
  RAISE EXCEPTION 'Native endpoint selection lost ordinals, fan, direction or confused middle membership';
 END IF;
 IF EXISTS((SELECT * FROM laplace_claims_each(keys,NULL,bits,'{}')
            EXCEPT ALL SELECT * FROM laplace_claims_each(keys,NULL,bits,'{}',0::smallint))
           UNION ALL (SELECT * FROM laplace_claims_each(keys,NULL,bits,'{}',0::smallint)
            EXCEPT ALL SELECT * FROM laplace_claims_each(keys,NULL,bits,'{}'))) THEN
  RAISE EXCEPTION 'Native directed overload changed complete membership results';
 END IF;
 BEGIN
  PERFORM * FROM laplace_claims_each(keys,NULL,bits,'{}',4::smallint);
  RAISE EXCEPTION 'invalid endpoint was accepted';
 EXCEPTION WHEN invalid_parameter_value THEN NULL;
 END;
 IF (SELECT count(*) FROM laplace_claims_each(keys,NULL,bits,'{}',1::smallint,NULL,0,ARRAY[b,b]))<>8
 OR (SELECT count(*) FROM laplace_claims_each(keys,NULL,bits,'{}',2::smallint,NULL,0,ARRAY[a]))<>4
 OR (SELECT count(*) FROM laplace_claims_each(keys,1,bits,'{}',1::smallint,ARRAY[c],3,ARRAY[b]))<>2
 OR EXISTS(SELECT FROM laplace_claims_each(keys,NULL,bits,'{}',1::smallint,NULL,0,ARRAY[c]))
 OR EXISTS(SELECT FROM laplace_claims_each(keys,NULL,bits,'{}',2::smallint,NULL,0,ARRAY[c]))
 OR EXISTS(SELECT FROM laplace_claims_each(keys,NULL,bits,'{}',1::smallint,NULL,0,'{}'::blake3[]))
 OR EXISTS((SELECT * FROM laplace_claims_each(keys,NULL,bits,'{}',1::smallint,NULL,0,NULL::blake3[])
             EXCEPT ALL SELECT * FROM laplace_claims_each(keys,NULL,bits,'{}',1::smallint))
            UNION ALL (SELECT * FROM laplace_claims_each(keys,NULL,bits,'{}',1::smallint)
             EXCEPT ALL SELECT * FROM laplace_claims_each(keys,NULL,bits,'{}',1::smallint,NULL,0,NULL::blake3[]))) THEN
  RAISE EXCEPTION 'Native opposite endpoints lost direction, input ordinals, null/empty scope, RLE, middle selection or qualification before fan';
 END IF;
 BEGIN
  PERFORM * FROM laplace_claims_each(keys,NULL,bits,'{}',3::smallint,NULL,0,ARRAY[b]);
  RAISE EXCEPTION 'undirected opposite endpoint was accepted';
 EXCEPTION WHEN invalid_parameter_value THEN NULL;
 END;
 IF (SELECT count(*) FROM laplace_claims_each(keys,NULL,bits,'{}',3::smallint,ARRAY[c]))<>3
 OR (SELECT count(*) FROM laplace_claims_each(keys,NULL,bits,'{}',3::smallint,ARRAY[c,pg_temp.leaf(100)]))<>6
 OR (SELECT count(*) FROM laplace_claims_each(keys,NULL,bits,'{}',3::smallint,ARRAY[b]))<>3
 OR EXISTS(SELECT FROM laplace_claims_each(keys,NULL,bits,'{}',3::smallint,ARRAY[a]))
 OR EXISTS(SELECT FROM laplace_claims_each(keys,NULL,bits,'{}',3::smallint,'{}'::blake3[]))
 OR (SELECT count(*) FROM laplace_claims_each(keys,NULL,bits,'{}',3::smallint,NULL::blake3[]))<>12
 OR (SELECT count(*) FROM laplace_claims_each(keys,1,bits,'{}',1::smallint,ARRAY[c]))<>2
 OR (SELECT count(*) FROM laplace_claims_each(keys,NULL,bits,'{}',3::smallint,
        ARRAY(SELECT pg_temp.leaf(i) FROM generate_series(1000,1600) i)||ARRAY[c]))<>3 THEN
  RAISE EXCEPTION 'Native indexed middle selection lost union, endpoint/RLE qualification, complete operand windows or fan';
 END IF;
 IF (SELECT count(*) FROM laplace_claims_each(keys,NULL,bits,'{}',3::smallint,NULL,3))<>9
 OR (SELECT count(*) FROM laplace_claims_each(keys,NULL,bits,'{}',3::smallint,NULL,2))<>3
 OR (SELECT count(*) FROM laplace_claims_each(keys,NULL,bits,'{}',3::smallint,NULL,NULL))<>12
 OR (SELECT count(*) FROM laplace_claims_each(keys,1,bits,'{}',1::smallint,ARRAY[b],3))<>2
 OR EXISTS(SELECT FROM laplace_claims_each(keys,NULL,bits,'{}',3::smallint,NULL,4)) THEN
  RAISE EXCEPTION 'Native logical arity selection lost RLE spans, input ordinals, complete shape or fan qualification';
 END IF;
 BEGIN
  PERFORM * FROM laplace_claims_each(keys,NULL,bits,'{}',3::smallint,NULL,-1);
  RAISE EXCEPTION 'negative arity was accepted';
 EXCEPTION WHEN invalid_parameter_value THEN NULL;
 END;
 IF EXISTS(SELECT FROM laplace_claims('{}'::blake3[],NULL,bits,'{}'))
 OR EXISTS(SELECT FROM laplace_claims_each(NULL,NULL,bits,'{}'))
 OR EXISTS(SELECT FROM laplace_claims_each(keys,NULL,NULL,'{}')) THEN
  RAISE EXCEPTION 'Native empty/null claim selection changed';
 END IF;
END $$;
DO $$
DECLARE a blake3:=pg_temp.leaf(97); b blake3:=pg_temp.leaf(98);
        w1 blake3:=md5('Laplace check regression claims witness-one')::blake3;
        w2 blake3:=md5('Laplace check regression claims witness-two')::blake3;
        ab blake3:=(SELECT id FROM selected_claim_fixture WHERE label='ab');
        acb blake3:=(SELECT id FROM selected_claim_fixture WHERE label='acb');
        keys blake3[]:=ARRAY[a,b];
        bits smallint[]:=ARRAY[laplace_bank_bit('kind','claim')];
BEGIN
 INSERT INTO attestation(claim,witness,lineage,games,tokens,score,"position",trust) VALUES
  (ab,w1,NULL,4,4,1.0,NULL,0.9),
  (acb,w2,NULL,4,4,0.0,NULL,0.9);
 IF (SELECT count(DISTINCT entity) FROM laplace_claims_each(keys,NULL,bits,'{}',0::smallint,NULL,0,NULL,ARRAY[w1]))<>1
 OR EXISTS(SELECT FROM laplace_claims_each(keys,NULL,bits,'{}',0::smallint,NULL,0,NULL,ARRAY[w1]) WHERE entity<>ab OR rating<=1500)
 OR (SELECT count(DISTINCT entity) FROM laplace_claims_each(keys,NULL,bits,'{}',0::smallint,NULL,0,NULL,ARRAY[w2]))<>1
 OR EXISTS(SELECT FROM laplace_claims_each(keys,NULL,bits,'{}',0::smallint,NULL,0,NULL,ARRAY[w2]) WHERE entity<>acb OR rating>=1500)
 OR EXISTS(SELECT FROM laplace_claims_each(keys,NULL,bits,'{}',0::smallint,NULL,0,NULL,'{}'::blake3[]))
 OR EXISTS((SELECT * FROM laplace_claims_each(keys,NULL,bits,'{}',0::smallint,NULL,0,NULL))
            EXCEPT ALL SELECT * FROM laplace_claims_each(keys,NULL,bits,'{}',0::smallint,NULL,0,NULL,NULL::blake3[]))
 OR EXISTS((SELECT * FROM laplace_claims_each(keys,NULL,bits,'{}',0::smallint,NULL,0,NULL,NULL::blake3[]))
            EXCEPT ALL SELECT * FROM laplace_claims_each(keys,NULL,bits,'{}',0::smallint,NULL,0,NULL)) THEN
  RAISE EXCEPTION 'Witness-scoped laplace_claims_each failed isolation or unscoped parity';
 END IF;
END $$;
-- The strongest claim and the smallest ID among tied runners-up are
-- deliberately late in heap order. Change input multiplicity and direction.
CREATE TEMP TABLE rank_fixture AS
SELECT i, ids, laplace_compose(ids) id
FROM generate_series(1,513) i
CROSS JOIN LATERAL (SELECT ARRAY[pg_temp.leaf(-1),pg_temp.leaf(i+4096),pg_temp.leaf(-2)] ids) f;
INSERT INTO entity(id,coord,hilbert)
SELECT id,laplace_coord('abc'),laplace_hilbert('abc') FROM rank_fixture;
INSERT INTO physicality(entity,tier,path,mask)
SELECT id,1,laplace_path(ids),laplace_mask_slot('kind','claim')
FROM rank_fixture ORDER BY i=513,id DESC;
INSERT INTO consensus
SELECT id,CASE WHEN i=513 THEN 1900 ELSE 1600 END,50,0.06,1 FROM rank_fixture;
DO $$
DECLARE a blake3:=pg_temp.leaf(-1); b blake3:=pg_temp.leaf(-2);
        bits smallint[]:=ARRAY[laplace_bank_bit('kind','claim')];
        expected blake3[]; width integer;
BEGIN
 SELECT array_agg(id ORDER BY i=513 DESC,id) INTO expected FROM rank_fixture;
 FOREACH width IN ARRAY ARRAY[1,4,63,64,65,256,512,513] LOOP
  IF (SELECT array_agg(entity ORDER BY ordinality) FROM laplace_claims(ARRAY[a,b],width,bits,'{}') WITH ORDINALITY)
     IS DISTINCT FROM expected[1:width] OR
     (SELECT count(*) FROM (SELECT i FROM laplace_claims_each(ARRAY[a,b,a],width,bits,'{}',3::smallint)
           WITH ORDINALITY GROUP BY i HAVING array_agg(entity ORDER BY ordinality)=expected[1:width]) correct)<>3 THEN
   RAISE EXCEPTION 'Fan % applied before the complete standing order',width;
  END IF;
 END LOOP;
END $$;
ROLLBACK;
