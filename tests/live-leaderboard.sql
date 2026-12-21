-- Compare the installed qualification and the selected candidate on one
-- snapshot. A transaction that has acquired an XID cannot use a saved page.
-- Invoke with psql -X -v candidate=/absolute/path/to/module -f this-file.
\set ON_ERROR_STOP on
SET statement_timeout='60s';
SET lock_timeout='1s';
SELECT replace(replace(pg_get_functiondef(p.oid),'FUNCTION public.laplace_leaderboard(',
 'FUNCTION pg_temp.laplace_leaderboard('),quote_literal(p.probin),quote_literal(:'candidate'))
FROM pg_proc p WHERE p.oid='public.laplace_leaderboard(integer[],integer,integer,bigint,integer,text,smallint,boolean)'::regprocedure \gexec

BEGIN ISOLATION LEVEL REPEATABLE READ;
SET LOCAL client_min_messages='debug1';
DO $$
DECLARE
 full_page jsonb; repeated jsonb; tail_page jsonb; checked jsonb;
BEGIN
 SELECT jsonb_agg(t ORDER BY ordinality) INTO full_page FROM
   pg_temp.laplace_leaderboard(ARRAY[1,2,3,4],20,0,1,160,NULL,NULL,false) WITH ORDINALITY t;
 SELECT jsonb_agg(t ORDER BY ordinality) INTO repeated FROM
   pg_temp.laplace_leaderboard(ARRAY[4,2,3,1,1],20,0,1,160,NULL,NULL,false) WITH ORDINALITY t;
 IF jsonb_array_length(full_page) IS DISTINCT FROM 80 OR repeated IS DISTINCT FROM full_page
 THEN RAISE EXCEPTION 'incomplete or changed ranked page'; END IF;
 SELECT jsonb_agg(to_jsonb(t)-'ordinality' ORDER BY ordinality) INTO tail_page FROM
   pg_temp.laplace_leaderboard(ARRAY[1,2,3,4],7,13,1,160,NULL,NULL,false) WITH ORDINALITY t;
 IF tail_page IS DISTINCT FROM (SELECT jsonb_agg(row_value-'ordinality' ORDER BY ord)
     FROM jsonb_array_elements(full_page) WITH ORDINALITY x(row_value,ord) WHERE (ord-1)%20>=13)
 THEN RAISE EXCEPTION 'page offset changed band order'; END IF;
 PERFORM pg_current_xact_id();
 SELECT jsonb_agg(t ORDER BY ordinality) INTO checked FROM
   public.laplace_leaderboard(ARRAY[1,2,3,4],20,0,1,160,NULL,NULL,false) WITH ORDINALITY t;
 IF checked IS DISTINCT FROM full_page THEN RAISE EXCEPTION 'full read differs from candidate'; END IF;
 SELECT jsonb_agg(t ORDER BY ordinality) INTO checked FROM
   pg_temp.laplace_leaderboard(ARRAY[1,2,3,4],20,0,1,160,NULL,NULL,false) WITH ORDINALITY t;
 IF checked IS DISTINCT FROM repeated THEN RAISE EXCEPTION 'writer snapshot changed page'; END IF;
END $$;
ROLLBACK;

BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY;
SET LOCAL client_min_messages='debug1';
SELECT pg_current_snapshot();
EXPLAIN (ANALYZE,BUFFERS,TIMING OFF) SELECT * FROM
 pg_temp.laplace_leaderboard(ARRAY[1,2,3,4],20,0,1,160,NULL,NULL,false);
EXPLAIN (ANALYZE,BUFFERS,TIMING OFF) SELECT * FROM
 pg_temp.laplace_leaderboard(ARRAY[1,2,3,4],20,0,1,160,NULL,NULL,false);
ROLLBACK;
