\set ECHO none
\pset format unaligned
\pset tuples_only on
SET client_min_messages=warning;
-- Walks over the stored DAG and the rated claims: antecedents,
-- upward and downward closure, best-first pull and declared chains. The
-- database is shared: every ID is a leaf no other content holds, and every
-- statement is rolled back.
BEGIN;
CREATE FUNCTION pg_temp.leaf(n integer) RETURNS blake3 LANGUAGE sql IMMUTABLE
RETURN md5('Laplace check regression walks leaf '||n)::blake3;
CREATE FUNCTION pg_temp.place(ids blake3[], t smallint) RETURNS void LANGUAGE sql AS $$
 INSERT INTO entity(id,coord,hilbert)
 SELECT u.id,laplace_coord('walks '||u.id::text),laplace_hilbert('walks '||u.id::text) FROM unnest(ids) u(id)
 ON CONFLICT DO NOTHING
$$;
CREATE FUNCTION pg_temp.hold(id blake3, parts blake3[], t smallint, claim boolean DEFAULT false) RETURNS void LANGUAGE sql AS $$
 SELECT pg_temp.place(ARRAY[id],t);
 INSERT INTO physicality(entity,tier,path,mask)
 SELECT id,t,laplace_path(parts),CASE WHEN claim THEN laplace_mask_slot('kind','claim') ELSE 0::bigint END
 FROM entity e WHERE e.id=hold.id
$$;

-- Antecedents mirror continuations, runs counted.
DO $$
DECLARE a blake3:=pg_temp.leaf(1); b blake3:=pg_temp.leaf(2); c blake3:=pg_temp.leaf(3); p geometry;
BEGIN
 p:=laplace_path(ARRAY[a,b,b,c]);
 IF laplace_precedes(p,ARRAY[b]) IS DISTINCT FROM ARRAY[a,b]
 OR laplace_follows(p,ARRAY[b]) IS DISTINCT FROM ARRAY[b,c]
 OR laplace_precedes(p,ARRAY[b,c]) IS DISTINCT FROM ARRAY[b]
 OR laplace_precedes(p,ARRAY[a]) IS NOT NULL
 OR laplace_follows(p,ARRAY[c]) IS NOT NULL THEN
  RAISE EXCEPTION 'Native antecedents do not mirror continuations';
 END IF;
END $$;

-- Upward and downward closure: each entity once, by hop and depth.
DO $$
DECLARE a blake3:=pg_temp.leaf(20); b blake3:=pg_temp.leaf(21); x blake3:=pg_temp.leaf(22);
        p1 blake3:=pg_temp.leaf(23); p2 blake3:=pg_temp.leaf(24); p3 blake3:=pg_temp.leaf(25);
BEGIN
 PERFORM pg_temp.place(ARRAY[a,b,x],0::smallint);
 PERFORM pg_temp.hold(p1,ARRAY[a,b],1::smallint);
 PERFORM pg_temp.hold(p2,ARRAY[p1,x],2::smallint);
 PERFORM pg_temp.hold(p3,ARRAY[p2,p1],3::smallint);
 IF (SELECT array_agg(entity::text||':'||hops||':'||tier ORDER BY hops,entity) FROM laplace_above(ARRAY[a],3))
    <>(SELECT array_agg(v.e::text||':'||v.h||':'||v.t ORDER BY v.h,v.e) FROM (VALUES (p1,1,1),(p2,2,2),(p3,2,3)) v(e,h,t))
 OR (SELECT array_agg(entity ORDER BY hops,entity) FROM laplace_above(ARRAY[a],3))
    <>(SELECT array_agg(entity ORDER BY ordinality) FROM laplace_above(ARRAY[a],3) WITH ORDINALITY)
 OR (SELECT array_agg(entity ORDER BY entity) FROM laplace_above(ARRAY[a,p1]))
    IS DISTINCT FROM (SELECT array_agg(v ORDER BY v) FROM unnest(ARRAY[p2,p3]) v)
 OR (SELECT count(*) FROM laplace_above(ARRAY[a],3,1))<>1
 OR EXISTS(SELECT FROM laplace_above(ARRAY[a],0))
 OR EXISTS(SELECT FROM laplace_above(ARRAY[p3],2)) THEN
  RAISE EXCEPTION 'Native upward closure lost a hop, a tier, the cap or the input exclusion';
 END IF;
 IF (SELECT count(*) FROM laplace_below(ARRAY[p3],3))<>6
 OR (SELECT count(*) FROM laplace_below(ARRAY[p3],3) WHERE parent=p1)<>2
 OR (SELECT min(depth) FROM laplace_below(ARRAY[p3],3) WHERE parent=p1)<>2
 OR (SELECT count(*) FROM laplace_below(ARRAY[p3],3) WHERE depth=2)<>4
 OR (SELECT array_agg(child ORDER BY ordinal) FROM laplace_below(ARRAY[p3]) WHERE parent=p3)<>ARRAY[p2,p1]
 OR (SELECT count(*) FROM laplace_below(ARRAY[p3,p3],1))<>2
 OR EXISTS(SELECT FROM laplace_below(ARRAY[p3],0)) THEN
  RAISE EXCEPTION 'Native downward closure expanded a parent twice or lost a depth';
 END IF;
 BEGIN PERFORM laplace_above(ARRAY[a],-1); RAISE EXCEPTION 'negative hops accepted';
 EXCEPTION WHEN invalid_parameter_value THEN NULL; END;
