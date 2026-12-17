\set ECHO none
\pset format unaligned
\pset tuples_only on
SET client_min_messages = warning;
BEGIN;

DO $$
DECLARE
  noun bigint := laplace_mask_slot('upos', 'NOUN');
  verb bigint := laplace_mask_slot('upos', 'VERB');
  number bigint := laplace_mask_slot('upos', 'NUM');
  animal bigint := laplace_mask_slot('lexfile', 'noun.animal');
  motion bigint := laplace_mask_slot('lexfile', 'verb.motion');
  subject bigint := laplace_mask_slot('deprel', 'nsubj');
  agent bigint := laplace_mask_slot('vnrole', 'Agent');
  claim bigint := laplace_mask_slot('kind', 'claim');
  record bigint := laplace_mask_slot('kind', 'record');
  upos_flags boolean := false;
  combined bigint;
BEGIN
  IF pg_column_size(noun) <> 8 THEN RAISE EXCEPTION 'not a fixed 8-byte carrier'; END IF;
  BEGIN
    PERFORM laplace_bank_bit('upos', 'NOUN');
    upos_flags := true;
  EXCEPTION WHEN invalid_parameter_value THEN
    upos_flags := false;
  END;
  combined := laplace_mask_merge(laplace_mask_merge(noun, animal), laplace_mask_merge(subject, agent));
  combined := laplace_mask_merge(combined, claim);
  IF NOT laplace_mask_valid(combined)
     OR laplace_mask_value(combined, 'upos') <> 7
     OR laplace_mask_value(combined, 'lexfile') <> 5
     OR NOT laplace_mask_has_value(combined, 'deprel', 'nsubj')
     OR NOT laplace_mask_has_value(combined, 'vnrole', 'Agent')
     OR NOT laplace_mask_has_value(combined, 'kind', 'claim') THEN
    RAISE EXCEPTION 'a bank failed packing or extraction';
  END IF;
  IF laplace_mask_has_value(number, 'upos', 'NOUN')
     OR (number & laplace_mask_field('upos')) = noun THEN
    RAISE EXCEPTION 'NUM must not match the NOUN field';
  END IF;
  IF upos_flags THEN
    IF laplace_mask_merge(noun, verb) <> (noun | verb)
       OR NOT laplace_mask_has_value(noun | verb, 'upos', 'NOUN')
       OR NOT laplace_mask_has_value(noun | verb, 'upos', 'VERB')
       OR laplace_mask_value(noun | verb, 'upos') <> -2 THEN
      RAISE EXCEPTION 'upos flag union failed for polysemous noun+verb';
    END IF;
  END IF;
  IF EXISTS (
    SELECT FROM (VALUES
      (claim,'kind','claim',true), (claim,'kind','record',false),
      (noun,'upos','NOUN',true), (noun,'upos','NUM',false),
      (claim,'kind','not_a_kind',false), (claim,'kind','claim',true),
      (noun,'upos','NOUN',true), (noun,'upos','',false)
    ) AS rows(mask,bank,value,expected)
    WHERE laplace_mask_has_value(mask,bank,value) IS DISTINCT FROM expected
  ) THEN RAISE EXCEPTION 'a cached mask binding escaped its bank/value arguments'; END IF;
  IF (combined & laplace_mask_field('upos')) <> noun
     OR (combined & claim) <> claim
     OR laplace_mask_merge(noun, animal) <> (noun | animal)
     OR laplace_mask_merge(claim, record) <> (claim | record)
     OR laplace_mask_value(claim | record, 'kind') <> -2 THEN
    RAISE EXCEPTION 'field filtering or compatible OR merge failed';
  END IF;
  IF laplace_mask_slot('upos', 'not_a_part_of_speech') IS NOT NULL
     OR laplace_mask_value(0::bigint, 'upos') <> -1
     OR NOT laplace_mask_has_all(0::bigint, '{}'::smallint[])
     OR laplace_mask_has_any(0::bigint, '{}'::smallint[])
     OR laplace_mask_has(claim, (-1)::smallint)
     OR laplace_mask_has(claim, 64::smallint)
     OR NOT laplace_mask_has('-9223372036854775808'::bigint, 63::smallint) THEN
    RAISE EXCEPTION 'missing values, empty queries, or bit 63 failed';
  END IF;
  BEGIN
    PERFORM laplace_mask_merge(animal, motion);
    RAISE EXCEPTION 'a conflicting enum was silently ORed into a third value';
  EXCEPTION WHEN data_exception THEN NULL;
  END;
  BEGIN
    PERFORM laplace_mask_has_all(claim, ARRAY[NULL]::smallint[]);
    RAISE EXCEPTION 'a null bit was accepted';
  EXCEPTION WHEN null_value_not_allowed THEN NULL;
  END;
END $$;

-- The database is shared: the stage schema is the deployed one, the tables
-- below are this case's own, its leaves are IDs no other content holds, and
-- the transaction is rolled back.
CREATE FUNCTION pg_temp.leaf(n integer) RETURNS blake3 LANGUAGE sql IMMUTABLE
RETURN md5('Laplace check regression mask leaf '||n)::blake3;
CREATE UNLOGGED TABLE stage.check_mask_entity (LIKE public.entity INCLUDING DEFAULTS INCLUDING CONSTRAINTS);
CREATE UNLOGGED TABLE stage.check_mask_physicality (LIKE public.physicality INCLUDING DEFAULTS INCLUDING CONSTRAINTS);

