-- Compare the deployed native holder reader with the public operator classes.
-- Sample source occurrences only. Both sides must return the entire set of
-- qualifying parents, including unselected games sharing sampled metadata.
\set ON_ERROR_STOP on
BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY;
SET LOCAL client_min_messages=debug1;
DO $$
DECLARE r record;
BEGIN
 FOR r IN
 WITH games AS MATERIALIZED (
 SELECT (laplace_parts(p.path))[1] AS line_id, (laplace_parts(p.path))[2] AS meta_id
 FROM physicality_t6 p
 WHERE p.mask ?& ARRAY[laplace_bank_bit('chess_game','decisive'),laplace_bank_bit('chess_game','white_win')]::smallint[] AND laplace_path_length(p.path)>=2
 LIMIT 257
), args AS MATERIALIZED (
 SELECT 'game' label,array_agg(meta_id) ids,5::smallint floor,ARRAY[laplace_bank_bit('chess_game','decisive'),laplace_bank_bit('chess_game','white_win')]::smallint[] bits
 FROM games
 UNION ALL
 -- The ordinary unmasked union shares entry leaves across the operand
 -- set. A repeated operand must neither hide nor duplicate a parent.
 SELECT 'member union',array_agg(meta_id) || (array_agg(meta_id))[1],5::smallint,'{}'::smallint[]
 FROM games
 UNION ALL
 -- The same parent qualifies on either child, and one input repeats.
 -- A shared single-bit posting must yield that parent exactly once.
 SELECT 'shared mask',ARRAY[line_id,meta_id,line_id],5::smallint,
        ARRAY[laplace_bank_bit('chess_game','white_win')]::smallint[]
 FROM (SELECT line_id,meta_id FROM games ORDER BY line_id,meta_id LIMIT 1) first_game
 UNION ALL
 SELECT 'tuple',array_agg((laplace_parts(m.path))[1]),4::smallint,ARRAY[laplace_bank_bit('kind','tuple')]::smallint[]
 FROM physicality_t5 m WHERE entity=ANY(ARRAY(SELECT meta_id FROM games)) AND mask ? 2::smallint
), actual AS MATERIALIZED (
 SELECT label,h.entity,h.tier FROM args a
 CROSS JOIN LATERAL public.laplace_holders(a.ids,'{}'::blake3[],false,a.floor,-1::bigint,3::smallint,a.bits,0::smallint) h
), ordered AS MATERIALIZED (
 SELECT label,h.entity,h.tier FROM args a
 CROSS JOIN LATERAL (SELECT entity,tier FROM physicality
 WHERE tier>a.floor AND path && a.ids AND (cardinality(a.bits)=0 OR mask ?& a.bits) OFFSET 0) h
), diff AS (
 (TABLE actual EXCEPT ALL TABLE ordered) UNION ALL (TABLE ordered EXCEPT ALL TABLE actual)
) SELECT label,cardinality(ids) AS inputs,(select count(*) from actual x where x.label=a.label) AS got,
(select count(*) from ordered x where x.label=a.label) AS expected,(select count(*) from diff x where x.label=a.label) AS delta FROM args a
 LOOP
   RAISE NOTICE '% inputs=% native=% indexed=% differences=%',r.label,r.inputs,r.got,r.expected,r.delta;
   IF coalesce(r.inputs,0)=0 OR r.expected=0 OR r.delta<>0 THEN
     RAISE EXCEPTION 'No usable evidence or unequal holder rows for %',r.label;
   END IF;
 END LOOP;
END $$;

-- These predicates must reach the same GIN scan. An opposite outcome is
-- not a match even when the same line and metadata occur together.
DO $$
DECLARE
  played blake3;
  members blake3[];
  yes_bits smallint[] := ARRAY[laplace_bank_bit('chess_game','decisive'),
                               laplace_bank_bit('chess_game','white_win')];
  no_bits smallint[] := ARRAY[laplace_bank_bit('chess_game','decisive'),
                              laplace_bank_bit('chess_game','black_win')];
BEGIN
  SELECT entity,laplace_parts(path) INTO STRICT played,members
    FROM physicality_t6 WHERE mask ?& yes_bits AND laplace_path_length(path)>=2 LIMIT 1;
  IF NOT EXISTS (SELECT FROM laplace_holders(ARRAY[members[1]],ARRAY[members[2]],false,
                     5::smallint,-1::bigint,3::smallint,yes_bits,1::smallint) WHERE entity=played)
     OR EXISTS (SELECT FROM laplace_holders(ARRAY[members[1]],ARRAY[members[2]],false,
                     5::smallint,-1::bigint,3::smallint,no_bits,1::smallint) WHERE entity=played) THEN
    RAISE EXCEPTION 'endpoint, second member and outcome must all qualify the same record';
  END IF;
END $$;
ROLLBACK;
