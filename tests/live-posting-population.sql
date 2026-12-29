\set ON_ERROR_STOP on
\timing on
BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY;
SET LOCAL statement_timeout='55s';
SELECT current_database(), extversion FROM pg_extension WHERE extname='laplace';
SELECT count(*) AS observed FROM physicality \gset
SELECT count(*)=3 AND bool_and(total=:observed AND df>=0 AND df<=total)
       AND min(total)=(SELECT sum(delta) FROM laplace_posting_population)
       AND laplace_publication_epoch()>=0 AS ok,
       min(total) AS normalization, array_agg(df ORDER BY ord) AS postings
  FROM laplace_salience(ARRAY[laplace_text_id('dog'),laplace_text_id('is'),laplace_text_id('dog')]) \gset
\echo visible :observed denominator :normalization df :postings
\if :ok
\else
DO $$ BEGIN RAISE EXCEPTION 'MVCC population and salience denominator differ'; END $$;
\endif
ROLLBACK;
