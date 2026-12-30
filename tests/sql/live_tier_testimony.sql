-- Run with psql -v candidate=/absolute/path/to/the/built/module -f this-file.
-- The private names exist only in this backend. Test the installed data
-- directly without replacing the installed extension or any public object.
\set ON_ERROR_STOP on
BEGIN;
SET LOCAL statement_timeout='6s';
SET LOCAL lock_timeout='500ms';
SET LOCAL max_parallel_workers_per_gather=0;
CREATE FUNCTION pg_temp.checked_tier(blake3[],smallint, OUT id blake3, OUT ordinal bigint)
RETURNS SETOF record AS :'candidate','laplace_present_ids_tier' LANGUAGE C STABLE STRICT;
CREATE FUNCTION pg_temp.checked_evidence(bytea[],smallint,integer,boolean,integer, OUT ordinal bigint,
  OUT claim_id bytea, OUT relation_id bytea, OUT relation_label text, OUT peer_id bytea,
  OUT peer_label text, OUT confidence double precision, OUT source_id bytea, OUT source_label text,
  OUT outcome smallint, OUT games double precision, OUT tokens double precision, OUT score double precision,
  OUT trust double precision, OUT dependence_root bytea, OUT position_val integer)
RETURNS SETOF record AS :'candidate','laplace_claim_testimony_labeled' LANGUAGE C STABLE STRICT;
CREATE FUNCTION pg_temp.checked_count(bytea[]) RETURNS bigint
AS :'candidate','laplace_claim_testimony_count' LANGUAGE C STABLE STRICT;
CREATE FUNCTION pg_temp.checked_postings(blake3[],boolean,boolean,OUT ord integer,
  OUT mask bigint,OUT df bigint,OUT total bigint,OUT info_bits double precision)
RETURNS SETOF record AS :'candidate','laplace_posting_stats' LANGUAGE C STABLE STRICT;

-- The independent single-key cursor must agree with the streamed trees,
-- pending-list merge and shared heap visibility checks in this snapshot.
WITH input AS (
  SELECT array_agg(laplace_text_id(word) ORDER BY i) ids
  FROM unnest(ARRAY['a','dog','a dog','dog','capital','人','France','宮','Zugzwang','the','of','and','cat','animal','what','a'])
       WITH ORDINALITY v(word,i)
), expected AS MATERIALIZED (
  SELECT i::integer ord,mask,df,total,info_bits FROM input
  CROSS JOIN LATERAL unnest(ids) WITH ORDINALITY k(id,i)
  CROSS JOIN LATERAL pg_temp.checked_postings(ARRAY[k.id],true,true)
), actual AS MATERIALIZED (
  SELECT r.* FROM input CROSS JOIN LATERAL pg_temp.checked_postings(ids,true,true) r
), errors AS (
  (TABLE expected EXCEPT ALL TABLE actual) UNION ALL (TABLE actual EXCEPT ALL TABLE expected)
)
SELECT (NOT EXISTS (TABLE errors) AND EXISTS (SELECT FROM actual WHERE df>0)) AS exact_postings \gset
\if :exact_postings
\echo PASS streamed posting counts, masks and repeated ordinals match single-key cursors
\else
DO $check$ BEGIN RAISE EXCEPTION 'posting batch mismatch'; END $check$;
\endif

