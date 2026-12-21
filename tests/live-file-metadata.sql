-- Compare byte-for-byte with the indexed file set, using the same snapshot
-- for file discovery, metadata resolution and both explicit and full pages.
\set ON_ERROR_STOP on
BEGIN ISOLATION LEVEL REPEATABLE READ;
SET LOCAL statement_timeout='6s';
SET LOCAL lock_timeout='500ms';
SET LOCAL max_parallel_workers_per_gather=0;
SELECT replace(replace(pg_get_functiondef(p.oid),'FUNCTION public.'||p.proname||'(', 'FUNCTION pg_temp.'||p.proname||'('),quote_literal(p.probin),quote_literal(:'candidate'))
FROM pg_proc p WHERE p.oid IN ('public.laplace_file_metadata(blake3[])'::regprocedure,'public.laplace_search_code(bytea[],text,integer,integer)'::regprocedure,'public.laplace_code_symbols(blake3[],boolean)'::regprocedure) \gexec
\timing on
CREATE TEMP TABLE matched AS SELECT file, unit_length, unit_tier FROM laplace_held_files(ARRAY[laplace_text_id('Laplace')],NULL,-1,9223372036854775807) WHERE file IS NOT NULL;
CREATE TEMP TABLE meta AS SELECT * FROM pg_temp.laplace_file_metadata(ARRAY(SELECT file FROM matched));
CREATE TEMP TABLE results AS SELECT row_number() over () AS pos, file, file_path, matched_keys FROM pg_temp.laplace_search_code(ARRAY[laplace_text_id('Laplace')::bytea],NULL,NULL,0);

CREATE TEMP TABLE page AS SELECT * FROM pg_temp.laplace_search_code(ARRAY[laplace_text_id('Laplace')::bytea],NULL,1,0);
DO $$
BEGIN
 IF NOT EXISTS (SELECT FROM matched) OR EXISTS (
    (SELECT file FROM matched EXCEPT ALL SELECT blake3_from_bytea(file) FROM results)
    UNION ALL
    (SELECT blake3_from_bytea(file) FROM results EXCEPT ALL SELECT file FROM matched)
 ) THEN RAISE EXCEPTION 'document search lost or repeated a file'; END IF;
 IF (SELECT count(*) FROM page) <> 1 OR NOT EXISTS (
    SELECT FROM page JOIN results USING (file,file_path,matched_keys) WHERE pos=1
 ) THEN RAISE EXCEPTION 'page one differs from the first eligible record'; END IF;
 IF EXISTS ((SELECT entity,coalesce(pathname,filename,'') FROM meta
             EXCEPT ALL SELECT blake3_from_bytea(file),file_path FROM results)
            UNION ALL (SELECT blake3_from_bytea(file),file_path FROM results
             EXCEPT ALL SELECT entity,coalesce(pathname,filename,'') FROM meta))
 THEN RAISE EXCEPTION 'file paths differ across readers'; END IF;
END $$;
SELECT count(*) AS files, count(pathname) AS recorded_paths, count(filename) AS recorded_names FROM meta;
ROLLBACK;
