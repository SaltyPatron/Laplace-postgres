\set ECHO none
\pset format unaligned
\pset tuples_only on
SET client_min_messages = warning;
-- The case runs on the deployed database in one transaction that it rolls
-- back. Its content, claims and witnesses are check-unique compositions, and
-- every read and write is keyed by them; the stage schema already exists.
BEGIN;
CREATE FUNCTION pg_temp.leaf(n integer) RETURNS blake3 LANGUAGE sql IMMUTABLE
  RETURN md5('Laplace check regression attestation leaf '||n)::blake3;
CREATE UNLOGGED TABLE stage.attestation_test (
  claim blake3 NOT NULL, witness blake3 NOT NULL, lineage blake3,
  games bigint NOT NULL, score double precision NOT NULL, trust double precision NOT NULL,
  PRIMARY KEY (claim, witness)
);

-- Real canonical content, coordinates and containment paths. Tier-0 atoms
-- remain in the mapped cache; no codepoint rows are inserted in the database.
CREATE TEMP TABLE series_words AS SELECT unnest(ARRAY['lpcheckxdog','lpcheckxis','lpcheckxnoun','lpcheckxsource','lpcheckxfile','lpcheckxone','lpcheckxtwo','lpcheckxthree']) AS content;
INSERT INTO entity (id, coord, hilbert)
  SELECT laplace_id(content), laplace_coord(content), laplace_hilbert(content) FROM series_words
  ON CONFLICT DO NOTHING;
INSERT INTO physicality (entity, tier, path)
  SELECT laplace_id(content), laplace_tier(content),
    laplace_path(ARRAY(SELECT laplace_cp_id(ascii(c)) FROM regexp_split_to_table(content, '') c)) FROM series_words
  ON CONFLICT DO NOTHING;
CREATE FUNCTION pg_temp.series_node(parts blake3[], kind text DEFAULT NULL, metadata bigint[] DEFAULT NULL) RETURNS blake3
LANGUAGE plpgsql AS $$
DECLARE composed blake3 := laplace_compose(parts); point geometry; path geometry := laplace_path(parts);
        coord geometry; altitude smallint; hilbert bigint; carrier bigint := 0; i integer;
BEGIN
  -- A check leaf (pg_temp.leaf) is neither stored nor a codepoint; it takes
  -- a fixed scalar coordinate, as any absent atom must have some placement.
  SELECT ST_GeomFromEWKB(laplace_centroid4d_ewkb(
           coalesce(e.coord,ST_GeomFromEWKB(laplace_cp_coord_ewkb(laplace_codepoint(p))),
                    laplace_coord('lpcheckxleaf')))),
         (max(coalesce(ph.tier,0)) + 1)::smallint
    INTO coord, altitude FROM unnest(parts) p LEFT JOIN entity e ON e.id = p
    LEFT JOIN LATERAL (SELECT max(tier) AS tier FROM physicality WHERE entity = p) ph ON true;
  hilbert := laplace_hilbert4(coord);
  IF kind IS NOT NULL THEN carrier := laplace_mask_slot('kind', kind); END IF;
  IF metadata IS NOT NULL THEN
    IF cardinality(metadata) <> ST_NPoints(path) THEN RAISE EXCEPTION 'fixture metadata does not match RLE vertices'; END IF;
    FOR i IN 1..cardinality(metadata) LOOP
      point := ST_PointN(path, i);
      path := ST_SetPoint(path, i - 1, ST_MakePoint(ST_X(point), ST_Y(point), ST_Z(point), ST_M(point) + metadata[i]));
    END LOOP;
  END IF;
  INSERT INTO entity (id, coord, hilbert, mask) VALUES (composed, coord, hilbert, carrier) ON CONFLICT DO NOTHING;
  INSERT INTO physicality (entity, tier, path, mask) VALUES (composed, altitude, path, carrier) ON CONFLICT DO NOTHING;
  RETURN composed;
END $$;
SAVEPOINT native_batch_realization;
DO $$
DECLARE deep blake3:=laplace_id('lpcheckxdog'); bang blake3:=laplace_cp_id(ascii('!'));
        lambda blake3:=laplace_cp_id(ascii('λ')); chinese blake3:=laplace_cp_id(ascii('中'));
        repeated blake3; tuple blake3; tuple_run blake3; nested_tuple blake3; package blake3;
        preview_claim blake3; preview_joint blake3; preview_binary blake3;
        expected text:='lpcheckxdog'||repeat('!',70); actual text[];
BEGIN
  -- Linear-size content with more than the former 64-level rejection: every
  -- identity, coordinate and packed path is made by the Native operators.
  FOR i IN 1..70 LOOP deep:=pg_temp.series_node(ARRAY[deep,bang]); END LOOP;
  repeated:=pg_temp.series_node(array_fill(laplace_id('lpcheckxdog'),ARRAY[3]));
  IF (SELECT array_agg(child ORDER BY ordinal) FROM laplace_constituents(ARRAY[laplace_id('lpcheckxdog'),laplace_id('lpcheckxdog')]))
       IS DISTINCT FROM ARRAY(SELECT laplace_cp_id(ascii(c))
         FROM regexp_split_to_table('lpcheckxdog','') WITH ORDINALITY s(c,n) ORDER BY n)
     OR (SELECT array_agg(child ORDER BY ordinal) FROM laplace_constituents(ARRAY[repeated]))
       IS DISTINCT FROM ARRAY[laplace_id('lpcheckxdog')]
     OR (SELECT run_length FROM laplace_constituents(ARRAY[repeated]))<>3
     OR EXISTS(SELECT FROM laplace_constituents(ARRAY[]::blake3[])) THEN
    RAISE EXCEPTION 'Native constituent read changed IDs, order, RLE runs or set membership';
  END IF;
  SELECT array_agg(content ORDER BY i) INTO actual FROM laplace_text_batch(ARRAY[lambda,deep,chinese,deep,repeated]);
  IF actual IS DISTINCT FROM ARRAY['λ',expected,'中',expected,repeat('lpcheckxdog',3)]
     OR laplace_text(deep)<>expected
     OR EXISTS(SELECT FROM laplace_text_batch(ARRAY[]::blake3[])) THEN
    RAISE EXCEPTION 'batch realization changed Unicode, runs, occurrences or deep Native content';
  END IF;
  tuple:=pg_temp.series_node(ARRAY[laplace_id('lpcheckxdog'),lambda,chinese],'tuple');
  tuple_run:=pg_temp.series_node(array_fill(laplace_id('lpcheckxdog'),ARRAY[2]),'tuple');
  nested_tuple:=pg_temp.series_node(ARRAY[tuple,tuple_run],'tuple');
  package:=pg_temp.series_node(ARRAY[laplace_id('lpcheckxfile'),deep],'file');
  SELECT array_agg(content ORDER BY i) INTO actual
  FROM laplace_labels(ARRAY[tuple,tuple_run,nested_tuple,package,'00000000000000000000000000000000'::blake3,deep]);
  IF actual IS DISTINCT FROM ARRAY['[lpcheckxdog · λ · 中]','[lpcheckxdog × 2]','[[lpcheckxdog · λ · 中] · [lpcheckxdog × 2]]',
                                  package::text,'00000000000000000000000000000000',expected] THEN
    RAISE EXCEPTION 'Native labels changed tuple structure, runs or selected identities';
  END IF;
  -- Shared content can serve several contextual roles. None of those roles
  -- may turn a scalar text surface, or its containing text, into an opaque id.
  -- A check-unique scalar word with a codepoint run; a real word such as 255
  -- may already be stored by real sources.
  preview_binary:=pg_temp.series_node(ARRAY(SELECT laplace_cp_id(ascii(c))
    FROM regexp_split_to_table('lpcheckxroll','') WITH ORDINALITY s(c,n) ORDER BY n),'claim');
  UPDATE physicality SET mask=laplace_mask256_or(mask, (laplace_mask_slot('kind','record') | laplace_mask_slot('kind','file'))::mask256)
    WHERE entity=preview_binary;
  preview_joint:=pg_temp.series_node(ARRAY[preview_binary,bang]);
  SELECT array_agg(content ORDER BY i) INTO actual FROM laplace_labels(ARRAY[preview_binary,preview_joint]);
  IF actual IS DISTINCT FROM ARRAY['lpcheckxroll','lpcheckxroll!']
     OR (SELECT content FROM laplace_labels(ARRAY[package]))<>package::text THEN
    RAISE EXCEPTION 'contextual row roles hid a shared Unicode surface or expanded opaque packaging';
  END IF;
  preview_claim:=pg_temp.series_node(ARRAY[laplace_id('lpcheckxdog'),laplace_id('lpcheckxis'),laplace_id('lpcheckxnoun')],'claim');
  preview_joint:=pg_temp.series_node(array_fill(laplace_id('lpcheckxdog'),ARRAY[4]),'claim');
  preview_binary:=pg_temp.series_node(ARRAY[laplace_id('lpcheckxdog'),laplace_id('lpcheckxnoun')],'claim');
  SELECT array_agg(fact ORDER BY i) INTO actual FROM laplace_claim_preview(ARRAY[
    preview_claim,preview_joint,preview_binary,
    preview_claim,package,'00000000000000000000000000000000'::blake3]);
  IF actual IS DISTINCT FROM ARRAY['lpcheckxnoun','lpcheckxdog × 4','lpcheckxnoun','lpcheckxnoun']
     OR EXISTS(SELECT FROM laplace_claim_preview(ARRAY[preview_claim])
       WHERE predicate IS DISTINCT FROM laplace_id('lpcheckxis') OR object IS DISTINCT FROM laplace_id('lpcheckxnoun') OR type_label<>'lpcheckxis')
     OR EXISTS(SELECT FROM laplace_claim_preview(ARRAY[]::blake3[])) THEN
    RAISE EXCEPTION 'Native preview changed typed claims, n-ary/RLE content, input occurrences or missing paths: %',actual;
  END IF;
  SELECT array_agg(label ORDER BY ordinal) INTO actual FROM laplace_resolve_refs(
    ARRAY[decode(deep::text,'hex'),decode(tuple::text,'hex'),decode(deep::text,'hex'),
          decode(lambda::text,'hex'),decode('00000000000000000000000000000000','hex')],
    ARRAY[NULL,NULL,'caller surface',NULL,NULL]);
  IF actual IS DISTINCT FROM ARRAY[expected,'[lpcheckxdog · λ · 中]','caller surface','λ','00000000000000000000000000000000']
     OR (SELECT count(*) FROM laplace_resolve_refs(
          ARRAY[decode(deep::text,'hex'),decode(lambda::text,'hex'),decode('00000000000000000000000000000000','hex')],
          ARRAY[NULL,NULL,NULL]) WHERE present)<>2 THEN
    RAISE EXCEPTION 'Native references changed occurrences, surfaces, virtual floor or missing membership';
  END IF;
  IF encode(laplace_resolve_ref('lpcheckxdog'),'hex')<>laplace_id('lpcheckxdog')::text
     OR encode(laplace_resolve_ref(upper(deep::text)),'hex')<>deep::text
     OR encode(laplace_resolve_ref('λ'),'hex')<>lambda::text
     OR laplace_resolve_ref('00000000000000000000000000000000') IS NOT NULL
     OR laplace_resolve_ref('') IS NOT NULL OR laplace_resolve_ref(NULL) IS NOT NULL
     OR EXISTS(SELECT FROM laplace_resolve_refs(NULL,NULL))
     OR EXISTS(SELECT FROM laplace_resolve_refs(ARRAY[]::bytea[],ARRAY[]::text[])) THEN
    RAISE EXCEPTION 'Native scalar/empty reference contract changed';
  END IF;
  BEGIN
    PERFORM laplace_resolve_refs(ARRAY[decode(deep::text,'hex')],ARRAY[]::text[]);
    RAISE EXCEPTION 'mismatched reference positions accepted';
  EXCEPTION WHEN invalid_parameter_value THEN NULL; END;
  BEGIN
    PERFORM laplace_resolve_refs(ARRAY[NULL]::bytea[],ARRAY[NULL]::text[]);
    RAISE EXCEPTION 'NULL reference identity accepted';
  EXCEPTION WHEN invalid_parameter_value THEN NULL; END;
  BEGIN
    PERFORM laplace_resolve_refs(ARRAY[decode('0011','hex')],ARRAY[NULL]::text[]);
    RAISE EXCEPTION 'malformed reference identity accepted';
  EXCEPTION WHEN invalid_parameter_value THEN NULL; END;
  BEGIN
    UPDATE physicality SET path=laplace_path(ARRAY[deep,bang]) WHERE entity=deep;
    PERFORM laplace_text_batch(ARRAY[deep]);
    RAISE EXCEPTION 'cyclic Native carrier accepted';
  EXCEPTION WHEN data_exception THEN NULL; END;
  IF laplace_text(deep)<>expected THEN RAISE EXCEPTION 'failed realization poisoned the next Native read'; END IF;
END $$;
ROLLBACK TO native_batch_realization;
RELEASE native_batch_realization;
CREATE TEMP TABLE series_claims (name text PRIMARY KEY, id blake3);
INSERT INTO series_claims VALUES
  ('a', pg_temp.series_node(ARRAY[laplace_id('lpcheckxdog'),laplace_id('lpcheckxis'),laplace_id('lpcheckxnoun')], 'claim')),
  ('b', pg_temp.series_node(ARRAY[laplace_id('lpcheckxnoun'),laplace_id('lpcheckxis'),laplace_id('lpcheckxdog')], 'claim'));
CREATE TEMP TABLE series_sources (name text PRIMARY KEY, id blake3);
DO $$
DECLARE source_name text; a blake3 := (SELECT id FROM series_claims WHERE name = 'a');
        b blake3 := (SELECT id FROM series_claims WHERE name = 'b'); rec blake3; file_meta blake3; file_trunk blake3; source_meta blake3;
BEGIN
  FOREACH source_name IN ARRAY ARRAY['one','two','three'] LOOP
    -- A record says claim a 1000 times and claim b 3 times; both counts are
    -- real RLE runs in M, above which file and source trunks contain them.
    rec := pg_temp.series_node(array_fill(a, ARRAY[1000]) || array_fill(b, ARRAY[3]) || ARRAY[laplace_id('lpcheckx'||source_name)], 'record',
                              ARRAY[2147483648,2147483648,0]::bigint[]);
    file_meta := pg_temp.series_node(ARRAY[laplace_id('lpcheckxfile'),laplace_id('lpcheckx'||source_name)], 'tuple');
    file_trunk := pg_temp.series_node(ARRAY[file_meta,rec], 'file', ARRAY[4294967296,5368709120]::bigint[]);
    source_meta := pg_temp.series_node(ARRAY[laplace_id('lpcheckxsource'),laplace_id('lpcheckx'||source_name)], 'tuple');
    INSERT INTO series_sources VALUES (source_name, pg_temp.series_node(ARRAY[source_meta,file_trunk], 'file', ARRAY[4294967296,5368709120]::bigint[]));
  END LOOP;
