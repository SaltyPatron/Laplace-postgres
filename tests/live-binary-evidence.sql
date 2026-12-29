-- Supply -v a=... -v b=... with two stored file IDs containing declarations.
\set ON_ERROR_STOP on
\timing on
BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY;
SET LOCAL statement_timeout='45s';
SELECT current_database(),extversion FROM pg_extension WHERE extname='laplace';
-- Compare all evidence columns, including duplicates, original ordinals,
-- claim vectors and the direction and rating null flags.
SELECT ARRAY[laplace_text_id('dog'),laplace_text_id('cat'),laplace_text_id('dog')] seeds \gset
WITH legacy AS MATERIALIZED (
  SELECT round,occ,source,target,route,claim,relation,rating,deviation,volatility,
         matches,witnesses,tier,distance,outbound,origins,targets,binding_claims
  FROM laplace_response_field(ARRAY(SELECT blake3_send(id) FROM unnest(:'seeds'::blake3[]) id),
                              4,1,0,160,'en')
), native AS MATERIALIZED (
  SELECT round,occ,blake3_send(source),blake3_send(target),route,blake3_send(claim),
         blake3_send(relation),rating,deviation,volatility,matches,witnesses,tier,
         distance,outbound,origins,targets,ARRAY(SELECT blake3_send(b) FROM unnest(binding_claims) b)
  FROM laplace_response_field(:'seeds'::blake3[],4,1,0,'en'::text)
), delta AS ((TABLE legacy EXCEPT ALL TABLE native) UNION ALL (TABLE native EXCEPT ALL TABLE legacy))
SELECT (SELECT count(*) FROM native) AS rows, count(*) AS differences,
       count(*)=0 AND EXISTS(TABLE native) AS field_ok FROM delta \gset
\echo field_rows :rows differences :differences
\if :field_ok
\else
DO $$BEGIN RAISE EXCEPTION 'Binary field evidence differs from deployed response contract';END$$;
\endif
-- Resolve only the IDs returned by the binary projection as an independent
-- test oracle. Include a repeated file and check both passes independently.
SELECT ARRAY[:'a',:'b',:'a']::blake3[] AS files \gset
WITH symbols AS MATERIALIZED (
  SELECT * FROM laplace_code_symbols(:'files'::blake3[],true,laplace_text_id('declared identifier'))
), keys AS (
  SELECT kind_id id FROM symbols UNION SELECT name_id FROM symbols
  UNION SELECT source_id FROM symbols UNION SELECT part_id FROM symbols
), labels AS MATERIALIZED (
  SELECT entity,content FROM laplace_text_batch(ARRAY(SELECT id FROM keys WHERE id IS NOT NULL))
), native AS (
  SELECT file_ord,file,count(*) FILTER(WHERE decl_ord>0) n,
     md5(string_agg(decl_ord::text||k.content||v.content||s.content,',' ORDER BY decl_ord)
         FILTER(WHERE decl_ord>0)) decls,
     md5(string_agg(repeat(p.content,runs::int),'' ORDER BY part_ord) FILTER(WHERE part_ord>0)) source
  FROM symbols LEFT JOIN labels k ON k.entity=kind_id LEFT JOIN labels v ON v.entity=name_id
    LEFT JOIN labels s ON s.entity=source_id LEFT JOIN labels p ON p.entity=part_id
  GROUP BY file_ord,file
), reference AS (
  SELECT file,count(*) FILTER(WHERE decl_ord>0) n,
    md5(string_agg(decl_ord::text||decl_kind||decl_name||decl_source,',' ORDER BY decl_ord)) decls,
    max(md5(source_text)) source
  FROM laplace_code_symbols(ARRAY[:'a',:'b']::blake3[],true) GROUP BY file
)
SELECT count(*)=3 AND sum(n.n)>0 AND bool_and(n.file=(:'files'::blake3[])[n.file_ord] AND
  n.n=r.n AND n.decls IS NOT DISTINCT FROM r.decls AND n.source=r.source) AS spans_ok,
  array_agg(n.n ORDER BY file_ord) AS counts,array_agg(n.decls ORDER BY file_ord) AS declarations,
  array_agg(n.source ORDER BY file_ord) AS sources
FROM native n JOIN reference r USING(file) \gset
\echo counts :counts declarations :declarations sources :sources
\if :spans_ok
\else
DO $$BEGIN RAISE EXCEPTION 'Missing or reordered declarations or byte-inexact file source';END$$;
\endif
ROLLBACK;