-- Range pruning must preserve equality in the shared upper partition.
-- Repeat the keys to exercise multiplicity and compare (ID,ordinal), not count alone.
WITH sample AS MATERIALIZED (
  SELECT entity,tier FROM physicality_t8plus ORDER BY entity,tier LIMIT 128
), input AS (
  SELECT array_agg(entity ORDER BY entity,tier) ids FROM sample
), targets(t) AS (
  SELECT unnest(ARRAY[7,8,9,10,32]::smallint[]) UNION SELECT tier FROM sample
), expected AS MATERIALIZED (
  SELECT t,k.id,k.ordinal FROM input CROSS JOIN targets
  CROSS JOIN LATERAL unnest(ids||ids) WITH ORDINALITY k(id,ordinal)
  WHERE EXISTS (SELECT FROM physicality p WHERE p.entity=k.id AND p.tier=t)
), actual AS MATERIALIZED (
  SELECT t,r.* FROM input CROSS JOIN targets
  CROSS JOIN LATERAL pg_temp.checked_tier(ids||ids,t) r
), errors AS (
  (TABLE expected EXCEPT ALL TABLE actual) UNION ALL
  (TABLE actual EXCEPT ALL TABLE expected)
)
SELECT (EXISTS (TABLE expected) AND NOT EXISTS (TABLE errors)) AS exact_tiers \gset
\if :exact_tiers
\echo PASS equality and ordinals across shared tiers
\else
DO $check$ BEGIN RAISE EXCEPTION 'populated tier or testimony check failed'; END $check$;
\endif

-- Every occurrence must be indistinguishable from that same input alone,
-- including the peer, witness, lineage, position, and each standing field.
-- Two endpoints of the same attested definition and two copies of an ISO claim test both access modes.
WITH keys AS (
  SELECT laplace_text_id('dog') d,laplace_text_id('sea') s,laplace_text_id('I') i
), cases AS (
  SELECT false direct, ARRAY[blake3_send(d),blake3_send(laplace_text_id('otter')),blake3_send(d),blake3_send(laplace_text_id('獺'))] ids FROM keys
  UNION ALL
  SELECT true,array_fill(blake3_send(laplace_compose(ARRAY[s,i])),ARRAY[2]) FROM keys
), runs AS MATERIALIZED (
  SELECT direct,ids,lim FROM cases CROSS JOIN unnest(ARRAY[-1,0,1,128]) lim
), actual AS MATERIALIZED (
  SELECT direct,lim,ordinal,to_jsonb(r)-'ordinal' data FROM runs
  CROSS JOIN LATERAL pg_temp.checked_evidence(ids,0::smallint,lim,direct,0) r
), expected AS MATERIALIZED (
  SELECT direct,lim,k.ord ordinal,to_jsonb(r)-'ordinal' data FROM runs
  CROSS JOIN LATERAL unnest(ids) WITH ORDINALITY k(id,ord)
  CROSS JOIN LATERAL pg_temp.checked_evidence(ARRAY[k.id],0::smallint,lim,direct,0) r
), errors AS (
  (TABLE expected EXCEPT ALL TABLE actual) UNION ALL
  (TABLE actual EXCEPT ALL TABLE expected)
), counts AS (
  SELECT direct,ordinal,count(*) FILTER(WHERE lim=-1) n,
         count(*) FILTER(WHERE lim=0) empty_n,count(*) FILTER(WHERE lim=1) one_n,
         count(*) FILTER(WHERE lim=128) page_n FROM actual GROUP BY direct,ordinal
)
SELECT (NOT EXISTS (TABLE errors) AND count(*)=6
        AND bool_and(n>0 AND empty_n=0 AND one_n=1 AND page_n=least(n,128))) exact_occurrences
FROM counts \gset
\if :exact_occurrences
\echo PASS testimony matches independent reads for repeated claims and both endpoint roles
\else
DO $check$ BEGIN RAISE EXCEPTION 'populated tier or testimony check failed'; END $check$;
\endif
WITH inputs AS (
  SELECT array_agg(blake3_send(laplace_text_id(word)) ORDER BY ord) ids
  FROM unnest(ARRAY['dog','otter','dog','獺']) WITH ORDINALITY w(word,ord)
)
SELECT pg_temp.checked_count(ids) = (
         SELECT count(*) FROM pg_temp.checked_evidence(ids,0::smallint,-1,false,0)
       ) AND pg_temp.checked_count(ARRAY[]::bytea[]) = 0 AS exact_count
FROM inputs \gset
\if :exact_count
\echo PASS evidence count includes every visible lineage and repeated input
\else
DO $check$ BEGIN RAISE EXCEPTION 'testimony count differs from unrestricted rows'; END $check$;
\endif
ROLLBACK;