END $$;
-- Reconstruct the same claims under independent witness registrations.
SAVEPOINT measurement_scope;
DO $$
DECLARE
  a blake3 := (SELECT id FROM series_claims WHERE name='a');
  b blake3 := (SELECT id FROM series_claims WHERE name='b');
  w1 blake3 := (SELECT id FROM series_sources WHERE name='one');
  w2 blake3 := (SELECT id FROM series_sources WHERE name='two');
  w3 blake3 := (SELECT id FROM series_sources WHERE name='three');
  roots blake3[] := ARRAY[w2,w1,w1,w3];
  before_tids tid[];
BEGIN
  INSERT INTO attestation(claim,witness,lineage,games,tokens,score,"position",trust) VALUES
    (w1,w1,NULL,0,0,0,NULL,0.85), (w2,w2,w1,0,0,0,NULL,0.85),
    (a,w1,NULL,2,2,0,NULL,NULL), (b,w2,NULL,2,2,0,NULL,NULL);
  IF (SELECT count(*) FROM laplace_measurement_batches(roots)
      WHERE cardinality(witnesses)=2 AND witnesses @> ARRAY[w1,w2] AND stored_rows=2) <> 1
     OR EXISTS (SELECT 1 FROM laplace_measurement_batches(ARRAY[]::blake3[]))
     OR laplace_measure_witness_batch(ARRAY[]::blake3[]) <> 0 THEN
    RAISE EXCEPTION 'incorrect registration selection or per-witness measurement';
  END IF;
  IF laplace_measure_witness_batch(roots) <> 4 THEN
    RAISE EXCEPTION 'measurement did not reconstruct the complete shared claims';
  END IF;
  IF (SELECT count(*) FROM attestation WHERE claim=a AND witness IN(w1,w2) AND games=1000) <> 2
     OR (SELECT count(*) FROM attestation WHERE claim=b AND witness IN(w1,w2) AND games=3) <> 2
     OR EXISTS (SELECT 1 FROM attestation WHERE witness=w3)
     OR NOT EXISTS (SELECT 1 FROM attestation WHERE claim=w2 AND witness=w2 AND lineage=w1)
     OR EXISTS (SELECT 1 FROM consensus WHERE claim IN(a,b)) THEN
    RAISE EXCEPTION 'measurement merged witnesses, lost RLE, or modified registration/standing';
  END IF;
  SELECT array_agg(ctid ORDER BY claim,witness) INTO before_tids FROM attestation WHERE witness IN(w1,w2);
  IF laplace_measure_witness_batch(ARRAY[w1,w2]) <> 4 OR laplace_measure_witness(w2) <> 2 THEN
    RAISE EXCEPTION 'measurement retry did not preserve single-root and multi-root cardinality';
  END IF;
  IF (SELECT array_agg(ctid ORDER BY claim,witness) FROM attestation WHERE witness IN(w1,w2))
     IS DISTINCT FROM before_tids THEN
    RAISE EXCEPTION 'replaying completed measurement rewrote unchanged testimony';
  END IF;
END $$;
ROLLBACK TO measurement_scope;
RELEASE measurement_scope;
-- The same two roots physically contain both claims. Only one testimony
-- has been admitted for a. Excluding it cannot promote a second container
-- to a witness. The still unpublished b must keep its own fallback.
SAVEPOINT publication_scope;
DO $$
DECLARE a blake3 := (SELECT id FROM series_claims WHERE name='a');
        b blake3 := (SELECT id FROM series_claims WHERE name='b');
        one_root blake3 := (SELECT id FROM series_sources WHERE name='one');
        two_root blake3 := (SELECT id FROM series_sources WHERE name='two');
        seen bigint[];
BEGIN
  INSERT INTO attestation(claim,witness,lineage,games,tokens,score,"position",trust) VALUES
    (one_root,one_root,NULL,0,0,0,NULL,0.85),
    (two_root,two_root,NULL,0,0,0,NULL,0.85),
    (a,one_root,NULL,4,4,1,NULL,NULL);
  SELECT array_agg(ordinal ORDER BY ordinal) INTO seen
    FROM laplace_standings_scoped(ARRAY[a,b,a,b], ARRAY[two_root]);
  IF seen IS DISTINCT FROM ARRAY[2,4]::bigint[] THEN
    RAISE EXCEPTION 'scope restored excluded testimony or lost unpublished evidence, ordinals %', seen;
  END IF;
  IF (SELECT matches FROM laplace_standings_scoped(ARRAY[a], ARRAY[one_root,two_root])) IS DISTINCT FROM 4 THEN
    RAISE EXCEPTION 'scope changed the admitted testimony count';
  END IF;
END $$;
ROLLBACK TO publication_scope;
RELEASE publication_scope;
-- The same prepared topology serves independent roots and a root containing
-- another requested root. Zero-count branches must not affect the latter's
-- own series, and batching/reordering roots cannot change any testimony field.
SAVEPOINT shared_downward_topology;
DO $$
DECLARE a blake3 := (SELECT id FROM series_claims WHERE name='a');
        one_root blake3 := (SELECT id FROM series_sources WHERE name='one');
        two_root blake3 := (SELECT id FROM series_sources WHERE name='two');
        only_a blake3; nested blake3; roots blake3[];
BEGIN
  only_a := pg_temp.series_node(array_fill(a,ARRAY[7]) || ARRAY[laplace_id('lpcheckxthree')],
      'record',ARRAY[2147483648,0]::bigint[]);
  nested := pg_temp.series_node(ARRAY[one_root,only_a],
      'file',ARRAY[5368709120,5368709120]::bigint[]);
  roots := ARRAY[two_root,nested,only_a,one_root,two_root];
  IF EXISTS (
    (SELECT * FROM laplace_contained_series(roots)
     EXCEPT ALL
     SELECT s.* FROM unnest(ARRAY[one_root,two_root,nested,only_a]) r
       CROSS JOIN LATERAL laplace_contained_series(ARRAY[r]) s)
    UNION ALL
    (SELECT s.* FROM unnest(ARRAY[one_root,two_root,nested,only_a]) r
       CROSS JOIN LATERAL laplace_contained_series(ARRAY[r]) s
     EXCEPT ALL
     SELECT * FROM laplace_contained_series(roots))
  ) THEN RAISE EXCEPTION 'shared downward topology changed root-local testimony'; END IF;
  IF (SELECT games FROM laplace_contained_series(roots) WHERE trunk=nested AND claim=a)<>1007
     OR (SELECT games FROM laplace_contained_series(roots) WHERE trunk=one_root AND claim=a)<>1000
     OR (SELECT games FROM laplace_contained_series(roots) WHERE trunk=only_a AND claim=a)<>7
     OR (SELECT count(*) FROM laplace_contained_series(roots))<>7 THEN
    RAISE EXCEPTION 'nested or disjoint root counts changed';
  END IF;
END $$;
ROLLBACK TO shared_downward_topology;
RELEASE shared_downward_topology;
INSERT INTO stage.attestation_test SELECT c.id, w.id, NULL, 1000, 1, 0.85
  FROM series_claims c, series_sources w WHERE c.name = 'a' AND w.name = 'one';
DO $$
DECLARE trunks blake3[] := ARRAY(SELECT id FROM series_sources ORDER BY id);
        claims blake3[] := ARRAY(SELECT id FROM series_claims ORDER BY id); found integer;
BEGIN
  SELECT count(*) INTO found FROM laplace_contained_series(trunks);
  IF found<>6 THEN RAISE EXCEPTION 'downward Native series lost a source or claim'; END IF;
  IF EXISTS (
    (SELECT claim,trunk,games,tokens,score,"position",dependence_root FROM laplace_contained_series(trunks)
     EXCEPT ALL
     SELECT claim,trunk,games,tokens,score,"position",dependence_root FROM laplace_attested_series(claims)
     WHERE trunk=ANY(trunks))
    UNION ALL
    (SELECT claim,trunk,games,tokens,score,"position",dependence_root FROM laplace_attested_series(claims)
     WHERE trunk=ANY(trunks)
     EXCEPT ALL
     SELECT claim,trunk,games,tokens,score,"position",dependence_root FROM laplace_contained_series(trunks))
  ) THEN RAISE EXCEPTION 'downward series differs from upward Native containment'; END IF;
  IF EXISTS (
    (SELECT * FROM laplace_contained_series(trunks,ARRAY[claims[1],claims[1]])
     EXCEPT ALL
     SELECT * FROM laplace_contained_series(trunks) WHERE claim=claims[1])
    UNION ALL
    (SELECT * FROM laplace_contained_series(trunks) WHERE claim=claims[1]
     EXCEPT ALL
     SELECT * FROM laplace_contained_series(trunks,ARRAY[claims[1],claims[1]]))
  ) OR (SELECT count(*) FROM laplace_contained_series(trunks,ARRAY[claims[1]]))<>3 THEN
    RAISE EXCEPTION 'selected downward series changed testimony or returned unrelated claims';
  END IF;
  IF EXISTS(SELECT FROM laplace_contained_series(trunks,ARRAY[]::blake3[]))
     OR EXISTS(SELECT FROM laplace_contained_series(ARRAY[]::blake3[],claims))
     OR EXISTS(SELECT FROM laplace_contained_series(trunks,ARRAY[laplace_id('lpcheckxdog')])) THEN
    RAISE EXCEPTION 'empty or unattested claim selection returned testimony';
  END IF;
  IF (SELECT count(*) FROM laplace_contained_series(ARRAY[trunks[1],trunks[1]]))<>2
     OR EXISTS(SELECT FROM laplace_contained_series(ARRAY[]::blake3[])) THEN
    RAISE EXCEPTION 'duplicate or empty trunk selection changed Native series';
  END IF;
  BEGIN
    PERFORM laplace_contained_series(ARRAY['00000000000000000000000000000000'::blake3]);
    RAISE EXCEPTION 'absent stored root accepted';
  EXCEPTION WHEN invalid_parameter_value THEN NULL; END;
  BEGIN
    PERFORM laplace_contained_series(ARRAY['00000000000000000000000000000000'::blake3],claims);
    RAISE EXCEPTION 'selected series accepted an absent stored root';
  EXCEPTION WHEN invalid_parameter_value THEN NULL; END;
END $$;
-- An unpublished source may already have committed structural containers.
-- Those containers are not independent historical witnesses for its pending
-- observations, however deep their packaging becomes.
DO $$
DECLARE a blake3 := (SELECT id FROM series_claims WHERE name='a');
        orphan blake3; before_row record; after_row record;
BEGIN
  SELECT * INTO before_row FROM laplace_series_snapshot('stage.attestation_test',ARRAY[a]);
  IF (SELECT count(*) FROM laplace_rivalry_slots(ARRAY[a,a])
       WHERE claim=a AND (slot_key IS NULL)=(side IS NULL)
       AND (slot_key IS NULL OR octet_length(slot_key)=33))<>1
     OR EXISTS (SELECT FROM laplace_rivalry_slots('{}')) THEN
    RAISE EXCEPTION 'Rivalry projection lost or duplicated a claim';
  END IF;
  orphan := pg_temp.series_node(ARRAY[a,laplace_id('lpcheckxfile')],'record',ARRAY[1073741824,0]::bigint[]);
  FOR i IN 1..80 LOOP
    orphan := pg_temp.series_node(ARRAY[laplace_id('lpcheckxfile'),orphan],'file',ARRAY[4294967296,0]::bigint[]);
  END LOOP;
  SELECT * INTO after_row FROM laplace_series_snapshot('stage.attestation_test',ARRAY[a]);
  IF before_row IS DISTINCT FROM after_row THEN
    RAISE EXCEPTION 'unpublished source containers changed historical evidence';
  END IF;
END $$;
-- Private computation shares the real Native solver without publishing an
-- unregistered source or retaining a consensus bucket lock during streaming.
SAVEPOINT private_observation_windows;
CREATE UNLOGGED TABLE stage.window_totals (
  LIKE stage.attestation_test INCLUDING DEFAULTS,
  tokens bigint NOT NULL DEFAULT 1,
  "position" integer,
  wins double precision NOT NULL,
  UNIQUE NULLS NOT DISTINCT (claim,witness,lineage),
  CHECK(games>0 AND games<=9007199254740992 AND wins>=0 AND wins<=games)
);
CREATE UNLOGGED TABLE stage.window_delta (LIKE stage.window_totals INCLUDING DEFAULTS);
DO $$
DECLARE a blake3 := (SELECT id FROM series_claims WHERE name='a');
        w blake3 := (SELECT id FROM series_sources WHERE name='one');
        ancestry blake3 := (SELECT id FROM series_sources WHERE name='two');
        before_rows text; before_locks bigint;
BEGIN
  SELECT md5(coalesce(string_agg(c::text,E'\n' ORDER BY c.claim),'')) INTO before_rows FROM consensus c
    WHERE c.claim IN (SELECT id FROM series_claims);
  SELECT count(*) INTO before_locks FROM pg_locks WHERE pid=pg_backend_pid() AND locktype='advisory';
  INSERT INTO stage.window_delta(claim,witness,lineage,games,score,trust,wins)
    VALUES(a,w,NULL,3,0,0.85,1.5),(a,w,ancestry,1,0,0.4,1);
  IF laplace_accumulate_series('stage.window_totals','stage.window_delta')<>2 THEN
    RAISE EXCEPTION 'private observations did not admit each dependence scope';
  END IF;
  TRUNCATE stage.window_delta;
  INSERT INTO stage.window_delta(claim,witness,lineage,games,score,trust,wins) VALUES(a,w,NULL,4,0,0.85,2);
  PERFORM laplace_accumulate_series('stage.window_totals','stage.window_delta');
  IF (SELECT count(*) FROM stage.window_totals)<>2
     OR NOT EXISTS(SELECT FROM stage.window_totals WHERE lineage IS NULL AND games=7 AND wins=3.5 AND score=0.5)
     OR NOT EXISTS(SELECT FROM stage.window_totals WHERE lineage IS NOT NULL AND games=1 AND wins=1 AND score=1)
     OR before_rows IS DISTINCT FROM (SELECT md5(coalesce(string_agg(c::text,E'\n' ORDER BY c.claim),'')) FROM consensus c
                                      WHERE c.claim IN (SELECT id FROM series_claims))
     OR before_locks<>(SELECT count(*) FROM pg_locks WHERE pid=pg_backend_pid() AND locktype='advisory') THEN
    RAISE EXCEPTION 'private windows changed carried totals, public standings or consensus locks';
  END IF;
  BEGIN
    PERFORM laplace_accumulate_series('public.consensus','stage.window_delta');
    RAISE EXCEPTION 'private accumulator accepted public state';
  EXCEPTION WHEN invalid_parameter_value THEN NULL; END;
  BEGIN
    PERFORM laplace_accumulate_series('stage.window_totals','stage.window_totals');
    RAISE EXCEPTION 'private accumulator accepted its own output as input';
  EXCEPTION WHEN invalid_parameter_value THEN NULL; END;
