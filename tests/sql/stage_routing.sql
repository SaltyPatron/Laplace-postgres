\set ECHO none
\pset format unaligned
\pset tuples_only on
SET client_min_messages=warning;
-- The database is shared: the words are content no source holds, the role,
-- grants and stage tables are this case's own, and the transaction is rolled back.
BEGIN;
SELECT 'laplace_check_routing_'||pg_backend_pid() AS writer \gset
CREATE ROLE :"writer";
SET LOCAL work_mem = '64kB';
SELECT laplace_ensure_stage();
CREATE TEMP TABLE routing_words AS
SELECT 'lpcheckstageenrich' || chr(97+i%26) || chr(97+(i/26)%26) || chr(97+(i/676)%26) AS content,
       laplace_id('lpcheckstageenrich' || chr(97+i%26) || chr(97+(i/26)%26) || chr(97+(i/676)%26)) AS id,
       laplace_tier('lpcheckstageenrich' || chr(97+i%26) || chr(97+(i/26)%26) || chr(97+(i/676)%26)) AS tier
FROM generate_series(0,2048) i;
ANALYZE routing_words;
CREATE TEMP TABLE routing_preexisting AS
SELECT count(*)::bigint AS cnt FROM routing_words w JOIN public.entity e ON e.id = w.id;
CREATE UNLOGGED TABLE stage.check_routing_entities (LIKE stage.entity INCLUDING DEFAULTS);
CREATE UNLOGGED TABLE stage.check_routing_paths (LIKE stage.physicality INCLUDING DEFAULTS);
CREATE FUNCTION pg_temp.routing_batch() RETURNS void LANGUAGE SQL AS $$
  INSERT INTO stage.check_routing_entities(id,coord,hilbert)
    SELECT laplace_id(content),laplace_coord(content),laplace_hilbert(content) FROM routing_words;
  INSERT INTO stage.check_routing_paths(entity,tier,path)
    SELECT laplace_id(content),laplace_tier(content),
      laplace_path(ARRAY(SELECT laplace_cp_id(ascii(c)) FROM regexp_split_to_table(content,'') c)) FROM routing_words;
$$;
SELECT pg_temp.routing_batch();
DO $$ DECLARE result record; pre bigint := (SELECT cnt FROM routing_preexisting); BEGIN
  SELECT * INTO result FROM laplace_merge_stage('stage.check_routing_entities','stage.check_routing_paths');
  IF result.entity_rows<>(2049 - pre) OR result.physicality_rows<>(2049 - pre) THEN
    RAISE EXCEPTION 'partition routing changed deduplicated insertion counts: % (preexisting=%)',result,pre;
  END IF;
END $$;
SELECT pg_temp.routing_batch();
UPDATE stage.check_routing_entities SET mask=laplace_mask_slot('kind','record');
UPDATE stage.check_routing_paths SET mask=laplace_mask256_slot('kind','tuple');
-- Parent UPDATE privileges must suffice even though routing prunes child
-- targets. The maintenance-test role has no UPDATE grant on any child.
GRANT USAGE ON SCHEMA stage TO :"writer";
GRANT SELECT ON stage.check_routing_entities,stage.check_routing_paths TO :"writer";
GRANT SELECT,INSERT,UPDATE ON public.entity,public.physicality TO :"writer";
SET SESSION AUTHORIZATION :"writer";
DO $$ BEGIN
  IF laplace_enrich_stage('stage.check_routing_entities','public.entity')<>2049
     OR laplace_enrich_stage('stage.check_routing_paths','public.physicality')<>2049 THEN
    RAISE EXCEPTION 'small-memory routing lost a changed carrier';
  END IF;
  PERFORM laplace_clean_partitions(laplace_stage_partitions('stage.check_routing_paths'));
END $$;
RESET SESSION AUTHORIZATION;
RESET work_mem;
DO $$ BEGIN
  IF EXISTS (SELECT FROM routing_words w JOIN public.entity e ON e.id=w.id
             JOIN public.physicality p ON p.entity=w.id AND p.tier=w.tier
             WHERE NOT laplace_mask_has_value(e.mask,'kind','record')
                OR NOT laplace_mask256_has_value(p.mask,'kind','tuple')
                OR ST_AsEWKB(p.path)<>ST_AsEWKB(laplace_path(ARRAY(
                  SELECT laplace_cp_id(ascii(c)) FROM regexp_split_to_table(w.content,'') c)))) THEN
    RAISE EXCEPTION 'routed enrichment lost role flags or changed canonical geometry';
  END IF;
