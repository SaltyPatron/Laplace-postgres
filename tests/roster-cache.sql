-- Run via psql -v roster_cache_check=1 -f tests/sql/read_ops.sql in a
-- disposable lp_read_check_<hex> database only. No write XID may be assigned
-- to the snapshot that calls the roster or it bypasses shared publication.
\set ON_ERROR_STOP on
DO $$
BEGIN
  IF current_database() !~ '^lp_read_check_[0-9a-f]+$' THEN
    RAISE EXCEPTION 'roster cache check requires an isolated reader database';
  END IF;
END $$;
COMMIT;

CREATE FUNCTION pg_temp.check_played(expected int) RETURNS void LANGUAGE plpgsql AS $$
DECLARE
  page jsonb;
  actual int;
BEGIN
  IF pg_current_xact_id_if_assigned() IS NOT NULL THEN
    RAISE EXCEPTION 'roster read in a writing transaction';
  END IF;
  page := public.laplace_chess_players(NULL,25,0)::jsonb;
  SELECT coalesce(sum((p->>'games')::int),0) INTO actual
    FROM pg_temp.roster_roots r, jsonb_array_elements(page->'players') p
    WHERE p->>'name'=r.player;
  IF actual <> expected THEN
    RAISE EXCEPTION 'expected % played games, got % in %',expected,actual,page;
  END IF;
END $$;

SET client_min_messages = debug1;
INSERT INTO attestation(claim,witness,lineage,games,tokens,score,"position",trust)
  SELECT original,original,NULL,0,0,0,NULL,0.90 FROM pg_temp.roster_roots;
SELECT pg_temp.check_played(0);
BEGIN;
DELETE FROM attestation USING pg_temp.roster_roots WHERE claim=original AND witness=original;
INSERT INTO attestation(claim,witness,lineage,games,tokens,score,"position",trust)
  SELECT replacement,replacement,NULL,0,0,0,NULL,0.90 FROM pg_temp.roster_roots;
COMMIT;
SELECT pg_temp.check_played(0);
INSERT INTO attestation(claim,witness,lineage,games,tokens,score,"position",trust)
  SELECT played,played,NULL,0,0,0,NULL,0.90 FROM pg_temp.roster_roots;
SELECT pg_temp.check_played(1);
-- Pass -v roster_reader=<existing read-only role> to alternate scopes.
-- Each switch invalidates the backend-local projection. DEBUG1 reports
-- a separate initial fill and shared reuse for both populated scopes.
\if :{?roster_reader}
GRANT SELECT ON pg_temp.roster_roots TO :"roster_reader";
SET ROLE :"roster_reader";
SELECT pg_temp.check_played(1);
RESET ROLE;
SELECT pg_temp.check_played(1);
SET ROLE :"roster_reader";
SELECT pg_temp.check_played(1);
RESET ROLE;
SELECT pg_temp.check_played(1);
\endif
INSERT INTO attestation(claim,witness,lineage,games,tokens,score,"position",trust)
  SELECT original,original,NULL,0,0,0,NULL,0.90 FROM pg_temp.roster_roots;
SELECT pg_temp.check_played(1);
DELETE FROM attestation USING pg_temp.roster_roots WHERE claim=original AND witness=original;
SELECT pg_temp.check_played(1);
DELETE FROM attestation USING pg_temp.roster_roots WHERE claim=played AND witness=played;
SELECT pg_temp.check_played(0);
SET client_min_messages = warning;
