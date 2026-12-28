-- psql -X -v ON_ERROR_STOP=1 -f tests/couple-live.sql
-- Supply -v words='{...}' to probe other exact spellings. Use
-- -v candidate_schema=pg_temp to compare an isolated build in this session.
-- The installed operators provide the baseline. Unbounded read operators
-- independently enumerate the relevant populations in the same statement.
\if :{?candidate_schema}
\else
\set candidate_schema public
\endif
\if :{?words}
\else
\set words '{otter,otters,Otter,whozqulqqa,the,dog}'
\endif
WITH samples AS MATERIALIZED (
 SELECT word,ord,laplace_text_id(word) AS s
 FROM unnest(:'words'::text[]) WITH ORDINALITY AS w(word,ord)
), q AS (
 SELECT array_agg(s ORDER BY ord) AS ids FROM samples
), sal AS MATERIALIZED (
 SELECT b.ord,b.df AS installed,a.df,d.df AS unordered
 FROM q CROSS JOIN LATERAL public.laplace_salience(ids) b
 JOIN LATERAL :"candidate_schema".laplace_salience(ids) a ON a.ord=b.ord
 JOIN LATERAL :"candidate_schema".laplace_salience_df(ids) d ON d.ord=b.ord
)
SELECT word,s,installed,df,unordered,holders.visible,holders.observations,
       old_read.old_strands,new_read.strands,new_read.containers,
       complete.claims,new_read.confidence,complete.best,
       (df=holders.visible AND unordered=holders.visible AND new_read.containers=holders.observations
        AND new_read.strands=least(1,complete.claims)
        AND new_read.confidence IS NOT DISTINCT FROM complete.best) AS agrees
FROM samples JOIN sal USING(ord)
CROSS JOIN LATERAL (
 SELECT count(*) visible,count(*) FILTER(WHERE kind=0) observations
 FROM public.laplace_holders(ARRAY[s],'{}',true,(-1)::smallint,(-1)::bigint,3::smallint)
) holders
CROSS JOIN LATERAL (
 SELECT count(*) FILTER(WHERE route=0) AS old_strands
 FROM public.laplace_couple(ARRAY[s],1,'{}',-1::smallint,0,0,NULL,2.0,NULL,NULL,NULL,NULL,NULL)
) old_read
CROSS JOIN LATERAL (
 SELECT count(*) FILTER(WHERE route=0) strands,count(*) FILTER(WHERE route=1) containers,
        max(laplace_confidence(rating,deviation,2)) FILTER(WHERE route=0) AS confidence
 FROM :"candidate_schema".laplace_couple(ARRAY[s],1,'{}',-1::smallint,0,0,NULL,2.0,NULL,NULL,NULL,NULL,NULL)
) new_read
CROSS JOIN LATERAL (
 SELECT count(*) claims,max(laplace_confidence(rating,deviation,2)) best
 FROM public.laplace_claims_each(ARRAY[s],NULL,ARRAY[laplace_bank_bit('kind','claim')]::smallint[],
                                '{}',3::smallint) c
 WHERE laplace_path_starts(c.path,s) <> laplace_path_ends(c.path,s)
) complete
ORDER BY ord;