END $$;
ROLLBACK TO private_observation_windows;
SAVEPOINT direct_partitioned_pending;
DO $$
DECLARE c_part blake3 := pg_temp.series_node(ARRAY[laplace_id('lpcheckxdog'), laplace_id('lpcheckxthree')], 'claim');
        w_part blake3 := pg_temp.series_node(ARRAY[laplace_id('lpcheckxsource'), laplace_id('lpcheckxthree')]);
        prov blake3 := laplace_id('lpcheckxtwo');
        b_idx int := get_byte(decode(c_part::text, 'hex'), 0) >> 4;
        b_mask int := 1 << b_idx;
        i int; hx text; lo text; hi text;
        old_att tid; old_standing tid;
        pub record; expected record; got record;
BEGIN
  PERFORM laplace_ensure_stage();
  CREATE TABLE stage.lp_pending_9999991 (
    LIKE stage.attestation INCLUDING DEFAULTS,
    wins double precision NOT NULL,
    claim_tier smallint,
    CHECK(games>0 AND games<=9007199254740992 AND wins>=0 AND wins<=games)
  ) PARTITION BY RANGE (claim);
  FOR i IN 0..15 LOOP
    hx := to_hex(i);
    lo := CASE WHEN i=0 THEN 'MINVALUE' ELSE quote_literal(hx||repeat('0',31)) END;
    hi := CASE WHEN i=15 THEN 'MAXVALUE' ELSE quote_literal(to_hex(i+1)||repeat('0',31)) END;
    EXECUTE format('CREATE UNLOGGED TABLE stage.lp_pending_9999991_%s PARTITION OF stage.lp_pending_9999991 FOR VALUES FROM (%s) TO (%s) WITH (autovacuum_enabled=false)', hx, lo, hi);
  END LOOP;
  PERFORM laplace_stage_own(9999991::bigint, ARRAY['stage.lp_pending_9999991'::regclass]);
  INSERT INTO attestation(claim,witness,lineage,games,tokens,score,"position",trust)
    VALUES (w_part, w_part, NULL, 0, 0, 0, NULL, 0.85);
  INSERT INTO stage.lp_pending_9999991(claim,witness,lineage,games,tokens,score,trust,wins)
    VALUES (c_part, prov, NULL, 3, 3, 0.5, 0.85, 1.5),
           (c_part, prov, NULL, 4, 4, 0.5, 0.85, 2.0);
  SELECT * INTO pub FROM laplace_stage_publish_attestations('stage.lp_pending_9999991','stage.lp_pending_9999991',ARRAY[w_part],b_mask,w_part);
  IF pub.admitted <> 1 OR pub.consensus_rows <> 1 THEN
    RAISE EXCEPTION 'partitioned direct pending publish mismatch: admitted=%, consensus=%', pub.admitted, pub.consensus_rows;
  END IF;
  IF NOT EXISTS (SELECT FROM attestation WHERE claim = c_part AND witness = w_part AND lineage IS NULL AND games = 7 AND tokens = 7 AND score = 0.5) THEN
    RAISE EXCEPTION 'partitioned direct pending did not fold duplicate rows or apply witness override';
  END IF;
  SELECT rating, deviation, volatility, matches INTO got FROM consensus WHERE claim = c_part;
  SELECT rating, deviation, volatility, matches INTO expected FROM laplace_series(ARRAY[w_part], ARRAY[7::bigint], ARRAY[0.5::float8], ARRAY[0.85::float8]);
  IF (got.rating, got.deviation, got.volatility, got.matches) IS DISTINCT FROM
     (expected.rating, expected.deviation, expected.volatility, expected.matches) THEN
    RAISE EXCEPTION 'partitioned direct pending consensus differs from Native standing';
  END IF;
  SELECT ctid INTO STRICT old_att FROM attestation WHERE claim=c_part AND witness=w_part;
  SELECT ctid INTO STRICT old_standing FROM consensus WHERE claim=c_part;
  UPDATE stage.lp_pending_9999991 SET claim_tier=(SELECT tier FROM physicality WHERE entity=c_part);
  BEGIN
    UPDATE stage.lp_pending_9999991 SET claim_tier=256;
    PERFORM laplace_stage_publish_attestations('stage.lp_pending_9999991','stage.lp_pending_9999991',NULL,b_mask,w_part);
    RAISE EXCEPTION 'invalid claim tier accepted';
  EXCEPTION WHEN invalid_parameter_value THEN NULL; END;
  SELECT * INTO pub FROM laplace_stage_publish_attestations('stage.lp_pending_9999991','stage.lp_pending_9999991',NULL,b_mask,w_part);
  IF pub.admitted <> 0 OR pub.consensus_rows <> 1
     OR NOT EXISTS (SELECT FROM attestation WHERE claim=c_part AND witness=w_part AND ctid=old_att)
     OR NOT EXISTS (SELECT FROM consensus WHERE claim=c_part AND ctid=old_standing) THEN
    RAISE EXCEPTION 'identical replay rewrote evidence or changed publication counts';
  END IF;
  UPDATE stage.lp_pending_9999991 SET tokens=tokens+1 WHERE games=3;
  PERFORM laplace_stage_publish_attestations('stage.lp_pending_9999991','stage.lp_pending_9999991',NULL,b_mask,w_part);
  IF NOT EXISTS (SELECT FROM attestation WHERE claim=c_part AND witness=w_part AND tokens=8)
     OR NOT EXISTS (SELECT FROM consensus WHERE claim=c_part AND ctid=old_standing) THEN
    RAISE EXCEPTION 'token correction must update the observation alone';
  END IF;
  UPDATE stage.lp_pending_9999991 SET wins=games, score=1;
  PERFORM laplace_stage_publish_attestations('stage.lp_pending_9999991','stage.lp_pending_9999991',NULL,b_mask,w_part);
  IF NOT EXISTS (SELECT FROM attestation WHERE claim=c_part AND witness=w_part AND score=1)
     OR NOT EXISTS (SELECT FROM consensus WHERE claim=c_part AND rating>expected.rating) THEN
    RAISE EXCEPTION 'score correction must change both evidence and standing';
  END IF;
END $$;
ROLLBACK TO direct_partitioned_pending;
DO $$
DECLARE c_lo blake3; c_hi blake3; cand blake3; b_idx int; b_mask int;
        w_part blake3 := pg_temp.series_node(ARRAY[laplace_id('lpcheckxsource'), laplace_id('lpcheckxtwo')]);
        prov blake3 := laplace_id('lpcheckxone');
        i int; hx text; lo text; hi text; byte0 int;
        pub1 record; pub2 record; expected record; got record; leaf regclass;
BEGIN
  FOR i IN 1..2000 LOOP
    cand := laplace_compose(ARRAY[laplace_id('lpcheckxdog'),pg_temp.leaf(90000 + i)]);
    byte0 := get_byte(decode(cand::text, 'hex'), 0);
    IF c_lo IS NULL AND (byte0 & 15) < 8 THEN
      c_lo := pg_temp.series_node(ARRAY[laplace_id('lpcheckxdog'),pg_temp.leaf(90000 + i)],'claim');
      b_idx := byte0 >> 4;
    ELSIF c_lo IS NOT NULL AND c_hi IS NULL AND (byte0 >> 4) = b_idx AND (byte0 & 15) >= 8 THEN
      c_hi := pg_temp.series_node(ARRAY[laplace_id('lpcheckxdog'),pg_temp.leaf(90000 + i)],'claim');
      EXIT;
    END IF;
  END LOOP;
  IF c_lo IS NULL OR c_hi IS NULL THEN RAISE EXCEPTION 'failed to synthesize same-bucket sub_mask claims'; END IF;
  b_mask := 1 << b_idx;
  PERFORM laplace_ensure_stage();
  CREATE TABLE stage.lp_pending_9999992 (
    LIKE stage.attestation INCLUDING DEFAULTS INCLUDING INDEXES,
    wins double precision NOT NULL,
    CHECK(games>0 AND games<=9007199254740992 AND wins>=0 AND wins<=games)
  ) PARTITION BY RANGE (claim);
  FOR i IN 0..15 LOOP
    hx := to_hex(i);
    lo := CASE WHEN i=0 THEN 'MINVALUE' ELSE quote_literal(hx||repeat('0',31)) END;
    hi := CASE WHEN i=15 THEN 'MAXVALUE' ELSE quote_literal(to_hex(i+1)||repeat('0',31)) END;
    EXECUTE format('CREATE UNLOGGED TABLE stage.lp_pending_9999992_%s PARTITION OF stage.lp_pending_9999992 FOR VALUES FROM (%s) TO (%s) WITH (autovacuum_enabled=false)', hx, lo, hi);
  END LOOP;
  PERFORM laplace_stage_own(9999992::bigint, ARRAY['stage.lp_pending_9999992'::regclass]);
  INSERT INTO attestation(claim,witness,lineage,games,tokens,score,"position",trust)
    VALUES (w_part, w_part, NULL, 0, 0, 0, NULL, 0.85);
  INSERT INTO stage.lp_pending_9999992(claim,witness,lineage,games,tokens,score,trust,wins)
    VALUES (c_lo, prov, NULL, 2, 2, 1.0, 0.85, 2.0),
           (c_lo, prov, NULL, 3, 3, 0.0, 0.85, 0.0),
           (c_hi, prov, NULL, 4, 4, 0.5, 0.85, 2.0);
  SELECT * INTO pub1 FROM laplace_stage_publish_attestations('stage.lp_pending_9999992','stage.lp_pending_9999992',ARRAY[w_part],b_mask,w_part,255);
  IF pub1.admitted <> 1 OR pub1.consensus_rows <> 1
     OR NOT EXISTS (SELECT FROM attestation WHERE claim = c_lo AND witness = w_part AND games = 5 AND tokens = 5)
     OR EXISTS (SELECT FROM attestation WHERE claim = c_hi AND witness = w_part) THEN
    RAISE EXCEPTION 'sub_mask low wave leaked or missed rows: admitted=%, consensus=%', pub1.admitted, pub1.consensus_rows;
  END IF;
  SELECT * INTO pub2 FROM laplace_stage_publish_attestations('stage.lp_pending_9999992','stage.lp_pending_9999992',ARRAY[w_part],b_mask,w_part,65280);
  IF pub2.admitted <> 1 OR pub2.consensus_rows <> 1
     OR NOT EXISTS (SELECT FROM attestation WHERE claim = c_hi AND witness = w_part AND games = 4 AND tokens = 4) THEN
    RAISE EXCEPTION 'sub_mask high wave mismatch: admitted=%, consensus=%', pub2.admitted, pub2.consensus_rows;
  END IF;
  SELECT rating, deviation, volatility, matches INTO got FROM consensus WHERE claim = c_lo;
  SELECT rating, deviation, volatility, matches INTO expected FROM laplace_series(ARRAY[w_part], ARRAY[5::bigint], ARRAY[0.4::float8], ARRAY[0.85::float8]);
  IF (got.rating, got.deviation, got.volatility, got.matches) IS DISTINCT FROM
     (expected.rating, expected.deviation, expected.volatility, expected.matches) THEN
    RAISE EXCEPTION 'sub_mask consensus differs from Native standing';
  END IF;
  BEGIN
    PERFORM * FROM laplace_stage_publish_attestations('stage.lp_pending_9999992','stage.lp_pending_9999992',ARRAY[w_part],b_mask,w_part,-1);
    RAISE EXCEPTION 'negative sub_mask accepted';
  EXCEPTION WHEN invalid_parameter_value THEN NULL; END;
  BEGIN
    PERFORM * FROM laplace_stage_publish_attestations('stage.lp_pending_9999992','stage.lp_pending_9999992',ARRAY[w_part],b_mask,w_part,65536);
    RAISE EXCEPTION 'out-of-range sub_mask accepted';
  EXCEPTION WHEN invalid_parameter_value THEN NULL; END;
  -- Publish disjoint ranges in reverse order. Duplicate observations for
  -- the lower claim must stay together, with the original standing.
  leaf := ('stage.lp_pending_9999992_' || to_hex(b_idx))::regclass;
  BEGIN
    PERFORM * FROM laplace_stage_publish_attestations(leaf,leaf,ARRAY[w_part],b_mask,w_part,c_hi,c_lo);
    RAISE EXCEPTION 'inverted claim range accepted';
  EXCEPTION WHEN invalid_parameter_value THEN NULL; END;
  SELECT * INTO pub2 FROM laplace_stage_publish_attestations(leaf,leaf,ARRAY[w_part],b_mask,w_part,c_hi,NULL::blake3);
  IF (pub2.admitted,pub2.consensus_rows,pub2.staged_rows)
       IS DISTINCT FROM (1::bigint,1::bigint,1::bigint) THEN
    RAISE EXCEPTION 'upper claim range repeated or skipped a claim: %', pub2;
  END IF;
  SELECT * INTO pub1 FROM laplace_stage_publish_attestations(leaf,leaf,ARRAY[w_part],b_mask,w_part,NULL,c_hi);
  IF (pub1.admitted,pub1.consensus_rows,pub1.staged_rows)
       IS DISTINCT FROM (1::bigint,1::bigint,2::bigint) THEN
    RAISE EXCEPTION 'lower claim range split a series: %', pub1;
  END IF;
  IF NOT EXISTS (SELECT FROM attestation WHERE claim=c_lo AND witness=w_part AND games=5 AND tokens=5 AND score=0.4)
     OR NOT EXISTS (SELECT FROM attestation WHERE claim=c_hi AND witness=w_part AND games=4 AND tokens=4 AND score=0.5)
     OR NOT EXISTS (SELECT FROM consensus WHERE claim=c_lo AND
        (rating,deviation,volatility,matches) IS NOT DISTINCT FROM
        (expected.rating,expected.deviation,expected.volatility,expected.matches)) THEN
    RAISE EXCEPTION 'range replay changed testimony or standing';
  END IF;