DO $$ BEGIN
  INSERT INTO stage.check_mask_entity (id, coord, hilbert, mask)
  VALUES (laplace_compose(ARRAY[pg_temp.leaf(97), pg_temp.leaf(98)]), laplace_coord('ab'), laplace_hilbert('ab'), laplace_mask_slot('upos', 'NOUN'));
  INSERT INTO stage.check_mask_physicality (entity, tier, path, mask)
  VALUES (laplace_compose(ARRAY[pg_temp.leaf(97), pg_temp.leaf(98)]), laplace_tier('ab'),
          laplace_path(ARRAY[pg_temp.leaf(97), pg_temp.leaf(98)]), laplace_mask_slot('kind', 'claim'));
  PERFORM laplace_merge_stage('stage.check_mask_entity', 'stage.check_mask_physicality');

  TRUNCATE stage.check_mask_entity, stage.check_mask_physicality;
  INSERT INTO stage.check_mask_entity (id, coord, hilbert, mask)
  VALUES (laplace_compose(ARRAY[pg_temp.leaf(97), pg_temp.leaf(98)]), laplace_coord('ab'), laplace_hilbert('ab'), laplace_mask_slot('lexfile', 'noun.animal'));
  INSERT INTO stage.check_mask_physicality (entity, tier, path, mask)
  VALUES (laplace_compose(ARRAY[pg_temp.leaf(97), pg_temp.leaf(98)]), laplace_tier('ab'),
          laplace_path(ARRAY[pg_temp.leaf(97), pg_temp.leaf(98)]),
          laplace_mask_slot('kind', 'record') | laplace_mask_slot('deprel', 'nsubj'));
  PERFORM laplace_merge_stage('stage.check_mask_entity', 'stage.check_mask_physicality');
END $$;

SET enable_seqscan = off;
DO $$
DECLARE query_plan json;
BEGIN
  IF (SELECT count(*) FROM public.entity WHERE id = laplace_compose(ARRAY[pg_temp.leaf(97), pg_temp.leaf(98)])) <> 1
     OR NOT (SELECT laplace_mask_has_value(mask, 'upos', 'NOUN') AND laplace_mask_has_value(mask, 'lexfile', 'noun.animal')
             FROM public.entity WHERE id = laplace_compose(ARRAY[pg_temp.leaf(97), pg_temp.leaf(98)])) THEN
    RAISE EXCEPTION 'global ID uniqueness or entity mask merge failed';
  END IF;
  IF (SELECT count(*) FROM public.physicality WHERE entity = laplace_compose(ARRAY[pg_temp.leaf(97), pg_temp.leaf(98)])) <> 1
     OR NOT (SELECT laplace_mask256_has_value(mask, 'kind', 'claim') AND laplace_mask256_has_value(mask, 'kind', 'record')
                    AND laplace_mask256_has_value(mask, 'deprel', 'nsubj')
             FROM public.physicality WHERE entity = laplace_compose(ARRAY[pg_temp.leaf(97), pg_temp.leaf(98)])) THEN
    RAISE EXCEPTION 'physicality mask OR merge failed';
  END IF;
  IF (SELECT count(*) FROM public.physicality WHERE path @> ARRAY[pg_temp.leaf(97)] AND mask ? 0::smallint) <> 1 THEN
    RAISE EXCEPTION 'the real combined path/mask GIN query failed';
  END IF;
  EXECUTE 'EXPLAIN (FORMAT JSON) SELECT entity FROM public.physicality WHERE path @> ARRAY[pg_temp.leaf(97)] AND mask ? 0::smallint'
    INTO query_plan;
  IF query_plan::text NOT LIKE '%Bitmap Index Scan%' THEN RAISE EXCEPTION 'the query did not use its GIN index'; END IF;
  IF (SELECT count(*) FROM public.entity WHERE id = laplace_compose(ARRAY[pg_temp.leaf(97), pg_temp.leaf(98)]) AND mask ? laplace_bank_bit('upos', 'NOUN')) <> 1 THEN
    RAISE EXCEPTION 'entity.mask bit-flag query failed for upos NOUN';
  END IF;
  EXECUTE 'EXPLAIN (FORMAT JSON) SELECT id FROM public.entity WHERE mask ? laplace_bank_bit(''upos'', ''NOUN'')'
    INTO query_plan;
  IF query_plan::text NOT LIKE '%Bitmap Index Scan%' THEN RAISE EXCEPTION 'entity.mask query did not use its entity_mask GIN index'; END IF;
  -- Verify full 64-bit immutable GIN extraction also indexes enum-bank bits without GUC restriction.
  DECLARE
    enum_bit smallint := (SELECT b::smallint FROM generate_series(0, 63) b
                          WHERE (laplace_mask_slot('lexfile', 'noun.animal') & (1::bigint << b)) <> 0 LIMIT 1);
  BEGIN
    IF enum_bit IS NULL OR (SELECT count(*) FROM public.entity
        WHERE id = laplace_compose(ARRAY[pg_temp.leaf(97), pg_temp.leaf(98)]) AND mask ? enum_bit) <> 1 THEN
      RAISE EXCEPTION 'immutable 64-bit entity_mask GIN failed enum-bank bit probe';
    END IF;
  END;
END $$;
RESET enable_seqscan;

ROLLBACK;
SELECT 'mask: 64-bit packing, enum filtering, set merges, global IDs and GIN passed';
