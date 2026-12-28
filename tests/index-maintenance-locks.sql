-- Run after installation in a disposable database. Exercise the real
-- reconciliation entry points twice, including the stage setup fast path.
\set ON_ERROR_STOP on
SELECT public.laplace_ensure_stage(), public.laplace_schema_indexes();
BEGIN;
SELECT public.laplace_ensure_stage(), public.laplace_schema_indexes();
DO $$
DECLARE conflicts text;
BEGIN
  SELECT string_agg(format('%s %s', l.relation::regclass, l.mode), ', ')
    INTO conflicts
    FROM pg_locks l JOIN pg_class c ON c.oid = l.relation
   WHERE l.pid = pg_backend_pid() AND c.relkind IN ('r','p')
     AND c.relnamespace IN ('public'::regnamespace, 'stage'::regnamespace)
     AND l.mode IN ('ShareLock','ShareRowExclusiveLock','ExclusiveLock','AccessExclusiveLock');
  IF conflicts IS NOT NULL THEN
    RAISE EXCEPTION 'Index verification blocked ingestion on %', conflicts;
  END IF;
END $$;
ROLLBACK;