END $$;
ROLLBACK TO direct_partitioned_pending;
DO $$
DECLARE a blake3 := (SELECT id FROM series_claims WHERE name = 'a');
        b blake3 := (SELECT id FROM series_claims WHERE name = 'b');
        snapshot record; expected record; before_rows text; after_rows text;
        before_locks bigint; after_locks bigint;
BEGIN
  SELECT md5(coalesce(string_agg(c::text, E'\n' ORDER BY c.claim), '')) INTO before_rows FROM consensus c
    WHERE c.claim IN (SELECT id FROM series_claims);
  SELECT count(*) INTO before_locks FROM pg_locks WHERE pid = pg_backend_pid() AND locktype = 'advisory';
  SELECT * INTO snapshot FROM laplace_series_snapshot('stage.attestation_test', ARRAY[a, a]);
  SELECT s.* INTO expected FROM stage.attestation_test p,
    LATERAL laplace_series(ARRAY[p.witness], ARRAY[p.games], ARRAY[p.score], ARRAY[p.trust]) s;
  IF (snapshot.rating, snapshot.deviation, snapshot.volatility, snapshot.matches) IS DISTINCT FROM
     (expected.rating, expected.deviation, expected.volatility, expected.matches) THEN
    RAISE EXCEPTION 'private snapshot differs from Native standing';
  END IF;
  SELECT md5(coalesce(string_agg(c::text, E'\n' ORDER BY c.claim), '')) INTO after_rows FROM consensus c
    WHERE c.claim IN (SELECT id FROM series_claims);
  SELECT count(*) INTO after_locks FROM pg_locks WHERE pid = pg_backend_pid() AND locktype = 'advisory';
  IF before_rows <> after_rows OR before_locks <> after_locks THEN
    RAISE EXCEPTION 'private snapshot changed public state or acquired a consensus lock';
  END IF;
  IF (SELECT count(*) FROM laplace_series_snapshot('stage.attestation_test', ARRAY[a, a])) <> 1
     OR EXISTS (SELECT FROM laplace_series_snapshot('stage.attestation_test', ARRAY[]::blake3[])) THEN
    RAISE EXCEPTION 'snapshot duplicate/empty selection changed';
  END IF;
  SELECT * INTO snapshot FROM laplace_series_snapshot('stage.attestation_test', ARRAY[b]);
  IF snapshot.claim IS DISTINCT FROM b OR snapshot.rating IS NOT NULL OR snapshot.matches IS NOT NULL THEN
    RAISE EXCEPTION 'snapshot did not preserve an evidence-free removal candidate';
  END IF;
  BEGIN
    PERFORM laplace_series_snapshot('public.consensus');
    RAISE EXCEPTION 'snapshot accepted a public pending table';
  EXCEPTION WHEN invalid_parameter_value THEN NULL; END;
  BEGIN
    PERFORM laplace_series_snapshot('stage.attestation_test', ARRAY[laplace_id('lpcheckxdog')]);
    RAISE EXCEPTION 'snapshot accepted a non-claim';
  EXCEPTION WHEN invalid_parameter_value THEN NULL; END;
END $$;
-- The stage-resident batch and the array adapter must share one Native
-- calculation, including duplicate selections and evidence-free removals.
CREATE UNLOGGED TABLE stage.attestation_selected (claim blake3);
INSERT INTO stage.attestation_selected SELECT id FROM series_claims;
INSERT INTO stage.attestation_selected SELECT id FROM series_claims WHERE name='a';
CREATE TEMP TABLE series_selected AS TABLE stage.attestation_selected;
DO $$
DECLARE wanted blake3[] := ARRAY(SELECT claim FROM stage.attestation_selected);
BEGIN
  IF EXISTS (
    (SELECT * FROM laplace_stage_snapshot('stage.attestation_test','stage.attestation_selected')
     EXCEPT ALL SELECT * FROM laplace_series_snapshot('stage.attestation_test',wanted))
    UNION ALL
    (SELECT * FROM laplace_series_snapshot('stage.attestation_test',wanted)
     EXCEPT ALL SELECT * FROM laplace_stage_snapshot('stage.attestation_test','series_selected'))
  ) THEN RAISE EXCEPTION 'stage and array selections disagree'; END IF;
  IF laplace_attest_stage('stage.attestation_test','stage.attestation_selected') <> 1
     OR laplace_attest_stage('stage.attestation_test','series_selected') <> 1 THEN
    RAISE EXCEPTION 'stage publication lost cumulative replay or selection deduplication';
  END IF;
  BEGIN
    PERFORM laplace_stage_snapshot('stage.attestation_test','public.consensus');
    RAISE EXCEPTION 'public changed-claim table accepted';
  EXCEPTION WHEN invalid_parameter_value THEN NULL; END;
END $$;
DO $$
DECLARE a blake3 := (SELECT id FROM series_claims WHERE name = 'a'); first consensus%ROWTYPE; expected record; result record;
BEGIN
  IF laplace_attest_series('stage.attestation_test') <> 1 THEN RAISE EXCEPTION 'first claim not merged'; END IF;
  SELECT * INTO first FROM consensus WHERE claim = a;
  SELECT s.* INTO expected FROM stage.attestation_test p,
    LATERAL laplace_series(ARRAY[p.witness], ARRAY[p.games], ARRAY[p.score], ARRAY[p.trust]) s;
  IF (first.rating, first.deviation, first.volatility, first.matches) IS DISTINCT FROM
     (expected.rating, expected.deviation, expected.volatility, expected.matches)
     OR first.rating <= 1500 OR first.deviation >= 350 OR first.matches <> 1000 THEN
    RAISE EXCEPTION 'set merge differs from the Native standing';
  END IF;
  PERFORM laplace_attest_series('stage.attestation_test');
  SELECT * INTO result FROM consensus WHERE claim = a;
  IF result IS DISTINCT FROM first THEN RAISE EXCEPTION 'replay changed the standing'; END IF;
  SELECT * INTO expected FROM laplace_series(ARRAY[a], ARRAY[3000000000::bigint], ARRAY[1.0::float8], ARRAY[0.85::float8]);
  IF expected.matches <> 3000000000 OR expected.witnesses <> 1 THEN RAISE EXCEPTION 'bigint games truncated'; END IF;
END $$;
CREATE TEMP TABLE series_single AS SELECT * FROM consensus WHERE claim = (SELECT id FROM series_claims WHERE name = 'a');
-- A second claim exercises changed-window isolation during subsequent updates.
INSERT INTO stage.attestation_test SELECT c.id, w.id, NULL, 3, 1, 0.85
  FROM series_claims c, series_sources w WHERE c.name = 'b' AND w.name = 'one';
SELECT laplace_attest_series('stage.attestation_test', ARRAY[(SELECT id FROM series_claims WHERE name = 'b')]) = 1;
CREATE TEMP TABLE series_untouched AS SELECT * FROM consensus WHERE claim = (SELECT id FROM series_claims WHERE name = 'b');
SAVEPOINT native_claim_set_reader;
DO $$
DECLARE floor_claim blake3; root blake3; dog blake3:=laplace_id('lpcheckxdog');
        floor_id blake3:=pg_temp.leaf(1); first_id blake3;
BEGIN
  floor_claim:=pg_temp.series_node(ARRAY[floor_id,laplace_id('lpcheckxis'),laplace_id('lpcheckxnoun')],'claim');
  root:=pg_temp.series_node(ARRAY[floor_claim,laplace_id('lpcheckxthree')],'record',ARRAY[2147483648,0]::bigint[]);
  INSERT INTO attestation(claim,witness,lineage,games,tokens,score,"position",trust)
    VALUES(root,root,NULL,0,0,0,NULL,0.85);
  INSERT INTO stage.attestation_test VALUES(floor_claim,root,NULL,1,1,0.85);
  PERFORM laplace_attest_series('stage.attestation_test',ARRAY[floor_claim]);
  IF EXISTS(SELECT FROM entity WHERE id=floor_id)
     OR (SELECT count(*) FROM laplace_claims_each(ARRAY[floor_id],NULL,'{}','{}'))<>1
     OR (SELECT count(*) FROM laplace_claims(ARRAY[floor_id],NULL,'{}','{}'))<>1 THEN
    RAISE EXCEPTION 'Native claim reader lost the virtual floor or materialized it';
  END IF;
  IF (SELECT count(*) FROM laplace_claims_each(ARRAY[dog,dog],NULL,'{}','{}'))<>4
     OR (SELECT count(DISTINCT i) FROM laplace_claims_each(ARRAY[dog,dog],NULL,'{}','{}'))<>2
     OR (SELECT count(*) FROM laplace_claims_each(ARRAY[dog],1,'{}','{}'))<>1
     OR EXISTS(SELECT FROM laplace_claims_each(ARRAY[dog],0,'{}','{}'))
     OR EXISTS(SELECT FROM laplace_claims_each(NULL,NULL,'{}','{}'))
     OR EXISTS(SELECT FROM laplace_claims_each(ARRAY[dog],NULL,'{}',ARRAY[laplace_id('lpcheckxis')])) THEN
    RAISE EXCEPTION 'Native occurrence, caller fan, NULL or refusal contract changed';
  END IF;
  SELECT entity INTO first_id FROM laplace_claims(ARRAY[dog],NULL,'{}','{}') ORDER BY entity LIMIT 1;
  IF first_id IS DISTINCT FROM (SELECT entity FROM laplace_claims(ARRAY[dog],1,'{}','{}')) THEN
    RAISE EXCEPTION 'bounded Native claim selection changed its declared ID order';
  END IF;
END $$;
ROLLBACK TO native_claim_set_reader;
RELEASE native_claim_set_reader;
INSERT INTO stage.attestation_test SELECT c.id, w.id, NULL, 1000, 1, 0.85
  FROM series_claims c, series_sources w WHERE c.name = 'a' AND w.name = 'two';
DO $$
DECLARE a blake3 := (SELECT id FROM series_claims WHERE name = 'a'); result consensus%ROWTYPE;
BEGIN
  PERFORM laplace_attest_series('stage.attestation_test', ARRAY[a]);
  SELECT * INTO result FROM consensus WHERE claim = a;
  IF result.rating <= 1832.828 OR result.deviation >= (SELECT deviation FROM series_single) OR result.matches <> 2000 THEN
    RAISE EXCEPTION 'independent agreement did not exceed one source''s limiting rating and reduce uncertainty';
  END IF;
  IF EXISTS ((SELECT * FROM consensus WHERE claim = (SELECT claim FROM series_untouched)) EXCEPT SELECT * FROM series_untouched) THEN
    RAISE EXCEPTION 'changed window updated a different claim';
  END IF;
END $$;
CREATE TEMP TABLE series_independent AS SELECT * FROM consensus WHERE claim = (SELECT id FROM series_claims WHERE name = 'a');
-- A derived source shares root one: 1000+1000 games at that root, not another
-- independent vote. The canonical Native fold must give exactly the same bits.
INSERT INTO stage.attestation_test SELECT c.id, w.id, root.id, 1000, 1, 0.85
  FROM series_claims c, series_sources w, series_sources root WHERE c.name = 'a' AND w.name = 'three' AND root.name = 'one';
DO $$
DECLARE a blake3 := (SELECT id FROM series_claims WHERE name = 'a'); one blake3 := (SELECT id FROM series_sources WHERE name = 'one');
        two blake3 := (SELECT id FROM series_sources WHERE name = 'two'); result consensus%ROWTYPE; expected record;
BEGIN
  PERFORM laplace_attest_series('stage.attestation_test', ARRAY[a]);
  SELECT * INTO result FROM consensus WHERE claim = a;
  SELECT * INTO expected FROM laplace_series(ARRAY[one,two], ARRAY[2000,1000]::bigint[], ARRAY[1,1]::float8[], ARRAY[0.85,0.85]::float8[]);
  IF (result.rating, result.deviation, result.volatility, result.matches) IS DISTINCT FROM
     (expected.rating, expected.deviation, expected.volatility, expected.matches) OR expected.witnesses <> 2 THEN
    RAISE EXCEPTION 'dependent witnesses were not folded before the solve';
  END IF;
END $$;
CREATE TEMP TABLE series_folded AS SELECT * FROM consensus WHERE claim = (SELECT id FROM series_claims WHERE name = 'a');
-- Reverse physical staging order, then replay: every standing bit is identical.
CREATE TEMP TABLE series_reordered AS SELECT * FROM stage.attestation_test ORDER BY witness DESC;
TRUNCATE stage.attestation_test;
INSERT INTO stage.attestation_test SELECT * FROM series_reordered;
DO $$
BEGIN
  PERFORM laplace_attest_series('stage.attestation_test', ARRAY[(SELECT id FROM series_claims WHERE name = 'a')]);
  IF EXISTS ((SELECT * FROM consensus WHERE claim = (SELECT claim FROM series_folded)) EXCEPT SELECT * FROM series_folded) THEN
    RAISE EXCEPTION 'staging order changed the standing';
  END IF;
END $$;
-- Publish the real sources' registrations and attestations, as the loader records them:
-- each source registers once on (w, w) with its lineage/trust, and each normal claim row
-- inherits that metadata (lineage=NULL, trust=NULL). Pending rows overlay that same evidence
-- and must not double its games.
INSERT INTO attestation(claim,witness,lineage,games,tokens,score,"position",trust)
  SELECT w.id, w.id, CASE WHEN w.name = 'three' THEN (SELECT id FROM series_sources WHERE name = 'one') END,
         0, 0, 0, NULL, 0.85
  FROM series_sources w;
INSERT INTO attestation(claim,witness,lineage,games,tokens,score,"position",trust)
  SELECT c.id, w.id, NULL,
         CASE c.name WHEN 'a' THEN 1000 ELSE 3 END, CASE c.name WHEN 'a' THEN 1000 ELSE 3 END, 1, NULL, NULL
  FROM series_claims c, series_sources w;
DO $$
DECLARE a blake3 := (SELECT id FROM series_claims WHERE name = 'a'); result consensus%ROWTYPE;
BEGIN
  IF (SELECT count(*) FROM laplace_attested(ARRAY[a]) WHERE witness AND games = 1000 AND score = 1000) <> 3 THEN
    RAISE EXCEPTION 'real containment did not recover all three source series';
  END IF;
  PERFORM laplace_attest_series('stage.attestation_test', ARRAY[a]);
  SELECT * INTO result FROM consensus WHERE claim = a;
  IF result IS DISTINCT FROM (SELECT s FROM series_folded s) THEN RAISE EXCEPTION 'pending and recorded evidence counted twice'; END IF;
  DELETE FROM stage.attestation_test;
  PERFORM laplace_attest_series('stage.attestation_test', ARRAY[a]);
  SELECT * INTO result FROM consensus WHERE claim = a;
  IF result IS DISTINCT FROM (SELECT s FROM series_folded s) THEN RAISE EXCEPTION 'containment handoff changed the standing'; END IF;