END $$;

-- COUPLE has one fan across directions, after eligibility. A predicate
-- occurrence and a reflexive claim outrank both endpoints but answer neither.
DO $$
DECLARE a blake3:=pg_temp.leaf(711); b blake3:=pg_temp.leaf(712);
        c blake3:=pg_temp.leaf(713); p blake3:=pg_temp.leaf(714);
        x blake3:=laplace_compose(ARRAY[a,b]); y blake3:=laplace_compose(ARRAY[b,c]);
        h1 blake3:=laplace_compose(ARRAY[x,a]); h2 blake3:=laplace_compose(ARRAY[b,x]);
        parts blake3[]; cid blake3; row_data record;
BEGIN
 PERFORM pg_temp.place(ARRAY[a,b,c,p],0::smallint);
 PERFORM pg_temp.hold(x,ARRAY[a,b],1::smallint);
 PERFORM pg_temp.hold(y,ARRAY[b,c],1::smallint);
 PERFORM pg_temp.hold(h1,ARRAY[x,a],2::smallint);
 PERFORM pg_temp.hold(h2,ARRAY[b,x],2::smallint);
 IF (SELECT count(*) FROM laplace_roles_of(ARRAY[x,x],ARRAY[x,x],NULL,2::smallint))<>4 THEN
    RAISE EXCEPTION 'role vote lost a holder or a duplicate pair';
 END IF;
 BEGIN
    PERFORM laplace_roles_of(ARRAY[x],ARRAY[x],1,2::smallint);
    RAISE EXCEPTION 'incomplete role evidence presented as an empty set';
 EXCEPTION WHEN program_limit_exceeded THEN NULL;
 END;
 FOR row_data IN SELECT * FROM (VALUES
      (ARRAY[a,x,b],2300,10),(ARRAY[x,p,x],2100,10),
      (ARRAY[x,p,c],1800,180),(ARRAY[y,p,x],1600,10)) v(ids,r,d)
 LOOP
    parts:=row_data.ids; cid:=laplace_compose(parts);
    PERFORM pg_temp.hold(cid,parts,2::smallint,true);
    INSERT INTO consensus VALUES(cid,row_data.r,row_data.d,0.06,10);
 END LOOP;
 IF (SELECT array_agg(entity ORDER BY occ) FROM laplace_couple(ARRAY[x,x],1,'{}',-1::smallint,0,0,NULL,2.0,NULL,NULL,NULL,NULL,NULL)
     WHERE route=0) IS DISTINCT FROM ARRAY[y,y]
 OR (SELECT entity FROM laplace_couple(ARRAY[x],1,'{}',-1::smallint,0,0,NULL,0,NULL,NULL,NULL,NULL,NULL) WHERE route=0)
     IS DISTINCT FROM c
 OR (SELECT entity FROM laplace_couple(ARRAY[x],1,'{}',-1::smallint,0,0,NULL,0,c,NULL,NULL,NULL,NULL) WHERE route=0)
     IS DISTINCT FROM y
 OR (SELECT count(*) FROM laplace_couple(ARRAY[x],1,'{}',-1::smallint,0,0,NULL,2.0,NULL,NULL,NULL,NULL,NULL)
     WHERE route=1 AND entity IN(h1,h2))<>2
 OR EXISTS(SELECT FROM laplace_couple(ARRAY[x],1,ARRAY[p],-1::smallint,0,0,NULL,2.0,NULL,NULL,NULL,NULL,NULL) WHERE route=0)
 OR EXISTS(SELECT FROM laplace_couple(ARRAY[x],0,'{}',-1::smallint,0,0,NULL,2.0,NULL,NULL,NULL,NULL,NULL))
 OR (SELECT count(*) FROM laplace_couple(ARRAY[x],9223372036854775807,'{}',-1::smallint,0,0,NULL,2.0,NULL,NULL,NULL,NULL,NULL) WHERE route=0)<>2 THEN
    RAISE EXCEPTION 'COUPLE lost scoped ranking, prompt exclusion, occurrence multiplicity or complete containment';
 END IF;
