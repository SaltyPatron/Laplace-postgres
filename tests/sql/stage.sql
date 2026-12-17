\set ECHO none
\pset format unaligned
\pset tuples_only on
SET client_min_messages = warning;
-- The database is shared: the stage tables are this case's own, its words
-- are content no source holds, and the transaction is rolled back.
BEGIN;
SELECT laplace_ensure_stage();
CREATE UNLOGGED TABLE stage.check_merge_entities (LIKE stage.entity INCLUDING DEFAULTS);
CREATE UNLOGGED TABLE stage.check_merge_paths (LIKE stage.physicality INCLUDING DEFAULTS);
CREATE UNLOGGED TABLE stage.check_other_run (id integer);
INSERT INTO stage.check_other_run VALUES (42);
CREATE FUNCTION pg_temp.fill_stage() RETURNS void LANGUAGE SQL AS $$
  INSERT INTO stage.check_merge_entities (id, coord, hilbert)
    SELECT laplace_id(t), laplace_coord(t), laplace_hilbert(t)
    FROM unnest(ARRAY['lpcheckstagedog','lpcheckstagecat','lpcheckstageant']) t;
  INSERT INTO stage.check_merge_paths (entity, tier, path)
    SELECT laplace_id(t), laplace_tier(t),
      laplace_path(ARRAY(SELECT laplace_cp_id(ascii(c)) FROM regexp_split_to_table(t, '') c))
    FROM unnest(ARRAY['lpcheckstagedog','lpcheckstagecat','lpcheckstageant']) t;
$$;
CREATE TEMP TABLE stage_preexisting AS
SELECT count(*)::bigint AS e_cnt FROM public.entity
WHERE id = ANY(ARRAY[laplace_id('lpcheckstagedog'),laplace_id('lpcheckstagecat'),laplace_id('lpcheckstageant')]);
SELECT pg_temp.fill_stage();
SELECT entity_rows = (3 - (SELECT e_cnt FROM stage_preexisting))
   AND physicality_rows = (3 - (SELECT e_cnt FROM stage_preexisting)) AS inserted
FROM laplace_merge_stage('stage.check_merge_entities', 'stage.check_merge_paths');
SELECT string_agg(laplace_text(laplace_id(t)), ',' ORDER BY t) = 'lpcheckstageant,lpcheckstagecat,lpcheckstagedog' AS reconstructed
FROM unnest(ARRAY['lpcheckstagedog','lpcheckstagecat','lpcheckstageant']) t;
SELECT NOT EXISTS (SELECT FROM stage.check_merge_entities) AND NOT EXISTS (SELECT FROM stage.check_merge_paths)
  AND (SELECT id FROM stage.check_other_run) = 42 AS isolated;
SELECT laplace_ensure_stage();
SELECT pg_temp.fill_stage();
SELECT entity_rows = 0 AND physicality_rows = 0 AND updated_rows = 0 AS replay
FROM laplace_merge_stage('stage.check_merge_entities', 'stage.check_merge_paths');
-- Exercise the actual destination update and replay under the same ID.
-- Changing a role within a member is valid. Moving its boundary is not.
DO $$
DECLARE
  word text := 'lpcheckmultipart';
  key_id blake3 := laplace_id(word);
  ids blake3[] := ARRAY(SELECT laplace_cp_id(ascii(c)) FROM regexp_split_to_table(word,'') c);
  strand geometry := laplace_path(ids[1:4]);
  pt geometry := ST_PointN(strand,1);
  annotated geometry := ST_SetPoint(strand,0,ST_MakePoint(ST_X(pt),ST_Y(pt),ST_Z(pt),1073741825));
  original geometry := ST_Collect(strand,laplace_path(ids[5:]));
  expected geometry := ST_Collect(annotated,laplace_path(ids[5:]));
  moved geometry := ST_Collect(laplace_path(ids[1:5]),laplace_path(ids[6:]));
  result record;