END $$;
-- Royalties use the standing solver's actual profile curvature. Source
-- counts and records remain testimony even when reliability supplies no information.
SAVEPOINT fisher_attribution;
DO $$
DECLARE a blake3 := (SELECT id FROM series_claims WHERE name='a');
        b blake3 := (SELECT id FROM series_claims WHERE name='b');
        one_root blake3 := (SELECT id FROM series_sources WHERE name='one');
        two_root blake3 := (SELECT id FROM series_sources WHERE name='two');
        three_root blake3 := (SELECT id FROM series_sources WHERE name='three');
        standing record; actual double precision; expected double precision; shares jsonb;
BEGIN
  SELECT * INTO standing FROM laplace_series(ARRAY[one_root,two_root,one_root],
    ARRAY[1000,1000,1000]::bigint[],ARRAY[1,1,1]::float8[],ARRAY[0.85,0.85,0.85]::float8[]);
  expected := (173.7178/standing.deviation)^2-1/((350/173.7178)^2+standing.volatility^2);
  SELECT sum(fisher_weight) INTO actual FROM laplace_source_attribution(ARRAY[a]);
  IF abs(actual-expected)>1e-10 OR actual<=0 THEN
    RAISE EXCEPTION 'attribution and standing posterior precision differ: % vs %',actual,expected;
  END IF;
  IF (SELECT sum(share_bp) FROM laplace_source_attribution(ARRAY[a,b,a]))<>10000
     OR EXISTS(SELECT FROM laplace_source_attribution(ARRAY[a,b]) WHERE claims_touched<>2 OR games<>1003)
     OR EXISTS((SELECT * FROM laplace_source_attribution(ARRAY[b,a,a]) EXCEPT ALL SELECT * FROM laplace_source_attribution(ARRAY[a,b]))
       UNION ALL (SELECT * FROM laplace_source_attribution(ARRAY[a,b]) EXCEPT ALL SELECT * FROM laplace_source_attribution(ARRAY[b,a,a])))
     OR (SELECT share_bp FROM laplace_source_attribution(ARRAY[a]) WHERE source_id=two_root)
       < 1.8*(SELECT share_bp FROM laplace_source_attribution(ARRAY[a]) WHERE source_id=one_root) THEN
    RAISE EXCEPTION 'shared lineage inflated precision, duplicated claims, or changed exact settlement';
  END IF;
  SELECT * INTO standing FROM laplace_series(ARRAY[two_root],ARRAY[1000]::bigint[],ARRAY[1]::float8[],ARRAY[0.85]::float8[]);
  IF NOT EXISTS(SELECT FROM laplace_source_standings(ARRAY[a,a],ARRAY[two_root])
      WHERE claim=a AND float8send(rating)=float8send(standing.rating)
        AND float8send(deviation)=float8send(standing.deviation)
        AND float8send(volatility)=float8send(standing.volatility) AND matches=1000)
     OR (SELECT count(*) FROM laplace_source_standings(ARRAY[a,a],ARRAY[two_root]))<>1
     OR EXISTS(SELECT FROM laplace_source_standings(ARRAY[a],ARRAY[laplace_id('absent scope')])) THEN
    RAISE EXCEPTION 'typed source standings changed Native solving, missing scope or claim-set membership';
  END IF;
  expected := (173.7178/standing.deviation)^2-1/((350/173.7178)^2+standing.volatility^2);
  IF (SELECT count(*) FROM laplace_source_attribution(ARRAY[a],ARRAY[two_root,two_root])
        WHERE source_id=two_root AND share_bp=10000 AND abs(fisher_weight-expected)<1e-10)<>1
     OR EXISTS(SELECT FROM laplace_source_attribution(ARRAY[a],ARRAY[laplace_id('absent scope')]))
     OR EXISTS(SELECT FROM laplace_source_attribution(ARRAY[]::blake3[])) THEN
    RAISE EXCEPTION 'source scope was applied after solving, or empty/missing selection acquired evidence';
  END IF;
  SELECT jsonb_agg(to_jsonb(r) ORDER BY source_id) INTO shares FROM laplace_source_attribution(ARRAY[a]) r;
  UPDATE attestation SET trust=-0.85 WHERE claim=witness AND witness IN (SELECT id FROM series_sources);
  IF (SELECT jsonb_agg(to_jsonb(r) ORDER BY source_id) FROM laplace_source_attribution(ARRAY[a]) r) IS DISTINCT FROM shares THEN
    RAISE EXCEPTION 'signed trust lost attribution or changed symmetric information';
  END IF;
  UPDATE attestation SET trust=0 WHERE claim=witness AND witness IN (SELECT id FROM series_sources);
  IF (SELECT count(*) FROM laplace_source_attribution(ARRAY[a]) WHERE share_bp=0 AND fisher_weight=0 AND games=1000)<>3
     OR (SELECT count(*) FROM laplace_attribution(ARRAY[a]) WHERE share_bp=0 AND games=1000)<>3 THEN
    RAISE EXCEPTION 'uninformative sources lost testimony or acquired royalties';
  END IF;
  UPDATE attestation SET lineage=CASE WHEN witness=one_root THEN two_root ELSE one_root END
    WHERE claim=witness AND witness IN (one_root,two_root);
  BEGIN
    PERFORM laplace_source_attribution(ARRAY[a]);
    RAISE EXCEPTION 'attribution accepted cyclic lineage';
  EXCEPTION WHEN null_value_not_allowed THEN NULL; END;
END $$;
ROLLBACK TO fisher_attribution;
RELEASE fisher_attribution;
-- Two-hop lineage, then a cycle: transitive copies fold; cycles fail atomically.
UPDATE attestation SET lineage = (SELECT id FROM series_sources WHERE name = 'one') WHERE claim = witness AND witness = (SELECT id FROM series_sources WHERE name = 'two');
UPDATE attestation SET lineage = (SELECT id FROM series_sources WHERE name = 'two') WHERE claim = witness AND witness = (SELECT id FROM series_sources WHERE name = 'three');
DO $$
DECLARE a blake3 := (SELECT id FROM series_claims WHERE name = 'a'); result consensus%ROWTYPE; expected record; before_cycle consensus%ROWTYPE;
BEGIN
  PERFORM laplace_attest_series('stage.attestation_test', ARRAY[a]);
  SELECT * INTO result FROM consensus WHERE claim = a;
  SELECT * INTO expected FROM laplace_series(ARRAY[(SELECT id FROM series_sources WHERE name = 'one')], ARRAY[3000]::bigint[], ARRAY[1]::float8[], ARRAY[0.85]::float8[]);
  IF (result.rating, result.deviation, result.volatility, result.matches) IS DISTINCT FROM
     (expected.rating, expected.deviation, expected.volatility, expected.matches) THEN RAISE EXCEPTION 'transitive lineage did not fold'; END IF;
  before_cycle := result;
  BEGIN
    UPDATE attestation SET lineage = (SELECT id FROM series_sources WHERE name = 'three') WHERE claim = witness AND witness = (SELECT id FROM series_sources WHERE name = 'one');
    PERFORM laplace_attest_series('stage.attestation_test', ARRAY[a]);
    RAISE EXCEPTION 'cyclic lineage was accepted';
  EXCEPTION WHEN null_value_not_allowed THEN NULL;
  END;
  SELECT * INTO result FROM consensus WHERE claim = a;
  IF result IS DISTINCT FROM before_cycle THEN RAISE EXCEPTION 'cyclic lineage partially updated consensus'; END IF;
  UPDATE attestation SET trust = -0.85 WHERE claim = witness AND witness IN (SELECT id FROM series_sources);
  PERFORM laplace_attest_series('stage.attestation_test', ARRAY[a]);
  SELECT * INTO result FROM consensus WHERE claim = a;
  IF abs(result.rating + before_cycle.rating - 3000) > 1e-8 OR abs(result.deviation - before_cycle.deviation) > 1e-8 THEN
    RAISE EXCEPTION 'signed trust did not reverse the outcome symmetrically';
  END IF;
  DELETE FROM attestation WHERE witness IN (SELECT id FROM series_sources);
  PERFORM laplace_attest_series('stage.attestation_test', ARRAY[a]);
  IF EXISTS (SELECT FROM consensus WHERE claim = a) THEN RAISE EXCEPTION 'standing survived removal of every witness'; END IF;
END $$;
DO $$
DECLARE id blake3 := (SELECT id FROM series_claims WHERE name = 'a');
BEGIN
  BEGIN
    PERFORM laplace_series(ARRAY[id], ARRAY[1,2]::bigint[], ARRAY[1]::float8[], ARRAY[0.85]::float8[]);
    RAISE EXCEPTION 'mismatched arrays accepted';
  EXCEPTION WHEN array_subscript_error THEN NULL; END;
  BEGIN
    PERFORM laplace_series(ARRAY[id], ARRAY[1]::bigint[], ARRAY['NaN'::float8], ARRAY[0.85]::float8[]);
    RAISE EXCEPTION 'NaN score accepted';
  EXCEPTION WHEN invalid_parameter_value THEN NULL; END;
  BEGIN
    PERFORM laplace_attest_series('series_folded');
    RAISE EXCEPTION 'non-stage table accepted';
  EXCEPTION WHEN invalid_parameter_value THEN NULL; END;
  INSERT INTO stage.attestation_test VALUES (laplace_id('lpcheckxdog'), id, NULL, 1, 1, 0.85);
  BEGIN
    PERFORM laplace_attest_series('stage.attestation_test');
    RAISE EXCEPTION 'content admitted to consensus as a claim';
  EXCEPTION WHEN invalid_parameter_value THEN NULL; END;
END $$;
-- Registered sources remain witnesses inside another trunk. Global tier
-- metadata, duplicate inputs and deep packaging must not hide containment.
DO $$
DECLARE a blake3 := (SELECT id FROM series_claims WHERE name = 'a');
        inner_source blake3 := (SELECT id FROM series_sources WHERE name = 'one');
        outer_source blake3; deep_source blake3; found integer;
BEGIN
  INSERT INTO attestation(claim,witness,lineage,games,tokens,score,"position",trust) VALUES (inner_source,inner_source,NULL,0,0,0,NULL,0.85);
  outer_source := pg_temp.series_node(ARRAY[laplace_id('lpcheckxthree'),inner_source], 'file', ARRAY[4294967296,0]::bigint[]);
  INSERT INTO attestation(claim,witness,lineage,games,tokens,score,"position",trust) VALUES (outer_source,outer_source,NULL,0,0,0,NULL,0.85);
  UPDATE physicality SET tier=1 WHERE entity=outer_source;
  SELECT count(*) INTO found FROM laplace_attested(ARRAY[a,a])
    WHERE witness AND trunk IN (inner_source,outer_source) AND games=1000 AND score=1000;
  IF found<>2 THEN RAISE EXCEPTION 'nested witness, duplicate input or global tier lost provenance'; END IF;
  deep_source := outer_source;
  FOR i IN 1..70 LOOP
    deep_source := pg_temp.series_node(ARRAY[laplace_id('lpcheckxone'),deep_source], 'file', ARRAY[4294967296,0]::bigint[]);
  END LOOP;
  INSERT INTO attestation(claim,witness,lineage,games,tokens,score,"position",trust) VALUES (deep_source,deep_source,NULL,0,0,0,NULL,0.85);
  SELECT count(*) INTO found FROM laplace_attested(ARRAY[a])
    WHERE witness AND trunk IN (inner_source,outer_source,deep_source) AND games=1000 AND score=1000;
  IF found<>3 THEN RAISE EXCEPTION 'deep containment truncated a registered witness'; END IF;
  SELECT count(*) INTO found FROM laplace_contained_series(ARRAY[inner_source,outer_source,deep_source])
    WHERE claim=a AND games=1000 AND score=1000;
  IF found<>3 THEN RAISE EXCEPTION 'downward traversal lost nested roots or relied on global tier'; END IF;
  SELECT count(*) INTO found FROM laplace_contained_series(ARRAY[inner_source,outer_source,deep_source],ARRAY[a])
    WHERE games=1000 AND score=1000;
  IF found<>3 THEN RAISE EXCEPTION 'selected series lost nested registered witnesses'; END IF;
  IF EXISTS(SELECT FROM laplace_contained_series(ARRAY[deep_source],ARRAY[laplace_id('lpcheckxdog')])) THEN
    RAISE EXCEPTION 'reverse selection admitted ordinary content as a claim';
  END IF;
  SELECT count(*) INTO found FROM laplace_attested(ARRAY[a],true) evidence
    JOIN physicality p ON p.entity=evidence.trunk
    WHERE NOT evidence.witness AND evidence.games=1000
      AND laplace_path_starts(p.path,laplace_compose(ARRAY[laplace_id('lpcheckxfile'),laplace_id('lpcheckxone')]));
  IF found<>1 THEN RAISE EXCEPTION 'file diagnostic omitted the containing file'; END IF;
END $$;
-- Read the record's stored outcomes before any source-level score fold.
DO $$
DECLARE a blake3 := (SELECT id FROM series_claims WHERE name='a');
        positive blake3; neutral blake3; negative blake3; source_id blake3;
        outcomes smallint[]; counts bigint[];
