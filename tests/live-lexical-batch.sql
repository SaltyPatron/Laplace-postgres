-- Pass -v candidate=/absolute/path/to/the/built/module. No installation.
-- The installed scalar result (all fields, including the supporting claim,
-- labels, direction, standings and witnesses) is the compatibility oracle.
\set ON_ERROR_STOP on
BEGIN ISOLATION LEVEL REPEATABLE READ;
SET LOCAL statement_timeout='5s';
SET LOCAL lock_timeout='500ms';
SET LOCAL max_parallel_workers_per_gather=0;
SELECT replace(replace(pg_get_functiondef(p.oid),'FUNCTION public.'||p.proname||'(', 'FUNCTION pg_temp.'||p.proname||'('),quote_literal(p.probin),quote_literal(:'candidate'))
FROM pg_proc p WHERE p.oid IN ('public.laplace_lexical_resolve(bytea,text[],integer,integer)'::regprocedure) \gexec
CREATE OR REPLACE FUNCTION pg_temp.laplace_lexical_resolve_many(
    terms bytea[],
    relation_names text[],
    lim integer DEFAULT NULL,
    max_text integer DEFAULT 0,
    OUT hop integer,
    OUT subject bytea,
    OUT subject_label text,
    OUT relation bytea,
    OUT relation_label text,
    OUT target bytea,
    OUT target_label text,
    OUT claim bytea,
    OUT via_claim bytea,
    OUT rating double precision,
    OUT deviation double precision,
    OUT confidence double precision,
    OUT matches bigint,
    OUT witnesses bigint,
    OUT ordinal integer) RETURNS SETOF record
    LANGUAGE c STABLE SUPPORT public.laplace_srf_support PARALLEL SAFE
    AS :'candidate', 'laplace_lexical_resolve';
CREATE TEMP TABLE request AS
SELECT ARRAY[decode('fb4a699eb6f2f0321b07939be4ad1e10','hex'),decode('4d5d85c3e0e96d5e0469a85b8220203d','hex')] ||
       ARRAY[public.laplace_text_id('apple')::bytea,public.laplace_text_id('dog')::bytea] ids,
       ARRAY['definition','definitions','definition of the synset','synset gloss','skos:definition','short definition','gloss','example','examples','example sentence'] criteria;
\timing on
CREATE TEMP TABLE reference_rows AS
SELECT side::integer AS ordinal, r.*
FROM request, unnest(ids) WITH ORDINALITY u(id,side)
CROSS JOIN LATERAL public.laplace_lexical_resolve(u.id, criteria, 2147483647, 0) r;
CREATE TEMP TABLE candidate_rows AS
SELECT r.*
FROM request, pg_temp.laplace_lexical_resolve_many(ids,criteria,NULL,0) r;
CREATE TEMP TABLE requested_rows AS
SELECT r.* FROM request, pg_temp.laplace_lexical_resolve_many(ids,criteria,1,0) r;
CREATE TEMP TABLE scalar_rows AS
SELECT side::integer AS ordinal,r.*
FROM request, unnest(ids) WITH ORDINALITY u(id,side)
CROSS JOIN LATERAL pg_temp.laplace_lexical_resolve(u.id,criteria,NULL,0) r;
DO $$
BEGIN
 IF EXISTS ((TABLE scalar_rows EXCEPT ALL TABLE reference_rows) UNION ALL
            (TABLE reference_rows EXCEPT ALL TABLE scalar_rows)) THEN
    RAISE EXCEPTION 'scalar compatibility failed';
 END IF;
 IF (SELECT count(DISTINCT ordinal) FROM reference_rows) <> 4 OR
    NOT EXISTS (SELECT FROM reference_rows WHERE via_claim IS NOT NULL) THEN
    RAISE EXCEPTION 'missing lexical evidence for populated case';
 END IF;
 IF EXISTS (
    (SELECT to_jsonb(r) FROM reference_rows r EXCEPT ALL SELECT to_jsonb(c) FROM candidate_rows c)
    UNION ALL
    (SELECT to_jsonb(c) FROM candidate_rows c EXCEPT ALL SELECT to_jsonb(r) FROM reference_rows r)
 ) THEN RAISE EXCEPTION 'lexical batch disagrees with installed scalar'; END IF;
 IF EXISTS (
    WITH winners AS (SELECT DISTINCT ON (ordinal) * FROM reference_rows
      ORDER BY ordinal,confidence DESC,matches DESC,hop,claim)
    (SELECT to_jsonb(r) FROM winners r EXCEPT ALL SELECT to_jsonb(c) FROM requested_rows c)
    UNION ALL
    (SELECT to_jsonb(c) FROM requested_rows c EXCEPT ALL SELECT to_jsonb(r) FROM winners r)
 ) THEN RAISE EXCEPTION 'per-occurrence winner changed'; END IF;
 IF EXISTS (SELECT FROM request, pg_temp.laplace_lexical_resolve_many(ids,criteria,0,0)) OR
    EXISTS (SELECT FROM request, pg_temp.laplace_lexical_resolve_many(ARRAY[]::bytea[],criteria,NULL,0)) THEN
    RAISE EXCEPTION 'empty selection produced results';
 END IF;
END $$;
SELECT ordinal,count(*) AS readings,count(via_claim) AS mediated FROM candidate_rows GROUP BY 1 ORDER BY 1;
ROLLBACK;