BEGIN
  FOR step IN 1..4 LOOP
    INSERT INTO stage.check_merge_entities (id,coord,hilbert)
      VALUES (key_id,laplace_coord(word),laplace_hilbert(word));
    INSERT INTO stage.check_merge_paths (entity,tier,path)
      VALUES (key_id,laplace_tier(word),CASE step WHEN 1 THEN original WHEN 4 THEN moved ELSE expected END);
    IF step=4 THEN
      IF NOT EXISTS (SELECT FROM laplace_merge_diagnostics('stage.check_merge_entities','stage.check_merge_paths')
                     WHERE id=key_id AND reason='path identity conflict' AND recorded_ewkb=ST_AsEWKB(expected)) THEN
        RAISE EXCEPTION 'diagnostics missed the changed member boundary or lost the recorded path';
      END IF;
    ELSIF EXISTS (SELECT FROM laplace_merge_diagnostics('stage.check_merge_entities','stage.check_merge_paths')) THEN
      RAISE EXCEPTION 'diagnostics rejected valid multipart stage at step %',step;
    END IF;
    BEGIN
      SELECT * INTO result FROM laplace_merge_stage('stage.check_merge_entities','stage.check_merge_paths');
      IF step=4 THEN RAISE EXCEPTION 'moved member boundary accepted on replay'; END IF;
      IF (step=2 AND result.updated_rows<>1) OR (step=3 AND result.updated_rows<>0) THEN
        RAISE EXCEPTION 'unexpected multipart update count at step %',step;
      END IF;
    EXCEPTION WHEN check_violation THEN
      IF step<>4 THEN RAISE; END IF;
    END;
    IF (SELECT ST_AsEWKB(path) FROM public.physicality WHERE entity=key_id)
         IS DISTINCT FROM ST_AsEWKB(CASE WHEN step=1 THEN original ELSE expected END) THEN
      RAISE EXCEPTION 'multipart path changed unexpectedly at step %',step;
    END IF;
  END LOOP;
  TRUNCATE stage.check_merge_entities,stage.check_merge_paths;
END $$;
-- A failure midway through merge must preserve all copied input and public
-- state, rather than leaving one side of an entity/path pair committed.
DO $$ BEGIN
  PERFORM pg_temp.fill_stage();
  INSERT INTO stage.check_merge_entities SELECT * FROM stage.check_merge_entities LIMIT 1;
  BEGIN
    PERFORM laplace_merge_stage('stage.check_merge_entities', 'stage.check_merge_paths');
    RAISE EXCEPTION 'duplicate stage IDs accepted';
  EXCEPTION WHEN check_violation THEN NULL; END;
  IF (SELECT count(*) FROM stage.check_merge_entities) <> 4 OR (SELECT count(*) FROM stage.check_merge_paths) <> 3 THEN
    RAISE EXCEPTION 'failed batch consumed pending input';
  END IF;