BEGIN
  positive:=pg_temp.series_node(ARRAY[laplace_id('lpcheckxdog'),a],'record',ARRAY[0,1073741824]::bigint[]);
  neutral:=pg_temp.series_node(ARRAY[laplace_id('lpcheckxis'),a],'record',ARRAY[0,9663676416]::bigint[]);
  negative:=pg_temp.series_node(ARRAY[laplace_id('lpcheckxnoun'),a],'record',ARRAY[0,18253611008]::bigint[]);
  source_id:=pg_temp.series_node(ARRAY[laplace_id('lpcheckxone'),positive,positive,neutral,negative],
    'file',ARRAY[4294967296,0,0,0]::bigint[]);
  INSERT INTO attestation(claim,witness,lineage,games,tokens,score,"position",trust) VALUES (source_id,source_id,NULL,0,0,0,NULL,0);
  SELECT array_agg(outcome ORDER BY outcome),array_agg(occurrences ORDER BY outcome)
    INTO outcomes,counts FROM laplace_testimony(ARRAY[a,a],ARRAY[source_id]);
  IF outcomes IS DISTINCT FROM ARRAY[0,1,2]::smallint[] OR counts IS DISTINCT FROM ARRAY[1,1,2]::bigint[] THEN
    RAISE EXCEPTION 'Native testimony lost stored outcomes, multiplicity or duplicate-input identity: %, %',outcomes,counts;
  END IF;
  IF EXISTS(SELECT FROM laplace_testimony(ARRAY[a],ARRAY[source_id])
    WHERE source<>source_id OR context NOT IN(positive,neutral,negative) OR ordinal<>1 OR trust<>0
       OR tokens<>occurrences OR dependence_root IS NOT NULL OR calculation) THEN
    RAISE EXCEPTION 'Native testimony changed record context, registration, ordinal or qualifiers';
  END IF;
  IF EXISTS(
    (SELECT claim,source,sum(occurrences)::float8,sum(tokens)::float8,sum(occurrences*score)
     FROM laplace_testimony(ARRAY[a]) GROUP BY claim,source
     EXCEPT ALL SELECT claim,trunk,games,tokens,score FROM laplace_attested(ARRAY[a]) WHERE witness)
    UNION ALL
    (SELECT claim,trunk,games,tokens,score FROM laplace_attested(ARRAY[a]) WHERE witness
     EXCEPT ALL SELECT claim,source,sum(occurrences)::float8,sum(tokens)::float8,sum(occurrences*score)
     FROM laplace_testimony(ARRAY[a]) GROUP BY claim,source)
  ) THEN RAISE EXCEPTION 'Record testimony does not reproduce exact existing source totals'; END IF;
  IF EXISTS(SELECT FROM laplace_testimony('{}'::blake3[])) OR
     EXISTS(SELECT FROM laplace_testimony(ARRAY[a],'{}'::blake3[])) THEN
    RAISE EXCEPTION 'Empty testimony selection returned evidence';
  END IF;
END $$;
-- One corpus may contain curated and calculated testimony. Calculation is a
-- contained registry-class qualifier, not a second witness. Copies of that
-- calculation in another corpus still share its dependence root.
DO $$
DECLARE c blake3; cls blake3 := laplace_text_id('DerivedCalculation');
        calculated blake3; curated blake3; first_source blake3; second_source blake3;
        expected record; actual consensus%ROWTYPE; found integer;
BEGIN
  INSERT INTO entity (id,coord,hilbert) VALUES
    (cls,laplace_coord('DerivedCalculation'),laplace_hilbert('DerivedCalculation'))
    ON CONFLICT DO NOTHING; -- the registry class may already be stored by real sources
  INSERT INTO physicality (entity,tier,path) VALUES
    (cls,laplace_tier('DerivedCalculation'),
     laplace_path(ARRAY(SELECT laplace_cp_id(ascii(ch)) FROM regexp_split_to_table('DerivedCalculation','') ch)))
    ON CONFLICT DO NOTHING;
  c := pg_temp.series_node(ARRAY[laplace_id('lpcheckxsource'),laplace_id('lpcheckxis'),laplace_id('lpcheckxnoun')],'claim');
  calculated := pg_temp.series_node(ARRAY[cls,c,laplace_id('lpcheckxone')],'record',ARRAY[7516192768,1073741824,0]::bigint[]);
  curated := pg_temp.series_node(ARRAY[c,laplace_id('lpcheckxtwo')],'record',ARRAY[1073741824,0]::bigint[]);
  first_source := pg_temp.series_node(ARRAY[laplace_id('lpcheckxsource'),calculated,curated],'file',ARRAY[4294967296,5368709120,5368709120]::bigint[]);
  second_source := pg_temp.series_node(ARRAY[laplace_id('lpcheckxthree'),calculated],'file',ARRAY[4294967296,5368709120]::bigint[]);
  INSERT INTO attestation(claim,witness,lineage,games,tokens,score,"position",trust)
    SELECT w,w,NULL,0,0,0,NULL,0.85 FROM unnest(ARRAY[first_source,second_source]) w;
  SELECT count(*) INTO found FROM laplace_attested_series(ARRAY[c])
    WHERE witness AND dependence_root=cls AND trust=0.70 AND games=1 AND score=1;
  IF found<>2 THEN RAISE EXCEPTION 'contained calculation did not retain its class root and trust'; END IF;
  SELECT count(*) INTO found FROM laplace_testimony(ARRAY[c],ARRAY[first_source,second_source])
    WHERE dependence_root=cls AND calculation AND trust=0.70 AND outcome=2 AND occurrences=1 AND score=1;
  IF found<>2 THEN RAISE EXCEPTION 'Native record testimony lost its declared calculation class'; END IF;
  SELECT count(*) INTO found FROM laplace_contained_series(ARRAY[first_source,second_source])
    WHERE claim=c AND dependence_root=cls AND dependence_trust=0.70 AND games=1 AND score=1;
  IF found<>2 THEN RAISE EXCEPTION 'downward calculation lost its dependence root or trust'; END IF;
  SELECT count(*) INTO found FROM laplace_contained_series(ARRAY[first_source,second_source],ARRAY[c])
    WHERE dependence_root=cls AND dependence_trust=0.70 AND games=1 AND score=1;
  IF found<>2 THEN RAISE EXCEPTION 'selected calculation lost its dependence root or trust'; END IF;
  SELECT count(*) INTO found FROM laplace_attested(ARRAY[c])
    WHERE witness AND trunk=first_source AND games=2 AND score=2 AND trust=0.85;
  IF found<>1 THEN RAISE EXCEPTION 'source provenance created extra calculation witnesses'; END IF;
  SELECT s.* INTO expected FROM laplace_series(ARRAY[first_source,cls,cls],ARRAY[1,1,1]::bigint[],
    ARRAY[1,1,1]::float8[],ARRAY[0.85,0.70,0.70]::float8[]) s;
  -- Publish what containment just proved: one attestation per source and
  -- dependence scope, as the loader records it.
  INSERT INTO attestation(claim,witness,lineage,games,tokens,score,"position",trust)
    SELECT c,trunk,dependence_root,games::bigint,greatest(tokens,games)::bigint,score/games,NULLIF("position",0),trust
    FROM laplace_attested_series(ARRAY[c]) WHERE witness;
  CREATE UNLOGGED TABLE stage.attestation_scope_test (LIKE stage.attestation_test INCLUDING DEFAULTS);
  PERFORM laplace_attest_series('stage.attestation_scope_test',ARRAY[c]);
  SELECT * INTO actual FROM consensus WHERE claim=c;
  IF ROW(float8send(actual.rating),float8send(actual.deviation),float8send(actual.volatility),actual.matches)
     IS DISTINCT FROM ROW(float8send(expected.rating),float8send(expected.deviation),float8send(expected.volatility),expected.matches)
  THEN RAISE EXCEPTION 'stored dependence scopes disagree with Native rooted solving'; END IF;
  INSERT INTO stage.attestation_scope_test VALUES (c,first_source,NULL,1,1,0.85),(c,first_source,cls,1,1,0.70);
  PERFORM laplace_attest_series('stage.attestation_scope_test',ARRAY[c]);
  PERFORM laplace_attest_series('stage.attestation_scope_test',ARRAY[c]);
  SELECT * INTO actual FROM consensus WHERE claim=c;
  IF ROW(float8send(actual.rating),float8send(actual.deviation),float8send(actual.volatility),actual.matches)
     IS DISTINCT FROM ROW(float8send(expected.rating),float8send(expected.deviation),float8send(expected.volatility),expected.matches)
  THEN RAISE EXCEPTION 'cumulative multi-root source replay duplicated games or replaced calculation trust'; END IF;
  BEGIN
    -- Containment, not the published rows, must reject an unknown class.
    DELETE FROM attestation WHERE claim=c;
    PERFORM pg_temp.series_node(ARRAY[laplace_id('lpcheckxdog'),c],'record',ARRAY[7516192768,1073741824]::bigint[]);
    PERFORM * FROM laplace_attested_series(ARRAY[c]);
    RAISE EXCEPTION 'unknown dependence class accepted';
  EXCEPTION WHEN invalid_parameter_value THEN NULL; END;
END $$;
SELECT 'dependence: source witness retained; stored and cumulative class-rooted series agree exactly';
-- Claim semantics come from the carrier kind, never a triple-only shape.
-- Exercise the same cumulative and persisted containment path at arities two
-- and four, including a four-part claim stored as one RLE vertex.
DO $$
DECLARE binary_claim blake3; joint_claim blake3; repeated_claim blake3;
        record_node blake3; source_node blake3; unasserted blake3; c blake3;
        wanted record; actual consensus%ROWTYPE; first consensus%ROWTYPE; found integer;
BEGIN
  binary_claim := pg_temp.series_node(ARRAY[laplace_id('lpcheckxdog'),laplace_id('lpcheckxnoun')],'claim');
  joint_claim := pg_temp.series_node(ARRAY[laplace_id('lpcheckxdog'),laplace_id('lpcheckxis'),laplace_id('lpcheckxnoun'),laplace_id('lpcheckxtwo')],'claim');
  repeated_claim := pg_temp.series_node(array_fill(laplace_id('lpcheckxdog'),ARRAY[4]),'claim');
  IF NOT EXISTS (SELECT FROM physicality WHERE entity=repeated_claim
                 AND laplace_path_length(path)=4 AND ST_NPoints(path)=1) THEN
    RAISE EXCEPTION 'n-ary RLE fixture lost logical arity';
  END IF;
  record_node := pg_temp.series_node(ARRAY[binary_claim,joint_claim,repeated_claim],'record',
                                     ARRAY[1073741824,1073741824,1073741824]::bigint[]);
  source_node := pg_temp.series_node(ARRAY[laplace_id('lpcheckxsource'),record_node],'file',
                                     ARRAY[4294967296,5368709120]::bigint[]);
  INSERT INTO attestation(claim,witness,lineage,games,tokens,score,"position",trust)
    VALUES (source_node,source_node,NULL,0,0,0,NULL,0.85);
  INSERT INTO attestation(claim,witness,lineage,games,tokens,score,"position",trust)
    SELECT id,source_node,NULL,1,1,1,NULL,NULL FROM unnest(ARRAY[binary_claim,joint_claim,repeated_claim]) id;
  CREATE UNLOGGED TABLE stage.attestation_arity_test (LIKE stage.attestation_test INCLUDING DEFAULTS);
  INSERT INTO stage.attestation_arity_test
    SELECT id,source_node,NULL,1,1,0.85 FROM unnest(ARRAY[binary_claim,joint_claim,repeated_claim]) id;
  IF laplace_attest_series('stage.attestation_arity_test') <> 3 THEN
    RAISE EXCEPTION 'binary or n-ary claim was not admitted';
  END IF;
  SELECT count(*) INTO found FROM laplace_contained_series(ARRAY[source_node])
    WHERE claim=ANY(ARRAY[binary_claim,joint_claim,repeated_claim]) AND games=1 AND score=1;
  IF found<>3 THEN RAISE EXCEPTION 'downward Native traversal lost binary or n-ary RLE claims'; END IF;
  FOREACH c IN ARRAY ARRAY[binary_claim,joint_claim,repeated_claim] LOOP
    SELECT * INTO first FROM consensus WHERE claim=c;
    SELECT * INTO wanted FROM laplace_series(ARRAY[source_node],ARRAY[1]::bigint[],ARRAY[1]::float8[],ARRAY[0.85]::float8[]);
    IF first.claim IS NULL OR ROW(float8send(first.rating),float8send(first.deviation),float8send(first.volatility),first.matches)
       IS DISTINCT FROM ROW(float8send(wanted.rating),float8send(wanted.deviation),float8send(wanted.volatility),wanted.matches) THEN
      RAISE EXCEPTION 'n-ary cumulative standing differs from Native';
    END IF;
    SELECT count(*) INTO found FROM laplace_attested_series(ARRAY[c])
      WHERE witness AND trunk=source_node AND games=1 AND score=1 AND trust=0.85;
    IF found<>1 THEN RAISE EXCEPTION 'n-ary claim lost its source containment'; END IF;
    PERFORM laplace_attest_series('stage.attestation_arity_test',ARRAY[c]);
    SELECT * INTO actual FROM consensus WHERE claim=c;
    IF actual IS DISTINCT FROM first THEN RAISE EXCEPTION 'n-ary cumulative replay added a game'; END IF;
    DELETE FROM stage.attestation_arity_test WHERE claim=c;
    PERFORM laplace_attest_series('stage.attestation_arity_test',ARRAY[c]);
    SELECT * INTO actual FROM consensus WHERE claim=c;
    IF actual IS DISTINCT FROM first THEN RAISE EXCEPTION 'n-ary stored containment disagrees with cumulative input'; END IF;
  END LOOP;
  unasserted := pg_temp.series_node(ARRAY[laplace_id('lpcheckxnoun'),laplace_id('lpcheckxtwo'),laplace_id('lpcheckxis'),laplace_id('lpcheckxdog')],'tuple');
  INSERT INTO stage.attestation_arity_test VALUES (unasserted,source_node,NULL,1,1,0.85);
  BEGIN
    PERFORM laplace_attest_series('stage.attestation_arity_test');
    RAISE EXCEPTION 'a non-claim n-ary tuple acquired a standing';
  EXCEPTION WHEN invalid_parameter_value THEN NULL; END;
END $$;
-- More than one cursor fetch must preserve every registered contribution.
-- These canonical RLE containers have no witness, so they cannot alter shares.
CREATE TEMP TABLE cursor_expected AS
SELECT * FROM laplace_attribution(ARRAY[(SELECT id FROM series_claims WHERE name='a')]);
CREATE TEMP TABLE cursor_records(id blake3);
CREATE TEMP TABLE cursor_root(id blake3);
DO $$
DECLARE a blake3 := (SELECT id FROM series_claims WHERE name='a');
        tail blake3 := laplace_id('lpcheckxone'); i integer;
BEGIN
  FOR i IN 1..2049 LOOP
    INSERT INTO cursor_records SELECT pg_temp.series_node(ARRAY[a] || array_fill(tail,ARRAY[i]),'record',ARRAY[1073741824,0]::bigint[]);
  END LOOP;
  INSERT INTO cursor_root SELECT pg_temp.series_node(ARRAY(SELECT id FROM cursor_records ORDER BY id),'tuple');
END $$;
SET LOCAL work_mem='64kB';
CREATE TEMP TABLE cursor_actual AS
SELECT * FROM laplace_attribution(ARRAY[(SELECT id FROM series_claims WHERE name='a')]);
DO $$ BEGIN
  IF EXISTS ((TABLE cursor_actual EXCEPT ALL TABLE cursor_expected)
             UNION ALL (TABLE cursor_expected EXCEPT ALL TABLE cursor_actual)) THEN
    RAISE EXCEPTION 'transfer windows changed registered witness attribution'
      USING DETAIL = format('expected=%s actual=%s indexed_files=%s selected_records=%s',
        (SELECT json_agg(r ORDER BY trunk) FROM cursor_expected r),
        (SELECT json_agg(r ORDER BY trunk) FROM cursor_actual r),
        (SELECT count(*) FROM public.physicality WHERE path && ARRAY(SELECT id FROM cursor_records)),
        (SELECT count(*) FROM cursor_records));
  END IF;
