-- psql -X -d laplace -f tests/live-explore-routes.sql
-- Installed pull image, populated lexical and annotation records.
\set ON_ERROR_STOP on
BEGIN ISOLATION LEVEL REPEATABLE READ;
SET LOCAL statement_timeout='15s';
SET LOCAL lock_timeout='1s';
CREATE TEMP TABLE evidence ON COMMIT DROP AS
SELECT * FROM laplace_response_field(
  ARRAY[decode(laplace_text_id('telephone')::text,'hex'),decode(laplace_text_id('dog')::text,'hex')],
  NULL,2,0,0,'en') WHERE route=0;
CREATE TEMP TABLE graph ON COMMIT DROP AS
SELECT root,g.* FROM unnest(ARRAY[laplace_text_id('Jefferson'),laplace_text_id('telephone'),
  laplace_text_id('dog')]) root
CROSS JOIN LATERAL laplace_graph_walk(root,4,24,256) g;
CREATE TEMP TABLE observed ON COMMIT DROP AS
SELECT claim_id c,source_id a,target_id b,predicate_id p,matches m,witnesses w
FROM graph WHERE kind='consensus'
UNION ALL
SELECT blake3_from_bytea(claim),blake3_from_bytea(CASE WHEN outbound THEN source ELSE target END),
       blake3_from_bytea(CASE WHEN outbound THEN target ELSE source END),
       blake3_from_bytea(relation),matches,witnesses FROM evidence;
ANALYZE observed;
DO $$
BEGIN
 IF (SELECT count(DISTINCT root) FROM graph WHERE kind='consensus')<>3 OR
    (SELECT count(DISTINCT occ) FROM evidence WHERE round=2)<>2 THEN
    RAISE EXCEPTION 'missing graph claims or second-round evidence'; END IF;
 IF NOT EXISTS (SELECT FROM evidence WHERE round=1 AND outbound
    AND blake3_from_bytea(relation)=laplace_text_id('part of speech')) THEN
    RAISE EXCEPTION 'lost direct annotation evidence'; END IF;
 IF EXISTS (SELECT FROM evidence WHERE round>1 AND blake3_from_bytea(source) IN
    (laplace_text_id('eng'),laplace_text_id('NOUN'),laplace_text_id('VERB'))) THEN
    RAISE EXCEPTION 'expanded a classification as a semantic peer'; END IF;
 IF NOT EXISTS (SELECT FROM evidence WHERE round=2 AND blake3_from_bytea(source)=laplace_text_id('i46360')) THEN
    RAISE EXCEPTION 'lost independent lexical route'; END IF;
 IF EXISTS (
    WITH keys AS MATERIALIZED (SELECT DISTINCT c FROM observed),
    paths AS MATERIALIZED (SELECT entity,laplace_parts(path) parts FROM laplace_paths(ARRAY(SELECT c FROM keys))),
    voices AS MATERIALIZED (SELECT claim,count(DISTINCT witness) n
       FROM keys JOIN attestation ON claim=c GROUP BY claim)
    SELECT FROM observed LEFT JOIN paths ON entity=c LEFT JOIN voices ON voices.claim=c
       LEFT JOIN consensus s ON s.claim=c
    WHERE parts IS NULL OR cardinality(parts) NOT IN (2,3)
       OR parts[1]<>a OR parts[cardinality(parts)]<>b
       OR (cardinality(parts)=3 AND parts[2] IS DISTINCT FROM p)
       OR laplace_compose(parts)<>c OR s.matches IS DISTINCT FROM m
       OR voices.n IS DISTINCT FROM w OR w<1
 ) THEN RAISE EXCEPTION 'claim differs from path, consensus or testimony'; END IF;
 IF EXISTS (SELECT FROM graph g WHERE kind='attestation'
    AND NOT EXISTS (SELECT FROM attestation WHERE witness=g.source_id AND claim=g.target_id))
    OR NOT EXISTS (SELECT FROM graph WHERE kind='attestation') THEN
    RAISE EXCEPTION 'missing or unsupported provenance'; END IF;
END $$;
SELECT root,kind,count(*) FROM graph GROUP BY 1,2 ORDER BY 1,2;
SELECT round,occ,count(*) FROM evidence GROUP BY 1,2 ORDER BY 1,2;
ROLLBACK;
