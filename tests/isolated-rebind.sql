-- Destructive DDL for the private cluster in isolated-install.py only.
\set ON_ERROR_STOP on
DO $$ BEGIN
  IF current_setting('laplace_test.cluster',true) IS DISTINCT FROM 'isolated'
    THEN RAISE EXCEPTION 'requires isolated-install.py'; END IF;
END $$;
BEGIN;
SET LOCAL client_min_messages = warning;
DO $$
DECLARE
  original oid := 'laplace_path_length(geometry)'::regprocedure;
  library text := (SELECT probin FROM pg_proc WHERE oid=original);
  statement text := pg_get_functiondef(original);
BEGIN
  IF EXISTS (SELECT FROM laplace_function_bindings() WHERE sql_scope)
    THEN RAISE EXCEPTION 'native SQL execution remains'; END IF;
  -- A distinct spelling of the same installed binary tests module correction
  -- on a function with dependent indexes, without loading an obsolete ABI.
  EXECUTE replace(statement, library, regexp_replace(library, '/([^/]+)$', '/./\1'));
  IF (SELECT probin FROM pg_proc WHERE oid=original) = library
    THEN RAISE EXCEPTION 'module drift fixture failed'; END IF;
  PERFORM laplace_restore_function_bindings();
  IF pg_get_functiondef(original) IS DISTINCT FROM statement
    THEN RAISE EXCEPTION 'module, attributes, or routine OID changed'; END IF;
END $$;
ALTER EXTENSION laplace DROP FUNCTION laplace_measure_witness_batch(blake3[]);
DO $$ BEGIN
  BEGIN
    PERFORM laplace_restore_function_bindings();
    RAISE EXCEPTION 'adopted a non-member function';
  EXCEPTION WHEN duplicate_object THEN NULL;
  END;
END $$;
DROP FUNCTION laplace_measure_witness_batch(blake3[]);
SELECT laplace_restore_function_bindings();
DO $$ BEGIN
  IF NOT EXISTS (
    SELECT FROM pg_depend WHERE classid='pg_proc'::regclass
      AND objid='laplace_measure_witness_batch(blake3[])'::regprocedure
      AND refclassid='pg_extension'::regclass AND deptype='e'
      AND refobjid=(SELECT oid FROM pg_extension WHERE extname='laplace')
  ) THEN RAISE EXCEPTION 'reconstructed function is missing extension membership'; END IF;
END $$;
ROLLBACK;
