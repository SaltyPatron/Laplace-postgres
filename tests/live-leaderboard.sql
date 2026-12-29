-- Compare the installed qualification and the selected candidate on one
-- snapshot. A transaction that has acquired an XID cannot use a saved page.
-- Invoke with psql -X -v candidate=/absolute/path/to/module -f this-file.
\set ON_ERROR_STOP on
SELECT replace(replace(pg_get_functiondef(p.oid),'FUNCTION public.laplace_leaderboard(',
 'FUNCTION pg_temp.laplace_leaderboard('),quote_literal(p.probin),quote_literal(:'candidate'))
FROM pg_proc p WHERE p.oid='public.laplace_leaderboard(integer[],integer,integer,bigint,integer,text,smallint,boolean)'::regprocedure \gexec

BEGIN ISOLATION LEVEL REPEATABLE READ;
SET LOCAL client_min_messages='debug1';
DO $$
DECLARE
 full_page jsonb; repeated jsonb; tail_page jsonb; checked jsonb;
 sparse_count integer;
 original_mem text := current_setting('work_mem');
 budget text;
BEGIN
 -- The part/whole band may be shorter than a page. Count its visible
 -- eligible claims independently, with the same positional requirement.
 SELECT count(*) INTO sparse_count FROM (
    SELECT p.entity
    FROM unnest(ARRAY['meronym','holonym','mero_part','holo_part','mero_member',
                      'holo_member','mero_substance','holo_substance','PART_OF','HAS_A']) k(name)
    CROSS JOIN LATERAL (
      SELECT p.entity FROM physicality p
      WHERE laplace_mask256_has(p.mask,0::smallint) AND laplace_path_length(p.path)>=3
        AND laplace_claim_predicate(p.path)=laplace_text_id(k.name)
        AND EXISTS (SELECT FROM consensus c WHERE c.claim=p.entity AND c.matches>=1)
      LIMIT 20
    ) p LIMIT 20
 ) eligible;
 SELECT jsonb_agg(t ORDER BY ordinality) INTO full_page FROM
   pg_temp.laplace_leaderboard(ARRAY[1,2,3,4],20,0,1,160,NULL,NULL,false) WITH ORDINALITY t;
 SELECT jsonb_agg(t ORDER BY ordinality) INTO repeated FROM
   pg_temp.laplace_leaderboard(ARRAY[4,2,3,1,1],20,0,1,160,NULL,NULL,false) WITH ORDINALITY t;
 IF jsonb_array_length(full_page) IS DISTINCT FROM 60+sparse_count OR repeated IS DISTINCT FROM full_page
    OR EXISTS (SELECT FROM generate_series(1,4) b
               WHERE (SELECT count(*) FROM jsonb_array_elements(full_page) r
                       WHERE (r->>'band')::int=b)
                  <> CASE WHEN b=4 THEN sparse_count ELSE 20 END)
 THEN RAISE EXCEPTION 'incomplete or changed ranked page'; END IF;
 SELECT jsonb_agg(to_jsonb(t)-'ordinality' ORDER BY ordinality) INTO tail_page FROM
   pg_temp.laplace_leaderboard(ARRAY[1,2,3,4],7,13,1,160,NULL,NULL,false) WITH ORDINALITY t;
 IF tail_page IS DISTINCT FROM (SELECT jsonb_agg(row_value-'ordinality' ORDER BY ord)
     FROM (SELECT row_value,ord,row_number() OVER (PARTITION BY row_value->>'band' ORDER BY ord) pos
           FROM jsonb_array_elements(full_page) WITH ORDINALITY x(row_value,ord)) ranked WHERE pos>13)
 THEN RAISE EXCEPTION 'page offset changed band order'; END IF;
 PERFORM pg_current_xact_id();
 SELECT jsonb_agg(t ORDER BY ordinality) INTO checked FROM
   public.laplace_leaderboard(ARRAY[1,2,3,4],20,0,1,160,NULL,NULL,false) WITH ORDINALITY t;
 IF checked IS DISTINCT FROM full_page THEN RAISE EXCEPTION 'full read differs from candidate'; END IF;
 SELECT jsonb_agg(t ORDER BY ordinality) INTO checked FROM
   pg_temp.laplace_leaderboard(ARRAY[1,2,3,4],20,0,1,160,NULL,NULL,false) WITH ORDINALITY t;
 IF checked IS DISTINCT FROM repeated THEN RAISE EXCEPTION 'writer snapshot changed page'; END IF;
 -- Force a mixed compact/spilled run and then a compact in-memory run
 -- without changing the visible claims or allowing frontier reuse.
 FOREACH budget IN ARRAY ARRAY['32MB','80MB'] LOOP
   PERFORM set_config('work_mem',budget,true);
   SELECT jsonb_agg(t ORDER BY ordinality) INTO checked FROM
     pg_temp.laplace_leaderboard(ARRAY[1,2,3,4],20,0,1,160,NULL,NULL,false) WITH ORDINALITY t;
   IF checked IS DISTINCT FROM full_page THEN
     RAISE EXCEPTION 'predicate recheck changed page at %',budget;
   END IF;
 END LOOP;
 PERFORM set_config('work_mem',original_mem,true);
 -- A rank merge may have prefetched a partition head for a band another
 -- partition has since filled. Compare offsets with a different request
 -- order while the writer snapshot excludes frontier reuse.
 SELECT jsonb_agg(t ORDER BY ordinality) INTO full_page FROM
   pg_temp.laplace_leaderboard(ARRAY[1,2,3,4],20,0,1,160,NULL,NULL,true) WITH ORDINALITY t;
 SELECT jsonb_agg(to_jsonb(t)-'ordinality' ORDER BY ordinality) INTO tail_page FROM
   pg_temp.laplace_leaderboard(ARRAY[4,3,2,1,1],7,13,1,160,NULL,NULL,true) WITH ORDINALITY t;
 IF tail_page IS DISTINCT FROM (SELECT jsonb_agg(row_value-'ordinality' ORDER BY ord)
     FROM (SELECT row_value,ord,row_number() OVER (PARTITION BY row_value->>'band' ORDER BY ord) pos
           FROM jsonb_array_elements(full_page) WITH ORDINALITY x(row_value,ord)) ranked WHERE pos>13)
 THEN RAISE EXCEPTION 'page offset changed match order'; END IF;
END $$;
ROLLBACK;

BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY;
SET LOCAL client_min_messages='debug1';
SELECT pg_current_snapshot();
EXPLAIN (ANALYZE,BUFFERS,TIMING OFF) SELECT * FROM
 pg_temp.laplace_leaderboard(ARRAY[1,2,3,4],20,0,1,160,NULL,NULL,false);
EXPLAIN (ANALYZE,BUFFERS,TIMING OFF) SELECT * FROM
 pg_temp.laplace_leaderboard(ARRAY[1,2,3,4],20,0,1,160,NULL,NULL,false);
EXPLAIN (ANALYZE,BUFFERS,TIMING OFF) SELECT * FROM
 pg_temp.laplace_leaderboard(ARRAY[1,2,3,4],20,0,1,160,NULL,NULL,true);
ROLLBACK;
