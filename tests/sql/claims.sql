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
 IF (SELECT array_agg(i ORDER BY i) FROM laplace_claims_each_to_goal(
        keys,1,bits,'{}',3::smallint,NULL,0,ARRAY[b],NULL,NULL,NULL,NULL))
       IS DISTINCT FROM ARRAY[1,3]::bigint[]
 OR EXISTS(SELECT FROM laplace_claims_each_to_goal(
        keys,1,bits,'{}',3::smallint,NULL,0,ARRAY[c],NULL,NULL,NULL,NULL))
 OR EXISTS(SELECT FROM laplace_claims_each_to_goal(
        keys,1,bits,'{}',3::smallint,NULL,0,ARRAY[b],'{}',NULL,NULL,NULL)) THEN
   RAISE EXCEPTION 'goal qualification lost input ordinals, position or scope';
 END IF;
 IF (SELECT count(*) FROM laplace_lexical_holders(ARRAY[b,b],ARRAY[c,c,b],NULL,3,3,2))<>6
 OR (SELECT count(DISTINCT (language_ordinal,ordinal))
       FROM laplace_lexical_holders(ARRAY[b,b],ARRAY[c,c,b],NULL,3,3,2))<>6
 OR EXISTS(SELECT FROM laplace_lexical_holders(ARRAY[b,b],ARRAY[c,c,b],NULL,3,3,2) h
           JOIN selected_claim_fixture f ON f.id=h.entity
           WHERE f.label<>CASE WHEN language_ordinal=3 THEN 'abb' ELSE 'acb' END)
 OR EXISTS(SELECT FROM laplace_lexical_holders(ARRAY[b],ARRAY[c],'{}',3,3,2))
 OR EXISTS(SELECT FROM laplace_lexical_holders(ARRAY[b],ARRAY[c],NULL,3,2,3)) THEN
   RAISE EXCEPTION 'lexical batch lost repeated keys, logical roles, arity or scope';
 END IF;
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
 OR (SELECT count(*) FROM laplace_claims_each(keys,NULL,bits,ARRAY[b,b],3::smallint,ARRAY[b,c,c]))<>3
 OR (SELECT count(*) FROM laplace_claims_each(ARRAY[a],NULL,bits,ARRAY[c],3::smallint,ARRAY[b,c]))<>1
 OR EXISTS(SELECT FROM laplace_claims_each(keys,NULL,bits,'{}',3::smallint,ARRAY[a]))
 OR EXISTS(SELECT FROM laplace_claims_each(keys,NULL,bits,'{}',3::smallint,'{}'::blake3[]))
 OR (SELECT count(*) FROM laplace_claims_each(keys,NULL,bits,'{}',3::smallint,NULL::blake3[]))<>12
 OR (SELECT count(*) FROM laplace_claims_each(keys,1,bits,'{}',1::smallint,ARRAY[c]))<>2
 OR (SELECT count(*) FROM laplace_claims_each(
        ARRAY(SELECT pg_temp.leaf(i) FROM generate_series(1000,1600) i)||keys,
        NULL,bits,'{}',3::smallint,ARRAY[b,c]))<>6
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
 IF (SELECT count(*) FROM laplace_lexical_holders(ARRAY[b],ARRAY[pg_temp.leaf(99)],ARRAY[w2],3,3,2))<>1
 OR EXISTS(SELECT FROM laplace_lexical_holders(ARRAY[b],ARRAY[pg_temp.leaf(99)],ARRAY[w1],3,3,2)) THEN
   RAISE EXCEPTION 'lexical authorization changed';
 END IF;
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
-- The summary is directed. A long, repeated path can be stronger than a
-- more frequently attested short path. A middle occurrence is not an endpoint.
DO $$
DECLARE x blake3:=pg_temp.leaf(-10); y blake3:=pg_temp.leaf(-11);
        marker blake3:=laplace_cp_id(97); ids blake3[]; claim_id blake3;
        summary record;
BEGIN
 FOR j IN 1..2 LOOP
  ids:=CASE WHEN j=1 THEN ARRAY[x,laplace_cp_id(98),y]
            ELSE ARRAY[x]||array_fill(marker,ARRAY[80])||ARRAY[y] END;
  claim_id:=laplace_compose(ids);
  INSERT INTO entity(id,coord,hilbert) VALUES (claim_id,laplace_coord('abc'),laplace_hilbert('abc'));
  INSERT INTO physicality(entity,tier,path,mask)
   VALUES (claim_id,1,laplace_path(ids),laplace_mask_slot('kind','claim'));
  INSERT INTO consensus VALUES (claim_id,CASE WHEN j=1 THEN 1500 ELSE 1900 END,50,0.06,CASE WHEN j=1 THEN 1000 ELSE 5 END);
 END LOOP;
 SELECT * INTO STRICT summary FROM laplace_relation_summary(blake3_send(x),blake3_send(y));
 IF summary.plane IS DISTINCT FROM 'relation' OR summary.matches IS DISTINCT FROM 5
    OR summary.relation IS DISTINCT FROM 'a' THEN
  RAISE EXCEPTION 'Summary lost strongest direct relationship or its predicate: %', summary;
 END IF;
 IF EXISTS (SELECT FROM (VALUES(y,x),(x,x),(x,marker),(x,pg_temp.leaf(-12))) v(lhs,rhs)
   CROSS JOIN LATERAL laplace_relation_summary(blake3_send(lhs),blake3_send(rhs)) s
   WHERE s.verdict IS DISTINCT FROM 'unattested' OR s.matches IS NOT NULL OR s.relation IS NOT NULL) THEN
  RAISE EXCEPTION 'Summary invented a reverse, reflexive, middle or unrelated relationship';
 END IF;