END $$;
-- The downward frontier exceeds a 64kB parameter window and result fetch.
-- It must still reconstruct every real assertion, including the final window.
DO $$
DECLARE root blake3 := (SELECT id FROM cursor_root);
        a blake3 := (SELECT id FROM series_claims WHERE name='a');
        found bigint;
BEGIN
  SELECT count(*) INTO found FROM laplace_contained_series(ARRAY[root])
    WHERE claim=a AND games=2049 AND score=2049;
  IF found<>1 THEN RAISE EXCEPTION 'downward cursor lost assertions across memory windows'; END IF;
  IF EXISTS (
    (SELECT claim,trunk,games,tokens,score,"position",dependence_root FROM laplace_contained_series(ARRAY[root])
     EXCEPT ALL
     SELECT claim,trunk,games,tokens,score,"position",dependence_root FROM laplace_attested_series(ARRAY[a]) WHERE trunk=root)
    UNION ALL
    (SELECT claim,trunk,games,tokens,score,"position",dependence_root FROM laplace_attested_series(ARRAY[a]) WHERE trunk=root
     EXCEPT ALL
     SELECT claim,trunk,games,tokens,score,"position",dependence_root FROM laplace_contained_series(ARRAY[root]))
  ) THEN RAISE EXCEPTION 'downward memory windows changed Native testimony'; END IF;
END $$;

-- A large frontier remains a parameter of bounded indexed Native windows.
-- Even under forced outer parallel planning, the Native walk owns its
-- frontier execution and must not start a worker fleet at every hop/window.
CREATE TEMP TABLE frontier_expected AS
SELECT * FROM laplace_attribution(ARRAY(SELECT id FROM series_claims ORDER BY name));
CREATE TEMP TABLE frontier_actual (LIKE frontier_expected);
DO $$ BEGIN
  IF (SELECT count(DISTINCT claim) FROM frontier_expected) <> 2
     OR EXISTS (SELECT FROM frontier_expected GROUP BY claim HAVING sum(share_bp) IS DISTINCT FROM 10000) THEN
    RAISE EXCEPTION 'large-frontier fixture has no complete witness attribution';
  END IF;
END $$;
SET LOCAL debug_parallel_query = on;
SET LOCAL max_parallel_workers_per_gather = 1;
SET LOCAL statement_timeout = '60s';
-- The real fold is an INSERT. Keep the outer command nonparallel so the
-- containment query itself, rather than the entire function, runs in workers.
INSERT INTO frontier_actual
SELECT * FROM laplace_attribution(
  ARRAY[(SELECT id FROM series_claims WHERE name='a')]
  || ARRAY(SELECT md5(i::text)::blake3 FROM generate_series(1,120000) i)
  || ARRAY[(SELECT id FROM series_claims WHERE name='b')]);
DO $$ BEGIN
  IF EXISTS (
    SELECT FROM (
      (TABLE frontier_actual EXCEPT ALL TABLE frontier_expected)
      UNION ALL
      (TABLE frontier_expected EXCEPT ALL TABLE frontier_actual)
    ) differences
  ) THEN RAISE EXCEPTION 'large frontier changed witness attribution'; END IF;
END $$;
-- Direct Native primary-index reads retain parent-column privileges. A
-- reader of IDs/masks cannot acquire paths through the containment function.
DO $$
DECLARE reader text := 'laplace_frontier_reader_' || pg_backend_pid();
        owner_name text := current_user;
        root blake3 := (SELECT id FROM cursor_root);
        a blake3 := (SELECT id FROM series_claims WHERE name='a');
        denied boolean := false;found bigint;
BEGIN
  EXECUTE format('CREATE ROLE %I',reader);
  EXECUTE format('GRANT USAGE ON SCHEMA public TO %I',reader);
  EXECUTE format('GRANT SELECT(entity,mask) ON public.physicality TO %I',reader);
  EXECUTE format('SET LOCAL ROLE %I',reader);
  BEGIN
    PERFORM count(*) FROM laplace_contained_series(ARRAY[root]);
  EXCEPTION WHEN insufficient_privilege THEN denied := true;
  END;
  EXECUTE format('SET LOCAL ROLE %I',owner_name);
  IF NOT denied THEN RAISE EXCEPTION 'Native frontier bypassed path-column privileges'; END IF;
  EXECUTE format('GRANT SELECT(path) ON public.physicality TO %I',reader);
  EXECUTE format('SET LOCAL ROLE %I',reader);
  SELECT count(*) INTO found FROM laplace_contained_series(ARRAY[root])
    WHERE claim=a AND games=2049 AND score=2049;
  EXECUTE format('SET LOCAL ROLE %I',owner_name);
  IF found<>1 THEN RAISE EXCEPTION 'column-scoped Native frontier lost testimony'; END IF;
  -- Enabling row-level security on the deployed physicality table would take
  -- its exclusive lock; that refusal is not exercised against shared data.
END $$;

SELECT 'attestation: large frontier preserves exact witness attribution';

-- A witness's declared metadata lives on its single canonical self-registration row
-- (claim = witness, games = 0) indexed by the partial unique index attestation_witness_reg.
DO $$
DECLARE w1 blake3 := md5('Laplace check regression attestation witness-trust-one')::blake3; w2 blake3 := md5('Laplace check regression attestation witness-trust-two')::blake3;
        derived blake3 := md5('Laplace check regression attestation witness-trust-lineage')::blake3; stranger blake3 := md5('Laplace check regression attestation witness-trust-none')::blake3;
        got double precision; n bigint;
BEGIN
  INSERT INTO attestation(claim,witness,lineage,games,tokens,score,"position",trust) VALUES
    (w1, w1, NULL, 0, 0, 0, NULL, 0.9),
    (w2, w2, derived, 0, 0, 0, NULL, 0.4);
  INSERT INTO attestation(claim,witness,lineage,games,tokens,score,"position",trust)
  SELECT md5('Laplace check regression attestation witness-trust-claim-'||g)::blake3, w1, CASE WHEN g % 2 = 0 THEN derived END, 1, 1, 1, NULL,
         CASE WHEN g % 2 = 0 THEN 0.25 ELSE NULL END
  FROM generate_series(1, 200) g;
  INSERT INTO attestation(claim,witness,lineage,games,tokens,score,"position",trust)
  VALUES (md5('Laplace check regression attestation witness-trust-claim-x')::blake3, w2, NULL, 1, 1, 1, NULL, NULL);
  SELECT trust INTO got FROM laplace_witness_trust(ARRAY[w1, stranger]) WHERE witness = w1;
  IF got IS DISTINCT FROM 0.9 THEN RAISE EXCEPTION 'witness trust did not come from self-registration row: %', got; END IF;
  IF EXISTS (SELECT FROM laplace_witness_trust(ARRAY[stranger])) THEN
    RAISE EXCEPTION 'an ID with no registration was reported as a witness';
  END IF;
  SELECT trust INTO got FROM laplace_witness_trust(ARRAY[w2]);
  IF got IS DISTINCT FROM 0.4 THEN RAISE EXCEPTION 'a witness with derived lineage lost its trust: %', got; END IF;
  SELECT count(*) INTO n FROM laplace_witness_trust(ARRAY[w1, w2, w1, stranger]);
  IF n <> 2 THEN RAISE EXCEPTION 'asked-witness form did not list each witness once: %', n; END IF;
  IF laplace_attestation_count(NULL) IS DISTINCT FROM (SELECT count(*) FROM attestation WHERE games>0)
     OR laplace_attestation_count(w1) IS DISTINCT FROM
        (SELECT count(DISTINCT claim) FROM attestation WHERE witness=w1 AND games>0) THEN
    RAISE EXCEPTION 'indexed testimony count differs from visible rows or distinct claims';
  END IF;
  IF laplace_attestation_count(w1) <> 200 OR laplace_attestation_count(w2) <> 1 THEN
    RAISE EXCEPTION 'laplace_attestation_count included self-registration rows: w1=%, w2=%',
      laplace_attestation_count(w1), laplace_attestation_count(w2);
  END IF;
END $$;
DO $$
DECLARE
  w1 blake3 := md5('Laplace check regression scoped w1')::blake3;
  w2 blake3 := md5('Laplace check regression scoped w2')::blake3;
  w_prefix blake3 := md5('Laplace check regression scoped tok-prefix')::blake3;
  w_shared blake3 := md5('Laplace check regression scoped tok-shared')::blake3;
  w_next1 blake3 := md5('Laplace check regression scoped tok-next1')::blake3;
  w_next2 blake3 := md5('Laplace check regression scoped tok-next2')::blake3;
  w_extra blake3 := md5('Laplace check regression scoped tok-extra')::blake3;
  rel blake3 := md5('Laplace check regression scoped rel')::blake3;
  obs_w1 blake3 := laplace_compose(ARRAY[w_prefix, w_shared, w_next1]);
  obs_w2 blake3 := laplace_compose(ARRAY[w_prefix, w_shared, w_next2]);
  doc_w1 blake3 := laplace_compose(ARRAY[obs_w1, w_extra]);
  cl_both blake3 := laplace_compose(ARRAY[w_shared, rel, w_next1]);
  cl_w2 blake3 := laplace_compose(ARRAY[w_shared, rel, w_next2]);
  r1 double precision; r2 double precision;