END $$;

-- Best-first pull and declared chains over rated claims.
CREATE TEMP TABLE walk_claims(label text, id blake3, parts blake3[], rating float8);
INSERT INTO walk_claims
SELECT label,laplace_compose(parts),parts,rating FROM (VALUES
 ('sx',ARRAY[pg_temp.leaf(30),pg_temp.leaf(40),pg_temp.leaf(31)],1700::float8),
 ('xg',ARRAY[pg_temp.leaf(31),pg_temp.leaf(40),pg_temp.leaf(33)],1700),
 ('sy',ARRAY[pg_temp.leaf(30),pg_temp.leaf(41),pg_temp.leaf(32)],1300),
 ('yg',ARRAY[pg_temp.leaf(32),pg_temp.leaf(41),pg_temp.leaf(33)],1300)) v(label,parts,rating);
DO $$ BEGIN
 PERFORM pg_temp.place(ARRAY[pg_temp.leaf(30),pg_temp.leaf(31),pg_temp.leaf(32),pg_temp.leaf(33),pg_temp.leaf(40),pg_temp.leaf(41)],0::smallint);
 PERFORM pg_temp.hold(id,parts,1::smallint,true) FROM walk_claims;
END $$;
INSERT INTO consensus SELECT id,rating,60,0.06,1000 FROM walk_claims;
DO $$
DECLARE s blake3:=pg_temp.leaf(30); x blake3:=pg_temp.leaf(31); y blake3:=pg_temp.leaf(32); g blake3:=pg_temp.leaf(33);
        r1 blake3:=pg_temp.leaf(40); r2 blake3:=pg_temp.leaf(41);
        sx blake3; xg blake3; sy blake3; yg blake3; hit record;
