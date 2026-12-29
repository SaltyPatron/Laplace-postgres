-- Source-side trajectory and named-player check. Use -v baseline=1 on
-- a pre-upgrade desktop. Do not derive expected names from the roster.
\set ON_ERROR_STOP on
\timing on
BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY;
SET LOCAL statement_timeout='120s';
SELECT current_database(),e.extversion,p.probin FROM pg_extension e,pg_proc p
 WHERE e.extname='laplace' AND p.oid='laplace_highway_ready()'::regprocedure;
WITH names AS MATERIALIZED (
    SELECT entity name_id FROM physicality WHERE path @> ARRAY[laplace_text_id('Carlsen')]
), records AS MATERIALIZED (
    SELECT laplace_parts(c.path) AS parts
    FROM laplace_claims_each(ARRAY(SELECT name_id FROM names),NULL,
         ARRAY[laplace_bank_bit('kind','claim')]::smallint[],'{}',2::smallint,
         ARRAY[laplace_text_id('FIDE registered player name')],3) c
), linked AS (
    SELECT parts[1] AS node,parts[3] AS player FROM records
    WHERE cardinality(parts)=3 AND parts[2]=laplace_text_id('FIDE registered player name')
), registered AS (
    SELECT DISTINCT node, player, (laplace_parts(p.path))[2] AS digits
    FROM linked JOIN laplace_physicalities(ARRAY(SELECT DISTINCT node FROM linked)) p ON p.entity=node
    WHERE cardinality(laplace_parts(p.path))=2 AND (laplace_parts(p.path))[1]=laplace_text_id('FIDE')
)
SELECT count(*) AS registered, count(distinct player) AS players,
   array_agg(distinct player order by player) AS registered_names,
   md5(string_agg(ROW(node,player,digits)::text,',' ORDER BY player,node)) AS signature
FROM registered
\gset
\echo registered :registered distinct_names :players digest :signature
SELECT :registered>=:players AND :players>20 AS enough
\gset
\if :enough
\else
    DO $$ BEGIN RAISE EXCEPTION 'Missing registered player claims on populated substrate'; END $$;
\endif
\if :{?baseline}
\else
WITH page AS MATERIALIZED (
    SELECT * FROM laplace_chess_players(NULL,NULL,ARRAY[laplace_text_id('Carlsen')],
        20,0,20,NULL,NULL,NULL,NULL) WITH ORDINALITY
), repeated AS MATERIALIZED (
    SELECT * FROM laplace_chess_players(NULL,NULL,ARRAY[laplace_text_id('Carlsen'),laplace_text_id('Carlsen')],
        13,7,20,NULL,NULL,NULL,NULL) WITH ORDINALITY
), data AS MATERIALIZED (
    SELECT * FROM laplace_chess_players(NULL,NULL,ARRAY[laplace_text_id('Carlsen')],
        2147483647,0,2147483647,NULL,NULL,NULL,NULL) WITH ORDINALITY
), ranked AS (
    SELECT *,row_number() OVER(ORDER BY games DESC,name_id) AS expected FROM data
)
SELECT (SELECT count(*) FROM page)=20 AND
    (SELECT count(*) FROM repeated)=13 AND
    (SELECT count(DISTINCT name_id)=count(*) AND bool_and(expected=ordinality AND games>=0 AND
        (fide_id IS NULL)=(digits_id IS NULL) AND (title_id IS NULL OR fide_id IS NOT NULL) AND
        NOT truncated) AND min(total_count)=count(*) AND max(total_count)=count(*) FROM ranked) AND
    NOT EXISTS(SELECT unnest(:'registered_names'::blake3[]) EXCEPT SELECT name_id FROM data WHERE registered) AND
    NOT EXISTS(SELECT name_id,games,registered,fide_id,digits_id,title_id,total_count,ordinality,true
               FROM data WHERE ordinality<=20 EXCEPT
               SELECT name_id,games,registered,fide_id,digits_id,title_id,total_count,ordinality,truncated FROM page) AND
    NOT EXISTS(SELECT name_id,games,registered,fide_id,digits_id,title_id,total_count,ordinality,truncated
               FROM page WHERE ordinality>7 EXCEPT
               SELECT name_id,games,registered,fide_id,digits_id,title_id,total_count,ordinality+7,truncated FROM repeated)
    AS matches, (SELECT count(*) FROM data) AS total
\gset
\echo played_and_registered :total
\if :matches
\else
    DO $$ BEGIN RAISE EXCEPTION 'Player roster lost registration, order, game or pagination information'; END $$;
\endif
SELECT NOT EXISTS(SELECT FROM laplace_chess_players(NULL,NULL,'{}'::blake3[],20,0,20,NULL,NULL,NULL,NULL)) AS no_keys
\gset
\if :no_keys
\else
    DO $$ BEGIN RAISE EXCEPTION 'Empty name set broadened the search'; END $$;
\endif
\endif
ROLLBACK;