BEGIN
  INSERT INTO entity(id,coord,hilbert)
  SELECT v.id, laplace_coord(v.lbl), laplace_hilbert(v.lbl)
  FROM (VALUES
    (w_prefix, 1::smallint, 'scopedprefix'),
    (w_shared, 1::smallint, 'scopedshared'),
    (w_next1, 1::smallint, 'scopednexta'),
    (w_next2, 1::smallint, 'scopednextb'),
    (w_extra, 1::smallint, 'scopedextra'),
    (rel, 1::smallint, 'scopedrel'),
    (obs_w1, 2::smallint, 'scopedobsa'),
    (obs_w2, 2::smallint, 'scopedobsb'),
    (doc_w1, 3::smallint, 'scopeddoca'),
    (cl_both, 2::smallint, 'scopedclboth'),
    (cl_w2, 2::smallint, 'scopedcltwo')
  ) v(id, t, lbl);

  INSERT INTO physicality(entity,tier,path,mask)
  SELECT p.id, p.t, p.path, p.mask
  FROM (VALUES
    (obs_w1, 2::smallint, laplace_path(ARRAY[w_prefix, w_shared, w_next1]), 0::bigint),
    (obs_w2, 2::smallint, laplace_path(ARRAY[w_prefix, w_shared, w_next2]), 0::bigint),
    (doc_w1, 3::smallint, laplace_path(ARRAY[obs_w1, w_extra]), 0::bigint),
    (cl_both, 2::smallint, laplace_path(ARRAY[w_shared, rel, w_next1]), laplace_mask_slot('kind','claim')),
    (cl_w2, 2::smallint, laplace_path(ARRAY[w_shared, rel, w_next2]), laplace_mask_slot('kind','claim'))
  ) p(id, t, path, mask);

  INSERT INTO consensus(claim,rating,deviation,volatility,matches) VALUES
    (cl_both, 1500, 350, 0.06, 2),
    (cl_w2, 1650, 90, 0.06, 8);

  INSERT INTO attestation(claim,witness,lineage,games,tokens,score,"position",trust) VALUES
    (doc_w1, w1, NULL, 4, 4, 1.0, NULL, 0.9),
    (obs_w2, w2, NULL, 4, 4, 1.0, NULL, 0.9),
    (cl_both, w1, NULL, 4, 4, 1.0, NULL, 0.9),
    (cl_both, w2, NULL, 4, 4, 0.0, NULL, 0.9),
    (cl_w2, w2, NULL, 8, 8, 1.0, NULL, 0.9);

  IF EXISTS((SELECT ordinal,claim,rating,deviation,volatility,matches FROM laplace_standings_scoped(ARRAY[cl_both], NULL))
            EXCEPT ALL SELECT ordinal,claim,rating,deviation,volatility,matches FROM laplace_standings(ARRAY[cl_both]))
  OR EXISTS((SELECT ordinal,claim,rating,deviation,volatility,matches FROM laplace_standings(ARRAY[cl_both]))
            EXCEPT ALL SELECT ordinal,claim,rating,deviation,volatility,matches FROM laplace_standings_scoped(ARRAY[cl_both], NULL))
  OR EXISTS(SELECT FROM laplace_standings_scoped(ARRAY[cl_both], '{}'::blake3[])) THEN
    RAISE EXCEPTION 'laplace_standings_scoped NULL/empty scope violated contract';
  END IF;
  SELECT rating INTO r1 FROM laplace_standings_scoped(ARRAY[cl_both], ARRAY[w1]);
  SELECT rating INTO r2 FROM laplace_standings_scoped(ARRAY[cl_both], ARRAY[w2]);
  IF r1 IS NULL OR r2 IS NULL OR r1 <= 1500 OR r2 >= 1500 THEN
    RAISE EXCEPTION 'laplace_standings_scoped failed witness polarity isolation: r1=%, r2=%', r1, r2;
  END IF;

  IF NOT EXISTS(SELECT FROM laplace_holders_with_standings(ARRAY[w_shared], '{}', false, -1::smallint, -1::bigint, 2::smallint, '{}'::smallint[], 0::smallint, ARRAY[w1]) WHERE entity = obs_w1)
  OR EXISTS(SELECT FROM laplace_holders_with_standings(ARRAY[w_shared], '{}', false, -1::smallint, -1::bigint, 2::smallint, '{}'::smallint[], 0::smallint, ARRAY[w1]) WHERE entity = obs_w2)
  OR NOT EXISTS(SELECT FROM laplace_holders_with_standings(ARRAY[w_shared], '{}', false, -1::smallint, -1::bigint, 2::smallint, '{}'::smallint[], 0::smallint, ARRAY[w2]) WHERE entity = obs_w2)
  OR EXISTS(SELECT FROM laplace_holders_with_standings(ARRAY[w_shared], '{}', false, -1::smallint, -1::bigint, 2::smallint, '{}'::smallint[], 0::smallint, ARRAY[w2]) WHERE entity = obs_w1)
  OR EXISTS(SELECT FROM laplace_holders_with_standings(ARRAY[w_shared], '{}', false, -1::smallint, -1::bigint, 2::smallint, '{}'::smallint[], 0::smallint, '{}'::blake3[])) THEN
    RAISE EXCEPTION 'laplace_holders_with_standings failed upward containment witness isolation';
  END IF;

  IF NOT EXISTS(SELECT FROM laplace_forward(ARRAY[w_prefix, w_shared], 64::bigint, ARRAY[w1]) WHERE next = w_next1)
  OR EXISTS(SELECT FROM laplace_forward(ARRAY[w_prefix, w_shared], 64::bigint, ARRAY[w1]) WHERE next = w_next2)
  OR NOT EXISTS(SELECT FROM laplace_forward_suffix(ARRAY[w_prefix, w_shared], 64::bigint, ARRAY[w1]) WHERE next = w_next1)
  OR EXISTS(SELECT FROM laplace_forward_suffix(ARRAY[w_prefix, w_shared], 64::bigint, ARRAY[w1]) WHERE next = w_next2)
  OR EXISTS(SELECT FROM laplace_forward(ARRAY[w_prefix, w_shared], 64::bigint, '{}'::blake3[])) THEN
    RAISE EXCEPTION 'laplace_forward / suffix failed witness isolation';
  END IF;

  -- Both word caches overflow. The joint segment still has two exact
  -- successors before witness filtering and exactly one after it.
  IF (SELECT count(*) FROM laplace_forward(ARRAY[w_prefix,w_shared],1)
        WHERE paths=2 AND runs=2 AND times=1 AND next IN (w_next1,w_next2)) <> 2
     OR (SELECT count(*) FROM laplace_forward(ARRAY[w_prefix,w_shared],1,ARRAY[w1])
        WHERE paths=1 AND runs=1 AND times=1 AND next=w_next1) <> 1
     OR EXISTS(SELECT * FROM laplace_forward(ARRAY[w_prefix,w_shared],0)
               EXCEPT ALL SELECT * FROM laplace_forward(ARRAY[w_prefix,w_shared],-1))
     OR EXISTS(SELECT * FROM laplace_forward(ARRAY[w_prefix,w_shared],-1)
               EXCEPT ALL SELECT * FROM laplace_forward(ARRAY[w_prefix,w_shared],0)) THEN
    RAISE EXCEPTION 'word-cache overflow changed exact forward counts or witness scope';
  END IF;

  -- The terminal has two observations and two claims. A one-row transfer
  -- must still count both ordered observations and preserve the full suffix.
  IF (SELECT count(*) FROM laplace_forward_batch(ARRAY[w_shared,w_shared],1,ARRAY[w1])
      WHERE next=w_next1 AND separator IS NULL AND ordinal IN (1,2)) <> 2
     OR EXISTS (SELECT FROM laplace_forward_batch(ARRAY[w_shared],1,ARRAY[w1]) WHERE next=w_next2)
     OR EXISTS (SELECT FROM laplace_forward_batch(ARRAY[w_shared],1,ARRAY[]::blake3[])) THEN
    RAISE EXCEPTION 'batched continuations lost occurrence ordinals or witness restrictions';
  END IF;
  IF (SELECT count(*) FROM laplace_forward_batch(ARRAY[w_shared,w_shared],1,ARRAY[w1],ARRAY[w_next1])
      WHERE next=w_next1 AND times=1 AND separator IS NULL AND ordinal IN (1,2)) <> 2
     OR EXISTS (SELECT FROM laplace_forward_batch(ARRAY[w_shared],1,ARRAY[w1],ARRAY[w_next2]))
     OR EXISTS (SELECT FROM laplace_forward_batch(ARRAY[w_shared],1,NULL,ARRAY[]::blake3[])) THEN
    RAISE EXCEPTION 'closed alphabet lost eligible transitions or admitted outside targets';
  END IF;
  IF (SELECT count(*) FROM laplace_forward_suffix(ARRAY[w_prefix, w_shared], 1)
       WHERE paths=2 AND runs=2 AND times=1 AND next IN (w_next1,w_next2)) <> 4
  OR EXISTS(SELECT FROM laplace_forward_suffix(ARRAY[w_prefix, w_shared], 1) WHERE next=rel)
  OR (SELECT count(*) FROM laplace_forward_suffix(ARRAY[w_prefix, w_shared], 1, ARRAY[w1])
       WHERE paths=1 AND runs=1 AND times=1 AND next=w_next1) <> 2
  OR EXISTS(SELECT FROM laplace_forward_suffix(ARRAY[w_prefix, w_shared], 1, ARRAY[w1]) WHERE next<>w_next1) THEN
    RAISE EXCEPTION 'suffix transfer size changed observation membership or witness scope';
  END IF;

  IF (SELECT count(*) FROM laplace_ordered_holders(ARRAY[w_prefix,w_shared],1,(-1)::smallint,NULL)
         WHERE entity IN (obs_w1,obs_w2))<>2
     OR (SELECT count(*) FROM laplace_ordered_holders(ARRAY[w_prefix,w_shared],2,(-1)::smallint,ARRAY[w1])
         WHERE entity=obs_w1)<>1
     OR EXISTS(SELECT FROM laplace_ordered_holders(ARRAY[w_prefix,w_shared],2,(-1)::smallint,ARRAY[w1])
               WHERE entity<>obs_w1)
     OR EXISTS(SELECT FROM laplace_ordered_holders(ARRAY[w_shared,w_prefix],2,(-1)::smallint,NULL))
     OR EXISTS(SELECT FROM laplace_ordered_holders(ARRAY[w_prefix,w_shared,w_next1],1,(-1)::smallint,NULL))
     OR EXISTS(SELECT FROM laplace_ordered_holders(ARRAY[w_prefix,w_shared],1,(-1)::smallint,'{}'::blake3[])) THEN
    RAISE EXCEPTION 'ordered holders lost direction, successor, pivot parity or scope';
  END IF;

  IF (SELECT count(*) FROM laplace_forward_suffix_sources(ARRAY[w_prefix,w_shared],1)
      WHERE paths=2 AND runs=2 AND times=1 AND
            ((next=w_next1 AND trajectory=obs_w1) OR (next=w_next2 AND trajectory=obs_w2)))<>4
     OR (SELECT count(*) FROM laplace_forward_suffix_sources(ARRAY[w_prefix,w_shared],64,ARRAY[w1])
         WHERE paths=1 AND runs=1 AND times=1 AND next=w_next1 AND trajectory=obs_w1)<>2
     OR EXISTS(SELECT FROM laplace_forward_suffix_sources(ARRAY[w_prefix,w_shared],1,ARRAY[w2])
               WHERE next<>w_next2 OR trajectory IS DISTINCT FROM obs_w2)
     OR EXISTS(SELECT FROM laplace_forward_suffix_sources(ARRAY[w_prefix,w_shared],1,'{}'::blake3[])) THEN
    RAISE EXCEPTION 'suffix source lost observation provenance or crossed witness scope';
  END IF;

  DECLARE
    repeated blake3[]:=array_fill(w_extra,ARRAY[4097]);
    composite blake3:=laplace_compose(repeated);
  BEGIN
    INSERT INTO entity(id,coord,hilbert) SELECT composite,coord,hilbert FROM entity WHERE id=w_extra;
    INSERT INTO physicality(entity,tier,path,mask) VALUES(composite,2,laplace_path(repeated),0::bigint);
    IF (SELECT count(*) FROM laplace_fills(ARRAY[w_extra,obs_w1,w_extra])
         WHERE entity=doc_w1 AND id IN (obs_w1,w_extra) AND times=1) <> 2
       OR NOT EXISTS (SELECT FROM laplace_fills(ARRAY[w_extra,obs_w1]) WHERE entity=composite AND times=4097)
       OR NOT EXISTS (SELECT FROM laplace_fills_closure(ARRAY[obs_w1],ARRAY[3::bigint])
                       WHERE entity=doc_w1 AND times=3 AND level=1) THEN
      RAISE EXCEPTION 'sparse parent matching lost multiplicities or counted a repeated key twice';
    END IF;
    IF NOT EXISTS (SELECT FROM laplace_forward_suffix(ARRAY[w_extra],1) WHERE next=w_extra AND times=4096)
       OR NOT EXISTS (SELECT FROM laplace_forward_suffix_sources(ARRAY[w_extra],1)
                     WHERE next=w_extra AND times=4096 AND trajectory=composite)
       OR NOT EXISTS (SELECT FROM laplace_forward(ARRAY[w_extra,w_extra],-1) WHERE next=w_extra AND times=4095) THEN
      RAISE EXCEPTION 'forward scan lost run-compressed successors';
    END IF;
  END;

  -- The other witness has a higher global standing and an extra holder.
  -- Neither may consume w1's one slot or suppress its observation.
  IF (SELECT entity FROM laplace_couple(ARRAY[w_shared],1,'{}',-1::smallint,0,0,ARRAY[w1],2.0,NULL,NULL,NULL,NULL,NULL)
        WHERE route=0) IS DISTINCT FROM w_next1
  OR (SELECT entity FROM laplace_couple(ARRAY[w_shared],1,'{}',-1::smallint,0,0,ARRAY[w1],2.0,NULL,NULL,NULL,NULL,NULL)
        WHERE route=1) IS DISTINCT FROM obs_w1 THEN
    RAISE EXCEPTION 'COUPLE applied fan before witness isolation';
  END IF;
  IF NOT EXISTS(SELECT FROM laplace_couple(ARRAY[w_shared], 64::bigint, '{}'::blake3[], -1::smallint, 0.0::float8, 8, ARRAY[w1],2.0,NULL,NULL,NULL,NULL,NULL) WHERE entity IN (cl_both, obs_w1))
  OR EXISTS(SELECT FROM laplace_couple(ARRAY[w_shared], 64::bigint, '{}'::blake3[], -1::smallint, 0.0::float8, 8, ARRAY[w1],2.0,NULL,NULL,NULL,NULL,NULL) WHERE entity IN (cl_w2, obs_w2))
  OR EXISTS(SELECT FROM laplace_couple(ARRAY[w_shared], 64::bigint, '{}'::blake3[], -1::smallint, 0.0::float8, 8, '{}'::blake3[],2.0,NULL,NULL,NULL,NULL,NULL)) THEN
    RAISE EXCEPTION 'laplace_couple failed witness isolation';
  END IF;

  -- Force the upward proof for two observations with a shared parent.
  -- A one-row transfer must reuse both successful and failed ancestor
  -- proofs without treating a metadata edge as a content occurrence.
  DECLARE
    wa blake3:=md5('scoped broad parent')::blake3;
    wb blake3:=md5('scoped one content parent')::blake3;
    filler blake3[]:=ARRAY(SELECT laplace_cp_id(cp) FROM generate_series(400,480) cp);
    va blake3[]:=ARRAY[obs_w1,obs_w2]||filler;
    vb blake3[]:=ARRAY[obs_w2,obs_w1]||filler;
    da blake3:=laplace_compose(va);
    db blake3:=laplace_compose(vb);
    metadata geometry:=laplace_path(vb);
    v geometry:=ST_PointN(metadata,1);
  BEGIN
    IF current_setting('laplace_test.cluster',true)='isolated' THEN
      PERFORM set_config('client_min_messages','debug1',true);
    END IF;
    metadata:=ST_SetPoint(metadata,0,ST_MakePoint(ST_X(v),ST_Y(v),ST_Z(v),
               ((4::bigint<<30)|1)::float8));
    INSERT INTO entity(id,coord,hilbert)
    SELECT id,laplace_coord(lbl),laplace_hilbert(lbl) FROM (VALUES
       (da,'scopeall'),(db,'scopecontent')) x(id,lbl);
    INSERT INTO physicality(entity,tier,path,mask)
    VALUES(da,3,laplace_path(va),0::bigint),(db,3,metadata,0::bigint);
    INSERT INTO attestation(claim,witness,lineage,games,tokens,score,"position",trust)
    VALUES(da,wa,NULL,1,1,1,NULL,0.9),(db,wb,NULL,1,1,1,NULL,0.9);
    IF (SELECT array_agg(ordinal ORDER BY ordinal)
          FROM laplace_testified_entities(ARRAY[obs_w2,obs_w1,obs_w1,db],ARRAY[wb,wb]))
          IS DISTINCT FROM ARRAY[2,3,4]::bigint[]
       OR (SELECT count(*) FROM laplace_testified_entities(ARRAY[obs_w2,obs_w1],ARRAY[wa]))<>2
       OR EXISTS (SELECT FROM laplace_testified_entities(ARRAY[obs_w1],NULL))
       OR EXISTS (SELECT FROM laplace_testified_entities(ARRAY[obs_w1],'{}')) THEN
      RAISE EXCEPTION 'trajectory admission lost positions or mixed content, metadata and sources';
    END IF;
    IF (SELECT count(*) FROM laplace_forward_suffix_sources(ARRAY[w_prefix,w_shared],1,ARRAY[wa])
        WHERE paths=2 AND runs=2 AND times=1 AND trajectory IN (obs_w1,obs_w2))<>4
       OR (SELECT count(*) FROM laplace_forward_suffix_sources(ARRAY[w_prefix,w_shared],1,ARRAY[wb])
           WHERE paths=1 AND runs=1 AND times=1 AND trajectory=obs_w1 AND next=w_next1)<>2
       OR EXISTS (SELECT FROM laplace_forward_suffix_sources(ARRAY[w_prefix,w_shared],1,ARRAY[wb])
                  WHERE trajectory IS DISTINCT FROM obs_w1)
       OR EXISTS (SELECT * FROM laplace_forward_suffix_sources(ARRAY[w_prefix,w_shared],1,ARRAY[wb,w2,wb])
                  EXCEPT ALL SELECT * FROM laplace_forward_suffix_sources(ARRAY[w_prefix,w_shared],-1,ARRAY[wa]))
       OR EXISTS (SELECT * FROM laplace_forward_suffix_sources(ARRAY[w_prefix,w_shared],-1,ARRAY[wa])
                  EXCEPT ALL SELECT * FROM laplace_forward_suffix_sources(ARRAY[w_prefix,w_shared],1,ARRAY[w2,wb]))
       OR EXISTS (SELECT FROM laplace_forward_suffix_sources(ARRAY[w_prefix,w_shared],1,ARRAY[w2])
                  WHERE trajectory IS DISTINCT FROM obs_w2) THEN
      RAISE EXCEPTION 'witness transfer mixed sources, admitted metadata, or lost a shared ancestor';
    END IF;
  END;
END $$;
SELECT 'attestation: witness trust reads one first-lineage row per witness';
ROLLBACK;
SELECT 'attestation: real containment, cumulative replay, independent agreement, rooted folding, lineage, signed trust and bigint games passed';
