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
CREATE OR REPLACE FUNCTION pg_temp.laplace_lexical_readings(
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
    OUT ordinal integer,
    OUT subject_upos text[]) RETURNS SETOF record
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

-- A roleset is itself a witnessed endpoint. Its final number is not
-- evidence for following all claims about that number. Use the actual
-- stored paths so the test also covers nested identifier composition.
CREATE TEMP TABLE roles AS
SELECT row_number() OVER (ORDER BY w)::int ord, laplace_text_id(w) root,
       id, (laplace_parts(path))[3] suffix
FROM (VALUES ('whiff','d7301c127cb170101b9d73a2a25a8d2a'::blake3),
             ('jealous','509c025b9a0872ac40941aa3ef18e562'::blake3),
             ('slaughter','06fc0c0855cdde0e063cad61ccb30834'::blake3)) v(w,id)
JOIN physicality ON entity=id
WHERE (laplace_parts(path))[1]=laplace_text_id(w)
  AND (laplace_parts(path))[2]=laplace_text_id('.');
CREATE TEMP TABLE role_hits AS
SELECT lang,ordinal,blake3_from_bytea(subject) subject,via_claim,subject_upos
FROM (VALUES (NULL::text),('en')) scope(lang)
CROSS JOIN LATERAL pg_temp.laplace_lexical_readings(
    ARRAY(SELECT blake3_send(root) FROM roles ORDER BY ord),NULL,NULL,0,lang);
DO $$
BEGIN
 IF (SELECT count(*) FROM roles)<>3 OR
    (SELECT count(*) FROM (SELECT DISTINCT lang,ordinal FROM role_hits
     JOIN roles ON ordinal=ord AND subject=id WHERE via_claim IS NOT NULL) h)<>6
 THEN RAISE EXCEPTION 'lost a witnessed roleset endpoint'; END IF;
 IF EXISTS (SELECT FROM role_hits JOIN roles ON ordinal=ord AND subject=suffix)
 THEN RAISE EXCEPTION 'followed a roleset suffix as a concept'; END IF;
 IF EXISTS (SELECT FROM role_hits JOIN roles ON ordinal=ord AND subject=id
    WHERE root=laplace_text_id('whiff') AND subject_upos IS DISTINCT FROM ARRAY['VERB'])
 THEN RAISE EXCEPTION 'roleset inherited the ambiguous spelling mask'; END IF;
END $$;

-- Preserve the target of the witnessed claim, but present the content of
-- a language-qualified description. Derive both from the live paths.
CREATE TEMP TABLE glosses AS
WITH found AS MATERIALIZED (
    SELECT r.* FROM roots CROSS JOIN LATERAL pg_temp.laplace_lexical_readings(
      ARRAY(SELECT blake3_send(laplace_text_id(w)) FROM unnest(words) w),
      ARRAY['skos:definition'],NULL,0,'en') r
), proof AS MATERIALIZED (
    SELECT entity,laplace_parts(path) p FROM laplace_paths(
        ARRAY(SELECT DISTINCT blake3_from_bytea(claim) FROM found))
), packages AS MATERIALIZED (
    SELECT entity,laplace_parts(path) t FROM laplace_paths(
        ARRAY(SELECT DISTINCT p[3] FROM proof))
)
SELECT target,target_label,p[3] package,laplace_text(t[1]) content
FROM found JOIN proof ON proof.entity=blake3_from_bytea(claim)
JOIN packages ON packages.entity=p[3]
WHERE cardinality(t)=2 AND t[2]=laplace_text_id('eng');
DO $$
BEGIN
 IF NOT EXISTS (SELECT FROM glosses) OR EXISTS (
      SELECT FROM glosses WHERE target IS DISTINCT FROM blake3_send(package)
       OR target_label IS DISTINCT FROM content)
 THEN RAISE EXCEPTION 'lost the gloss package or exposed its language wrapper as prose'; END IF;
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
