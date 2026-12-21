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
CREATE TEMP TABLE trace ON COMMIT DROP AS
SELECT 'question' AS sample, t.* FROM laplace_forward_trace('How does lightning work?',32,5,0.,10,4,8) t
UNION ALL
SELECT 'word', t.* FROM laplace_forward_trace('telephone',128,5,0.,10,2,24) t;
CREATE TEMP TABLE trace_claims ON COMMIT DROP AS
WITH oriented AS (
 SELECT (CASE WHEN support_outbound THEN support_anchor_id_hex ELSE entity_id_hex END)::blake3 a,
        (CASE WHEN support_outbound THEN entity_id_hex ELSE support_anchor_id_hex END)::blake3 b,
        support_relation_id_hex::blake3 p, support_witnesses m, support_sources w
 FROM trace WHERE declared_result
)
SELECT *,laplace_compose(ARRAY[a,p,b]) c,
       CASE WHEN p=laplace_text_id('member') THEN laplace_compose(ARRAY[a,b]) END pair
FROM oriented;
DO $$
BEGIN
 IF (SELECT count(DISTINCT (sample,event)) FROM trace WHERE declared_result)<>4 OR
    EXISTS (SELECT FROM trace WHERE declared_result AND
      (support_anchor_id_hex IS NULL OR support_anchor_id_hex=entity_id_hex OR
       support_relation_id_hex IS NULL OR support_sources<1)) THEN
    RAISE EXCEPTION 'missing or self-supported trace events'; END IF;
 IF EXISTS (SELECT FROM trace WHERE sample='question' AND
    (ordered_context_count<>8 OR support_anchor_id_hex=laplace_text_id('?')::text)) THEN
    RAISE EXCEPTION 'lost an ordered separator or promoted it to a topic'; END IF;
 IF EXISTS (
   WITH ids AS MATERIALIZED (SELECT c FROM trace_claims UNION SELECT pair FROM trace_claims WHERE pair IS NOT NULL),
   paths AS MATERIALIZED (SELECT entity,laplace_parts(path) parts FROM laplace_paths(ARRAY(SELECT c FROM ids))),
   voices AS MATERIALIZED (SELECT claim,count(DISTINCT witness) n FROM ids JOIN attestation ON claim=c GROUP BY claim),
   verified AS MATERIALIZED (SELECT entity,parts,n,matches FROM paths JOIN voices ON voices.claim=entity
     JOIN consensus s ON s.claim=entity)
   SELECT FROM trace_claims t WHERE NOT EXISTS (
     SELECT FROM verified WHERE n=t.w AND matches=t.m AND
      ((entity=t.c AND parts=ARRAY[t.a,t.p,t.b]) OR (entity=t.pair AND parts=ARRAY[t.a,t.b])))
 ) THEN RAISE EXCEPTION 'trace does not match ordered testimony and standing'; END IF;
END $$;
SELECT sample,event,count(*) FROM trace GROUP BY 1,2 ORDER BY 1,2;
-- The loader treats scalar roots as ROM entries. Their assignments still
-- have packed claim masks. Stored subjects must carry the same UPOS flags.
CREATE TEMP TABLE assignments ON COMMIT DROP AS
WITH keys AS (
 SELECT array_agg(laplace_text_id(s)) a
 FROM unnest(ARRAY['dog','telephone','Jefferson','lightning','work','How','does','?']) s
), carriers AS MATERIALIZED (
 SELECT mask,laplace_parts(path) p FROM keys,
 LATERAL laplace_holders_with_standings(a,'{}',true,(-1)::smallint,(-1)::bigint,1::smallint,NULL,1::smallint)
), binary_tags AS MATERIALIZED (
 SELECT p[1] subject,p[2] tag,mask FROM carriers WHERE cardinality(p)=2
), tag_keys AS (
 SELECT array_agg(DISTINCT tag) ids FROM binary_tags
), slots AS MATERIALIZED (
 SELECT ids[i] tag,laplace_mask_slot(b.bank,content) bits
 FROM tag_keys CROSS JOIN LATERAL laplace_labels(ids)
 CROSS JOIN LATERAL laplace_bank_of(ids[i]) b WHERE b.bank='upos'
), subjects AS MATERIALIZED (
 SELECT a[ord] subject,mask FROM keys,LATERAL laplace_posting_stats(a,true,false)
)
SELECT subject,tag,bits,t.mask path_mask,s.mask subject_mask,laplace_is_atom_id(subject) atom
FROM binary_tags t JOIN slots USING(tag) LEFT JOIN subjects s USING(subject);
DO $$
BEGIN
 IF (SELECT count(DISTINCT subject) FROM assignments)<>8 OR
    EXISTS (SELECT FROM assignments WHERE bits IS NULL OR bits=0 OR
            (path_mask & bits) IS DISTINCT FROM bits OR
            (NOT atom AND (subject_mask & bits) IS DISTINCT FROM bits))
 THEN RAISE EXCEPTION 'witnessed UPOS tags disagree with carrier masks'; END IF;
END $$;
SELECT atom,count(*) AS assignments FROM assignments GROUP BY 1 ORDER BY 1;
ROLLBACK;
