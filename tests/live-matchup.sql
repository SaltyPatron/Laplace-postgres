-- Re-run with psql -v candidate=/absolute/path/to/module -f this-file.
-- Use only the populated substrate. Derive the bank assignments from
-- actual packed carriers without relying on display labels or frequency.
\set ON_ERROR_STOP on
BEGIN ISOLATION LEVEL REPEATABLE READ;
SET LOCAL statement_timeout='5s';
SET LOCAL lock_timeout='500ms';
SET LOCAL max_parallel_workers_per_gather=0;
SELECT replace(replace(pg_get_functiondef(p.oid),'FUNCTION public.'||p.proname||'(', 'FUNCTION pg_temp.'||p.proname||'('),quote_literal(p.probin),quote_literal(:'candidate'))
FROM pg_proc p WHERE p.oid IN ('public.laplace_response_field(bytea[],integer,integer,integer,integer,text)'::regprocedure,'public.laplace_lexical_resolve(bytea,text[],integer,integer)'::regprocedure) \gexec
CREATE TEMP TABLE direct ON COMMIT DROP AS SELECT * FROM laplace_response_field(ARRAY[decode('fb4a699eb6f2f0321b07939be4ad1e10','hex'),decode('4d5d85c3e0e96d5e0469a85b8220203d','hex')],24,1,0,0,NULL);
CREATE TEMP TABLE properties ON COMMIT DROP AS
SELECT f.occ,f.claim,f.target FROM direct f
JOIN physicality p ON p.entity=blake3_from_bytea(f.claim)
CROSS JOIN LATERAL laplace_bank_of(blake3_from_bytea(f.target)) b
WHERE f.outbound AND b.carrier='entity' AND cardinality(laplace_parts(p.path))=2
AND laplace_mask_slot(b.bank,f.target_label)>0
AND laplace_mask256_has_all(p.mask,ARRAY(SELECT j::smallint FROM generate_series(0,63) j
             WHERE laplace_mask_slot(b.bank,f.target_label) & (1::bigint<<j) <> 0));
\timing on
CREATE TEMP TABLE result ON COMMIT DROP AS SELECT * FROM pg_temp.laplace_response_field(ARRAY[decode('fb4a699eb6f2f0321b07939be4ad1e10','hex'),decode('4d5d85c3e0e96d5e0469a85b8220203d','hex')],24,2,0,0,NULL);
SELECT round,occ,route,count(*) FROM result GROUP BY 1,2,3 ORDER BY 1,2,3;
DO $$
BEGIN
 IF (SELECT count(DISTINCT occ) FROM properties)<>2 THEN
   RAISE EXCEPTION 'expected the two witnessed binary assignments'; END IF;
 IF EXISTS (
   (SELECT to_jsonb(r)-'targets' FROM direct r EXCEPT ALL SELECT to_jsonb(r)-'targets' FROM result r WHERE round=1)
   UNION ALL
   (SELECT to_jsonb(r)-'targets' FROM result r WHERE round=1 EXCEPT ALL SELECT to_jsonb(r)-'targets' FROM direct r)
 ) THEN RAISE EXCEPTION 'first round evidence changed'; END IF;
 IF EXISTS (SELECT FROM properties p JOIN result r USING(claim) WHERE cardinality(r.targets)>0)
    OR EXISTS (SELECT FROM result r,properties p WHERE r.round>1 AND p.claim=ANY(r.binding_claims))
 THEN RAISE EXCEPTION 'a shared intrinsic value was used as a relation'; END IF;
 IF (SELECT count(DISTINCT occ) FROM result WHERE round=2)<>2 OR EXISTS (
   SELECT FROM result r WHERE r.round=2 AND
    (NOT EXISTS (SELECT FROM direct d WHERE d.claim=ANY(r.binding_claims) AND d.target=r.source AND d.occ=ANY(r.origins))
     OR NOT EXISTS (SELECT FROM physicality p WHERE p.entity=blake3_from_bytea(r.claim)
                AND laplace_compose(laplace_parts(p.path))=p.entity
                AND blake3_from_bytea(r.source)=ANY(laplace_parts(p.path))
                AND blake3_from_bytea(r.target)=ANY(laplace_parts(p.path))))
 ) THEN RAISE EXCEPTION 'missing or ungrounded follow-on strand'; END IF;
END $$;
SELECT round,occ,count(*) FROM pg_temp.laplace_response_field(ARRAY[decode('fb4a699eb6f2f0321b07939be4ad1e10','hex'),decode('4d5d85c3e0e96d5e0469a85b8220203d','hex')],24,2,0,0,'eng') GROUP BY 1,2;
SELECT side,count(*) FROM unnest(ARRAY[decode('fb4a699eb6f2f0321b07939be4ad1e10','hex'),decode('4d5d85c3e0e96d5e0469a85b8220203d','hex')]) WITH ORDINALITY AS u(id,side) CROSS JOIN LATERAL pg_temp.laplace_lexical_resolve(u.id,ARRAY['definition','definitions','definition of the synset','synset gloss','skos:definition','short definition','gloss','example','examples','example sentence'],24,0) r GROUP BY side;
-- The unbounded default must equal the complete eligible field. The
-- positive request must be a subset, including every returned binding.
CREATE TEMP TABLE full_field AS SELECT * FROM pg_temp.laplace_response_field(ARRAY[decode('fb4a699eb6f2f0321b07939be4ad1e10','hex'),decode('4d5d85c3e0e96d5e0469a85b8220203d','hex')],NULL,2,0,0,NULL);
CREATE TEMP TABLE all_rows AS SELECT * FROM pg_temp.laplace_response_field(ARRAY[decode('fb4a699eb6f2f0321b07939be4ad1e10','hex'),decode('4d5d85c3e0e96d5e0469a85b8220203d','hex')],2147483647,2,0,0,NULL);
DO $$
BEGIN
 IF EXISTS ((TABLE full_field EXCEPT ALL TABLE all_rows) UNION ALL
            (TABLE all_rows EXCEPT ALL TABLE full_field)) OR EXISTS (
   SELECT occ,round,route,target,claim FROM result
   EXCEPT ALL SELECT occ,round,route,target,claim FROM full_field
 ) THEN RAISE EXCEPTION 'incomplete default field'; END IF;
END $$;
SELECT round,route,occ,count(*) FROM full_field GROUP BY 1,2,3 ORDER BY 1,2,3;
ROLLBACK;
