-- Compare index-only scope proofs with heap visibility after a concurrent
-- visibility boundary. This uses the private installation only.
DO $$ BEGIN
  IF current_setting('laplace_test.cluster',true) IS DISTINCT FROM 'isolated' THEN
    RAISE EXCEPTION 'requires isolated-install.py';
  END IF;
END $$;
CREATE TEMP TABLE source_keys AS
SELECT i, laplace_text_id('scope-proof-source-' || i) AS id FROM generate_series(1,80) AS i;
CREATE TEMP TABLE claims AS
SELECT i, laplace_text_id('scope-proof-claim-' || i) AS id FROM generate_series(1,80) AS i;
INSERT INTO attestation(claim,witness,games,tokens,score,trust)
SELECT id,id,0,0,0,0.75 FROM source_keys WHERE i < 80;
INSERT INTO attestation(claim,witness,games,tokens,score,trust)
SELECT c.id,s.id,1,1,0.5,CASE WHEN c.i=80 THEN 0.25 END
FROM claims c JOIN source_keys s USING(i);
VACUUM attestation;
SET client_min_messages = debug1;
DO $$
DECLARE
  candidates blake3[] := ARRAY(SELECT id FROM claims ORDER BY i);
  scope blake3[] := ARRAY(SELECT id FROM source_keys WHERE i<>2 ORDER BY i);
  ords bigint[];
BEGIN
  candidates := candidates || candidates[1];
  SELECT array_agg(ordinal ORDER BY ordinal) INTO ords FROM laplace_testified_entities(candidates,scope);
  IF ords IS DISTINCT FROM ARRAY(SELECT i::bigint FROM generate_series(1,81) i WHERE i<>2) THEN
    RAISE EXCEPTION 'incorrect visible scoped claims or duplicate input ordinals %',ords;
  END IF;
  DELETE FROM attestation WHERE claim=candidates[1];
  SELECT array_agg(ordinal ORDER BY ordinal) INTO ords FROM laplace_testified_entities(candidates,scope);
  IF ords IS DISTINCT FROM ARRAY(SELECT i::bigint FROM generate_series(3,80) i) THEN
    RAISE EXCEPTION 'stale proof after delete %',ords;
  END IF;
  UPDATE attestation SET trust=NULL WHERE claim=candidates[80];
  BEGIN
    PERFORM laplace_testified_entities(candidates,scope);
    RAISE EXCEPTION 'unregistered source without trust proved a claim';
  EXCEPTION WHEN data_exception THEN
    IF SQLERRM NOT LIKE '%unregistered witness%' THEN RAISE; END IF;
  END;
END $$;
RESET client_min_messages;
DELETE FROM attestation WHERE witness IN (SELECT id FROM source_keys);
