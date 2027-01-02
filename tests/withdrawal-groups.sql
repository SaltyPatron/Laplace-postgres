-- Registration/occurrence contract, executed on the two CLI witnesses in
-- withdrawal_scope.py. No group is persisted beyond this transaction.
BEGIN;
DO $$ BEGIN
  IF current_setting('laplace_test.cluster',true) IS DISTINCT FROM 'isolated'
    THEN RAISE EXCEPTION 'requires isolated-install.py'; END IF;
END $$;
CREATE TEMP TABLE pair ON COMMIT DROP AS
  SELECT :'left_id'::blake3 AS a, :'right_id'::blake3 AS b;

-- Build ordinary compositions or named envelopes, copying the metadata
-- role from the actual CLI path rather than constructing its bit fields.
CREATE FUNCTION pg_temp.wrap(first_id blake3, second_id blake3, named boolean, owner_id blake3)
RETURNS blake3 LANGUAGE plpgsql AS $$
DECLARE
  ids blake3[] := ARRAY[first_id,second_id];
  root blake3 := laplace_compose(ids);
  p geometry := laplace_path(ids);
  first_point geometry;
  role double precision;
  pt geometry;
BEGIN
  SELECT ST_GeomFromEWKB(laplace_centroid4d_ewkb(coord)) INTO STRICT pt
    FROM entity WHERE id=ANY(ids) HAVING count(*)=2;
  IF named THEN
    first_point := ST_PointN(p,1);
    SELECT ST_M(ST_PointN(path,1)) INTO STRICT role FROM physicality WHERE entity=owner_id;
    p := ST_SetPoint(p,0,ST_MakePoint(ST_X(first_point),ST_Y(first_point),ST_Z(first_point),role));
  END IF;
  INSERT INTO entity(id,coord,hilbert) VALUES(root,pt,laplace_hilbert4(pt));
  INSERT INTO physicality(entity,tier,path)
    SELECT root,1+max(tier),p FROM physicality WHERE entity=ANY(ids);
  IF owner_id IS NOT NULL THEN
    INSERT INTO attestation(claim,witness,lineage,games,tokens,score,trust)
      SELECT root,root,lineage,0,0,0,trust FROM attestation WHERE claim=owner_id AND witness=owner_id;
  END IF;
  RETURN root;
END $$;

DO $$
DECLARE
  x pair%ROWTYPE;
  trunk blake3;
  removed bigint;
  scenario text;
  expected bigint;
BEGIN
  SELECT * INTO STRICT x FROM pair;
  FOREACH scenario IN ARRAY ARRAY['ordinary','independent','single','mixed','multiple','protected'] LOOP
    BEGIN
      expected := 1;
      IF scenario='ordinary' THEN
        trunk := pg_temp.wrap(laplace_id('Rin'),x.a,false,x.a);
      ELSIF scenario='independent' THEN
        trunk := pg_temp.wrap(laplace_id('Rin'),x.a,true,x.b);
      ELSIF scenario='single' THEN
        trunk := pg_temp.wrap(laplace_id('Rin'),x.a,true,x.a);
        expected := 2;
      ELSE
        IF scenario<>'mixed' THEN
          UPDATE attestation SET lineage=(SELECT lineage FROM attestation WHERE claim=x.a AND witness=x.a)
            WHERE claim=x.b AND witness=x.b;
          expected := 3;
        END IF;
        trunk := pg_temp.wrap(laplace_id('Rin'),pg_temp.wrap(x.a,x.b,false,NULL),true,x.a);
      END IF;
      IF scenario='protected' THEN
        BEGIN
          PERFORM laplace_forget_witnesses(ARRAY[x.a],NULL,true);
          RAISE EXCEPTION 'protected member was not rejected';
        EXCEPTION WHEN invalid_parameter_value THEN
          IF SQLERRM <> 'withdrawal includes a retained witness' THEN RAISE; END IF;
        END;
      END IF;
      SELECT witnesses_removed INTO STRICT removed FROM laplace_forget_witnesses(ARRAY[trunk]);
      IF removed<>expected OR EXISTS (SELECT FROM attestation WHERE claim=trunk AND witness=trunk)
         OR (SELECT count(*) FROM attestation WHERE claim=witness)<>3-expected
         OR (expected=2 AND NOT EXISTS (SELECT FROM attestation WHERE claim=x.b AND witness=x.b)) THEN
        RAISE EXCEPTION 'group % removed %, expected %',scenario,removed,expected;
      END IF;
      RAISE SQLSTATE 'ZX001'; -- roll back just this scenario
    EXCEPTION WHEN SQLSTATE 'ZX001' THEN NULL;
    END;
  END LOOP;
END $$;
SELECT 'groups verified';
ROLLBACK;