END $$;
TRUNCATE stage.check_merge_entities, stage.check_merge_paths;
SELECT pg_temp.fill_stage();
UPDATE stage.check_merge_paths SET mask = laplace_mask256_slot('kind', 'tuple');
SELECT entity_rows = 0 AND physicality_rows = 0 AND updated_rows = 3 AS carriers_merged
FROM laplace_merge_stage('stage.check_merge_entities', 'stage.check_merge_paths');
SELECT bool_and(laplace_mask256_has_value(p.mask, 'kind', 'tuple')) AS carriers_preserved
FROM physicality p WHERE p.entity = ANY(ARRAY[laplace_id('lpcheckstagedog'),laplace_id('lpcheckstagecat'),laplace_id('lpcheckstageant')]);
-- Complete set validation must still reject identity conflicts and missing
-- partner rows, leaving the caller's copied batch available for correction.
DO $$ BEGIN
  PERFORM pg_temp.fill_stage();
  UPDATE stage.check_merge_entities SET hilbert = hilbert + 1 WHERE id = laplace_id('lpcheckstagedog');
  BEGIN
    PERFORM laplace_merge_stage('stage.check_merge_entities', 'stage.check_merge_paths');
    RAISE EXCEPTION 'conflicting identity accepted';
  EXCEPTION WHEN check_violation THEN NULL; END;
  IF (SELECT count(*) FROM stage.check_merge_entities) <> 3 THEN
    RAISE EXCEPTION 'identity rejection consumed pending input';
  END IF;
  TRUNCATE stage.check_merge_entities, stage.check_merge_paths;
  DELETE FROM public.physicality WHERE entity = laplace_id('lpcheckstagenew');
  DELETE FROM public.entity WHERE id = laplace_id('lpcheckstagenew');
  INSERT INTO stage.check_merge_entities (id, coord, hilbert)
    SELECT laplace_id('lpcheckstagenew'), laplace_coord('lpcheckstagenew'), laplace_hilbert('lpcheckstagenew');
  BEGIN
    PERFORM laplace_merge_stage('stage.check_merge_entities', 'stage.check_merge_paths');
    RAISE EXCEPTION 'unpaired entity accepted';
  EXCEPTION WHEN check_violation THEN NULL; END;
  IF (SELECT count(*) FROM stage.check_merge_entities) <> 1 THEN
    RAISE EXCEPTION 'pair rejection consumed pending input';
  END IF;
END $$;
DO $$ BEGIN
  BEGIN
    PERFORM laplace_merge_stage('public.entity', 'stage.check_merge_paths');
    RAISE EXCEPTION 'public input table accepted';
  EXCEPTION WHEN invalid_parameter_value THEN NULL; END;
END $$;
-- Every successfully merged batch must be ready for indexed containment
-- reads, without paying a pending-list scan at every provenance frontier.
DO $$ DECLARE remaining bigint; cleaned bigint; untouched bigint;
  touched text:='lpcheckstagetouched';
  unrelated text:='lpcheckstage unrelated';
BEGIN
  SELECT coalesce(sum(pg_catalog.gin_clean_pending_list(i.indexrelid)),0) INTO remaining
  FROM pg_index i JOIN pg_class c ON c.oid=i.indexrelid JOIN pg_am a ON a.oid=c.relam
  WHERE a.amname='gin' AND i.indrelid IN
    (SELECT tableoid FROM public.physicality
     WHERE entity=ANY(ARRAY[laplace_id('lpcheckstagedog'),laplace_id('lpcheckstagecat'),laplace_id('lpcheckstageant')]));
  IF remaining<>0 THEN RAISE EXCEPTION 'stage merge left pending GIN entries'; END IF;
  INSERT INTO public.entity (id,coord,hilbert)
    SELECT laplace_id(t),laplace_coord(t),laplace_hilbert(t)
    FROM unnest(ARRAY[touched,unrelated]) t ON CONFLICT DO NOTHING;
  INSERT INTO public.physicality (entity,tier,path)
    SELECT laplace_id(t),laplace_tier(t),
      laplace_path(ARRAY(SELECT laplace_cp_id(ascii(c)) FROM regexp_split_to_table(t,'') c))
    FROM unnest(ARRAY[touched,unrelated]) t ON CONFLICT (entity, tier) DO UPDATE SET mask = EXCLUDED.mask;
  IF (SELECT tableoid FROM public.physicality WHERE entity=laplace_id(touched))
     =(SELECT tableoid FROM public.physicality WHERE entity=laplace_id(unrelated)) THEN
    RAISE EXCEPTION 'maintenance fixture requires distinct destination partitions';
  END IF;
  CREATE UNLOGGED TABLE stage.check_maintenance_paths (LIKE stage.physicality INCLUDING DEFAULTS);
  INSERT INTO stage.check_maintenance_paths SELECT * FROM public.physicality WHERE entity=laplace_id(touched);
  cleaned := laplace_clean_stage('stage.check_maintenance_paths');
  SELECT coalesce(sum(pg_catalog.gin_clean_pending_list(i.indexrelid)),0) INTO untouched
  FROM pg_index i JOIN public.physicality p ON p.tableoid=i.indrelid
    JOIN pg_class c ON c.oid=i.indexrelid JOIN pg_am a ON a.oid=c.relam
  WHERE a.amname='gin' AND p.entity=laplace_id(unrelated);
  IF cleaned<=0 OR untouched<=0 OR laplace_clean_stage('stage.check_maintenance_paths')<>0 THEN
    RAISE EXCEPTION 'maintenance failed to drain copied partitions or swept unrelated indexes';
  END IF;
  TRUNCATE stage.check_maintenance_paths;
  IF laplace_clean_stage('stage.check_maintenance_paths')<>0 THEN
    RAISE EXCEPTION 'empty copied paths caused index maintenance';
  END IF;
  BEGIN
    PERFORM laplace_clean_stage('public.physicality');
    RAISE EXCEPTION 'maintenance accepted public input';
  EXCEPTION WHEN invalid_parameter_value THEN NULL; END;