END $$;
-- An ISO homograph is not a language vote on a dependency edge. Two
-- separately attested senses support the same two prompt occurrences.
DO $$
DECLARE word_id blake3:=laplace_text_id('qlangfixture'); lang blake3:=laplace_text_id('eng');
        homograph blake3:=laplace_text_id('obl'); sense blake3; parts blake3[]; cid blake3;
        predicate blake3:=laplace_text_id('lexical sense'); vote record;
BEGIN
 INSERT INTO entity(id,coord,hilbert)
  SELECT laplace_text_id(t),laplace_coord(t),laplace_hilbert(t)
  FROM (VALUES('eng'),('obl')) codes(t) ON CONFLICT DO NOTHING;
 INSERT INTO physicality(entity,tier,path,mask)
  SELECT laplace_text_id(t),1,laplace_path(laplace_parts(t)),0::bigint
  FROM (VALUES('eng'),('obl')) codes(t) ON CONFLICT DO NOTHING;
 FOR j IN 1..4 LOOP
  parts:=ARRAY[CASE WHEN j=4 THEN pg_temp.leaf(-42) ELSE word_id END,lang,pg_temp.leaf(-20-j)];
  sense:=laplace_compose(parts);
  INSERT INTO entity(id,coord,hilbert) VALUES(sense,laplace_coord('xyz'),laplace_hilbert('xyz'));
  INSERT INTO physicality(entity,tier,path,mask) VALUES(sense,2,laplace_path(parts),laplace_mask_slot('kind','tuple'));
  parts:=ARRAY[word_id,CASE WHEN j=1 THEN homograph ELSE predicate END,sense];
  cid:=laplace_compose(parts);
  INSERT INTO entity(id,coord,hilbert) VALUES(cid,laplace_coord('xyz'),laplace_hilbert('xyz'));
  INSERT INTO physicality(entity,tier,path,mask) VALUES(cid,3,laplace_path(parts),laplace_mask_slot('kind','claim'));
  INSERT INTO consensus VALUES(cid,1600,50,0.06,10);
  IF j=1 AND EXISTS (SELECT FROM laplace_prompt_languages('qlangfixture')) THEN
   RAISE EXCEPTION 'An ISO homograph on an unrelated edge became language evidence';
  END IF;
 END LOOP;
 SELECT * INTO STRICT vote FROM laplace_prompt_languages('qlangfixture');
 IF vote.language IS DISTINCT FROM 'eng' OR vote.score IS DISTINCT FROM 1 THEN
  RAISE EXCEPTION 'A single word was not counted as one occurrence: %',vote;
 END IF;
 -- The punctuation has a real language claim. Its segment must not
 -- borrow Alphabetic from the following word or trailing storage.
 parts:=ARRAY[laplace_text_id('.'),laplace_text_id('language'),lang];
 cid:=laplace_compose(parts);
 INSERT INTO entity(id,coord,hilbert) VALUES(cid,laplace_coord('xyz'),laplace_hilbert('xyz')) ON CONFLICT DO NOTHING;
 INSERT INTO physicality(entity,tier,path,mask) VALUES(cid,2,laplace_path(parts),laplace_mask_slot('kind','claim')) ON CONFLICT DO NOTHING;
 INSERT INTO consensus VALUES(cid,1600,50,0.06,10) ON CONFLICT DO NOTHING;
 IF EXISTS (SELECT FROM laplace_prompt_languages(' .')) THEN
  RAISE EXCEPTION 'Punctuation provided language evidence outside its segment';
 END IF;
 SELECT * INTO STRICT vote FROM laplace_prompt_languages('. qlangfixture.');
 IF vote.language IS DISTINCT FROM 'eng' OR vote.score IS DISTINCT FROM 1 THEN
  RAISE EXCEPTION 'Punctuation borrowed an adjacent letter: %',vote;
 END IF;
 SELECT * INTO STRICT vote FROM laplace_prompt_languages('qlangfixture qlangfixture');
 IF vote.language IS DISTINCT FROM 'eng' OR vote.score IS DISTINCT FROM 2 THEN
  RAISE EXCEPTION 'Incorrect supported occurrence count: %',vote;
 END IF;
END $$;
-- A highway page counts distinct physical claims regardless of standing.
-- A repeated slot in one row counts once. An observation is not a claim.
DO $$
DECLARE
 slot blake3:=laplace_text_id('ADJ'); parts blake3[]; cid blake3; n bigint; baseline bigint;
BEGIN
 SELECT claim_count INTO STRICT baseline FROM laplace_highway_divisions('upos',1,0)
 WHERE entity_id=blake3_send(slot);
 INSERT INTO entity(id,coord,hilbert) VALUES(slot,laplace_coord('ADJ'),laplace_hilbert('ADJ'))
 ON CONFLICT DO NOTHING;
 FOR j IN 1..71 LOOP
  parts:=ARRAY[pg_temp.leaf(-1000-j),slot,slot];
  cid:=laplace_compose(parts);
  INSERT INTO entity(id,coord,hilbert) VALUES(cid,laplace_coord('abc'),laplace_hilbert('abc'));
  INSERT INTO physicality(entity,tier,path,mask)
  VALUES(cid,2,laplace_path(parts),CASE WHEN j<=70 THEN laplace_mask_slot('kind','claim') ELSE 0 END);
 END LOOP;
 SELECT claim_count INTO STRICT n FROM laplace_highway_divisions('upos',2,0) WHERE entity_id=blake3_send(slot);
 IF n IS DISTINCT FROM baseline+70 THEN RAISE EXCEPTION 'Incorrect highway count, expected %, received %',baseline+70,n; END IF;
END $$;
ROLLBACK;