BEGIN
 SELECT id INTO sx FROM walk_claims WHERE label='sx'; SELECT id INTO xg FROM walk_claims WHERE label='xg';
 SELECT id INTO sy FROM walk_claims WHERE label='sy'; SELECT id INTO yg FROM walk_claims WHERE label='yg';
 SELECT * INTO hit FROM laplace_pull(ARRAY[s],ARRAY[g]) WHERE goal;
 IF hit IS NULL OR hit.chain<>ARRAY[s,x,g] OR hit.claims<>ARRAY[sx,xg]
 OR hit.via<>x OR hit.claim<>xg OR hit.relation<>r1 OR hit.rating<>1700 OR hit.deviation<>60 OR hit.seed<>s OR hit.hops<>2
 OR hit.cost<=(SELECT cost FROM laplace_pull(ARRAY[s],ARRAY[g]) WHERE id=x) THEN
  RAISE EXCEPTION 'Native pull did not take the cheapest chain to its goal';
 END IF;
  -- 2 * cost(sx) < cost(sy). Settling y before g would close a more expensive path first.
 IF (SELECT array_agg(id ORDER BY ordinal) FROM laplace_pull(ARRAY[s],ARRAY[g])) IS DISTINCT FROM ARRAY[s,x,g]
 OR (SELECT array_agg(id ORDER BY ordinal) FROM laplace_pull(ARRAY[s])) IS DISTINCT FROM ARRAY[s,x,g,y]
 OR (SELECT count(*) FROM laplace_pull(ARRAY[s],ARRAY[g]) WHERE ordinal=1 AND id=s AND hops=0 AND cost=0
       AND via IS NULL AND claim IS NULL AND relation IS NULL AND chain=ARRAY[s] AND claims='{}')<>1
 OR (SELECT cost FROM laplace_pull(ARRAY[s]) WHERE id=x)>=(SELECT cost FROM laplace_pull(ARRAY[s]) WHERE id=y) THEN
  RAISE EXCEPTION 'Native pull lost its close order or the seed row';
 END IF;
 IF (SELECT chain FROM laplace_pull(ARRAY[s],ARRAY[g],middle=>ARRAY[r2]) WHERE goal)<>ARRAY[s,y,g]
 OR EXISTS(SELECT FROM laplace_pull(ARRAY[s],middle=>ARRAY[r2]) WHERE id=x)
 OR EXISTS(SELECT FROM laplace_pull(ARRAY[s],hops=>1) WHERE id=g)
 OR (SELECT count(*) FROM laplace_pull(ARRAY[s],nodes=>2))<>2
 OR (SELECT count(*) FROM laplace_pull(ARRAY[r1]))<>1
 OR EXISTS(SELECT FROM laplace_pull(ARRAY[s],refuse=>ARRAY[r1]) WHERE id=x)
 OR EXISTS(SELECT FROM laplace_pull('{}'::blake3[]))
 OR EXISTS(SELECT FROM laplace_pull(NULL::blake3[])) THEN
  RAISE EXCEPTION 'Native pull lost a middle, hop, node, refusal or empty bound';
 END IF;
 -- The requested strand count applies after filtering, across either direction.
 -- At x, sx and xg have equal standings. Their IDs break the tie.
 IF (SELECT array_agg(id ORDER BY ordinal) FROM laplace_pull(ARRAY[s],hops=>1,fan=>1))
       IS DISTINCT FROM ARRAY[s,x]
 OR (SELECT claim FROM laplace_pull(ARRAY[x],hops=>1,fan=>1) WHERE hops=1)
       IS DISTINCT FROM LEAST(sx,xg)
 OR (SELECT claim FROM laplace_pull(ARRAY[s],hops=>1,fan=>1,refuse=>ARRAY[r1]) WHERE hops=1)
       IS DISTINCT FROM sy
 OR (SELECT hub FROM laplace_pull(ARRAY[s],fan=>1) WHERE id=s) IS DISTINCT FROM true
 OR (SELECT hub FROM laplace_pull(ARRAY[s],fan=>2) WHERE id=s) IS DISTINCT FROM false
 OR (SELECT array_agg(id ORDER BY ordinal) FROM laplace_pull(ARRAY[s],fan=>NULL))
       IS DISTINCT FROM ARRAY[s,x,g,y]
 OR (SELECT claims FROM laplace_pull(ARRAY[s],ARRAY[g],fan=>NULL) WHERE goal)
       IS DISTINCT FROM ARRAY[sx,xg] THEN
  RAISE EXCEPTION 'pull lost a qualified strand, misordered a tie or misreported overflow';
 END IF;
 BEGIN PERFORM laplace_pull(ARRAY[s],ARRAY[g],nodes=>2); RAISE EXCEPTION 'unresolved goal silently omitted';
 EXCEPTION WHEN program_limit_exceeded THEN NULL; END;
 BEGIN PERFORM laplace_pull(ARRAY[s],per_hop=>-1); RAISE EXCEPTION 'negative crossing tax accepted';
 EXCEPTION WHEN invalid_parameter_value THEN NULL; END;
 BEGIN PERFORM laplace_pull(ARRAY[s],hops=>-1); RAISE EXCEPTION 'negative hops accepted';
 EXCEPTION WHEN invalid_parameter_value THEN NULL; END;

 IF (SELECT array_agg(entity||':'||claim||':'||relation||':'||depth ORDER BY depth)
     FROM laplace_chains(ARRAY[s],ARRAY[r1,r1],ARRAY[1,1],ARRAY[0,1],ARRAY[false,false]))
    <>ARRAY[x||':'||sx||':'||r1||':0',g||':'||xg||':'||r1||':1']
 OR (SELECT array_agg(entity ORDER BY depth) FROM laplace_chains(ARRAY[g],ARRAY[r2,r2],ARRAY[1,1],ARRAY[0,1],ARRAY[true,true]))
    <>ARRAY[y,s]
 OR EXISTS(SELECT FROM laplace_chains(ARRAY[s],ARRAY[r1,r2],ARRAY[1,1],ARRAY[0,1],ARRAY[false,false]))
 OR EXISTS(SELECT FROM laplace_chains(ARRAY[s],ARRAY[r1],ARRAY[1],ARRAY[0],ARRAY[true]))
 OR (SELECT array_agg(DISTINCT root||':'||program||':'||entity::text ORDER BY root||':'||program||':'||entity::text)
     FROM laplace_chains(ARRAY[g,s],ARRAY[r2,r1],ARRAY[1,2],ARRAY[0,0],ARRAY[true,false]))
    <>ARRAY['1:1:'||y::text,'2:2:'||x::text]
 OR (SELECT count(DISTINCT path)||':'||min(path)||':'||max(path)
     FROM laplace_chains(ARRAY[g,s],ARRAY[r2,r1],ARRAY[1,2],ARRAY[0,0],ARRAY[true,false]))<>'2:0:1'
 OR (SELECT count(*) FROM laplace_chains(ARRAY[s],ARRAY[r1,r1],ARRAY[1,1],ARRAY[0,1],ARRAY[false,false])
     WHERE rating=1700 AND deviation=60 AND matches=1000)<>2 THEN
  RAISE EXCEPTION 'Native chains lost a step, a direction, completeness or a root';
 END IF;
 BEGIN PERFORM laplace_chains(ARRAY[s,g],ARRAY[r1],ARRAY[1],ARRAY[0],ARRAY[false],1); RAISE EXCEPTION 'cap ignored';
 EXCEPTION WHEN program_limit_exceeded THEN NULL; END;
 BEGIN PERFORM laplace_chains(ARRAY[s],ARRAY[r1],ARRAY[1,2],ARRAY[0],ARRAY[false]); RAISE EXCEPTION 'ragged arrays accepted';
 EXCEPTION WHEN invalid_parameter_value THEN NULL; END;
