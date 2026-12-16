\set ECHO none
\pset format unaligned
\pset tuples_only on
SET client_min_messages = warning;
-- An unregistered handle must never authorize a reading, even if the
-- same sentence can be read using the installed UD witness.
DO $$
DECLARE
  src blake3 := laplace_text_id('unregistered grammar scope ' || pg_backend_pid()::text);
  passage_text text := E'Iris carries the blue ledger.  Iris carries the ledger?\nPip carries the letter.';
  rebuilt text;
  sentences integer;
  answers integer;
BEGIN
  SELECT string_agg(passage,'' ORDER BY sentence),count(*),
         count(*) FILTER(WHERE relation IS NOT NULL OR context IS NOT NULL OR evidence IS NOT NULL
                  OR subject IS NOT NULL OR object_text IS NOT NULL OR predicate IS NOT NULL
                  OR disposition IS NULL OR disposition='Candidate')
    INTO rebuilt,sentences,answers FROM laplace_predications(passage_text,src);
  IF rebuilt IS DISTINCT FROM passage_text OR sentences<>3 OR answers<>0 THEN
    RAISE EXCEPTION 'Missing source scope allowed a reading or lost text';
  END IF;
  IF EXISTS(SELECT FROM laplace_named_predications(passage_text,src,ARRAY['Iris','Pip'])
            WHERE relation IS NOT NULL OR cardinality(declared_names)<>0) THEN
    RAISE EXCEPTION 'A cast declaration supplied an unwitnessed verb frame';
  END IF;
  IF EXISTS(SELECT FROM laplace_predications('',src))
     OR EXISTS(SELECT FROM laplace_perceptions(laplace_text_id('unregistered edition'),src))
     OR EXISTS(SELECT FROM laplace_predications(E' \t\n',src))
     OR EXISTS(SELECT FROM laplace_aligned_readings(laplace_text_id('unregistered edition'),src)) THEN
    RAISE EXCEPTION 'Empty input or missing registration emitted an answer';
  END IF;
  BEGIN
    PERFORM * FROM laplace_predications(repeat('a',65537),src);
    RAISE EXCEPTION 'Passage overflow was silently accepted';
  EXCEPTION WHEN program_limit_exceeded THEN NULL;
  END;
END $$;
SELECT 'Reading scope, exact sentence coverage and explicit limits passed';