END $$;
SET LOCAL work_mem = '64kB';
-- Column UPDATE/SELECT grants on the parent remain sufficient as well.
REVOKE SELECT,UPDATE ON public.entity FROM :"writer";
GRANT SELECT(id,mask),UPDATE(mask) ON public.entity TO :"writer";
UPDATE stage.check_routing_entities SET mask=mask|laplace_mask_slot('kind','tuple');
SET SESSION AUTHORIZATION :"writer";
DO $$ BEGIN
  IF (SELECT array_agg(ordinal ORDER BY ordinal) FROM laplace_present_ids(
      ARRAY[laplace_id('lpcheckstageenrichaaa'),laplace_id('not in this routing fixture'),
            laplace_id('lpcheckstageenrichaaa')])) IS DISTINCT FROM ARRAY[1,3]::bigint[] THEN
    RAISE EXCEPTION 'Native presence lost duplicate ordinals, admitted an absent ID or required child grants';
  END IF;
  IF laplace_enrich_stage('stage.check_routing_entities','public.entity')<>2049 THEN
    RAISE EXCEPTION 'parent column grants were not preserved';
  END IF;
END $$;
RESET SESSION AUTHORIZATION;
REVOKE SELECT(id,mask) ON public.entity FROM :"writer";
SET SESSION AUTHORIZATION :"writer";
DO $$ BEGIN
  BEGIN
    PERFORM laplace_present_ids(ARRAY[laplace_id('not in this routing fixture')]);
    RAISE EXCEPTION 'Native presence bypassed parent SELECT privileges';
  EXCEPTION WHEN insufficient_privilege THEN NULL; END;
END $$;
RESET SESSION AUTHORIZATION;
REVOKE UPDATE(mask) ON public.entity FROM :"writer";
GRANT SELECT ON public.entity TO :"writer";
TRUNCATE stage.check_routing_entities,stage.check_routing_paths;
SELECT pg_temp.routing_batch();
DO $$ DECLARE result record; BEGIN
  SELECT * INTO result FROM laplace_merge_stage('stage.check_routing_entities','stage.check_routing_paths');
  IF result.entity_rows<>0 OR result.physicality_rows<>0 OR result.updated_rows<>0 THEN
    RAISE EXCEPTION 'routed replay changed existing carriers: %',result;
  END IF;
  BEGIN
    PERFORM laplace_enrich_stage('public.entity','public.entity');
    RAISE EXCEPTION 'public input accepted';
  EXCEPTION WHEN invalid_parameter_value THEN NULL; END;
  BEGIN
    PERFORM laplace_enrich_stage('stage.check_routing_entities','stage.check_routing_paths');
    RAISE EXCEPTION 'noncanonical destination accepted';
  EXCEPTION WHEN invalid_parameter_value THEN NULL; END;
END $$;
CREATE UNLOGGED TABLE stage.check_routing_wrong_type(id text,mask bigint);
CREATE UNLOGGED TABLE stage.check_routing_null_id AS SELECT NULL::blake3 AS id,0::bigint AS mask;
DO $$ BEGIN
  BEGIN
    PERFORM laplace_enrich_stage('stage.check_routing_wrong_type','public.entity');
    RAISE EXCEPTION 'non-Native ID type accepted';
  EXCEPTION WHEN invalid_parameter_value THEN NULL; END;
  BEGIN
    IF laplace_enrich_stage('stage.check_routing_null_id','public.entity')<>0 THEN
      RAISE EXCEPTION 'null input acquired a destination';
    END IF;
  EXCEPTION WHEN null_value_not_allowed THEN NULL; END;
END $$;
SELECT pg_temp.routing_batch();
REVOKE UPDATE ON public.entity,public.physicality FROM :"writer";
SET SESSION AUTHORIZATION :"writer";
DO $$ BEGIN
  BEGIN
    PERFORM laplace_enrich_stage('stage.check_routing_entities','public.entity');
    RAISE EXCEPTION 'unchanged input bypassed destination UPDATE privileges';
  EXCEPTION WHEN insufficient_privilege THEN NULL; END;
  BEGIN
    PERFORM laplace_clean_partitions(laplace_stage_partitions('stage.check_routing_paths'));
    RAISE EXCEPTION 'deferred maintenance bypassed destination write privileges';
  EXCEPTION WHEN insufficient_privilege THEN NULL; END;
END $$;
RESET SESSION AUTHORIZATION;
ROLLBACK;
SELECT 'stage routing: 2049 carriers, small-memory windows, parent privileges and exact replay passed';
