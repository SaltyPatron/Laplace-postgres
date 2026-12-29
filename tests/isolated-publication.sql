-- Exercise binary framing, Native writers and rollback on the private cluster.
BEGIN;
DO $$ BEGIN
  IF current_setting('laplace_test.cluster',true) IS DISTINCT FROM 'isolated' THEN
    RAISE EXCEPTION 'requires isolated-install.py';
  END IF;
END $$;
CREATE FUNCTION pg_temp.frame(VARIADIC fields bytea[]) RETURNS bytea LANGUAGE sql AS $$
  SELECT int2send(cardinality(fields)::smallint) ||
    string_agg(int4send(coalesce(octet_length(v),-1)) || coalesce(v,''::bytea),''::bytea ORDER BY i)
  FROM unnest(fields) WITH ORDINALITY f(v,i)
$$;
DO $$
DECLARE
  members blake3[] := ARRAY[laplace_cp_id(41021),laplace_cp_id(41022),laplace_cp_id(41023)];
  key_id blake3 := laplace_compose(members);
  epoch bigint := laplace_publication_epoch();
  initial_generation blake3 := laplace_read_generation();
  wit blake3 := members[1];
  lineage blake3 := members[2];
  bits mask256 := laplace_mask256_merge(laplace_mask256_slot('kind','claim'),
    laplace_mask256_merge(laplace_mask256_slot('chess_phase','opening'),
                          laplace_mask256_slot('math_domain','computability')));
  entities bytea := pg_temp.frame(blake3_send(key_id),ST_AsEWKB(laplace_coord(chr(41021)||chr(41022)||chr(41023))),
      int8send(laplace_hilbert(chr(41021)||chr(41022)||chr(41023))),int8send(0),boolsend(false));
  paths bytea := pg_temp.frame(blake3_send(key_id),int2send(1::smallint),ST_AsEWKB(laplace_path(members)),
      mask256_send(bits),boolsend(false));
  registrations bytea := pg_temp.frame(blake3_send(wit),blake3_send(lineage),float8send(0.6));
  observations bytea := pg_temp.frame(blake3_send(key_id),blake3_send(wit),blake3_send(lineage),
      int8send(1),int8send(2),float8send(1),int4send(7),float8send(0.6),float8send(1),int2send(1::smallint));
  result record;
BEGIN
  BEGIN
    PERFORM laplace_publish_batch(entities,paths,registrations,observations || int2send(9::smallint));
    RAISE EXCEPTION 'malformed last observation accepted';
  EXCEPTION WHEN invalid_binary_representation THEN NULL;
  END;
  BEGIN
    PERFORM laplace_publish_batch(entities,paths,registrations,pg_temp.frame(blake3_send(key_id),blake3_send(wit),
        blake3_send(lineage),int8send(0),int8send(2),float8send(1),int4send(7),float8send(0.6),float8send(1),int2send(1::smallint)));
    RAISE EXCEPTION 'zero-game observation accepted';
  EXCEPTION WHEN invalid_parameter_value THEN NULL;
  END;
  IF EXISTS (SELECT FROM entity WHERE id=key_id) OR EXISTS (SELECT FROM attestation WHERE witness=wit) THEN
    RAISE EXCEPTION 'late error left a partial publication';
  END IF;
  FOR attempt IN 1..2 LOOP
    SELECT * INTO STRICT result FROM laplace_publish_batch(entities,paths,registrations,observations);
    IF laplace_read_generation()=initial_generation THEN
      RAISE EXCEPTION 'native writer failed to change the visible generation';
    END IF;
    IF (SELECT sum(delta) FROM laplace_posting_population) IS DISTINCT FROM
       (SELECT count(*) FROM physicality) THEN
      RAISE EXCEPTION 'posting population diverged during publication attempt %',attempt;
    END IF;
    IF result.entity_rows<>2-attempt OR result.physicality_rows<>2-attempt OR
       result.admitted<>2-attempt OR result.updated_rows<>0 OR
       NOT EXISTS (SELECT FROM physicality WHERE entity=key_id AND tier=1 AND mask256_send(mask)=mask256_send(bits)) OR
       NOT EXISTS (SELECT FROM attestation a WHERE a.claim=wit AND a.witness=wit AND a.lineage=members[2]) OR
       NOT EXISTS (SELECT FROM attestation a WHERE a.claim=key_id AND a.witness=wit AND a.games=1 AND a.tokens=2
                   AND a.position=7 AND a.score=1) OR
       NOT EXISTS (SELECT FROM consensus WHERE claim=key_id AND matches=1) THEN
      RAISE EXCEPTION 'publication attempt % gave %',attempt,result;
    END IF;
  END LOOP;
  IF laplace_publication_epoch()<>epoch THEN
    RAISE EXCEPTION 'insert or replay invalidated a positive presence proof';
  END IF;
  SELECT * INTO STRICT result FROM laplace_publish_batch(entities,paths,registrations,observations,epoch);
  IF result.entity_rows<>0 OR result.physicality_rows<>0 THEN
    RAISE EXCEPTION 'guarded replay rewrote immutable paths';
  END IF;
  BEGIN
    DELETE FROM physicality WHERE entity=key_id;
    IF laplace_publication_epoch()<>epoch+1 THEN
      RAISE EXCEPTION 'removal did not invalidate presence';
    END IF;
    BEGIN
      PERFORM laplace_publish_batch(entities,paths,registrations,observations,epoch);
      RAISE EXCEPTION 'stale publication accepted';
    EXCEPTION WHEN serialization_failure THEN NULL;
    END;
    IF EXISTS (SELECT FROM physicality WHERE entity=key_id) THEN RAISE EXCEPTION 'partial publication'; END IF;
    RAISE SQLSTATE 'P0011';
  EXCEPTION WHEN SQLSTATE 'P0011' THEN NULL;
  END;
  IF laplace_publication_epoch()<>epoch OR NOT EXISTS (SELECT FROM physicality WHERE entity=key_id) THEN
    RAISE EXCEPTION 'rollback did not restore posting generation and paths';
  END IF;
  SELECT * INTO STRICT result FROM laplace_publish_batch('','','','');
  IF result.entity_rows+result.physicality_rows+result.updated_rows+result.admitted+result.consensus_rows<>0 THEN
    RAISE EXCEPTION 'empty publication changed data';
  END IF;
END $$;
ROLLBACK;
