-- psql -X -d laplace -v subject=chess -f tests/live-container-pages.sql
-- Requires a populated term with at least 101 distinct direct parents.
\set ON_ERROR_STOP on
BEGIN ISOLATION LEVEL REPEATABLE READ;
SET LOCAL statement_timeout='30s';
SET LOCAL lock_timeout='1s';
CREATE TEMP TABLE subject ON COMMIT DROP AS SELECT laplace_resolve_ref(:'subject') AS id;
DO $$
DECLARE
  seed bytea := (SELECT id FROM subject);
  direct bigint;
  mismatched bigint;
  received bigint;
  distinct_ids bigint;
BEGIN
  IF seed IS NULL THEN RAISE EXCEPTION 'Unknown term'; END IF;
  SELECT total_count INTO direct FROM laplace_entity_containers(seed,1,1,0,160);
  IF direct IS NULL OR direct <= 100 THEN
    RAISE EXCEPTION 'Expected more than 100 direct parents, got %', direct;
  END IF;
  WITH whole AS MATERIALIZED (
    SELECT ord,entity_id,tier,hop_count,total_count
    FROM laplace_entity_containers(seed,3,100,0,160) WITH ORDINALITY AS c(entity_id,tier,category,hop_count,label,total_count,source_id,source_label,ord)
  ), paged AS MATERIALIZED (
    SELECT start_at+ord AS ord,entity_id,tier,hop_count,total_count
    FROM (VALUES (0),(50)) p(start_at)
    CROSS JOIN LATERAL laplace_entity_containers(seed,3,50,start_at,160) WITH ORDINALITY AS c(entity_id,tier,category,hop_count,label,total_count,source_id,source_label,ord)
  )
  SELECT count(*),count(DISTINCT entity_id),
         (SELECT count(*) FROM ((TABLE whole EXCEPT ALL TABLE paged) UNION ALL (TABLE paged EXCEPT ALL TABLE whole)) diffs)
  INTO received,distinct_ids,mismatched FROM paged;
  IF received<>100 OR distinct_ids<>100 OR mismatched<>0 THEN
    RAISE EXCEPTION 'Inconsistent container pages: % rows, % distinct, % differences', received, distinct_ids, mismatched;
  END IF;
  IF EXISTS (SELECT FROM laplace_entity_containers(seed,3,1,0,160) WHERE total_count IS NOT NULL) THEN
    RAISE EXCEPTION 'A walk that still has deeper frontiers reported a total';
  END IF;
  IF (SELECT count(*) FROM laplace_entity_containers(seed,1,2,(direct-1)::integer,160)
      WHERE total_count = direct AND hop_count = 1) <> 1 THEN
    RAISE EXCEPTION 'Direct parent count does not locate the last parent';
  END IF;
  RAISE NOTICE 'Container paging agrees for % direct parents and two three-hop pages', direct;
END $$;
ROLLBACK;