END $$;
-- Working-window maintenance preserves immediate readback while allowing
-- closed child waves to share one final drain. The returned OIDs are the
-- actual routed destinations, never a client-side partition convention.
DO $$ DECLARE result record; routed oid[]; expected oid[]; BEGIN
  TRUNCATE stage.check_merge_entities,stage.check_merge_paths;
  PERFORM pg_temp.fill_stage();
  SELECT array_agg(DISTINCT tableoid::oid ORDER BY tableoid::oid) INTO expected
    FROM public.physicality WHERE entity=ANY(ARRAY[laplace_id('lpcheckstagedog'),laplace_id('lpcheckstagecat'),laplace_id('lpcheckstageant')]);
  SELECT array_agg(p ORDER BY p) INTO routed FROM unnest(laplace_stage_partitions('stage.check_merge_paths')) p;
  IF routed IS DISTINCT FROM expected THEN RAISE EXCEPTION 'maintenance returned incorrect destination partitions'; END IF;
  UPDATE stage.check_merge_paths SET mask=laplace_mask256_slot('kind','claim');
  SELECT * INTO result FROM laplace_merge_stage('stage.check_merge_entities','stage.check_merge_paths',true);
  SELECT array_agg(p ORDER BY p) INTO routed FROM unnest(result.pending_partitions) p;
  IF result.entity_rows<>0 OR result.physicality_rows<>0 OR result.updated_rows<0
      OR routed IS DISTINCT FROM expected THEN RAISE EXCEPTION 'deferred merge lost metadata or maintenance destinations'; END IF;
  IF EXISTS(SELECT FROM unnest(ARRAY['lpcheckstagedog','lpcheckstagecat','lpcheckstageant']) t WHERE laplace_text(laplace_id(t))<>t)
      THEN RAISE EXCEPTION 'deferred maintenance broke immediate content readback'; END IF;
  IF laplace_clean_partitions(result.pending_partitions)<=0
      OR laplace_clean_partitions(result.pending_partitions)<>0
      OR laplace_clean_partitions(ARRAY[]::oid[])<>0
      OR cardinality(laplace_stage_partitions('stage.check_merge_paths'))<>0
      THEN RAISE EXCEPTION 'working-window maintenance failed to drain exact destinations'; END IF;
  SELECT * INTO result FROM laplace_merge_stage('stage.check_merge_entities','stage.check_merge_paths',true);
  IF cardinality(result.pending_partitions)<>0 THEN RAISE EXCEPTION 'empty merge scheduled maintenance'; END IF;
  BEGIN
    PERFORM laplace_clean_partitions(ARRAY['public.entity'::regclass::oid]);
    RAISE EXCEPTION 'maintenance accepted a foreign relation';
  EXCEPTION WHEN invalid_parameter_value THEN NULL; END;
  BEGIN
    PERFORM laplace_clean_partitions(ARRAY[NULL]::oid[]);
    RAISE EXCEPTION 'maintenance accepted a null partition';
  EXCEPTION WHEN invalid_parameter_value THEN NULL; END;
  BEGIN
    PERFORM laplace_merge_stage('stage.check_merge_entities','stage.check_merge_paths',NULL);
    RAISE EXCEPTION 'merge accepted an undefined maintenance policy';
  EXCEPTION WHEN invalid_parameter_value THEN NULL; END;
