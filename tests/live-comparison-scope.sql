-- Run against the populated desktop with -v candidate=... (library without suffix).
\set ON_ERROR_STOP on
BEGIN ISOLATION LEVEL REPEATABLE READ;
SET LOCAL statement_timeout='30s';
SET LOCAL lock_timeout='1s';
CREATE OR REPLACE FUNCTION pg_temp.laplace_lexical_resolve_many(
    terms bytea[],
    relation_names text[],
    lim integer,
    max_text integer,
    preferred_lang text,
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
CREATE OR REPLACE FUNCTION pg_temp.laplace_compare_curves4d(
    x_id bytea, y_id bytea, max_text integer,
    OUT side integer, OUT ordinal integer,
    OUT x double precision, OUT y double precision,
    OUT z double precision, OUT m double precision,
    OUT frechet double precision, OUT dtw double precision, OUT hausdorff double precision,
    OUT child bytea, OUT child_label text) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 64 SUPPORT public.laplace_srf_support PARALLEL SAFE
    AS :'candidate', 'laplace_compare_curves4d';

-- Each input has a witnessed English sense and another language at the
-- same spelling. Validate against the language vertex, never label text.
CREATE TEMP TABLE roots AS SELECT ARRAY['Nyssa','pelota','grief','castrato','pelota'] words;
CREATE TEMP TABLE readings AS
SELECT r.* FROM roots CROSS JOIN LATERAL pg_temp.laplace_lexical_resolve_many(
    ARRAY(SELECT blake3_send(laplace_text_id(w)) FROM unnest(words) w),
    ARRAY['definition'],NULL,0,'en') r;
DO $$
BEGIN
 IF (SELECT count(distinct ordinal) FROM readings)<>(SELECT cardinality(words) FROM roots)
 THEN RAISE EXCEPTION 'lost a lexical input'; END IF;
 IF EXISTS (
     SELECT FROM readings r JOIN physicality p ON p.entity=blake3_from_bytea(r.via_claim)
     JOIN physicality s ON s.entity=(laplace_parts(p.path))[3]
     WHERE cardinality(laplace_parts(s.path))=3 AND
       (laplace_parts(s.path))[2] NOT IN (laplace_text_id('en'),laplace_text_id('eng')))
 THEN RAISE EXCEPTION 'foreign sense reentered readings'; END IF;
 IF EXISTS (
   (SELECT to_jsonb(r)-'ordinal' FROM readings r WHERE ordinal=2
    EXCEPT ALL SELECT to_jsonb(r)-'ordinal' FROM readings r WHERE ordinal=5)
   UNION ALL
   (SELECT to_jsonb(r)-'ordinal' FROM readings r WHERE ordinal=5
    EXCEPT ALL SELECT to_jsonb(r)-'ordinal' FROM readings r WHERE ordinal=2))
 THEN RAISE EXCEPTION 'lost repeated input bindings'; END IF;
END $$;

CREATE TEMP TABLE curves AS
SELECT * FROM pg_temp.laplace_compare_curves4d(
    blake3_send(laplace_text_id('battle')),blake3_send(laplace_text_id('communion')),160);
DO $$
BEGIN
 IF (SELECT array_agg(word ORDER BY side) FROM
     (SELECT side,string_agg(child_label,'' ORDER BY ordinal) word FROM curves GROUP BY side) p)
       IS DISTINCT FROM ARRAY['battle','communion']
 THEN RAISE EXCEPTION 'lost run positions'; END IF;
 IF EXISTS (SELECT FROM curves WHERE child IS DISTINCT FROM blake3_send(laplace_text_id(child_label)))
 THEN RAISE EXCEPTION 'wrong child handle'; END IF;
 IF EXISTS (
   WITH original AS (SELECT to_jsonb(p) row FROM public.laplace_compare_curves4d(
      blake3_send(laplace_text_id('battle')),blake3_send(laplace_text_id('communion'))) p),
   labeled AS (SELECT to_jsonb(c)-'child'-'child_label' row FROM curves c)
   (TABLE original EXCEPT ALL TABLE labeled) UNION ALL (TABLE labeled EXCEPT ALL TABLE original))
 THEN RAISE EXCEPTION 'curve coordinates or metrics changed'; END IF;
END $$;
ROLLBACK;