END $$;
DO $$
DECLARE s blake3:=pg_temp.leaf(30); x blake3:=pg_temp.leaf(31); y blake3:=pg_temp.leaf(32); g blake3:=pg_temp.leaf(33);
        sx blake3; xg blake3; sy blake3; yg blake3;
        w1 blake3:=md5('Laplace check regression walks witness-one')::blake3;
        w2 blake3:=md5('Laplace check regression walks witness-two')::blake3;
        hit record;
BEGIN
 SELECT id INTO sx FROM walk_claims WHERE label='sx'; SELECT id INTO xg FROM walk_claims WHERE label='xg';
 SELECT id INTO sy FROM walk_claims WHERE label='sy'; SELECT id INTO yg FROM walk_claims WHERE label='yg';
 INSERT INTO attestation(claim,witness,lineage,games,tokens,score,"position",trust) VALUES
  (sx,w1,NULL,10,10,1.0,NULL,0.9),
  (xg,w1,NULL,10,10,1.0,NULL,0.9),
  (sy,w2,NULL,10,10,1.0,NULL,0.9),
  (yg,w2,NULL,10,10,1.0,NULL,0.9);
 SELECT * INTO hit FROM laplace_pull(ARRAY[s],ARRAY[g],4,64,256,NULL,'{}',400.0,0.25,ARRAY[w2]) WHERE goal;
 IF hit IS NULL OR hit.chain<>ARRAY[s,y,g] OR hit.claims<>ARRAY[sy,yg]
 OR EXISTS(SELECT FROM laplace_pull(ARRAY[s],ARRAY[g],4,64,256,NULL,'{}',400.0,0.25,ARRAY[w2]) WHERE id=x) THEN
  RAISE EXCEPTION 'Witness-scoped laplace_pull (w2) leaked out-of-scope route';
 END IF;
 SELECT * INTO hit FROM laplace_pull(ARRAY[s],ARRAY[g],4,64,256,NULL,'{}',400.0,0.25,ARRAY[w1]) WHERE goal;
 IF hit IS NULL OR hit.chain<>ARRAY[s,x,g] OR hit.claims<>ARRAY[sx,xg]
 OR EXISTS(SELECT FROM laplace_pull(ARRAY[s],ARRAY[g],4,64,256,NULL,'{}',400.0,0.25,ARRAY[w1]) WHERE id=y)
 OR EXISTS(SELECT FROM laplace_pull(ARRAY[s],ARRAY[g],4,64,256,NULL,'{}',400.0,0.25,'{}'::blake3[]) WHERE hops>0) THEN
  RAISE EXCEPTION 'Witness-scoped laplace_pull (w1/empty) failed isolation';
 END IF;