END $$;
-- A client's positive classifications survive staging. Only claimed-new keys
-- participate in the final flat overlap check, including ordinary replay.
TRUNCATE stage.check_merge_entities,stage.check_merge_paths;
ALTER TABLE stage.check_merge_entities ADD COLUMN present boolean NOT NULL DEFAULT true;
ALTER TABLE stage.check_merge_paths ADD COLUMN present boolean NOT NULL DEFAULT true;
DO $$ BEGIN PERFORM pg_temp.fill_stage(); END $$;
DO $$ DECLARE result record; BEGIN
  IF EXISTS(SELECT FROM laplace_present_stage('stage.check_merge_entities','public.entity','id','present'))
     OR EXISTS(SELECT FROM laplace_present_stage('stage.check_merge_paths','public.physicality','entity','present')) THEN
    RAISE EXCEPTION 'positive client classifications were probed again';
  END IF;
  SELECT * INTO result FROM laplace_merge_stage('stage.check_merge_entities','stage.check_merge_paths');
  IF result.entity_rows<>0 OR result.physicality_rows<>0 OR result.updated_rows<>0 THEN
    RAISE EXCEPTION 'classified replay changed canonical rows';
  END IF;
  IF EXISTS(SELECT FROM pg_locks WHERE pid=pg_backend_pid() AND locktype='advisory'
            AND classid=1279348803::oid AND objid=4294967294::oid) THEN
    RAISE EXCEPTION 'structural merge retained a global apply lock';
  END IF;
END $$;
DO $$ BEGIN PERFORM pg_temp.fill_stage(); END $$;
UPDATE stage.check_merge_entities SET present=false;
UPDATE stage.check_merge_paths SET present=false;
DO $$ DECLARE result record; BEGIN
  IF (SELECT count(*) FROM laplace_present_stage('stage.check_merge_entities','public.entity','id','present'))<>3
     OR (SELECT count(*) FROM laplace_present_stage('stage.check_merge_paths','public.physicality','entity','present'))<>3 THEN
    RAISE EXCEPTION 'flat verification lost an overlapping canonical ID';
  END IF;
  SELECT * INTO result FROM laplace_merge_stage('stage.check_merge_entities','stage.check_merge_paths');
  IF result.entity_rows<>0 OR result.physicality_rows<>0 OR result.updated_rows<>0 THEN
    RAISE EXCEPTION 'overlap verification inserted duplicate canonical rows';
  END IF;
  IF to_regclass(format('stage.lp_plan_%s_%s','stage.check_merge_entities'::regclass::oid,'stage.check_merge_paths'::regclass::oid)) IS NOT NULL THEN
    RAISE EXCEPTION 'merge retained its private classification plan';
  END IF;
END $$;
-- Existing content needs no coordinate/Hilbert retransmission. A metadata-only
-- update keeps the recorded path while adding a genuinely new carrier role.
ALTER TABLE stage.check_merge_entities ALTER coord DROP NOT NULL,ALTER hilbert DROP NOT NULL;
ALTER TABLE stage.check_merge_paths ALTER path DROP NOT NULL;
DO $$ BEGIN PERFORM pg_temp.fill_stage(); END $$;
UPDATE stage.check_merge_entities SET coord=NULL,hilbert=NULL;
UPDATE stage.check_merge_paths SET path=NULL,mask=laplace_mask256_slot('kind','record');
DO $$ DECLARE result record; BEGIN
  SELECT * INTO result FROM laplace_merge_stage('stage.check_merge_entities','stage.check_merge_paths');
  IF result.entity_rows<>0 OR result.physicality_rows<>0
     OR EXISTS(SELECT FROM unnest(ARRAY['lpcheckstagedog','lpcheckstagecat','lpcheckstageant']) t JOIN public.physicality p ON p.entity=laplace_id(t)
       WHERE NOT laplace_mask256_has_value(p.mask,'kind','record')
          OR laplace_text(p.entity)<>t) THEN
    RAISE EXCEPTION 'metadata-only update changed content or lost its new role';
  END IF;
