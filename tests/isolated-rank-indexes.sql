-- Only the loopback installation owned by isolated-install.py may run this.
\set ON_ERROR_STOP on
BEGIN;
DO $$ BEGIN
  IF current_setting('laplace_test.cluster',true) IS DISTINCT FROM 'isolated' THEN
    RAISE EXCEPTION 'requires isolated-install.py';
  END IF;
END $$;
SET LOCAL search_path = pg_catalog;
SELECT public.laplace_verify_rank_indexes();
SET LOCAL search_path = public;
DO $$
BEGIN
  BEGIN
    ALTER INDEX consensus_matches RENAME TO original_matches;
    CREATE INDEX consensus_matches ON consensus(matches);
    PERFORM laplace_schema_indexes();
    RAISE EXCEPTION 'ascending stream published';
  EXCEPTION WHEN object_not_in_prerequisite_state THEN
    IF SQLERRM NOT LIKE 'Unusable ranked reader index consensus_matches on %' THEN RAISE; END IF;
  END;
  BEGIN
    ALTER INDEX physicality_predicates RENAME TO original_predicates;
    CREATE INDEX physicality_predicates ON physicality(laplace_claim_predicate(path), entity, tier)
      WHERE laplace_mask256_has(mask, 0::smallint) AND laplace_path_length(path) >= 4;
    PERFORM laplace_schema_indexes();
    RAISE EXCEPTION 'wrong eligibility published';
  EXCEPTION WHEN object_not_in_prerequisite_state THEN
    IF SQLERRM NOT LIKE 'Unusable ranked reader index physicality_predicates on %' THEN RAISE; END IF;
  END;
  BEGIN
    ALTER INDEX consensus_matches RENAME TO original_matches;
    CREATE INDEX consensus_matches ON ONLY consensus(matches DESC);
    PERFORM laplace_verify_rank_indexes();
    RAISE EXCEPTION 'unattached index published';
  EXCEPTION WHEN object_not_in_prerequisite_state THEN
    IF SQLERRM NOT LIKE 'Unusable ranked reader index consensus_matches on %' THEN RAISE; END IF;
  END;
END $$;
SELECT laplace_verify_rank_indexes();
ROLLBACK;