END $$;
-- The oracle enumerates simple paths directly from the input triples. Each
-- crossing has positive cost, so removing a cycle strictly improves a path.
-- A->B->C beats A->C, but only A->C can still reach D in two hops.
-- A->E is a lower-ranked first step and gives the cheapest route to F.
CREATE TEMP TABLE pull_graph AS
 SELECT a,b,mu::float8 AS mu,rd::float8 AS rd,
        ARRAY[pg_temp.leaf(a),pg_temp.leaf(99),pg_temp.leaf(b)] AS parts
 FROM (VALUES (71,72,2300,30),(72,73,2300,30),(71,73,1450,20),
              (73,74,2100,20),(71,75,1800,30),(75,76,2250,30),
              (72,76,1000,20),(72,75,1400,50),(71,77,2060,240),
              (71,78,1800,30)) edges(a,b,mu,rd);
DO $$
DECLARE width integer; horizon integer; risk float8; s blake3 := pg_temp.leaf(71);
BEGIN
 PERFORM pg_temp.place(ARRAY(SELECT pg_temp.leaf(i) FROM generate_series(71,78) i) || ARRAY[pg_temp.leaf(99)],0::smallint);
 PERFORM pg_temp.hold(laplace_compose(parts),parts,1::smallint,true) FROM pull_graph;
 INSERT INTO consensus SELECT laplace_compose(parts),mu,rd,0.06,1000 FROM pull_graph;
 FOREACH risk IN ARRAY ARRAY[0.0,2.0,4.0] LOOP
  FOR horizon IN 1..5 LOOP
   FOREACH width IN ARRAY ARRAY[0,1,2,3,64,NULL] LOOP
    IF EXISTS (
      WITH RECURSIVE strands AS (
        SELECT a,b,mu,rd,laplace_compose(parts) AS claim FROM pull_graph
        UNION ALL SELECT b,a,mu,rd,laplace_compose(parts) FROM pull_graph
      ), ranked AS (
        SELECT *,row_number() OVER (PARTITION BY a ORDER BY
          laplace_confidence(mu,rd,risk) DESC,claim) AS pos FROM strands
      ), edges AS (
        SELECT * FROM ranked WHERE width IS NULL OR pos<=width
      ), paths(v,seen,cost) AS (
        SELECT 71,ARRAY[71],0::float8
        UNION ALL
        SELECT e.b,seen||e.b,p.cost-ln(laplace_confidence(e.mu,e.rd,risk))+0.05
        FROM paths p JOIN edges e ON e.a=p.v
        WHERE cardinality(seen)<=horizon AND NOT e.b=ANY(seen)
      ), best AS (
        SELECT pg_temp.leaf(v) AS id,min(cost) AS cost FROM paths GROUP BY v
      ), actual AS (
        SELECT * FROM laplace_pull(ARRAY[s],NULL,horizon,width,100,NULL,'{}',risk,0.05)
      )
      SELECT FROM best FULL JOIN actual USING(id)
       WHERE best.cost IS NULL OR actual.cost IS NULL
          OR abs(best.cost-actual.cost)>1e-12
          OR cardinality(chain)<>hops+1 OR cardinality(claims)<>hops
          OR chain[1]<>s OR chain[hops+1]<>actual.id
    ) THEN
     RAISE EXCEPTION 'pull disagrees with exhaustive paths at k %, depth %, fan %',risk,horizon,width;
    END IF;
   END LOOP;
  END LOOP;
 END LOOP;
 IF (SELECT chain FROM laplace_pull(ARRAY[s],ARRAY[pg_temp.leaf(74)],2,NULL) WHERE goal)
     IS DISTINCT FROM ARRAY[s,pg_temp.leaf(73),pg_temp.leaf(74)]
 OR (SELECT chain FROM laplace_pull(ARRAY[s],ARRAY[pg_temp.leaf(76)],2,NULL) WHERE goal)
     IS DISTINCT FROM ARRAY[s,pg_temp.leaf(75),pg_temp.leaf(76)]
 OR EXISTS(SELECT FROM laplace_pull(ARRAY[s],ARRAY[pg_temp.leaf(74)],1,NULL) WHERE goal) THEN
    RAISE EXCEPTION 'lost a shorter arrival, a later winning edge or an explicit hop boundary';
 END IF;
END $$;
ROLLBACK;