END $$;
-- Reversed/reordered heap scan order between stage_e and stage_p (e.g. FSM
-- page reuse of small present=true path=NULL rows) must align pairs by ID so
-- novel entities never lose their physicality rows.
DO $$ DECLARE result record; pre_al bigint; BEGIN
  SELECT count(*) INTO pre_al FROM public.entity WHERE id=laplace_id('lpcheckstagealign');
  TRUNCATE stage.check_merge_entities,stage.check_merge_paths;
  INSERT INTO stage.check_merge_entities(id,coord,hilbert,mask,present)
    SELECT laplace_id('lpcheckstagedog'),NULL,NULL,0,true
    UNION ALL
    SELECT laplace_id('lpcheckstagealign'),
           laplace_coord('lpcheckstagealign'),laplace_hilbert('lpcheckstagealign'),0,false;
  INSERT INTO stage.check_merge_paths(entity,tier,path,mask,present)
    SELECT laplace_id('lpcheckstagealign'),laplace_tier('lpcheckstagealign'),
           laplace_path(ARRAY(SELECT laplace_cp_id(ascii(c)) FROM regexp_split_to_table('lpcheckstagealign','') c)),(0::bigint)::mask256,false
    UNION ALL
    SELECT laplace_id('lpcheckstagedog'),laplace_tier('lpcheckstagedog'),NULL,laplace_mask256_slot('kind','record'),true;
  SELECT * INTO result FROM laplace_merge_stage('stage.check_merge_entities','stage.check_merge_paths');
  IF result.entity_rows<>(1 - pre_al) OR result.physicality_rows<>(1 - pre_al)
     OR NOT EXISTS(SELECT 1 FROM public.entity WHERE id=laplace_id('lpcheckstagealign'))
     OR NOT EXISTS(SELECT 1 FROM public.physicality WHERE entity=laplace_id('lpcheckstagealign'))
     OR laplace_text(laplace_id('lpcheckstagealign'))<>'lpcheckstagealign' THEN
    RAISE EXCEPTION 'reordered stage_e/stage_p dropped physicality or broke alignment';
  END IF;
END $$;
-- The bulk publisher owns its FK plan policy, never the caller's session.
-- PostgreSQL must restore even an explicitly selected caller policy after
-- successful publication and after a rejected identity payload.
DO $$ DECLARE original text:=current_setting('plan_cache_mode'); policy text; BEGIN
 FOREACH policy IN ARRAY ARRAY['auto','force_custom_plan','force_generic_plan'] LOOP
  PERFORM set_config('plan_cache_mode',policy,true);
  PERFORM pg_temp.fill_stage();
  PERFORM laplace_merge_stage('stage.check_merge_entities','stage.check_merge_paths');
  IF current_setting('plan_cache_mode')<>policy THEN RAISE EXCEPTION 'bulk publication leaked its plan policy'; END IF;
  PERFORM pg_temp.fill_stage();
  UPDATE stage.check_merge_entities SET hilbert=hilbert+1;
  BEGIN
   PERFORM laplace_merge_stage('stage.check_merge_entities','stage.check_merge_paths');
   RAISE EXCEPTION 'bulk publication accepted conflicting identity';
  EXCEPTION WHEN check_violation THEN NULL; END;
  IF current_setting('plan_cache_mode')<>policy THEN RAISE EXCEPTION 'failed publication leaked its plan policy'; END IF;
  TRUNCATE stage.check_merge_entities,stage.check_merge_paths;
 END LOOP;
 PERFORM set_config('plan_cache_mode',original,true);
END $$;
ROLLBACK;
