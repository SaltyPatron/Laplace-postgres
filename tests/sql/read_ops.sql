\set ECHO none
\pset format unaligned
\pset tuples_only on
SET client_min_messages = warning;
BEGIN;

CREATE FUNCTION pg_temp.put_node(parts blake3[], carrier bigint DEFAULT 0) RETURNS blake3
LANGUAGE plpgsql AS $$
DECLARE
  composed blake3 := laplace_compose(parts);
  path geometry := laplace_path(parts);
  coord geometry;
  altitude smallint;
  hilbert bigint;
BEGIN
  -- A singleton is its child, including a codepoint. Inserting a
  -- physicality row here would promote every later use of that child.
  IF cardinality(parts) = 1 THEN RETURN parts[1]; END IF;
  SELECT ST_GeomFromEWKB(laplace_centroid4d_ewkb(
           coalesce(e.coord, ST_GeomFromEWKB(laplace_cp_coord_ewkb(laplace_codepoint(p)))))),
         (max(coalesce(ph.tier, 0)) + 1)::smallint
    INTO coord, altitude
    FROM unnest(parts) p LEFT JOIN entity e ON e.id = p
    LEFT JOIN LATERAL (SELECT max(tier) AS tier FROM physicality WHERE entity = p) ph ON true;
  hilbert := laplace_hilbert4(coord);
  INSERT INTO entity (id, coord, hilbert, mask)
    VALUES (composed, coord, hilbert, carrier) ON CONFLICT DO NOTHING;
  INSERT INTO physicality (entity, tier, path, mask)
    VALUES (composed, altitude, path, carrier) ON CONFLICT DO NOTHING;
  RETURN composed;
END $$;

CREATE FUNCTION pg_temp.put_text(txt text, carrier bigint DEFAULT 0) RETURNS blake3
LANGUAGE plpgsql AS $$
DECLARE
  cps blake3[];
BEGIN
  SELECT array_agg(laplace_cp_id(ascii(c)) ORDER BY n) INTO cps
    FROM regexp_split_to_table(txt, '') WITH ORDINALITY t(c, n);
  RETURN pg_temp.put_node(cps, carrier);
END $$;

DO $$
DECLARE
  -- Interleave xact_id digits with distinct position markers so no repeated multi-char substring
  -- ever triggers sub-word folding inside pg_temp.put_text's flat codepoint fixture helper.
  tag text := 'ro' || (
    SELECT string_agg(substr('ghjkmqvwxz', n::int, 1) || d, '' ORDER BY n)
      FROM regexp_split_to_table(right(pg_current_xact_id()::text, 10), '') WITH ORDINALITY t(d, n)
  );
  c_mask bigint := laplace_mask_slot('kind', 'claim');
  w_a blake3 := pg_temp.put_text(tag || 'quasar');
  w_b blake3 := pg_temp.put_text(tag || 'pancake');
  w_b_cap blake3 := pg_temp.put_text(initcap(tag || 'pancake'));
  w_bridge blake3 := pg_temp.put_text(tag || 'shared');
  w_r2_a blake3 := pg_temp.put_text(tag || 'r2targeta');
  w_r2_b blake3 := pg_temp.put_text(tag || 'r2targetb');
  w_def blake3 := pg_temp.put_text('definition');
  w_hyp blake3 := pg_temp.put_text('hypernym');
  w_w1 blake3 := pg_temp.put_text(tag || 'wit1');
  w_w2 blake3 := pg_temp.put_text(tag || 'wit2');
  w_mid blake3;
  cl blake3;
  cl_def blake3;
  cl_hyp blake3;
  n_occ1_r2 integer;
  n_occ2_r2 integer;
  n_bridged integer;
  n_outbound integer;
  wits_found bigint;
  n_band1 integer;
  n_band2 integer;
  n_exact integer;
  n_var integer;
  n_mask integer;
  max_lbl_len integer;
  -- Phase-2 lexical & taxonomy fixtures
  w_lex_sense blake3;
  w_syn_rel blake3 := pg_temp.put_text('synonym');
  w_hyponym blake3 := pg_temp.put_text('hyponym');
  w_en blake3 := pg_temp.put_text('en');
  w_lex_word blake3 := pg_temp.put_text(tag || 'canine');
  w_lex_synset blake3 := pg_temp.put_text(tag || 'syn01');
  w_lex_sense_node blake3;
  w_def_direct blake3 := pg_temp.put_text(tag || 'directdef');
  w_def_syn blake3 := pg_temp.put_text(tag || 'synsetdef');
  w_syn_peer blake3 := pg_temp.put_text(tag || 'hound');
  cl_lex_direct blake3;
  cl_lex_bridge blake3;
  cl_lex_syn_def blake3;
  cl_lex_sense_syn blake3;
  n_hop1 integer;
  n_hop2 integer;
  lex_wits bigint;
  lex_max_len integer;
  w_tax_root blake3 := pg_temp.put_text(tag || 'dog');
  w_tax_up1 blake3 := pg_temp.put_text(tag || 'canid');
  w_tax_up2 blake3 := pg_temp.put_text(tag || 'mammal');
  w_tax_dn1 blake3 := pg_temp.put_text(tag || 'terrier');
  w_tax_dn2 blake3 := pg_temp.put_text(tag || 'beagle');
  w_tax_dn_inv blake3 := pg_temp.put_text(tag || 'poodle');
  n_tax_self integer;
  n_tax_up integer;
  n_tax_down integer;
  n_tax_max_d integer;
  n_tax_capped integer;
BEGIN
  -- Seed w_a with 20 Round-1 claims (crowding test) + 1 Round-2 hop from w_bridge
  FOR i IN 1..20 LOOP
    w_mid := pg_temp.put_text(tag || 'filla' || i::text);
    cl := pg_temp.put_node(ARRAY[w_a, w_hyp, w_mid], c_mask);
    INSERT INTO consensus(claim, rating, deviation, volatility, matches)
      VALUES (cl, 1800.0 + i, 50.0, 0.06, 2) ON CONFLICT DO NOTHING;
  END LOOP;
  -- Shared bridge node reached from both w_a and w_b, plus R2 hops from each side
  cl_hyp := pg_temp.put_node(ARRAY[w_a, w_hyp, w_bridge], c_mask);
  INSERT INTO consensus(claim, rating, deviation, volatility, matches)
    VALUES (cl_hyp, 2100.0, 40.0, 0.06, 5) ON CONFLICT DO NOTHING;
  INSERT INTO attestation(claim, witness, lineage, games, tokens, score, "position", trust)
    VALUES (w_w1, w_w1, NULL, 0, 0, 0.0, NULL, 0.90),
           (w_w2, w_w2, NULL, 0, 0, 0.0, NULL, 0.90),
           (cl_hyp, w_w1, NULL, 2, 2, 1.0, 1, NULL),
           (cl_hyp, w_w2, NULL, 3, 3, 1.0, 1, NULL)
    ON CONFLICT DO NOTHING;

  cl_def := pg_temp.put_node(ARRAY[w_b, w_def, w_bridge], c_mask);
  INSERT INTO consensus(claim, rating, deviation, volatility, matches)
    VALUES (cl_def, 2050.0, 45.0, 0.06, 4) ON CONFLICT DO NOTHING;

  -- With no endpoint or predicate restriction the ranked reader must
  -- share the same posting union as the full read. The bridge belongs to
  -- two claims, the highest ranked claim serves three input positions,
  -- and w_b still needs its own winner.
  DECLARE
    inputs blake3[] := ARRAY[w_a,w_bridge,w_a,w_b];
    full_scans bigint;
    ranked_scans bigint;
    winners blake3[];
  BEGIN
    PERFORM * FROM laplace_scan_counters(true);
    PERFORM * FROM laplace_claims_each(inputs,NULL,'{0}','{}');
    SELECT gin_scans INTO full_scans FROM laplace_scan_counters(true);
    SELECT array_agg(entity ORDER BY i) INTO winners
      FROM laplace_claims_each(inputs,1,'{0}','{}');
    SELECT gin_scans INTO ranked_scans FROM laplace_scan_counters(true);
    IF winners IS DISTINCT FROM ARRAY[cl_hyp,cl_hyp,cl_hyp,cl_def]
       OR full_scans = 0 OR ranked_scans <> full_scans THEN
      RAISE EXCEPTION 'shared claim frontier returned %, scans % vs %', winners, ranked_scans, full_scans;
    END IF;
  END;

  -- Fan is per eligible destination. Predicate-only occurrences, a
  -- self-loop and a return to the seed all outrank the desired path.
  DECLARE
    a blake3 := pg_temp.put_text(tag || 'fanwalkentry');
    hub blake3 := pg_temp.put_text(tag || 'fanwalkfrequent');
    b blake3 := pg_temp.put_text(tag || 'fanwalkstep');
    z blake3 := pg_temp.put_text(tag || 'fanwalkexit');
    loops blake3 := pg_temp.put_node(ARRAY[a,w_hyp,a],c_mask);
    ab blake3 := pg_temp.put_node(ARRAY[a,w_hyp,b],c_mask);
    bz blake3 := pg_temp.put_node(ARRAY[b,w_hyp,z],c_mask);
  BEGIN
    INSERT INTO consensus(claim,rating,deviation,volatility,matches)
      VALUES (loops,2400,40,0.06,9),(ab,2100,40,0.06,6),(bz,1900,40,0.06,3);
    -- This traversable edge has the better standing, but higher total
    -- crossing cost once postings for the destination have been counted.
    INSERT INTO consensus(claim,rating,deviation,volatility,matches)
      VALUES (pg_temp.put_node(ARRAY[a,w_def,hub],c_mask),2350,40,0.06,8);
    FOR j IN 1..8 LOOP
      INSERT INTO consensus(claim,rating,deviation,volatility,matches)
        VALUES (pg_temp.put_node(ARRAY[hub,a,pg_temp.put_text(tag || 'fanwalkother' || j::text)],c_mask),
                2300,40,0.06,7);
    END LOOP;
    IF NOT EXISTS (SELECT FROM laplace_walk_trace(NULL,encode(a::bytea,'hex'),'hypernym',2,1,3)
                   WHERE hops=2 AND entity_id=z::bytea)
       OR NOT EXISTS (SELECT FROM laplace_entity_web(a::bytea,2,1,3)
                      WHERE hop=2 AND source_id=b::bytea AND object_id=z::bytea)
       OR EXISTS (SELECT FROM laplace_entity_web(a::bytea,1,1,3)
                  WHERE object_id<>b::bytea) THEN
      RAISE EXCEPTION 'a non-traversable claim took the eligible edge slot';
    END IF;
  END;

  -- Neither subject's top two claims contain their common object.
  DECLARE
    x blake3 := pg_temp.put_text(tag || 'contrastx');
    y blake3 := pg_temp.put_text(tag || 'contrasty');
    shared blake3 := pg_temp.put_text(tag || 'contrastshared');
    origin blake3;
  BEGIN
    FOREACH origin IN ARRAY ARRAY[x,y] LOOP
      FOR j IN 1..3 LOOP
        INSERT INTO consensus VALUES
          (pg_temp.put_node(ARRAY[origin,w_hyp,pg_temp.put_node(ARRAY[origin,laplace_cp_id(48+j)])],c_mask),
           2000,40,0.06,2);
      END LOOP;
      INSERT INTO consensus VALUES (pg_temp.put_node(ARRAY[origin,w_hyp,shared],c_mask),1750,40,0.06,2);
    END LOOP;
    IF (SELECT holder FROM laplace_matchup_contrast(x::bytea,y::bytea,1,160)
        WHERE fact_label=tag || 'contrastshared') IS DISTINCT FROM 'both' THEN
      RAISE EXCEPTION 'contrast ranked a side before establishing shared membership';
    END IF;
  END;

  -- The less highly rated bridge claim is the only eligible one. Require
  -- more than 32 bits, including bit 143 and a bit in the last word.
  DECLARE
    wanted smallint[] := ARRAY[0,143,192]::smallint[] || ARRAY(SELECT generate_series(80,111)::smallint);
    previous mask256;
    previous_entity bigint;
    noun_bit smallint := laplace_bank_bit('upos','NOUN');
    altitude smallint;
    anchor geometry;
  BEGIN
    SELECT mask, tier INTO STRICT previous, altitude FROM physicality WHERE entity=cl_def;
    UPDATE physicality SET mask=laplace_mask256_or(previous,
        '100000000000080000000ffffffff00000000000000000000'::mask256) WHERE entity=cl_def;
    IF (SELECT count(DISTINCT i) FROM laplace_claims_each(
          ARRAY[w_bridge,w_bridge],1,wanted,'{}',3::smallint,NULL,3,ARRAY[w_a,w_b],NULL,altitude,altitude,NULL)
          WHERE entity=cl_def AND tier=altitude AND laplace_mask256_has_all(mask,wanted)) <> 2
       OR EXISTS (SELECT FROM laplace_claims_each(
          ARRAY[w_bridge],1,wanted,'{}',2::smallint,NULL,3,NULL,NULL,altitude,altitude,ARRAY[143]::smallint[]))
       OR EXISTS (SELECT FROM laplace_claims_each(
          ARRAY[w_bridge],1,wanted,'{}',2::smallint,NULL,3,NULL,NULL,(altitude+1)::smallint,NULL,NULL)) THEN
      RAISE EXCEPTION 'typed claim selection lost scope, ordinals, tier or mask before fan';
    END IF;
    IF (SELECT count(*) FROM laplace_forward_holders(
          ARRAY[w_bridge],1,NULL,altitude,altitude,wanted,NULL,3::smallint)
          WHERE entity=cl_def AND tier=altitude AND laplace_mask256_has_all(mask,wanted)) <> 1
       OR EXISTS (SELECT FROM laplace_forward_holders(
          ARRAY[w_bridge],1,NULL,altitude,altitude,wanted,ARRAY[192]::smallint[],3::smallint)) THEN
      RAISE EXCEPTION 'typed forward holder did not preserve the full physicality mask';
    END IF;
    IF (SELECT count(*) FROM laplace_physicalities(ARRAY[cl_def,cl_def],altitude,altitude)
          WHERE entity=cl_def AND tier=altitude AND laplace_mask256_has_all(mask,wanted)) <> 2
       OR EXISTS (SELECT FROM laplace_physicalities(ARRAY[cl_def],(altitude+1)::smallint,NULL)) THEN
      RAISE EXCEPTION 'bounded physicality lookup lost ordinals, mask or tier';
    END IF;
    IF (SELECT count(*) FROM laplace_holders_with_standings(
          ARRAY[w_bridge,w_bridge],'{}',true,(altitude-1)::smallint,1,3::smallint,
          wanted,0::smallint,NULL,altitude,NULL)
          WHERE entity=cl_def AND tier=altitude AND laplace_mask256_has_all(mask,wanted)) <> 2
       OR EXISTS (SELECT FROM laplace_holders_with_standings(
          ARRAY[w_bridge],'{}',true,(altitude-1)::smallint,1,3::smallint,
          wanted,0::smallint,NULL,altitude,ARRAY[192]::smallint[])) THEN
      RAISE EXCEPTION 'bounded holder lost repeated parts or full physicality mask';
    END IF;
    BEGIN
      PERFORM FROM laplace_holders_with_standings(
          ARRAY[w_bridge],'{}',true,(altitude-1)::smallint,-1,3::smallint,
          wanted,0::smallint,NULL,altitude,NULL);
      RAISE EXCEPTION 'bounded holders accepted a negative cap';
    EXCEPTION WHEN invalid_parameter_value THEN NULL; END;
    IF NOT EXISTS (SELECT FROM laplace_couple(ARRAY[w_bridge],1,'{}',-1::smallint,0.0,0,NULL,
                    2.0,NULL,altitude,altitude,wanted,NULL) WHERE route=0 AND via=w_bridge AND rel=w_def AND entity=w_b
                    AND vertices=ARRAY[w_b,w_def,w_bridge]) THEN
      RAISE EXCEPTION 'typed couple lost the eligible lower-ranked strand';
    END IF;
    SELECT coord INTO STRICT anchor FROM entity WHERE id=cl_def;
    IF NOT EXISTS (SELECT FROM laplace_hilbert_neighbors(anchor,NULL,1,altitude,wanted,NULL) WHERE id=cl_def)
       OR EXISTS (SELECT FROM laplace_hilbert_neighbors(anchor,NULL,1,altitude,wanted,ARRAY[143]::smallint[])) THEN
      RAISE EXCEPTION 'Hilbert nomination violated its physicality scope';
    END IF;
    -- Lexical bits belong to the identity; the high-word requirements
    -- belong to the path. Neither carrier alone satisfies this request.
    SELECT mask INTO STRICT previous_entity FROM entity WHERE id=cl_def;
    UPDATE entity SET mask=mask | laplace_mask_slot('upos','NOUN') WHERE id=cl_def;
    IF NOT EXISTS (SELECT FROM laplace_hilbert_neighbors(anchor,NULL,1,altitude,wanted || noun_bit,NULL)
                     WHERE id=cl_def)
       OR NOT EXISTS (SELECT FROM laplace_knn4d_masked(anchor,1,false,altitude,altitude,wanted || noun_bit,NULL)
                       WHERE id=cl_def AND tier=altitude AND distance=0)
       OR NOT EXISTS (SELECT FROM laplace_knn4d_masked(anchor,1,true,altitude,altitude,wanted || noun_bit,NULL)
                       WHERE id=cl_def AND tier=altitude)
       OR EXISTS (SELECT FROM laplace_knn4d_masked(anchor,1,true,altitude,altitude,wanted || noun_bit,ARRAY[143]::smallint[]))
       OR EXISTS (SELECT FROM laplace_hilbert_neighbors(anchor,NULL,1,altitude,wanted || noun_bit,ARRAY[noun_bit])) THEN
      RAISE EXCEPTION 'entity and physicality masks were not both checked before form ranking';
    END IF;
    UPDATE entity SET mask=previous_entity WHERE id=cl_def;
    UPDATE physicality SET mask=previous WHERE entity=cl_def;
  END;

  -- The same claim has two different witnesses. A page must pick the
  -- requested testimony, never its registration or the other series.
  IF (SELECT count(*) FROM laplace_source_roster(blake3_send(w_w1),5)) <> 1
     OR NOT EXISTS (SELECT FROM laplace_source_roster(blake3_send(w_w1),1)
                    WHERE subject_id=blake3_send(w_a) AND object_id=blake3_send(w_bridge)
                      AND observations=2)
     OR NOT EXISTS (SELECT FROM laplace_source_roster(blake3_send(w_w2),1) WHERE observations=3)
     OR EXISTS (SELECT FROM laplace_source_roster(blake3_send(w_w1),0)) THEN
    RAISE EXCEPTION 'source roster lost witness isolation, qualification or exact games';
  END IF;

  -- Sparse and dense middles must agree with packed endpoints. The
  -- restricted predicate is not a substitute for the opposite endpoint.
  IF (SELECT count(*) FROM laplace_claims_each(ARRAY[w_a,w_b],NULL,'{0}','{}',
        1::smallint,ARRAY[w_def],3,ARRAY[w_bridge]) WHERE entity=cl_def AND i=2) <> 1
     OR EXISTS (SELECT FROM laplace_claims_each(ARRAY[w_a,w_b],NULL,'{0}','{}',
        1::smallint,ARRAY[w_def],3,ARRAY[w_a]))
     OR NOT EXISTS (SELECT FROM laplace_claims_each(ARRAY[w_a],NULL,'{0}','{}',
        1::smallint,ARRAY[w_hyp],3,ARRAY[w_bridge]) WHERE entity=cl_hyp) THEN
    RAISE EXCEPTION 'predicate index and directed claim selection disagree';
  END IF;

  IF NOT EXISTS (SELECT FROM laplace_entity_claims(ARRAY[blake3_send(w_bridge)],
        2::smallint,1,false,false,160,ARRAY[blake3_send(w_def)],'{}')
        WHERE claim_id=blake3_send(cl_def))
     OR EXISTS (SELECT FROM laplace_entity_claims(ARRAY[blake3_send(w_b)],
        1::smallint,1,false,false,160,ARRAY[blake3_send(w_def)],ARRAY[blake3_send(w_bridge)])
        WHERE claim_id=blake3_send(cl_def))
     OR EXISTS (SELECT FROM laplace_entity_claims(ARRAY[blake3_send(w_a)],
        1::smallint,1,false,false,160,'{}','{}')) THEN
    RAISE EXCEPTION 'claim eligibility must precede per-ordinal ranking and rendering';
  END IF;

  -- An opposite-role set can span several index windows. The same
  -- directed bindings must survive either input order and duplicate keys.
  DECLARE
    distractors blake3[] := ARRAY(SELECT laplace_cp_id(15000+i) FROM generate_series(1,137) i);
    left_keys blake3[] := ARRAY[w_a] || distractors || ARRAY[w_b,w_a];
    right_keys blake3[] := distractors || ARRAY[w_bridge];
    prior_work_mem text := current_setting('work_mem');
  BEGIN
    PERFORM set_config('work_mem','2MB',true);
    -- Both directional banks and the member bank share the mask cursor.
    -- Repeated anchors retain their ordinals. A hit on an endpoint alone
    -- does not satisfy the predicate even if it is also in the member bank.
    IF (SELECT array_agg(i ORDER BY i) FROM laplace_claims_each(
          left_keys || ARRAY[w_bridge],NULL,'{0}','{}',3::smallint,
          ARRAY[w_hyp,w_def],0,NULL) WHERE entity=cl_hyp)
          IS DISTINCT FROM ARRAY[1,140,141]::bigint[]
       OR EXISTS (SELECT FROM laplace_claims_each(
          left_keys || ARRAY[w_bridge],NULL,'{0}','{}',3::smallint,
          ARRAY[w_bridge],0,NULL) WHERE entity=cl_hyp) THEN
      RAISE EXCEPTION 'endpoint/member/mask intersection lost a role or skipped the packed recheck';
    END IF;
    IF (SELECT array_agg(i ORDER BY i) FROM laplace_claims_each(left_keys,NULL,'{0}','{}',
          1::smallint,ARRAY[w_hyp],3,right_keys) WHERE entity=cl_hyp)
          IS DISTINCT FROM ARRAY[1,140]::bigint[]
       OR (SELECT array_agg(i ORDER BY i) FROM laplace_claims_each(left_keys,NULL,'{0}','{}',
          1::smallint,NULL,3,ARRAY[w_bridge]) WHERE entity=cl_hyp)
          IS DISTINCT FROM ARRAY[1,140]::bigint[]
       OR NOT EXISTS (SELECT FROM laplace_claims_each(ARRAY[w_a],NULL,'{0}','{}',
          1::smallint,NULL,3,right_keys) WHERE entity=cl_hyp AND i=1)
       OR NOT EXISTS (SELECT FROM laplace_claims_each(right_keys,NULL,'{0}','{}',
          2::smallint,ARRAY[w_def],3,left_keys) WHERE entity=cl_def AND i=138)
       OR EXISTS (SELECT FROM laplace_claims_each(right_keys,NULL,'{0}','{}',
          1::smallint,ARRAY[w_def,w_hyp],3,left_keys) WHERE entity IN (cl_def,cl_hyp)) THEN
      RAISE EXCEPTION 'directed set join lost an occurrence or transposed the endpoint roles';
    END IF;
    PERFORM set_config('work_mem',prior_work_mem,true);
  END;

  cl := pg_temp.put_node(ARRAY[w_bridge, w_hyp, w_r2_a], c_mask);
  INSERT INTO consensus(claim, rating, deviation, volatility, matches)
    VALUES (cl, 1950.0, 50.0, 0.06, 3) ON CONFLICT DO NOTHING;

  w_mid := pg_temp.put_text(tag || 'bnode');
  cl := pg_temp.put_node(ARRAY[w_b, w_hyp, w_mid], c_mask);
  INSERT INTO consensus(claim, rating, deviation, volatility, matches)
    VALUES (cl, 1900.0, 50.0, 0.06, 3) ON CONFLICT DO NOTHING;
  cl := pg_temp.put_node(ARRAY[w_mid, w_def, w_r2_b], c_mask);
  INSERT INTO consensus(claim, rating, deviation, volatility, matches)
    VALUES (cl, 1880.0, 50.0, 0.06, 3) ON CONFLICT DO NOTHING;

  IF EXISTS (
    WITH full_field AS (
      SELECT occ,source,target,claim,relation,rating,deviation,matches,witnesses,outbound
        FROM public.laplace_response_field(ARRAY[w_a,w_b,w_a],8,2,0,NULL::text)
        WHERE round=1 AND route=0
    ), eligible AS (
      SELECT * FROM full_field f WHERE EXISTS
        (SELECT FROM full_field g WHERE g.target=f.target AND g.occ<>f.occ)
    ), projected AS (
      SELECT occ,source,target,claim,relation,rating,deviation,matches,witnesses,outbound
        FROM public.laplace_shared_targets(ARRAY[w_a,w_b,w_a],8,NULL::text)
    )
    (SELECT * FROM eligible EXCEPT ALL SELECT * FROM projected)
    UNION ALL (SELECT * FROM projected EXCEPT ALL SELECT * FROM eligible)
  ) OR EXISTS(SELECT FROM public.laplace_shared_targets(ARRAY[w_a],8,NULL::text)) THEN
    RAISE EXCEPTION 'shared targets differ from the seeded relation field';
  END IF;

  -- 1. laplace_response_field: balanced R2, honest claim ID, witnesses, outbound, targets, max_text
  SELECT count(*) FILTER (WHERE round = 2 AND occ = 1),
         count(*) FILTER (WHERE round = 2 AND occ = 2),
         count(*) FILTER (WHERE cardinality(targets) > 0),
         count(*) FILTER (WHERE route = 0 AND outbound IS TRUE),
         max(octet_length(target_label))
    INTO n_occ1_r2, n_occ2_r2, n_bridged, n_outbound, max_lbl_len
    FROM public.laplace_response_field(ARRAY[blake3_send(w_a), blake3_send(w_b)], 8, 2, 0, 10);

  IF n_occ1_r2 < 1 OR n_occ2_r2 < 1 THEN
    RAISE EXCEPTION 'laplace_response_field did not balance R2 per occurrence (occ1=%, occ2=%)', n_occ1_r2, n_occ2_r2;
  END IF;
  IF n_bridged < 1 OR n_outbound < 1 THEN
    RAISE EXCEPTION 'laplace_response_field missing bridges or outbound flag (bridged=%, outbound=%)', n_bridged, n_outbound;
  END IF;
  IF max_lbl_len > 10 THEN
    RAISE EXCEPTION 'laplace_response_field exceeded max_text=10 (got %)', max_lbl_len;
  END IF;

  SELECT witnesses INTO wits_found
    FROM public.laplace_response_field(ARRAY[blake3_send(w_a)], 8, 1, 0, 160)
   WHERE claim = blake3_send(cl_hyp) LIMIT 1;
  IF wits_found IS DISTINCT FROM 2 THEN
    RAISE EXCEPTION 'laplace_response_field expected 2 distinct witnesses for cl_hyp, got %', wits_found;
  END IF;

  -- 1b. laplace_response_field 6-arg preferred_lang: ISO-639 expansion (en-US / English -> en/eng),
  --     3-vertex sense filtering, 2-vertex language-tagged value filtering, descriptive word probe, and high-frequency endpoint qualification
  DECLARE
    t_mask_l bigint := laplace_mask_slot('kind', 'tuple');
    w_eng blake3 := pg_temp.put_text('eng');
    w_fra blake3 := pg_temp.put_text('fra');
    w_iso1 blake3 := pg_temp.put_node(ARRAY[pg_temp.put_text('iso'), laplace_cp_id(32), pg_temp.put_text('639'), laplace_cp_id(45), pg_temp.put_text('1')]);
    w_name_rel blake3 := pg_temp.put_text('name');
    w_english blake3 := pg_temp.put_text('English');
    w_lang_rel blake3 := pg_temp.put_text('language');
    w_ls_rel blake3 := pg_temp.put_node(ARRAY[pg_temp.put_text('lexical'), laplace_cp_id(32), pg_temp.put_text('sense')]);
    w_topic blake3 := pg_temp.put_text(tag || 'waffle');
    w_syn blake3 := pg_temp.put_text('i999991');
    w_sense_en blake3 := pg_temp.put_node(ARRAY[w_topic, w_eng, w_syn], t_mask_l);
    w_sense_fr blake3 := pg_temp.put_node(ARRAY[w_topic, w_fra, w_syn], t_mask_l);
    w_kw1 blake3 := pg_temp.put_text(tag || 'crispy');
    w_kw2 blake3 := pg_temp.put_text(tag || 'griddle');
    w_kw_fr1 blake3 := pg_temp.put_text(tag || 'gaufre');
    w_kw_fr2 blake3 := pg_temp.put_text(tag || 'chaude');
    w_def_en blake3 := pg_temp.put_node(ARRAY[w_kw1, laplace_cp_id(32), w_kw2]);
    w_def_fr blake3 := pg_temp.put_node(ARRAY[w_kw_fr1, laplace_cp_id(32), w_kw_fr2]);
    w_tag_en blake3 := pg_temp.put_node(ARRAY[w_def_en, w_eng], t_mask_l);
    w_tag_fr blake3 := pg_temp.put_node(ARRAY[w_def_fr, w_fra], t_mask_l);
    w_112 blake3 := pg_temp.put_text('112', t_mask_l);
    w_ex_rel blake3 := pg_temp.put_text('example');
    w_words_in_syn blake3 := pg_temp.put_node(ARRAY[pg_temp.put_text('words'), laplace_cp_id(32), pg_temp.put_text('in'), laplace_cp_id(32), pg_temp.put_text('the'), laplace_cp_id(32), pg_temp.put_text('synset')]);
    cl_112 blake3;
    cl_tmp blake3;
    n_en_senses integer;
    n_fr_senses integer;
    n_en_defs integer;
    n_fr_defs integer;
    n_shared_r2 integer;
    lb_lbl text;
    lb_pj text;
    lb_wits bigint;
    lb_matches bigint;
  BEGIN
    IF w_words_in_syn IS DISTINCT FROM laplace_text_id('words in the synset') THEN
      RAISE EXCEPTION 'test setup mismatch for words in the synset ID';
    END IF;
    -- ISO-639 links: [eng, iso 639-1, en], [eng, name, English]
    cl_tmp := pg_temp.put_node(ARRAY[w_eng, w_iso1, w_en], c_mask);
    INSERT INTO consensus(claim, rating, deviation, volatility, matches) VALUES (cl_tmp, 1900.0, 40.0, 0.06, 2) ON CONFLICT DO NOTHING;
    cl_tmp := pg_temp.put_node(ARRAY[w_eng, w_name_rel, w_english], c_mask);
    INSERT INTO consensus(claim, rating, deviation, volatility, matches) VALUES (cl_tmp, 1900.0, 40.0, 0.06, 2) ON CONFLICT DO NOTHING;

    -- Attest explicit language claims on definitions (b4b120b: language is an attested property, not inferred from constituent co-occurrence)
    cl_tmp := pg_temp.put_node(ARRAY[w_def_en, w_lang_rel, w_eng], c_mask);
    INSERT INTO consensus(claim, rating, deviation, volatility, matches) VALUES (cl_tmp, 1900.0, 40.0, 0.06, 2) ON CONFLICT DO NOTHING;
    cl_tmp := pg_temp.put_node(ARRAY[w_def_fr, w_lang_rel, w_fra], c_mask);
    INSERT INTO consensus(claim, rating, deviation, volatility, matches) VALUES (cl_tmp, 1900.0, 40.0, 0.06, 2) ON CONFLICT DO NOTHING;

    -- Senses and definitions on topic & synset i999991
    cl_tmp := pg_temp.put_node(ARRAY[w_topic, w_ls_rel, w_sense_en], c_mask);
    INSERT INTO consensus(claim, rating, deviation, volatility, matches) VALUES (cl_tmp, 1950.0, 40.0, 0.06, 2) ON CONFLICT DO NOTHING;
    cl_tmp := pg_temp.put_node(ARRAY[w_topic, w_ls_rel, w_sense_fr], c_mask);
    INSERT INTO consensus(claim, rating, deviation, volatility, matches) VALUES (cl_tmp, 1960.0, 40.0, 0.06, 2) ON CONFLICT DO NOTHING;
    cl_tmp := pg_temp.put_node(ARRAY[w_topic, w_hyp, w_syn], c_mask);
    INSERT INTO consensus(claim, rating, deviation, volatility, matches) VALUES (cl_tmp, 1940.0, 40.0, 0.06, 2) ON CONFLICT DO NOTHING;
    cl_tmp := pg_temp.put_node(ARRAY[w_syn, w_words_in_syn, w_sense_en], c_mask);
    INSERT INTO consensus(claim, rating, deviation, volatility, matches) VALUES (cl_tmp, 1940.0, 40.0, 0.06, 2) ON CONFLICT DO NOTHING;
    cl_tmp := pg_temp.put_node(ARRAY[w_syn, w_words_in_syn, w_sense_fr], c_mask);
    INSERT INTO consensus(claim, rating, deviation, volatility, matches) VALUES (cl_tmp, 1945.0, 40.0, 0.06, 2) ON CONFLICT DO NOTHING;
    cl_tmp := pg_temp.put_node(ARRAY[w_syn, w_def, w_def_en], c_mask);
    INSERT INTO consensus(claim, rating, deviation, volatility, matches) VALUES (cl_tmp, 1920.0, 40.0, 0.06, 2) ON CONFLICT DO NOTHING;
    cl_tmp := pg_temp.put_node(ARRAY[w_syn, w_def, w_def_fr], c_mask);
    INSERT INTO consensus(claim, rating, deviation, volatility, matches) VALUES (cl_tmp, 1930.0, 40.0, 0.06, 2) ON CONFLICT DO NOTHING;
    cl_tmp := pg_temp.put_node(ARRAY[w_topic, w_def, w_tag_en], c_mask);
    INSERT INTO consensus(claim, rating, deviation, volatility, matches) VALUES (cl_tmp, 1910.0, 40.0, 0.06, 2) ON CONFLICT DO NOTHING;
    cl_tmp := pg_temp.put_node(ARRAY[w_topic, w_def, w_tag_fr], c_mask);
    INSERT INTO consensus(claim, rating, deviation, volatility, matches) VALUES (cl_tmp, 1915.0, 40.0, 0.06, 2) ON CONFLICT DO NOTHING;

    -- Verify 'en-US' resolves via compound primary subtag 'en' -> ISO-639 'eng', keeping English & excluding French
    SELECT count(*) FILTER (WHERE target = blake3_send(w_sense_en)),
           count(*) FILTER (WHERE target = blake3_send(w_sense_fr)),
           count(*) FILTER (WHERE target IN (blake3_send(w_def_en), blake3_send(w_tag_en))),
           count(*) FILTER (WHERE target IN (blake3_send(w_def_fr), blake3_send(w_tag_fr)))
      INTO n_en_senses, n_fr_senses, n_en_defs, n_fr_defs
      FROM public.laplace_response_field(ARRAY[blake3_send(w_topic)], 16, 2, 0, 160, 'en-US')
     WHERE route = 0;
    IF n_en_senses < 1 OR n_fr_senses <> 0 OR n_en_defs < 2 OR n_fr_defs <> 0 THEN
      RAISE EXCEPTION 'laplace_response_field preferred_lang=en-US failed (en_s=%, fr_s=%, en_d=%, fr_d=%)',
        n_en_senses, n_fr_senses, n_en_defs, n_fr_defs;
    END IF;

    -- Verify 'English' resolves via [eng, name, English]
    SELECT count(*) FILTER (WHERE target = blake3_send(w_sense_en)),
           count(*) FILTER (WHERE target = blake3_send(w_sense_fr))
      INTO n_en_senses, n_fr_senses
      FROM public.laplace_response_field(ARRAY[blake3_send(w_topic)], 16, 1, 0, 160, 'English')
     WHERE route = 0;
    IF n_en_senses < 1 OR n_fr_senses <> 0 THEN
      RAISE EXCEPTION 'laplace_response_field preferred_lang=English failed (en_s=%, fr_s=%)', n_en_senses, n_fr_senses;
    END IF;

    -- The earlier shared handle has a different population: two incoming
    -- strands and a continuation. Enumerate all three before testing a
    -- single continuation on a distinct handle.
    IF (SELECT count(DISTINCT claim) FROM laplace_response_field(
        ARRAY[blake3_send(w_bridge)],NULL,1,0,160)
        WHERE route=0 AND claim IN (blake3_send(cl_hyp),blake3_send(cl_def),
          blake3_send(laplace_compose(ARRAY[w_bridge,w_hyp,w_r2_a])))) <> 3 THEN
      RAISE EXCEPTION 'shared bridge lost a competing strand';
    END IF;
    IF (SELECT count(DISTINCT entity) FROM laplace_couple(ARRAY[w_bridge],-1,'{}',-1::smallint,0,0,
            NULL,2,NULL,NULL,NULL,NULL,NULL) WHERE route=0 AND entity IN (w_a,w_b,w_r2_a)) <> 3 THEN
      RAISE EXCEPTION 'unrestricted typed peer read lost a competing strand';
    END IF;

    -- Two stronger claims about the same peer must not displace a
    -- different peer. Check both orientations and repeated occurrences.
    DECLARE
      seed blake3 := pg_temp.put_text(tag || 'peer-origin');
      peer1 blake3 := pg_temp.put_text(tag || 'peer-one');
      peer2 blake3 := pg_temp.put_text(tag || 'peer-two');
      strongest blake3 := pg_temp.put_node(ARRAY[peer1,w_hyp,seed],c_mask);
      duplicate blake3 := pg_temp.put_node(ARRAY[seed,w_def,peer1],c_mask);
      other_claim blake3 := pg_temp.put_node(ARRAY[seed,w_hyp,peer2],c_mask);
      hits integer;
    BEGIN
      INSERT INTO consensus(claim,rating,deviation,volatility,matches)
        VALUES (strongest,2200,45,0.06,4),(duplicate,2100,45,0.06,4),(other_claim,1900,45,0.06,4);
      SELECT count(*) INTO hits FROM (
        SELECT occ FROM laplace_strand_peers(ARRAY[seed,seed],2,'{}',NULL,2,NULL,NULL,NULL,NULL,NULL)
        GROUP BY occ HAVING count(*)=2 AND count(*) FILTER (WHERE entity=peer1 AND claim=strongest)=1
          AND count(*) FILTER (WHERE entity=peer2 AND claim=other_claim)=1
      ) qualified;
      IF hits<>2 THEN RAISE EXCEPTION 'ranked peer prefix lost an endpoint or occurrence'; END IF;
      IF (SELECT array_agg(entity) FROM laplace_strand_peers(ARRAY[seed],1,'{}',NULL,2,peer1,NULL,NULL,NULL,NULL))
          IS DISTINCT FROM ARRAY[peer2] THEN RAISE EXCEPTION 'excluded peer consumed the prefix'; END IF;
      IF EXISTS (SELECT FROM laplace_strand_peers(ARRAY[seed],-1,'{}','{}',2,NULL,NULL,NULL,NULL,NULL))
          OR EXISTS (SELECT FROM laplace_strand_peers(ARRAY[seed],-1,'{}',NULL,2,NULL,NULL,NULL,ARRAY[255]::smallint[],NULL))
          THEN RAISE EXCEPTION 'peer projection lost witness or upper-mask scope'; END IF;
    END;

    -- A common holder with many unrelated paths has one rated outgoing
    -- edge. The path count cannot prove absence of that edge. Unrated
    -- containers and the edge back to the input must not become replies.
    DECLARE
      shared_id blake3 := pg_temp.put_text(tag || 'frequent');
      root_id blake3 := pg_temp.put_text(tag || 'origin');
      answer_id blake3 := pg_temp.put_text(tag || 'target');
      wanted blake3;
      reached integer;
      holder_a blake3;
      holder_b blake3;
    BEGIN
      cl_tmp := pg_temp.put_node(ARRAY[root_id,w_hyp,shared_id],c_mask);
      wanted := pg_temp.put_node(ARRAY[shared_id,w_hyp,answer_id],c_mask);
      INSERT INTO consensus VALUES (cl_tmp,2200,20,0.06,5),(wanted,2000,20,0.06,4);
      -- An equivalent tier restriction must not introduce a cap on
      -- observation holders or discard them because of a hub marker.
      holder_a := pg_temp.put_node(ARRAY[shared_id,w_a],laplace_mask_slot('kind','tuple'));
      holder_b := pg_temp.put_node(ARRAY[shared_id,w_b],laplace_mask_slot('kind','tuple'));
      IF (SELECT count(DISTINCT entity) FROM laplace_couple(ARRAY[shared_id],1,'{}',-1::smallint,0,0,
          NULL,2,NULL,2::smallint,2::smallint,NULL,NULL) WHERE route=1 AND entity IN (holder_a,holder_b)) <> 2
        OR EXISTS (WITH eligible AS (
            SELECT entity,occ,route,tier FROM laplace_couple(ARRAY[shared_id],1,'{}',-1::smallint,0,0,
              NULL,2,NULL,NULL,NULL,NULL,NULL) WHERE route=1 AND tier=2
          ), scoped AS (
            SELECT entity,occ,route,tier FROM laplace_couple(ARRAY[shared_id],1,'{}',-1::smallint,0,0,
              NULL,2,NULL,2::smallint,2::smallint,NULL,NULL) WHERE route=1
          ) (TABLE eligible EXCEPT ALL TABLE scoped) UNION ALL (TABLE scoped EXCEPT ALL TABLE eligible)) THEN
        RAISE EXCEPTION 'equivalent tier qualification changed the returned trajectories';
      END IF;
      PERFORM pg_temp.put_node(ARRAY[shared_id,laplace_cp_id(i)])
        FROM generate_series(1000,9193) i;
      SELECT count(*), count(*) FILTER (WHERE target=blake3_send(answer_id) AND claim=blake3_send(wanted))
        INTO n_shared_r2,reached FROM public.laplace_response_field(ARRAY[blake3_send(root_id)],1,2,0,160)
        WHERE round=2 AND route=0;
      IF n_shared_r2<>1 OR reached<>1 THEN
        RAISE EXCEPTION 'frequent endpoint lost its sole continuation or emitted unrelated evidence';
      END IF;
    END;

    -- The preferred lemma and gloss must remain visible behind an entire
    -- higher-rated set of lexicalizations from a different language.
    FOR j IN 1..49 LOOP
      cl_tmp := pg_temp.put_node(ARRAY[w_syn,w_words_in_syn,
        pg_temp.put_node(ARRAY[pg_temp.put_text(tag || 'frenchlabel' || j::text),w_fra,w_syn],t_mask_l)],c_mask);
      INSERT INTO consensus VALUES (cl_tmp,2020,40,0.06,2);
    END LOOP;

    -- Verify laplace_leaderboard 6-arg: exact-text '112' (never [1 x 2 . 2]), true distinct witnesses, & CILI ILI resolution
    cl_112 := pg_temp.put_node(ARRAY[w_syn, w_ex_rel, w_112], c_mask);
    INSERT INTO consensus(claim, rating, deviation, volatility, matches)
      VALUES (cl_112, 2400.0, 20.0, 0.06, 9) ON CONFLICT DO NOTHING;
    INSERT INTO attestation(claim, witness, lineage, games, tokens, score, "position", trust)
      VALUES (cl_112, w_w1, NULL, 4, 4, 1.0, 1, NULL),
             (cl_112, w_w2, NULL, 5, 5, 1.0, 1, NULL)
      ON CONFLICT DO NOTHING;

    UPDATE physicality SET mask=laplace_mask256_or(mask,
        laplace_mask256_or(laplace_mask256_slot('chess_variant','standard'),
                           laplace_mask256_slot('math_domain','computability')))
      WHERE entity=cl_112;
    IF (SELECT count(*) FROM (
        SELECT id,tier,mask FROM laplace_leaderboard(ARRAY[1],10,0,1,160)
        UNION ALL SELECT id,tier,mask FROM laplace_leaderboard(ARRAY[1],10,0,1,160,'en-US')
        UNION ALL SELECT id,tier,mask FROM laplace_leaderboard(ARRAY[1],10,0,1,160,'en-US',NULL,false)
      ) l JOIN physicality p ON p.entity=cl_112 AND p.tier=l.tier
      WHERE l.id=blake3_send(cl_112) AND mask256_send(l.mask)=mask256_send(p.mask))<>3 THEN
      RAISE EXCEPTION 'legacy leaderboard lost physical mask words or path tier';
    END IF;
    SELECT label, parts_json, matches, witnesses
      INTO lb_lbl, lb_pj, lb_matches, lb_wits
      FROM public.laplace_leaderboard(ARRAY[1], 10, 0, 1, 160, 'en-US')
     WHERE id = blake3_send(cl_112) LIMIT 1;

    IF lb_lbl IS NULL OR lb_lbl LIKE '%×%' OR lb_pj LIKE '%×%' OR lb_pj NOT LIKE '%"112"%' THEN
      RAISE EXCEPTION 'laplace_leaderboard RLE garbled 112 (lbl=%, pj=%)', lb_lbl, lb_pj;
    END IF;
    IF lb_matches <> 9 OR lb_wits <> 2 THEN
      RAISE EXCEPTION 'laplace_leaderboard witnesses mismatch (matches=%, witnesses=%)', lb_matches, lb_wits;
    END IF;
    IF lb_pj NOT LIKE ('%' || tag || 'waffle%' || tag || 'crispy%') THEN
      RAISE EXCEPTION 'laplace_leaderboard did not resolve CILI ILI i999991 to lemma+gloss in parts_json (pj=%)', lb_pj;
    END IF;
  END;

  -- 2. laplace_leaderboard: governed bands 1 & 2 honored honestly + global mode + invalid band fails loud
  -- An index key is the second logical position even when the first two
  -- children share one run. Binary membership has no predicate.
  IF laplace_claim_predicate(laplace_path(ARRAY[w_a,w_a,w_b])) IS DISTINCT FROM w_a
     OR laplace_claim_predicate(laplace_path(ARRAY[w_a,w_b,w_b])) IS DISTINCT FROM w_b
     OR laplace_claim_predicate(laplace_path(ARRAY[w_a,w_b])) IS NOT NULL THEN
    RAISE EXCEPTION 'claim predicate did not preserve run or membership semantics';
  END IF;
  -- The fixture writes its own rows in this transaction. Verify their
  -- visibility and every tie at a nonzero offset against a full SQL sort.
  IF ARRAY(SELECT id FROM public.laplace_leaderboard(NULL,7,3,1,160,NULL,NULL,true)
             WITH ORDINALITY AS page ORDER BY page.ordinality)
     IS DISTINCT FROM ARRAY(
       SELECT blake3_send(c.claim) FROM consensus c WHERE c.matches>=1
       ORDER BY c.matches DESC, laplace_confidence(c.rating,c.deviation,2::float8) DESC,c.claim
       LIMIT 7 OFFSET 3) THEN
    RAISE EXCEPTION 'match-count page lost a tie, order or visible row';
  END IF;
  -- The same match count spans multiple partitions and the requested
  -- page boundary. Restrict the oracle to this transaction's claims.
  DECLARE
    games bigint := 1 + coalesce((SELECT matches FROM consensus ORDER BY matches DESC LIMIT 1),0);
    tied blake3[];
    band_source blake3 := pg_temp.put_text(tag || 'bandtie');
    original_work_mem text := current_setting('work_mem');
  BEGIN
    -- Span several posting blocks and force temporary storage. Every
    -- candidate is visible only to the writing transaction.
    PERFORM set_config('work_mem','64kB',true);
    WITH inserted AS (
      INSERT INTO consensus(claim,rating,deviation,volatility,matches)
      SELECT pg_temp.put_node(ARRAY[band_source,w_hyp,laplace_cp_id(12500+j)],c_mask),
             1750+(j%3)*20,40,0.06,games FROM generate_series(1,4097) j
      RETURNING claim
    )
    SELECT array_agg(claim) INTO tied FROM inserted;
    IF ARRAY(SELECT claim_id FROM laplace_leaderboard(ARRAY[w_hyp],c_mask::mask256,NULL,games,11,9,true)
             WITH ORDINALITY page WHERE predicate_id=w_hyp AND subject_id=band_source
             AND object_id IS NOT NULL AND octet_length(mask256_send(mask))=32 ORDER BY page.ordinality)
       IS DISTINCT FROM ARRAY(
         SELECT c.claim FROM consensus c WHERE c.claim=ANY(tied)
         ORDER BY c.matches DESC,laplace_confidence(c.rating,c.deviation,2::float8) DESC,c.claim
         LIMIT 11 OFFSET 9) THEN
      RAISE EXCEPTION 'binary leaderboard lost a boundary tie, carrier or endpoint';
    END IF;
    IF ARRAY(SELECT claim_id FROM laplace_leaderboard(ARRAY[w_hyp],NULL,NULL,games,5,3,false)
             WITH ORDINALITY page ORDER BY page.ordinality)
       IS DISTINCT FROM ARRAY(
         SELECT c.claim FROM consensus c WHERE c.claim=ANY(tied)
         ORDER BY laplace_confidence(c.rating,c.deviation,2::float8) DESC,c.matches DESC,c.claim
         LIMIT 5 OFFSET 3)
       OR EXISTS (SELECT FROM laplace_leaderboard('{}'::blake3[],NULL,NULL,games,1,0,false))
       OR EXISTS (SELECT FROM laplace_leaderboard(NULL::blake3[],laplace_mask256_slot('math_domain','computability'),
                                                 NULL,games,1,0,false)) THEN
      RAISE EXCEPTION 'binary predicate, mask or confidence ordering failed';
    END IF;
    IF ARRAY(SELECT id FROM laplace_leaderboard(ARRAY[2],4,2,games,160,NULL,NULL,true)
               WITH ORDINALITY page WHERE band=2 ORDER BY page.ordinality)
       IS DISTINCT FROM ARRAY(
         SELECT blake3_send(c.claim) FROM consensus c WHERE c.claim=ANY(tied)
         ORDER BY c.matches DESC,laplace_confidence(c.rating,c.deviation,2::float8) DESC,c.claim
         LIMIT 4 OFFSET 2) THEN
      RAISE EXCEPTION 'banded match-count page lost a qualified claim, tie or offset';
    END IF;
    IF ARRAY(SELECT id FROM laplace_leaderboard(ARRAY[2],13,5,games,160,NULL,NULL,false)
               WITH ORDINALITY page WHERE band=2 ORDER BY page.ordinality)
       IS DISTINCT FROM ARRAY(
         SELECT blake3_send(c.claim) FROM consensus c WHERE c.claim=ANY(tied)
         ORDER BY laplace_confidence(c.rating,c.deviation,2::float8) DESC,c.matches DESC,c.claim
         LIMIT 13 OFFSET 5) THEN
      RAISE EXCEPTION 'spilled predicate intersection changed confidence order';
    END IF;
    -- The definition page closes before any taxonomy winner. Other
    -- partitions already hold definition heads when that happens.
    WITH inserted AS (
      INSERT INTO consensus(claim,rating,deviation,volatility,matches)
      SELECT pg_temp.put_node(ARRAY[band_source,w_def,laplace_cp_id(12500+j)],c_mask),
             CASE WHEN j%5=0 THEN 1600 ELSE 2100 END,40,0.06,
             games+CASE WHEN j%5=0 THEN 2 ELSE 0 END FROM generate_series(1,513) j
      RETURNING claim
    )
    SELECT array_agg(claim) INTO tied FROM inserted;
    IF EXISTS (
      WITH actual AS (
        SELECT band,id,row_number() OVER (PARTITION BY band ORDER BY ordinality) pos
        FROM laplace_leaderboard(ARRAY[1,2],4,2,games,160,NULL,NULL,true) WITH ORDINALITY
      ), expected AS (
        SELECT CASE WHEN c.claim=ANY(tied) THEN 1 ELSE 2 END band,
               blake3_send(c.claim) id,
               row_number() OVER (PARTITION BY c.claim=ANY(tied)
                 ORDER BY c.matches DESC,laplace_confidence(c.rating,c.deviation,2::float8) DESC,c.claim)-2 pos
        FROM consensus c WHERE c.matches>=games
      )
      SELECT FROM actual a FULL JOIN (SELECT * FROM expected WHERE pos BETWEEN 1 AND 4) b
        USING (band,pos) WHERE a.id IS DISTINCT FROM b.id
    ) THEN
      RAISE EXCEPTION 'partition heads kept a closed band or skipped a visible winner';
    END IF;
    PERFORM set_config('work_mem',original_work_mem,true);
  END;
  SELECT count(*) FILTER (WHERE band = 1 AND band_name = 'definition'),
         count(*) FILTER (WHERE band = 2 AND band_name = 'taxonomy')
    INTO n_band1, n_band2
    FROM public.laplace_leaderboard(ARRAY[1, 2], 5, 0, 1, 160);
  IF n_band1 < 1 OR n_band2 < 1 THEN
    RAISE EXCEPTION 'laplace_leaderboard missing band 1/2 rows (b1=%, b2=%)', n_band1, n_band2;
  END IF;

  BEGIN
    PERFORM * FROM public.laplace_leaderboard(ARRAY[99], 5, 0, 1, 160);
    RAISE EXCEPTION 'laplace_leaderboard failed to reject unknown band 99';
  EXCEPTION WHEN invalid_parameter_value THEN NULL; END;

  -- 3. laplace_browse_entities: prefix exact + case_variant, entity_mask GIN, and invalid args fail loud
  SELECT count(*) FILTER (WHERE id = blake3_send(w_b) AND match_kind = 'exact'),
         count(*) FILTER (WHERE id = blake3_send(w_b_cap) AND match_kind = 'case_variant')
    INTO n_exact, n_var
    FROM public.laplace_browse_entities(NULL, NULL, tag || 'pancake', 25, 0, 160);
  IF n_exact <> 1 OR n_var <> 1 THEN
    RAISE EXCEPTION 'laplace_browse_entities prefix lookup failed (exact=%, var=%)', n_exact, n_var;
  END IF;

  -- Repeated words must not crowd a later segment out of discovery.
  IF NOT EXISTS (
      SELECT FROM public.laplace_browse_entities(NULL, NULL,
        repeat(tag || 'quasar ', 65) || tag || 'pancake', 25, 0, 160)
      WHERE id=blake3_send(w_b) AND match_kind='constituent') THEN
    RAISE EXCEPTION 'late query segment disappeared from browse';
  END IF;

  SELECT count(*) INTO n_mask
    FROM public.laplace_browse_entities(NULL, ARRAY[laplace_bank_bit('kind', 'claim')::int4], NULL, 25, 0, 160)
   WHERE (entity_mask & c_mask) <> 0;
  IF n_mask < 1 THEN
    RAISE EXCEPTION 'laplace_browse_entities mask_bits GIN scan returned 0 claim rows';
  END IF;

  BEGIN
    PERFORM * FROM public.laplace_browse_entities(NULL, ARRAY[99], NULL, 10, 0, 160);
    RAISE EXCEPTION 'laplace_browse_entities failed to reject out-of-range mask bit 99';
  EXCEPTION WHEN invalid_parameter_value THEN NULL; END;

  -- 4. laplace_lexical_resolve: 1-hop direct + 2-hop sense/synset-bridged claims, witnesses, labels & validation
  w_lex_sense := pg_temp.put_node(ARRAY[pg_temp.put_text('lexical'), laplace_cp_id(32), pg_temp.put_text('sense')]);
  IF w_lex_sense IS DISTINCT FROM laplace_text_id('lexical sense') THEN
    RAISE EXCEPTION 'test setup mismatch for lexical sense ID';
  END IF;
  w_lex_sense_node := pg_temp.put_node(ARRAY[w_lex_word, pg_temp.put_text('eng'), w_lex_synset], laplace_mask_slot('kind', 'tuple'));

  cl_lex_direct := pg_temp.put_node(ARRAY[w_lex_word, w_def, w_def_direct], c_mask);
  INSERT INTO consensus(claim, rating, deviation, volatility, matches)
    VALUES (cl_lex_direct, 2080.0, 40.0, 0.06, 5) ON CONFLICT DO NOTHING;
  INSERT INTO attestation(claim, witness, lineage, games, tokens, score, "position", trust)
    VALUES (cl_lex_direct, w_w1, NULL, 2, 2, 1.0, 1, NULL),
           (cl_lex_direct, w_w2, NULL, 3, 3, 1.0, 1, NULL)
    ON CONFLICT DO NOTHING;

  cl_lex_bridge := pg_temp.put_node(ARRAY[w_lex_word, w_lex_sense, w_lex_sense_node], c_mask);
  INSERT INTO consensus(claim, rating, deviation, volatility, matches)
    VALUES (cl_lex_bridge, 2000.0, 45.0, 0.06, 3) ON CONFLICT DO NOTHING;

  cl_lex_syn_def := pg_temp.put_node(ARRAY[w_lex_synset, w_def, w_def_syn], c_mask);
  INSERT INTO consensus(claim, rating, deviation, volatility, matches)
    VALUES (cl_lex_syn_def, 2040.0, 42.0, 0.06, 4) ON CONFLICT DO NOTHING;

  cl_lex_sense_syn := pg_temp.put_node(ARRAY[w_lex_sense_node, w_syn_rel, w_syn_peer], c_mask);
  INSERT INTO consensus(claim, rating, deviation, volatility, matches)
    VALUES (cl_lex_sense_syn, 1960.0, 50.0, 0.06, 2) ON CONFLICT DO NOTHING;

  SELECT count(*) FILTER (WHERE hop = 1 AND via_claim IS NULL AND claim = blake3_send(cl_lex_direct)
                            AND relation_label = 'definition' AND target_label = tag || 'directdef'),
         count(*) FILTER (WHERE hop = 2 AND via_claim = blake3_send(cl_lex_bridge)
                            AND ((claim = blake3_send(cl_lex_syn_def) AND target_label = tag || 'synsetdef')
                              OR (claim = blake3_send(cl_lex_sense_syn) AND relation_label = 'synonym' AND target_label = tag || 'hound')))
    INTO n_hop1, n_hop2
    FROM public.laplace_lexical_resolve(blake3_send(w_lex_word), ARRAY['definition', 'synonym'], 20, 0);
  IF n_hop1 <> 1 OR n_hop2 <> 2 THEN
    RAISE EXCEPTION 'laplace_lexical_resolve failed 1-hop/2-hop resolution (hop1=%, hop2=%)', n_hop1, n_hop2;
  END IF;

  SELECT witnesses INTO lex_wits
    FROM public.laplace_lexical_resolve(blake3_send(w_lex_word), ARRAY['definition'], 20, 0)
   WHERE claim = blake3_send(cl_lex_direct) LIMIT 1;
  IF lex_wits IS DISTINCT FROM 2 THEN
    RAISE EXCEPTION 'laplace_lexical_resolve expected 2 distinct witnesses, got %', lex_wits;
  END IF;

  SELECT max(octet_length(target_label)) INTO lex_max_len
    FROM public.laplace_lexical_resolve(blake3_send(w_lex_word), ARRAY['definition'], 20, 6);
  IF lex_max_len > 6 THEN
    RAISE EXCEPTION 'laplace_lexical_resolve exceeded max_text=6 (got %)', lex_max_len;
  END IF;

  BEGIN
    PERFORM * FROM public.laplace_lexical_resolve(E'\\x0102'::bytea, ARRAY['definition'], 10, 0);
    RAISE EXCEPTION 'laplace_lexical_resolve failed to reject short term bytea';
  EXCEPTION WHEN invalid_binary_representation THEN NULL; END;

  BEGIN
    PERFORM * FROM public.laplace_lexical_resolve(blake3_send(w_lex_word), ARRAY['definition'], -1, 0);
    RAISE EXCEPTION 'laplace_lexical_resolve failed to reject negative lim';
  EXCEPTION WHEN invalid_parameter_value THEN NULL; END;

  -- 5. laplace_taxonomy_tree: multi-depth up & down (explicit hyponym + inverse hypernym), caps & validation
  cl := pg_temp.put_node(ARRAY[w_tax_root, w_hyp, w_tax_up1], c_mask);
  INSERT INTO consensus(claim, rating, deviation, volatility, matches)
    VALUES (cl, 2050.0, 40.0, 0.06, 4) ON CONFLICT DO NOTHING;
  cl := pg_temp.put_node(ARRAY[w_tax_up1, w_hyp, w_tax_up2], c_mask);
  INSERT INTO consensus(claim, rating, deviation, volatility, matches)
    VALUES (cl, 2020.0, 45.0, 0.06, 3) ON CONFLICT DO NOTHING;
  cl := pg_temp.put_node(ARRAY[w_tax_root, w_hyponym, w_tax_dn1], c_mask);
  INSERT INTO consensus(claim, rating, deviation, volatility, matches)
    VALUES (cl, 1980.0, 45.0, 0.06, 3) ON CONFLICT DO NOTHING;
  cl := pg_temp.put_node(ARRAY[w_tax_dn1, w_hyponym, w_tax_dn2], c_mask);
  INSERT INTO consensus(claim, rating, deviation, volatility, matches)
    VALUES (cl, 1940.0, 50.0, 0.06, 2) ON CONFLICT DO NOTHING;
  cl := pg_temp.put_node(ARRAY[w_tax_dn_inv, w_hyp, w_tax_root], c_mask);
  INSERT INTO consensus(claim, rating, deviation, volatility, matches)
    VALUES (cl, 1960.0, 48.0, 0.06, 2) ON CONFLICT DO NOTHING;

  SELECT count(*) FILTER (WHERE direction = 'self' AND depth = 0 AND parent IS NULL AND child = blake3_send(w_tax_root)),
         count(*) FILTER (WHERE direction = 'up' AND ((depth = 1 AND parent = blake3_send(w_tax_root) AND child_label = tag || 'canid')
                                                   OR (depth = 2 AND parent = blake3_send(w_tax_up1) AND child_label = tag || 'mammal'))),
         count(*) FILTER (WHERE direction = 'down' AND ((depth = 1 AND child_label = tag || 'terrier')
                                                     OR (depth = 1 AND child_label = tag || 'poodle')
                                                     OR (depth = 2 AND parent = blake3_send(w_tax_dn1) AND child_label = tag || 'beagle')))
    INTO n_tax_self, n_tax_up, n_tax_down
    FROM public.laplace_taxonomy_tree(blake3_send(w_tax_root), ARRAY['hypernym'], ARRAY['hyponym'], 3, 64, 160);
  IF n_tax_self <> 1 OR n_tax_up <> 2 OR n_tax_down <> 3 THEN
    RAISE EXCEPTION 'laplace_taxonomy_tree mismatch (self=%, up=%, down=%)', n_tax_self, n_tax_up, n_tax_down;
  END IF;

  SELECT max(depth), count(*) INTO n_tax_max_d, n_tax_capped
    FROM public.laplace_taxonomy_tree(blake3_send(w_tax_root), ARRAY['hypernym'], ARRAY['hyponym'], 1, 3, 160);
  IF n_tax_max_d > 1 OR n_tax_capped > 3 THEN
    RAISE EXCEPTION 'laplace_taxonomy_tree failed depth/node bounds (max_d=%, count=%)', n_tax_max_d, n_tax_capped;
  END IF;

  DECLARE
    prev_id blake3 := w_tax_up2;
    next_id blake3;
  BEGIN
    FOR i IN 3..7 LOOP
      next_id := pg_temp.put_text(tag || 'ancestor' || i);
      cl := pg_temp.put_node(ARRAY[prev_id,w_hyp,next_id],c_mask);
      INSERT INTO consensus VALUES (cl,2020,45,0.06,3);
      prev_id := next_id;
    END LOOP;
    IF NOT EXISTS(SELECT FROM public.laplace_taxonomy_tree(blake3_send(w_tax_root), ARRAY['hypernym'], ARRAY['hyponym'],7,64,160)
                  WHERE direction='up' AND depth=7 AND child=blake3_send(next_id))
    OR EXISTS(SELECT FROM public.laplace_taxonomy_tree(blake3_send(w_tax_root), ARRAY['hypernym'], ARRAY['hyponym'],6,64,160)
              WHERE child=blake3_send(next_id)) THEN
      RAISE EXCEPTION 'taxonomy lost or exceeded requested depth';
    END IF;
  END;

  BEGIN
    PERFORM * FROM public.laplace_taxonomy_tree(blake3_send(w_tax_root), ARRAY['hypernym'], ARRAY['hyponym'], 0, 64, 160);
    RAISE EXCEPTION 'laplace_taxonomy_tree failed to reject max_depth=0';
  EXCEPTION WHEN invalid_parameter_value THEN NULL; END;

  BEGIN
    PERFORM * FROM public.laplace_taxonomy_tree(blake3_send(w_tax_root), ARRAY['hypernym'], ARRAY['hyponym'], 2, 0, 160);
    RAISE EXCEPTION 'laplace_taxonomy_tree failed to reject max_nodes=0';
  EXCEPTION WHEN invalid_parameter_value THEN NULL; END;

  -- 6. laplace_chess_player: 2-vertex + 3-vertex FIDE seats, RLE date '2026.11.11', replayable + unreplayable records, validation
  DECLARE
    t_mask bigint := laplace_mask_slot('kind', 'tuple');
    m_tuple double precision := 3221225473.0; -- (LP_SAID_TUPLE << 30) | 1
    cp_dash blake3 := laplace_cp_id(45);      -- '-'
    cp_one  blake3 := laplace_cp_id(49);      -- '1'
    cp_eq   blake3 := laplace_cp_id(61);      -- '='
    w_fide_tag blake3 := pg_temp.put_text('FIDE');
    w_fide_num blake3 := pg_temp.put_text('9988776');
    w_fide_node blake3 := pg_temp.put_node(ARRAY[w_fide_tag, w_fide_num], t_mask);
    w_alice blake3 := pg_temp.put_text(tag || 'alice');
    w_alice_alias blake3 := pg_temp.put_text(tag || 'alicefide');
    w_bob blake3 := pg_temp.put_text(tag || 'bob');
    w_elo1 blake3 := pg_temp.put_text('2850');
    w_elo2 blake3 := pg_temp.put_text('2790');
    w_elo3 blake3 := pg_temp.put_text('2910');
    w_ev blake3 := pg_temp.put_text(tag || 'championship');
    w_eco1 blake3 := pg_temp.put_text('C65');
    w_eco2 blake3 := pg_temp.put_text('B10');
    w_y26 blake3 := pg_temp.put_text('2026');
    w_m11 blake3 := pg_temp.put_text('11', t_mask); -- also marked tuple to test exact-text realization over [1 x 2]
    w_d28 blake3 := pg_temp.put_text('28');
    w_date1 blake3 := pg_temp.put_node(ARRAY[w_y26, w_m11, w_m11], t_mask);
    w_date2 blake3 := pg_temp.put_node(ARRAY[w_y26, w_m11, w_d28], t_mask);
    w_seat_a blake3 := pg_temp.put_node(ARRAY[w_alice, w_elo1], t_mask);
    w_seat_b blake3 := pg_temp.put_node(ARRAY[w_bob, w_elo2], t_mask);
    w_seat_af blake3;
    w_pair1 blake3;
    w_pair2 blake3;
    w_meta1 blake3;
    w_meta2 blake3;
    w_line1 blake3 := pg_temp.put_text(tag || 'line1');
    w_raw2 blake3 := pg_temp.put_text(tag || 'raw2');
    w_rec1 blake3;
    w_rec2 blake3;
    p_geom geometry;
    res_j jsonb;
  BEGIN
    -- 3-vertex FIDE seat [fide_node(TUPLE), alice_alias, 2910]
    w_seat_af := laplace_compose(ARRAY[w_fide_node, w_alice_alias, w_elo3]);
    p_geom := laplace_path(ARRAY[w_fide_node, w_alice_alias, w_elo3]);
    p_geom := ST_SetPoint(p_geom, 0, ST_MakePoint(ST_X(ST_PointN(p_geom, 1)), ST_Y(ST_PointN(p_geom, 1)), ST_Z(ST_PointN(p_geom, 1)), m_tuple));
    INSERT INTO entity (id, coord, hilbert, mask)
      SELECT w_seat_af, coord, hilbert, t_mask FROM entity WHERE id = w_seat_a ON CONFLICT DO NOTHING;
    INSERT INTO physicality (entity, tier, path, mask) VALUES (w_seat_af, 3, p_geom, t_mask) ON CONFLICT DO NOTHING;

    -- Seat pair 1: [seat_a(TUPLE), seat_b(TUPLE)]
    w_pair1 := laplace_compose(ARRAY[w_seat_a, w_seat_b]);
    p_geom := laplace_path(ARRAY[w_seat_a, w_seat_b]);
    p_geom := ST_SetPoint(p_geom, 0, ST_MakePoint(ST_X(ST_PointN(p_geom, 1)), ST_Y(ST_PointN(p_geom, 1)), ST_Z(ST_PointN(p_geom, 1)), m_tuple));
    p_geom := ST_SetPoint(p_geom, 1, ST_MakePoint(ST_X(ST_PointN(p_geom, 2)), ST_Y(ST_PointN(p_geom, 2)), ST_Z(ST_PointN(p_geom, 2)), m_tuple));
    INSERT INTO entity (id, coord, hilbert, mask)
      SELECT w_pair1, coord, hilbert, t_mask FROM entity WHERE id = w_seat_a ON CONFLICT DO NOTHING;
    INSERT INTO physicality (entity, tier, path, mask) VALUES (w_pair1, 4, p_geom, t_mask) ON CONFLICT DO NOTHING;

    -- Seat pair 2: [seat_b(TUPLE), seat_af(TUPLE)]
    w_pair2 := laplace_compose(ARRAY[w_seat_b, w_seat_af]);
    p_geom := laplace_path(ARRAY[w_seat_b, w_seat_af]);
    p_geom := ST_SetPoint(p_geom, 0, ST_MakePoint(ST_X(ST_PointN(p_geom, 1)), ST_Y(ST_PointN(p_geom, 1)), ST_Z(ST_PointN(p_geom, 1)), m_tuple));
    p_geom := ST_SetPoint(p_geom, 1, ST_MakePoint(ST_X(ST_PointN(p_geom, 2)), ST_Y(ST_PointN(p_geom, 2)), ST_Z(ST_PointN(p_geom, 2)), m_tuple));
    INSERT INTO entity (id, coord, hilbert, mask)
      SELECT w_pair2, coord, hilbert, t_mask FROM entity WHERE id = w_seat_a ON CONFLICT DO NOTHING;
    INSERT INTO physicality (entity, tier, path, mask) VALUES (w_pair2, 4, p_geom, t_mask) ON CONFLICT DO NOTHING;

    -- Meta 1 (White wins, date 2026.11.11)
    w_meta1 := laplace_compose(ARRAY[w_pair1, cp_one, w_date1, w_ev, cp_dash, cp_dash, w_eco1, cp_dash, cp_dash, cp_dash]);
    p_geom := laplace_path(ARRAY[w_pair1, cp_one, w_date1, w_ev, cp_dash, cp_dash, w_eco1, cp_dash, cp_dash, cp_dash]);
    p_geom := ST_SetPoint(p_geom, 0, ST_MakePoint(ST_X(ST_PointN(p_geom, 1)), ST_Y(ST_PointN(p_geom, 1)), ST_Z(ST_PointN(p_geom, 1)), m_tuple));
    INSERT INTO entity (id, coord, hilbert, mask)
      SELECT w_meta1, coord, hilbert, t_mask FROM entity WHERE id = w_seat_a ON CONFLICT DO NOTHING;
    INSERT INTO physicality (entity, tier, path, mask) VALUES (w_meta1, 5, p_geom, t_mask) ON CONFLICT DO NOTHING;

    -- Meta 2 (Draw, date 2026.11.28)
    w_meta2 := laplace_compose(ARRAY[w_pair2, cp_eq, w_date2, w_ev, cp_dash, cp_dash, w_eco2, cp_dash, cp_dash, cp_dash]);
    p_geom := laplace_path(ARRAY[w_pair2, cp_eq, w_date2, w_ev, cp_dash, cp_dash, w_eco2, cp_dash, cp_dash, cp_dash]);
    p_geom := ST_SetPoint(p_geom, 0, ST_MakePoint(ST_X(ST_PointN(p_geom, 1)), ST_Y(ST_PointN(p_geom, 1)), ST_Z(ST_PointN(p_geom, 1)), m_tuple));
    INSERT INTO entity (id, coord, hilbert, mask)
      SELECT w_meta2, coord, hilbert, t_mask FROM entity WHERE id = w_seat_a ON CONFLICT DO NOTHING;
    INSERT INTO physicality (entity, tier, path, mask) VALUES (w_meta2, 5, p_geom, t_mask) ON CONFLICT DO NOTHING;

    -- Game rec 1: [line1, meta1(TUPLE)] (replays = true)
    w_rec1 := laplace_compose(ARRAY[w_line1, w_meta1]);
    p_geom := laplace_path(ARRAY[w_line1, w_meta1]);
    p_geom := ST_SetPoint(p_geom, 1, ST_MakePoint(ST_X(ST_PointN(p_geom, 2)), ST_Y(ST_PointN(p_geom, 2)), ST_Z(ST_PointN(p_geom, 2)), m_tuple));
    INSERT INTO entity (id, coord, hilbert, mask)
      SELECT w_rec1, coord, hilbert, 0 FROM entity WHERE id = w_seat_a ON CONFLICT DO NOTHING;
    INSERT INTO physicality (entity, tier, path, mask) VALUES (w_rec1, 6, p_geom, 0::bigint) ON CONFLICT DO NOTHING;

    -- Game rec 2: [meta2(TUPLE), raw2] (replays = false)
    w_rec2 := laplace_compose(ARRAY[w_meta2, w_raw2]);
    p_geom := laplace_path(ARRAY[w_meta2, w_raw2]);
    p_geom := ST_SetPoint(p_geom, 0, ST_MakePoint(ST_X(ST_PointN(p_geom, 1)), ST_Y(ST_PointN(p_geom, 1)), ST_Z(ST_PointN(p_geom, 1)), m_tuple));
    INSERT INTO entity (id, coord, hilbert, mask)
      SELECT w_rec2, coord, hilbert, 0 FROM entity WHERE id = w_seat_a ON CONFLICT DO NOTHING;
    INSERT INTO physicality (entity, tier, path, mask) VALUES (w_rec2, 6, p_geom, 0::bigint) ON CONFLICT DO NOTHING;

    -- No first-page or depth sample establishes that a witness has no games.
    -- Only the ninth record is a game, behind more than twelve carrier levels.
    -- w_rec1 is stored too, but has no active witness in this check.
    DECLARE
      children blake3[];
      node_id blake3;
      vertex geometry;
      roster jsonb;
    BEGIN
      SELECT array_agg(pg_temp.put_text(tag || 'irrelevant' || i) ORDER BY i)
        INTO children FROM generate_series(1,8) i;
      node_id := pg_temp.put_node(children || ARRAY[w_rec2]);
      SELECT path INTO STRICT p_geom FROM physicality WHERE entity=node_id;
      FOR k IN 0..8 LOOP
        vertex := ST_PointN(p_geom,k+1);
        p_geom := ST_SetPoint(p_geom,k,ST_MakePoint(ST_X(vertex),ST_Y(vertex),ST_Z(vertex),2147483649.0));
      END LOOP;
      UPDATE physicality SET path=p_geom WHERE entity=node_id;
      FOR k IN 1..14 LOOP
        node_id := pg_temp.put_node(ARRAY[node_id,pg_temp.put_text(tag || 'group' || k)]);
        SELECT path INTO STRICT p_geom FROM physicality WHERE entity=node_id;
        vertex := ST_PointN(p_geom,1);
        UPDATE physicality SET path=ST_SetPoint(p_geom,0,ST_MakePoint(ST_X(vertex),ST_Y(vertex),ST_Z(vertex),5368709121.0))
          WHERE entity=node_id;
      END LOOP;
      INSERT INTO attestation(claim,witness,lineage,games,tokens,score,"position",trust)
        VALUES (node_id,node_id,NULL,0,0,0,NULL,0.90);
      roster := public.laplace_chess_players(NULL,25,0)::jsonb;
      IF NOT EXISTS (SELECT FROM jsonb_array_elements(roster->'players') p
                     WHERE p->>'name'=tag || 'bob' AND (p->>'games')::int=1) THEN
        RAISE EXCEPTION 'missed late raw record or counted unwitnessed replay: %',roster;
      END IF;
      -- The same occurrence appears under two unchanged container links
      -- without a RECORD there. Its later RECORD use must still be checked.
      CREATE TEMP TABLE roster_roots AS
        SELECT node_id AS played, tag || 'bob' AS player,
               pg_temp.put_node(ARRAY[pg_temp.put_node(ARRAY[w_rec2,children[1]]),children[2]]) AS original,
               pg_temp.put_node(ARRAY[pg_temp.put_node(ARRAY[w_rec2,children[3]]),children[4]]) AS replacement;
      DELETE FROM attestation WHERE claim=node_id AND witness=node_id;
      roster := public.laplace_chess_players(NULL,25,0)::jsonb;
      IF EXISTS (SELECT FROM jsonb_array_elements(roster->'players') p
                 WHERE p->>'name'=tag || 'bob' AND (p->>'games')::int>0) THEN
        RAISE EXCEPTION 'withdrawn witness retained in roster';
      END IF;
      roster := public.laplace_chess_players(tag || 'bob',25,0)::jsonb;
      IF EXISTS (SELECT FROM jsonb_array_elements(roster->'players') p
                 WHERE p->>'name'=tag || 'bob' AND (p->>'games')::int>0) THEN
        RAISE EXCEPTION 'search resurrected an unwitnessed game from a stale seat';
      END IF;
    END;

    res_j := public.laplace_chess_player(
      ARRAY[blake3_send(w_alice), blake3_send(w_alice_alias)],
      blake3_send(w_fide_node), 25, 0, 25)::jsonb;

    IF public.laplace_chess_player(ARRAY[blake3_send(w_alice),blake3_send(w_alice_alias)],
          blake3_send(w_fide_node),601,0,601)::jsonb IS DISTINCT FROM res_j THEN
      RAISE EXCEPTION 'a larger complete page changed player evidence';
    END IF;
    IF (res_j->>'games_complete')::boolean IS NOT TRUE
       OR (res_j->'overall'->>'games')::int <> 2
       OR (res_j->'overall'->>'wins')::int <> 1
       OR (res_j->'overall'->>'draws')::int <> 1
       OR (res_j->'overall'->>'losses')::int <> 0
       OR (res_j->'as_white'->>'wins')::int <> 1
       OR (res_j->'as_black'->>'draws')::int <> 1
       OR (res_j->>'peak_rating')::int <> 2910
       OR (res_j->>'opponents_total')::int <> 1
       OR (res_j->'opponents'->0->>'name') <> (tag || 'bob')
       OR jsonb_array_length(res_j->'games') <> 2
       OR (res_j->'games'->0->>'date') <> '2026.11.28'
       OR (res_j->'games'->0->>'replays')::boolean IS NOT FALSE
       OR (res_j->'games'->0->>'line') IS NOT NULL
       OR (res_j->'games'->0->>'outcome')::int <> 1
       OR (res_j->'games'->1->>'date') <> '2026.11.11'
       OR (res_j->'games'->1->>'replays')::boolean IS NOT TRUE
       OR (res_j->'games'->1->>'outcome')::int <> 2
       OR (res_j->'games'->1->>'eco') <> 'C65'
       OR jsonb_array_length(res_j->'alias_counts') <> 2 THEN
      RAISE EXCEPTION 'laplace_chess_player mismatch: %', res_j::text;
    END IF;

    BEGIN
      PERFORM public.laplace_chess_player(ARRAY[]::bytea[], NULL, 25, 0, 25);
      RAISE EXCEPTION 'laplace_chess_player failed to reject empty name_ids';
    EXCEPTION WHEN invalid_parameter_value THEN NULL; END;

    BEGIN
      PERFORM public.laplace_chess_player(ARRAY[E'\\x0102'::bytea], NULL, 25, 0, 25);
      RAISE EXCEPTION 'laplace_chess_player failed to reject short name_id';
    EXCEPTION WHEN invalid_binary_representation THEN NULL; END;

    BEGIN
      PERFORM public.laplace_chess_player(ARRAY[blake3_send(w_alice)], NULL, 0, 0, 25);
      RAISE EXCEPTION 'laplace_chess_player failed to reject lim=0';
    EXCEPTION WHEN invalid_parameter_value THEN NULL; END;

    BEGIN
      PERFORM public.laplace_chess_player(ARRAY[blake3_send(w_alice)], NULL, 25, -1, 25);
      RAISE EXCEPTION 'laplace_chess_player failed to reject negative off';
    EXCEPTION WHEN invalid_parameter_value THEN NULL; END;

    -- 6b. Self-play deduplication: same player in both seats must count once in overall/opponents/total/games
    DECLARE
      w_sf blake3 := pg_temp.put_text(tag || 'stockfish_sp');
      w_seat_sf blake3;
      w_pair_sf blake3;
      w_meta_sf blake3;
      w_rec_sf blake3;
      w_rec_sf_study blake3;
      w_raw_study blake3 := pg_temp.put_text(tag || 'raw_study');
      m_tuple_run2 double precision := 3221225474.0; -- (LP_SAID_TUPLE << 30) | 2 (RLE self-play pair)
      m_metadata double precision := 4294967297.0; -- (LP_SAID_METADATA << 30) | 1
      sf_j jsonb;
    BEGIN
      w_seat_sf := pg_temp.put_node(ARRAY[w_sf, cp_dash], t_mask);

      w_pair_sf := laplace_compose(ARRAY[w_seat_sf, w_seat_sf]);
      p_geom := laplace_path(ARRAY[w_seat_sf, w_seat_sf]);
      IF ST_GeometryType(p_geom) = 'ST_Point' THEN
        p_geom := ST_MakePoint(ST_X(p_geom), ST_Y(p_geom), ST_Z(p_geom), m_tuple_run2);
      ELSE
        p_geom := ST_SetPoint(p_geom, 0, ST_MakePoint(ST_X(ST_PointN(p_geom, 1)), ST_Y(ST_PointN(p_geom, 1)), ST_Z(ST_PointN(p_geom, 1)), m_tuple));
        p_geom := ST_SetPoint(p_geom, 1, ST_MakePoint(ST_X(ST_PointN(p_geom, 2)), ST_Y(ST_PointN(p_geom, 2)), ST_Z(ST_PointN(p_geom, 2)), m_tuple));
      END IF;
      INSERT INTO entity (id, coord, hilbert, mask)
        SELECT w_pair_sf, coord, hilbert, t_mask FROM entity WHERE id = w_seat_a ON CONFLICT DO NOTHING;
      INSERT INTO physicality (entity, tier, path, mask)
        VALUES (w_pair_sf, 4, p_geom, t_mask) ON CONFLICT DO NOTHING;

      w_meta_sf := laplace_compose(ARRAY[w_pair_sf, cp_eq, w_date1, cp_dash, cp_dash, cp_dash, w_eco1, cp_dash, cp_dash, cp_dash]);
      p_geom := laplace_path(ARRAY[w_pair_sf, cp_eq, w_date1, cp_dash, cp_dash, cp_dash, w_eco1, cp_dash, cp_dash, cp_dash]);
      p_geom := ST_SetPoint(p_geom, 0, ST_MakePoint(ST_X(ST_PointN(p_geom, 1)), ST_Y(ST_PointN(p_geom, 1)), ST_Z(ST_PointN(p_geom, 1)), m_tuple));
      INSERT INTO entity (id, coord, hilbert, mask)
        SELECT w_meta_sf, coord, hilbert, t_mask FROM entity WHERE id = w_seat_a ON CONFLICT DO NOTHING;
      INSERT INTO physicality (entity, tier, path, mask)
        VALUES (w_meta_sf, 5, p_geom, t_mask) ON CONFLICT DO NOTHING;

      w_rec_sf := laplace_compose(ARRAY[w_meta_sf, w_raw2]);
      p_geom := laplace_path(ARRAY[w_meta_sf, w_raw2]);
      p_geom := ST_SetPoint(p_geom, 0, ST_MakePoint(ST_X(ST_PointN(p_geom, 1)), ST_Y(ST_PointN(p_geom, 1)), ST_Z(ST_PointN(p_geom, 1)), m_tuple));
      INSERT INTO entity (id, coord, hilbert, mask)
        SELECT w_rec_sf, coord, hilbert, 0 FROM entity WHERE id = w_seat_a ON CONFLICT DO NOTHING;
      INSERT INTO physicality (entity, tier, path, mask)
        VALUES (w_rec_sf, 6, p_geom, 0::bigint) ON CONFLICT DO NOTHING;

      -- Study/opening-book record (LP_SAID_METADATA) for the same player must NOT be counted as a competitive played game.
      w_rec_sf_study := laplace_compose(ARRAY[w_meta_sf, w_raw_study]);
      p_geom := laplace_path(ARRAY[w_meta_sf, w_raw_study]);
      p_geom := ST_SetPoint(p_geom, 0, ST_MakePoint(ST_X(ST_PointN(p_geom, 1)), ST_Y(ST_PointN(p_geom, 1)), ST_Z(ST_PointN(p_geom, 1)), m_metadata));
      INSERT INTO entity (id, coord, hilbert, mask)
        SELECT w_rec_sf_study, coord, hilbert, 0 FROM entity WHERE id = w_seat_a ON CONFLICT DO NOTHING;
      INSERT INTO physicality (entity, tier, path, mask)
        VALUES (w_rec_sf_study, 6, p_geom, 0::bigint) ON CONFLICT DO NOTHING;

      sf_j := public.laplace_chess_player(ARRAY[blake3_send(w_sf)], NULL, 25, 0, 25)::jsonb;
      IF (sf_j->'overall'->>'games')::int <> 1
         OR (sf_j->'overall'->>'draws')::int <> 1
         OR (sf_j->'as_white'->>'games')::int <> 1
         OR (sf_j->'as_black'->>'games')::int <> 1
         OR (sf_j->>'total')::int <> 1
         OR jsonb_array_length(sf_j->'games') <> 1
         OR (sf_j->'games'->0->>'both_sides')::boolean IS NOT TRUE
         OR (sf_j->'opponents'->0->>'games')::int <> 1 THEN
        RAISE EXCEPTION 'laplace_chess_player self-play/study dedup failed: %', sf_j::text;
      END IF;
    END;

    -- 6c. Unbounded full scan (-1) and confidence-sorted testimony in laplace_entity_claims / laplace_claim_testimony_labeled
    DECLARE
      n_all_claims int;
      n_all_testimony int;
      top_conf double precision;
      min_conf double precision;
    BEGIN
      SELECT count(*) INTO n_all_claims
      FROM public.laplace_entity_claims(ARRAY[blake3_send(w_a)], 1::smallint, -1, false, false, 160);
      SELECT count(*), max(confidence), min(confidence) INTO n_all_testimony, top_conf, min_conf
      FROM public.laplace_claim_testimony_labeled(ARRAY[blake3_send(w_a)], 0::smallint, -1, false, 160);
      IF n_all_claims < 1 OR n_all_testimony < 1 THEN
        RAISE EXCEPTION 'unbounded (-1) scan returned empty (claims=%, testimony=%)', n_all_claims, n_all_testimony;
      END IF;
      DECLARE
        first_conf double precision;
      BEGIN
        SELECT confidence INTO first_conf
        FROM public.laplace_claim_testimony_labeled(ARRAY[blake3_send(w_a)], 0::smallint, 1, false, 160)
        LIMIT 1;
        IF first_conf < top_conf - 1e-12 THEN
          RAISE EXCEPTION 'laplace_claim_testimony_labeled(lim=1) did not return highest-confidence row (got %, max %)', first_conf, top_conf;
        END IF;
      END;
    END;

    -- 6d. laplace_graph_walk pre-fanout edge-family, tier-bound, and min_witnesses filters
    DECLARE
      gw_cons int;
      gw_path int;
      gw_w2 int;
      gw_t1 int;
    BEGIN
      -- Consensus-only walk returns consensus peers with zero path edges even at fanout=2
      SELECT count(*) FILTER (WHERE kind = 'consensus'),
             count(*) FILTER (WHERE kind = 'path')
        INTO gw_cons, gw_path
        FROM public.laplace_graph_walk(w_a, 2, 2, 32, ARRAY['consensus'], NULL::smallint, NULL::smallint, 0::bigint);
      IF gw_cons < 1 OR gw_path <> 0 THEN
        RAISE EXCEPTION 'laplace_graph_walk consensus-only failed (cons=%, path=%)', gw_cons, gw_path;
      END IF;

      -- min_witnesses=2 keeps cl_hyp (2 witnesses) and drops 1-witness/0-witness claims
      SELECT count(*) INTO gw_w2
        FROM public.laplace_graph_walk(w_a, 1, 8, 32, ARRAY['consensus'], NULL::smallint, NULL::smallint, 2::bigint)
       WHERE claim_id = cl_hyp;
      IF gw_w2 <> 1 THEN
        RAISE EXCEPTION 'laplace_graph_walk min_witnesses=2 missed 2-witness claim cl_hyp (got %)', gw_w2;
      END IF;

      -- min_tier=1 excludes Tier-0 codepoints while keeping Tier-1+ targets
      SELECT count(*) INTO gw_t1
        FROM public.laplace_graph_walk(w_a, 1, 8, 32, ARRAY['path'], 1::smallint, 3::smallint, 0::bigint)
       WHERE laplace_codepoint(target_id) IS NOT NULL;
      IF gw_t1 <> 0 THEN
        RAISE EXCEPTION 'laplace_graph_walk min_tier=1 leaked Tier-0 atoms (got %)', gw_t1;
      END IF;

      -- Fail loud on invalid family, empty family array, inverted tier range, negative min_witnesses
      BEGIN
        PERFORM * FROM public.laplace_graph_walk(w_a, 1, 4, 16, ARRAY['bogus_family'], NULL::smallint, NULL::smallint, 0::bigint);
        RAISE EXCEPTION 'laplace_graph_walk failed to reject unknown family';
      EXCEPTION WHEN invalid_parameter_value THEN NULL;
      END;
      BEGIN
        PERFORM * FROM public.laplace_graph_walk(w_a, 1, 4, 16, ARRAY[]::text[], NULL::smallint, NULL::smallint, 0::bigint);
        RAISE EXCEPTION 'laplace_graph_walk failed to reject empty families';
      EXCEPTION WHEN invalid_parameter_value THEN NULL;
      END;
      BEGIN
        PERFORM * FROM public.laplace_graph_walk(w_a, 1, 4, 16, NULL::text[], 3::smallint, 1::smallint, 0::bigint);
        RAISE EXCEPTION 'laplace_graph_walk failed to reject min_tier > max_tier';
      EXCEPTION WHEN invalid_parameter_value THEN NULL;
      END;
      BEGIN
        PERFORM * FROM public.laplace_graph_walk(w_a, 1, 4, 16, NULL::text[], NULL::smallint, NULL::smallint, -1::bigint);
        RAISE EXCEPTION 'laplace_graph_walk failed to reject negative min_witnesses';
      EXCEPTION WHEN invalid_parameter_value THEN NULL;
      END;

      -- 6e. Artery-first routing & predicate diversification:
      -- Add 1 high-standing definition claim alongside w_a's 20 hypernym claims.
      -- At fan=4 on default (all-family) walk, hop 1 MUST include both predicates (definition + hypernym)
      -- and MUST NOT burn hop-1 slots on Tier-0 single-character spelling capillaries.
      DECLARE
        w_def_peer blake3 := pg_temp.put_text(tag || 'defartery');
        cl_def_art blake3 := pg_temp.put_node(ARRAY[w_a, w_def, w_def_peer], c_mask);
        n_div_preds int;
        n_t0_hop1 int;
      BEGIN
        INSERT INTO consensus(claim, rating, deviation, volatility, matches)
          VALUES (cl_def_art, 1790.0, 55.0, 0.06, 2) ON CONFLICT DO NOTHING;
        INSERT INTO attestation(claim, witness, lineage, games, tokens, score, "position", trust)
          VALUES (cl_def_art, w_w1, NULL, 1, 1, 1.0, 1, NULL) ON CONFLICT DO NOTHING;
        -- Also attest one hypernym claim so both have witness rows for induced()
        SELECT count(DISTINCT predicate_id) FILTER (WHERE kind = 'consensus'),
               count(*) FILTER (WHERE target_hop = 1 AND laplace_codepoint(target_id) IS NOT NULL)
          INTO n_div_preds, n_t0_hop1
          FROM public.laplace_graph_walk(w_a, 1, 4, 32);
        IF n_div_preds < 2 THEN
          RAISE EXCEPTION 'laplace_graph_walk did not diversify distinct predicates on hop 1 (preds=%)', n_div_preds;
        END IF;
        IF n_t0_hop1 <> 0 THEN
          RAISE EXCEPTION 'laplace_graph_walk leaked Tier-0 character capillaries into hop 1 when arteries filled fan (t0=%)', n_t0_hop1;
        END IF;
      END;

      -- 6f. Witness trunk -> LP_SAID_HOLDS shard -> LP_SAID_RECORD attested claims (ATOMIC10X shape)
      --     AND O(1) laplace_preview_labels on witness trunk, file, collection, holds shard, and large record.
      DECLARE
        m_meta_v double precision := 4294967297.0;  -- (LP_SAID_METADATA << 30) | 1
        m_holds_v double precision := 5368709121.0; -- (LP_SAID_HOLDS << 30) | 1
        m_rec_v double precision := 2147483649.0;   -- (LP_SAID_RECORD << 30) | 1
        w_src_name blake3 := pg_temp.put_text(tag || 'CorpusX');
        w_p1 blake3 := pg_temp.put_text(tag || 'xAttr');
        w_p2 blake3 := pg_temp.put_text(tag || 'xIntent');
        w_s1 blake3 := pg_temp.put_text(tag || 'actoralpha');
        w_o1 blake3 := pg_temp.put_text(tag || 'brave');
        w_s2 blake3 := pg_temp.put_text(tag || 'actorbeta');
        w_o2 blake3 := pg_temp.put_text(tag || 'succeed');
        cl_r1 blake3 := pg_temp.put_node(ARRAY[w_s1, w_p1, w_o1], c_mask);
        cl_r2 blake3 := pg_temp.put_node(ARRAY[w_s2, w_p2, w_o2], c_mask);
        w_chunk blake3;
        w_body blake3;
        w_fmeta blake3;
        w_cfile blake3;
        w_trunk blake3;
        w_reverse blake3;
        w_coll blake3;
        g_tmp geometry;
        n_trunk_att int;
        n_trunk_cons int;
        n_holds_hop1 int;
        prev_arr text[];
      BEGIN
        -- Chunk holding LP_SAID_RECORD claims
        w_chunk := laplace_compose(ARRAY[cl_r1, cl_r2]);
        g_tmp := laplace_path(ARRAY[cl_r1, cl_r2]);
        g_tmp := ST_SetPoint(g_tmp, 0, ST_MakePoint(ST_X(ST_PointN(g_tmp, 1)), ST_Y(ST_PointN(g_tmp, 1)), ST_Z(ST_PointN(g_tmp, 1)), m_rec_v));
        g_tmp := ST_SetPoint(g_tmp, 1, ST_MakePoint(ST_X(ST_PointN(g_tmp, 2)), ST_Y(ST_PointN(g_tmp, 2)), ST_Z(ST_PointN(g_tmp, 2)), m_rec_v));
        INSERT INTO entity(id, coord, hilbert, mask) SELECT w_chunk, coord, hilbert, 0 FROM entity WHERE id = cl_r1 ON CONFLICT DO NOTHING;
        INSERT INTO physicality(entity, tier, path, mask) VALUES (w_chunk, 4, g_tmp, 0::bigint) ON CONFLICT DO NOTHING;

        -- Body holding LP_SAID_HOLDS chunk (2 chunks)
        w_body := laplace_compose(ARRAY[w_chunk, w_chunk]);
        g_tmp := laplace_path(ARRAY[w_chunk, w_chunk]);
        IF ST_GeometryType(g_tmp) = 'ST_Point' THEN
          g_tmp := ST_MakePoint(ST_X(g_tmp), ST_Y(g_tmp), ST_Z(g_tmp), 5368709122.0); -- (LP_SAID_HOLDS << 30) | 2
        ELSE
          g_tmp := ST_SetPoint(g_tmp, 0, ST_MakePoint(ST_X(ST_PointN(g_tmp, 1)), ST_Y(ST_PointN(g_tmp, 1)), ST_Z(ST_PointN(g_tmp, 1)), m_holds_v));
          g_tmp := ST_SetPoint(g_tmp, 1, ST_MakePoint(ST_X(ST_PointN(g_tmp, 2)), ST_Y(ST_PointN(g_tmp, 2)), ST_Z(ST_PointN(g_tmp, 2)), m_holds_v));
        END IF;
        INSERT INTO entity(id, coord, hilbert, mask) SELECT w_body, coord, hilbert, 0 FROM entity WHERE id = cl_r1 ON CONFLICT DO NOTHING;
        INSERT INTO physicality(entity, tier, path, mask) VALUES (w_body, 5, g_tmp, 0::bigint) ON CONFLICT DO NOTHING;

        -- Named file [meta(s4), body(s5)]
        w_fmeta := pg_temp.put_node(ARRAY[pg_temp.put_text('pathname'), pg_temp.put_text(tag || 'corpus.jsonl')]);
        w_cfile := laplace_compose(ARRAY[w_fmeta, w_body]);
        g_tmp := laplace_path(ARRAY[w_fmeta, w_body]);
        g_tmp := ST_SetPoint(g_tmp, 0, ST_MakePoint(ST_X(ST_PointN(g_tmp, 1)), ST_Y(ST_PointN(g_tmp, 1)), ST_Z(ST_PointN(g_tmp, 1)), m_meta_v));
        g_tmp := ST_SetPoint(g_tmp, 1, ST_MakePoint(ST_X(ST_PointN(g_tmp, 2)), ST_Y(ST_PointN(g_tmp, 2)), ST_Z(ST_PointN(g_tmp, 2)), m_holds_v));
        INSERT INTO entity(id, coord, hilbert, mask) SELECT w_cfile, coord, hilbert, laplace_mask_slot('kind', 'file') FROM entity WHERE id = cl_r1 ON CONFLICT DO NOTHING;
        INSERT INTO physicality(entity, tier, path, mask) VALUES (w_cfile, 6, g_tmp, laplace_mask_slot('kind', 'file')) ON CONFLICT DO NOTHING;

        -- Collection [file, file]
        w_coll := pg_temp.put_node(ARRAY[w_cfile, w_cfile]);

        -- Witness trunk [src_name(s4), file(s0)]
        w_trunk := laplace_compose(ARRAY[w_src_name, w_cfile]);
        g_tmp := laplace_path(ARRAY[w_src_name, w_cfile]);
        g_tmp := ST_SetPoint(g_tmp, 0, ST_MakePoint(ST_X(ST_PointN(g_tmp, 1)), ST_Y(ST_PointN(g_tmp, 1)), ST_Z(ST_PointN(g_tmp, 1)), m_meta_v));
        INSERT INTO entity(id, coord, hilbert, mask) SELECT w_trunk, coord, hilbert, 0 FROM entity WHERE id = cl_r1 ON CONFLICT DO NOTHING;
        INSERT INTO physicality(entity, tier, path, mask) VALUES (w_trunk, 7, g_tmp, 0::bigint) ON CONFLICT DO NOTHING;

        -- Register trunk as witness and attest both LP_SAID_RECORD claims + consensus standings
        INSERT INTO attestation(claim, witness, lineage, games, tokens, score, "position", trust)
          VALUES (w_trunk, w_trunk, NULL, 0, 0, 0.0, NULL, 0.80),
                 (cl_r1, w_trunk, NULL, 1, 1, 1.0, 1, NULL),
                 (cl_r2, w_trunk, NULL, 1, 1, 1.0, 2, NULL) ON CONFLICT DO NOTHING;
        INSERT INTO consensus(claim, rating, deviation, volatility, matches)
          VALUES (cl_r1, 1950.0, 45.0, 0.06, 2),
                 (cl_r2, 1940.0, 45.0, 0.06, 2) ON CONFLICT DO NOTHING;

        -- Both endpoints and the mask must match the same physical row.
        -- The newly inserted paths may still be in the GIN pending list.
        IF (SELECT array_agg(entity) FROM laplace_claims_each(
              ARRAY[w_s1,w_s2],NULL,ARRAY[0::smallint],'{}',1::smallint,
              NULL,3,ARRAY[w_o2])) IS DISTINCT FROM ARRAY[cl_r2]
           OR (SELECT array_agg(entity) FROM laplace_claims_each(
              ARRAY[w_o1,w_o2],NULL,ARRAY[0::smallint],'{}',2::smallint,
              NULL,3,ARRAY[w_s1])) IS DISTINCT FROM ARRAY[cl_r1]
           OR EXISTS (SELECT FROM laplace_claims_each(
              ARRAY[w_s1],NULL,ARRAY[0::smallint],'{}',1::smallint,
              NULL,3,ARRAY[w_o2])) THEN
          RAISE EXCEPTION 'masked endpoint intersection crossed records or lost direction';
        END IF;

        -- Walking witness trunk MUST discover LP_SAID_RECORD attestations & project consensus claims!
        SELECT count(*) FILTER (WHERE kind = 'attestation' AND source_id = w_trunk),
               count(*) FILTER (WHERE kind = 'consensus' AND claim_id IN (cl_r1, cl_r2)),
               count(*) FILTER (WHERE target_id = w_body AND target_hop <= 2)
          INTO n_trunk_att, n_trunk_cons, n_holds_hop1
          FROM public.laplace_graph_walk(w_trunk, 2, 8, 64);
        IF n_trunk_att < 2 OR n_trunk_cons < 2 THEN
          RAISE EXCEPTION 'laplace_graph_walk missed LP_SAID_RECORD witness attestations/consensus (att=%, cons=%)', n_trunk_att, n_trunk_cons;
        END IF;

        -- Repeated storage paths to the same two claims do not count twice.
        -- One allowed choice must report a real omission. With two choices
        -- the testimony-only walk is exhaustive, including through HOLDs.
        IF (SELECT count(*) FROM public.laplace_graph_walk(
              w_trunk,1,1,32,ARRAY['attestation'],NULL,NULL,0::bigint)
            WHERE source_id=w_trunk AND target_id=cl_r1 AND truncated) <> 1 THEN
          RAISE EXCEPTION 'testimony preview lost the first qualified record or its omission flag';
        END IF;
        IF (SELECT count(DISTINCT target_id) FROM public.laplace_graph_walk(
              w_trunk,1,2,32,ARRAY['attestation'],NULL,NULL,0::bigint)
            WHERE source_id=w_trunk AND target_id IN (cl_r1,cl_r2) AND NOT truncated) <> 2 THEN
          RAISE EXCEPTION 'testimony preview counted repeated storage paths as new claims';
        END IF;

        -- Store the two existing claim children in the opposite order to
        -- their heap insertion. Neither child is role-marked on this parent,
        -- so the next frontier must scatter the claim rows by parent ordinal.
        w_reverse := pg_temp.put_node(ARRAY[cl_r2,cl_r1]);
        INSERT INTO attestation(claim,witness,lineage,games,tokens,score,"position",trust)
          VALUES (w_reverse,w_reverse,NULL,0,0,0,NULL,0.80),
                 (cl_r2,w_reverse,NULL,1,1,1,1,NULL),
                 (cl_r1,w_reverse,NULL,1,1,1,2,NULL);
        IF (SELECT count(*) FROM public.laplace_graph_walk(
              w_reverse,1,1,32,ARRAY['attestation'],NULL,NULL,0::bigint)
            WHERE source_id=w_reverse AND target_id=cl_r2 AND truncated) <> 1 THEN
          RAISE EXCEPTION 'testimony was chosen by heap order rather than stored occurrence order';
        END IF;

        -- O(1) laplace_preview_labels must cleanly label witness trunk, file, holds body, chunk, collection, and Tier-0 space
        prev_arr := public.laplace_preview_labels(ARRAY[
          blake3_send(w_trunk), blake3_send(w_cfile), blake3_send(w_chunk),
          blake3_send(w_body), blake3_send(w_coll), blake3_send(laplace_cp_id(32)),
          NULL::bytea
        ], 96);
        IF prev_arr[1] IS DISTINCT FROM (tag || 'CorpusX') THEN
          RAISE EXCEPTION 'laplace_preview_labels witness trunk mismatch: %', prev_arr[1];
        END IF;
        IF prev_arr[2] IS DISTINCT FROM (tag || 'corpus.jsonl') THEN
          RAISE EXCEPTION 'laplace_preview_labels file mismatch: %', prev_arr[2];
        END IF;
        IF prev_arr[3] IS NULL OR prev_arr[3] NOT LIKE ('%' || tag || 'actoralpha%(+1)') THEN
          RAISE EXCEPTION 'laplace_preview_labels record chunk mismatch: %', prev_arr[3];
        END IF;
        IF prev_arr[4] IS NULL OR prev_arr[4] NOT LIKE ('%' || tag || 'actoralpha%(+1)') THEN
          RAISE EXCEPTION 'laplace_preview_labels holds body mismatch: %', prev_arr[4];
        END IF;
        IF prev_arr[5] IS NULL OR prev_arr[5] NOT LIKE ('%' || tag || 'corpus.jsonl%') THEN
          RAISE EXCEPTION 'laplace_preview_labels file collection mismatch: %', prev_arr[5];
        END IF;
        IF prev_arr[6] IS DISTINCT FROM ' ' OR prev_arr[7] IS NOT NULL THEN
          RAISE EXCEPTION 'laplace_preview_labels Tier-0 or NULL mismatch: %, %', prev_arr[6], prev_arr[7];
        END IF;

        -- Long plain-text sentence (>32 vertices) must preview multiple leading tokens, never break at vertex 0
        DECLARE
          long_parts blake3[] := ARRAY[]::blake3[];
          w_long_sent blake3;
          long_prev text;
        BEGIN
          FOR idx IN 1..20 LOOP
            long_parts := long_parts || ARRAY[pg_temp.put_text('tok' || idx::text), laplace_cp_id(32)];
          END LOOP;
          w_long_sent := pg_temp.put_node(long_parts);
          long_prev := (public.laplace_preview_labels(ARRAY[blake3_send(w_long_sent)], 64))[1];
          IF long_prev IS NULL OR long_prev NOT LIKE 'tok1 tok2 tok3 tok4%' THEN
            RAISE EXCEPTION 'laplace_preview_labels truncated long plain sentence prematurely: %', long_prev;
          END IF;
        END;

        BEGIN
          PERFORM public.laplace_preview_labels(ARRAY[blake3_send(w_trunk)], 4);
          RAISE EXCEPTION 'laplace_preview_labels failed to reject max_chars=4';
        EXCEPTION WHEN invalid_parameter_value THEN NULL;
        END;
      END;
    END;
  END;

  -- Verify zero-SPI lexical senses, translations, multi-tier completions, walk continuations, code search, and spectral anchors
  DECLARE
    w_ili blake3 := pg_temp.put_text('i999991');
    w_eng blake3 := pg_temp.put_text('eng');
    w_fra blake3 := pg_temp.put_text('fra');
    w_fr_word blake3 := pg_temp.put_text(tag || 'chien');
    w_c1 blake3 := pg_temp.put_text(tag || 'capital');
    w_c2 blake3 := pg_temp.put_text(tag || 'of');
    w_c3 blake3 := pg_temp.put_text(tag || 'france');
    w_c4 blake3 := pg_temp.put_text(tag || 'paris');
    cp_sp blake3 := laplace_cp_id(32);
    ph_1 blake3;
    ph_2 blake3;
    sent_up blake3;
    cl_tr1 blake3;
    cl_tr2 blake3;
    w_pathname blake3 := pg_temp.put_text('pathname');
    w_fpath blake3 := pg_temp.put_text('src/' || tag || '_engine.c');
    w_fn_tok1 blake3 := pg_temp.put_text(tag || 'fnalpha');
    w_fn_tok2 blake3 := pg_temp.put_text(tag || 'fnbeta');
    w_fn_unit blake3;
    w_file_meta blake3;
    w_code_file blake3;
    meta_geom geometry;
    m_meta bigint := 4294967296; -- LP_SAID_METADATA
    n_found integer;
  BEGIN
    -- Senses: w_lex_word already wired in Phase-2 lexical fixtures above
    SELECT count(*) INTO n_found FROM public.laplace_lexical_senses(
      blake3_send(w_lex_word), ARRAY['definition', 'synset_of'], 10);
    IF n_found < 1 THEN
      RAISE EXCEPTION 'laplace_lexical_senses returned 0 rows for w_lex_word';
    END IF;
    IF NOT EXISTS (SELECT 1 FROM public.laplace_lexical_senses(
          w_lex_word, w_lex_sense, ARRAY[]::blake3[], 10) s
        WHERE s.lemma = w_lex_word AND s.arity = 3 AND s.gloss IS NULL
          AND s.language_id IS NOT NULL AND s.synset IS NOT NULL AND s.witnesses > 0)
       OR EXISTS (SELECT FROM public.laplace_lexical_senses(
          w_lex_word, w_fr_word, ARRAY[]::blake3[], 10)) THEN
      RAISE EXCEPTION 'binary senses must preserve components and respect the supplied predicate';
    END IF;

    -- Translations via shared ILI [src, 'lexical sense', [src, eng, ili]] + [dst, 'lexical sense', [dst, fra, ili]]
    DECLARE
      s_en blake3 := pg_temp.put_node(ARRAY[w_lex_word, w_eng, w_ili]);
      s_fr blake3 := pg_temp.put_node(ARRAY[w_fr_word, w_fra, w_ili]);
    BEGIN
      cl_tr1 := pg_temp.put_node(ARRAY[w_lex_word, w_lex_sense, s_en], c_mask);
      cl_tr2 := pg_temp.put_node(ARRAY[w_fr_word, w_lex_sense, s_fr], c_mask);
      INSERT INTO consensus(claim, rating, deviation, volatility, matches)
        VALUES (cl_tr1, 1950.0, 50.0, 0.06, 3),
               (cl_tr2, 1940.0, 50.0, 0.06, 3) ON CONFLICT DO NOTHING;
    END;
    SELECT count(*) INTO n_found FROM public.laplace_lexical_translations(tag || 'canine', 10)
      WHERE translation = (tag || 'chien') AND language = 'fra';
    IF n_found <> 1 THEN
      RAISE EXCEPTION 'laplace_lexical_translations missed ILI bridge translation: %', n_found;
    END IF;

    -- Multi-tier upward physicality ascent in laplace_completions & laplace_walk_continuations:
    -- ph_1 = [capital, ' ', of], ph_2 = [france, ' ', paris], sent_up = [ph_1, ' ', ph_2]
    ph_1 := pg_temp.put_node(ARRAY[w_c1, cp_sp, w_c2]);
    ph_2 := pg_temp.put_node(ARRAY[w_c3, cp_sp, w_c4]);
    sent_up := pg_temp.put_node(ARRAY[ph_1, cp_sp, ph_2]);
    SELECT count(*) INTO n_found FROM public.laplace_completions((tag || 'capital') || ' ' || (tag || 'of'), 10)
      WHERE label IN ((tag || 'france'), ((tag || 'france') || ' ' || (tag || 'paris')));
    IF n_found < 1 THEN
      RAISE EXCEPTION 'laplace_completions failed multi-tier upward physicality ascent without trailing space';
    END IF;
    SELECT count(*) INTO n_found FROM public.laplace_walk_continuations(blake3_send(ph_1), 8, 0, 0.5, 32, 42)
      WHERE reply IN ((tag || 'france'), ((tag || 'france') || ' ' || (tag || 'paris')));
    IF n_found < 1 THEN
      RAISE EXCEPTION 'laplace_walk_continuations failed multi-tier continuation from ph_1';
    END IF;

    -- Code search: file = [meta(LP_SAID_METADATA: [pathname, fpath]), fn_unit([fn_tok1, sp, fn_tok2])]
    w_fn_unit := pg_temp.put_node(ARRAY[w_fn_tok1, cp_sp, w_fn_tok2]);
    w_file_meta := pg_temp.put_node(ARRAY[w_pathname, w_fpath]);
    w_code_file := laplace_compose(ARRAY[w_file_meta, w_fn_unit]);
    meta_geom := laplace_path(ARRAY[w_file_meta, w_fn_unit]);
    meta_geom := ST_SetPoint(meta_geom, 0, ST_MakePoint(ST_X(ST_PointN(meta_geom, 1)), ST_Y(ST_PointN(meta_geom, 1)), ST_Z(ST_PointN(meta_geom, 1)), ST_M(ST_PointN(meta_geom, 1)) + m_meta));
    INSERT INTO entity(id, coord, hilbert, mask)
      SELECT w_code_file, coord, hilbert, laplace_mask_slot('kind', 'file') FROM entity WHERE id = w_fn_unit ON CONFLICT DO NOTHING;
    INSERT INTO physicality(entity, tier, path, mask)
      VALUES (w_code_file, 4, meta_geom, laplace_mask_slot('kind', 'file')) ON CONFLICT DO NOTHING;
    -- A one-field metadata record collapses to the key/value pair itself.
    IF (SELECT count(*) FROM laplace_file_metadata(ARRAY[w_code_file,w_fn_unit,w_code_file])
        WHERE is_file AND pathname = 'src/' || tag || '_engine.c') <> 2 OR
       (SELECT is_file FROM laplace_file_metadata(ARRAY[w_fn_unit])) IS DISTINCT FROM false THEN
      RAISE EXCEPTION 'metadata lost a repeated file or classified its contents as a file';
    END IF;
    DECLARE
      leaf_name blake3 := pg_temp.put_text(tag || '.lean');
      segment blake3 := pg_temp.put_text('proof');
      full_path blake3 := pg_temp.put_node(array_fill(segment, ARRAY[260]) || ARRAY[leaf_name]);
      pkg blake3 := pg_temp.put_node(ARRAY[pg_temp.put_text('packaging'),pg_temp.put_text('tar')]);
      info blake3 := pg_temp.put_node(ARRAY[
        pg_temp.put_node(ARRAY[w_pathname,full_path]),
        pg_temp.put_node(ARRAY[pg_temp.put_text('filename'),leaf_name]),
        pg_temp.put_node(ARRAY[pg_temp.put_text('syntax'),pg_temp.put_text('lean')])]);
      packaged blake3;
      direct blake3;
      long_name text := repeat('proof/',200) || tag || '.lean';
    BEGIN
      FOR depth IN 1..12 LOOP
        info := pg_temp.put_node(ARRAY[info,pkg]);
      END LOOP;
      packaged := pg_temp.put_node(ARRAY[info,w_fn_unit],laplace_mask_slot('kind','file'));
      direct := pg_temp.put_node(ARRAY[pg_temp.put_node(ARRAY[w_pathname,pg_temp.put_text(long_name)]),
                                       w_fn_unit],laplace_mask_slot('kind','file'));
      IF NOT EXISTS (SELECT FROM laplace_file_metadata(ARRAY[packaged,full_path,info])
                     WHERE entity=packaged AND is_file AND filename=tag || '.lean' AND syntax='lean'
                       AND pathname=repeat('proof/',260) || tag || '.lean') OR
         (SELECT pathname FROM laplace_file_metadata(ARRAY[direct])) IS DISTINCT FROM long_name THEN
        RAISE EXCEPTION 'metadata lost a packaging layer, pathname bytes or repeated path segments';
      END IF;
      IF (SELECT file_path FROM laplace_code_symbols(ARRAY[packaged],false) GROUP BY file_path)
         IS DISTINCT FROM (SELECT pathname FROM laplace_file_metadata(ARRAY[packaged])) OR
         (SELECT file_path FROM laplace_code_symbols(ARRAY[direct],false) GROUP BY file_path)
         IS DISTINCT FROM long_name THEN
        RAISE EXCEPTION 'code symbol paths differ from the complete file metadata';
      END IF;
    END;
    SELECT count(*) INTO n_found FROM public.laplace_search_code(
      ARRAY[blake3_send(w_fn_tok1), blake3_send(w_fn_tok2)], '_engine.c', 10, 0)
      WHERE file_path = ('src/' || tag || '_engine.c') AND matched_keys = 3;
    IF n_found <> 1 THEN
      RAISE EXCEPTION 'laplace_search_code failed path filter or LCA unit realization: %', n_found;
    END IF;

    -- Packed-path aggregation contract. These IDs are structural operands.
    -- The repeated pair in the first path must count once, repeated input
    -- ordinals twice. A gap, reverse direction and missing standing contribute
    -- nothing. The weighted result is (1700 * 3 + 1300) / 4 = 1600.
    DECLARE
      a blake3 := pg_temp.put_node(ARRAY[w_a,w_b]);
      b blake3 := w_r2_b;
      x blake3;
      y blake3;
      z blake3;
      matched integer;
    BEGIN
      a := pg_temp.put_node(ARRAY[a,w_r2_a]);
      a := pg_temp.put_node(ARRAY[a,w_r2_a]);
      x := pg_temp.put_node(ARRAY[a,b,a,b],c_mask);
      y := pg_temp.put_node(ARRAY[w_mid,a,b],c_mask);
      z := pg_temp.put_node(ARRAY[b,a,w_mid,b],c_mask);
      PERFORM pg_temp.put_node(ARRAY[a,b,w_mid],c_mask);
      INSERT INTO consensus VALUES (x,1700,40,0.06,3),(y,1300,80,0.06,1),(z,2100,40,0.06,10);
      SELECT count(*) INTO matched FROM public.laplace_chess_continuations(
          blake3_send(a),ARRAY[blake3_send(b),blake3_send(w_def),blake3_send(b)],2)
      WHERE ordinal IN (1,3) AND games=4 AND rating=1600 AND deviation=50;
      IF matched<>2 THEN RAISE EXCEPTION 'continuation pair aggregation mismatch, got %',matched; END IF;
      SELECT count(*) INTO matched FROM public.laplace_chess_continuation_curves(
          blake3_send(a),ARRAY[blake3_send(b),blake3_send(w_def),blake3_send(b)],2,1,'{}')
      WHERE ordinal IN (1,3) AND games=4 AND rating=1600 AND deviation=50
        AND trajectory=x AND path IS NOT NULL AND game_rating=1700 AND game_matches=3;
      IF matched<>2 THEN RAISE EXCEPTION 'curve aggregation or election mismatch, got %',matched; END IF;
      SELECT count(*) INTO matched FROM public.laplace_chess_continuation_curves(
          blake3_send(a),ARRAY[blake3_send(b)],1,1,ARRAY[w_mid])
      WHERE games=3 AND rating=1700 AND deviation=40 AND trajectory=x;
      IF matched<>1 THEN RAISE EXCEPTION 'excluded prefix leaked into continuation'; END IF;
      BEGIN
        PERFORM FROM public.laplace_chess_continuations(blake3_send(a),ARRAY[blake3_send(b)],NULL);
        RAISE EXCEPTION 'NULL cap accepted';
      EXCEPTION WHEN invalid_parameter_value THEN NULL; END;
      BEGIN
        PERFORM FROM public.laplace_chess_continuations(NULL,NULL,0);
        RAISE EXCEPTION 'zero cap accepted';
      EXCEPTION WHEN invalid_parameter_value THEN NULL; END;
      BEGIN
        PERFORM FROM public.laplace_chess_continuation_curves(NULL,NULL,-1,1,'{}');
        RAISE EXCEPTION 'negative cap accepted';
      EXCEPTION WHEN invalid_parameter_value THEN NULL; END;
      UPDATE consensus SET rating=1700,deviation=40 WHERE claim=y;
      SELECT count(*) INTO matched FROM public.laplace_chess_continuation_curves(
          blake3_send(a),ARRAY[blake3_send(b)],2,1,'{}')
      WHERE trajectory IN (x,y) AND games=4 AND rating=1700 AND deviation=40;
      IF matched<>2 THEN RAISE EXCEPTION 'curve fan split a tie, got %',matched; END IF;
      BEGIN
        PERFORM FROM public.laplace_chess_continuations(blake3_send(a),ARRAY[blake3_send(b)],1);
        RAISE EXCEPTION 'continuation cap returned a partial standing';
      EXCEPTION WHEN program_limit_exceeded THEN NULL; END;
    END;

    -- The positional mask must include the sign bit, reject an unrepresentable
    -- position and report deferred work when an explicit level is exhausted.
    IF NOT EXISTS (SELECT FROM public.laplace_held_closure(array_fill(w_a,ARRAY[64]),0::smallint,-1,0,NULL)
                   WHERE entity=w_a AND keys_mask=-1 AND cut AND NOT expanded) THEN
      RAISE EXCEPTION 'closure lost an input bit or silently stopped at depth zero';
    END IF;
    BEGIN
      PERFORM * FROM public.laplace_held_closure(array_fill(w_a,ARRAY[65]),0::smallint,-1,0,NULL);
      RAISE EXCEPTION 'closure accepted an unrepresentable position';
    EXCEPTION WHEN invalid_parameter_value THEN NULL; END;
    BEGIN
      PERFORM * FROM public.laplace_held_closure(ARRAY[w_a,w_b],0::smallint,-1,NULL,1);
      RAISE EXCEPTION 'closure truncated an explicit seed set';
    EXCEPTION WHEN invalid_parameter_value THEN NULL; END;

    -- Membership is checked before graph slots are spent. Only the final
    -- eligible claim has witnesses, despite a competing high-rated prefix.
    DECLARE
      anchor blake3 := pg_temp.put_text(tag || 'graphsource');
      terminal blake3 := pg_temp.put_text(tag || 'graphend');
      eligible blake3 := pg_temp.put_node(ARRAY[anchor,w_hyp,terminal],c_mask);
      composite blake3;
      container blake3;
      only_edge record;
    BEGIN
      FOR j IN 1..97 LOOP
        cl := pg_temp.put_node(ARRAY[anchor,w_hyp,laplace_cp_id(5000+j)],c_mask);
        INSERT INTO consensus VALUES (cl,2100+j,40,0.06,2);
      END LOOP;
      INSERT INTO consensus VALUES (eligible,1300,40,0.06,2);
      INSERT INTO attestation(claim,witness,lineage,games,tokens,score,"position",trust)
        VALUES (eligible,w_w1,NULL,1,1,1,1,NULL),(eligible,w_w2,NULL,1,1,1,1,NULL);
      SELECT * INTO STRICT only_edge FROM public.laplace_graph_walk(
          anchor,1,1,2,ARRAY['consensus'],NULL::smallint,NULL::smallint,2::bigint);
      IF only_edge.claim_id IS DISTINCT FROM eligible OR only_edge.truncated THEN
        RAISE EXCEPTION 'graph filtered out the only witnessed peer or reported false truncation';
      END IF;

      -- A run of scalar children cannot use a slot requested for a composition.
      composite := pg_temp.put_node(ARRAY[terminal,w_w2]);
      container := pg_temp.put_node(ARRAY(SELECT laplace_cp_id(6000+j) FROM generate_series(1,113) j)
                                    || ARRAY[composite]);
      SELECT * INTO STRICT only_edge FROM public.laplace_graph_walk(
          container,1,1,2,ARRAY['path'],2::smallint,NULL::smallint,0::bigint);
      IF only_edge.target_id IS DISTINCT FROM composite OR only_edge.ordinal<>114 OR only_edge.truncated THEN
        RAISE EXCEPTION 'graph lost a late eligible child or its original placement';
      END IF;
      IF NOT EXISTS (SELECT FROM public.laplace_graph_walk(
          container,1,1,2,ARRAY['path'],NULL::smallint,NULL::smallint,0::bigint) WHERE truncated) THEN
        RAISE EXCEPTION 'graph failed to disclose an actual omitted child';
      END IF;
    END;

    -- Gauge-locked spectral anchors (lp_eigenmap -> lp_procrustes against S^3/B^4 entity.coord)
    SELECT count(*) INTO n_found FROM public.laplace_spectral_anchors(
      ARRAY[w_a, w_b, w_bridge, w_lex_word, w_fr_word, w_ili], 2, 128)
      WHERE fiedler_gap >= 0.0 AND cardinality(coords) = 2 AND procrustes_shift >= 0.0;
    IF n_found <> 6 THEN
      RAISE EXCEPTION 'laplace_spectral_anchors failed gauge-locked eigenmap contract: %', n_found;
    END IF;
  END;
END $$;

-- Narrow beams must still see the only connected path through stronger dead ends.
DO $$
DECLARE
  a blake3 := pg_temp.put_text('reachxa');
  b blake3 := pg_temp.put_text('reachxb');
  c blake3 := pg_temp.put_text('reachxc');
  d blake3 := pg_temp.put_text('reachxd');
  e blake3 := pg_temp.put_text('reachxe');
  other blake3 := pg_temp.put_text('reachxf');
  rel blake3 := pg_temp.put_text('hypernym');
  bits bigint := laplace_mask_slot('kind', 'claim');
  n int;
  result text;
BEGIN
  INSERT INTO consensus(claim, rating, deviation, volatility, matches)
    SELECT pg_temp.put_node(ARRAY[x,rel,y],bits), rating, 50, 0.06, 2
    FROM (VALUES (a,b,1600),(b,c,1600),(d,c,1600),(e,d,1600),
                 (a,other,2200),(e,pg_temp.put_text('reachxg'),2200)) edges(x,y,rating);
  SELECT count(*), min(reply) INTO n, result FROM laplace_converse_intent(
    'reason', blake3_send(a), blake3_send(e), 'hypernym', NULL,NULL,NULL,4,1,10,false,false,NULL);
  IF n <> 1 OR result <> 'reachxa -> reachxb -> reachxc -> reachxd -> reachxe' THEN
    RAISE EXCEPTION 'reason lost or duplicated the connected path: %, %',n,result;
  END IF;
  IF EXISTS (SELECT FROM laplace_converse_intent(
      'reason', blake3_send(a), blake3_send(e), 'hypernym', NULL,NULL,NULL,3,1,10,false,false,NULL))
     OR EXISTS (SELECT FROM laplace_converse_intent(
      'reason', blake3_send(a), blake3_send(e), 'hyponym', NULL,NULL,NULL,4,1,10,false,false,NULL)) THEN
    RAISE EXCEPTION 'reason escaped requested depth or relation';
  END IF;
  SELECT count(*) INTO n FROM laplace_converse_intent(
    'reason', blake3_send(a), blake3_send(b), 'hypernym', NULL,NULL,NULL,1,1,10,false,false,NULL);
  IF n <> 1 THEN RAISE EXCEPTION 'reason lost direct one-hop evidence'; END IF;
  -- The default route image treats lateral relations as terminal in a walk.
  IF EXISTS (SELECT FROM laplace_converse_intent(
      'astar',blake3_send(a),blake3_send(c),depth=>2,breadth=>4,use_geometry=>true)) THEN
    RAISE EXCEPTION 'astar extended a local relation';
  END IF;
  -- Add traversable edges. Two equally rated sources share a settled band,
  -- and each reached neighbor now has both a local and a traversable link.
  INSERT INTO consensus(claim, rating, deviation, volatility, matches)
    SELECT pg_temp.put_node(ARRAY[x,pg_temp.put_text('reachpath'),y],bits),2400,50,0.06,2
    FROM (VALUES (a,b),(b,c),(a,other)) edges(x,y);
  DECLARE plain record; geometric record;
  BEGIN
    SELECT * INTO STRICT plain FROM laplace_converse_intent(
      'astar',blake3_send(a),blake3_send(c),depth=>2,breadth=>4,use_geometry=>false);
    SELECT * INTO STRICT geometric FROM laplace_converse_intent(
      'astar',blake3_send(a),blake3_send(c),depth=>2,breadth=>4,use_geometry=>true);
    IF plain.reply IS DISTINCT FROM 'reachxa -> reachxb -> reachxc'
       OR plain IS DISTINCT FROM geometric THEN
      RAISE EXCEPTION 'astar geometry changed the supported path or standing: % %',plain,geometric;
    END IF;
    IF EXISTS (SELECT FROM laplace_converse_intent(
        'astar',blake3_send(a),blake3_send(c),depth=>1,breadth=>4,use_geometry=>true)) THEN
      RAISE EXCEPTION 'astar geometry admitted an unsupported short path';
    END IF;
  END;
END $$;

-- The complete first hop has more IDs than a small page can hold. Two
-- different rows share a source beyond four parents. An unconnected row
-- must never inherit that source from another member of the batch.
DO $$
DECLARE
  seed blake3 := pg_temp.put_text('container-page-seed');
  root_label blake3 := pg_temp.put_text('container-root');
  p blake3;
  parents blake3[] := '{}';
  node blake3;
  witness_id blake3;
  seen integer;
  delta integer;
BEGIN
  FOR i IN 1..140 LOOP
    p := pg_temp.put_node(ARRAY[seed,laplace_cp_id(1024+i)]);
    parents := array_append(parents,p);
  END LOOP;
  node := pg_temp.put_node(ARRAY[parents[1],parents[2]]);
  FOR i IN 1..6 LOOP
    node := pg_temp.put_node(ARRAY[node,laplace_cp_id(2048+i)]);
  END LOOP;
  witness_id := pg_temp.put_node(ARRAY[root_label,node]);
  INSERT INTO attestation(claim,witness,games,tokens,score,trust)
    VALUES(witness_id,witness_id,0,0,0,1);
  WITH actual AS MATERIALIZED (
    SELECT entity_id,source_id,total_count FROM laplace_entity_containers(blake3_send(seed),1,140,0,160)
  ), expected AS (
    SELECT blake3_send(x) AS entity_id,
           CASE WHEN x=parents[1] OR x=parents[2] THEN blake3_send(witness_id) END AS source_id,
           140::bigint AS total_count FROM unnest(parents) x
  ), diff AS (
    (TABLE actual EXCEPT ALL TABLE expected) UNION ALL (TABLE expected EXCEPT ALL TABLE actual)
  ) SELECT (SELECT count(*) FROM actual),count(*) INTO seen,delta FROM diff;
  IF seen<>140 OR delta<>0 THEN
    RAISE EXCEPTION 'container origins crossed rows or stopped early: % rows, % differences',seen,delta;
  END IF;
  IF NOT EXISTS (SELECT FROM laplace_entity_containers(blake3_send(seed),1,1,0,160)
                 WHERE total_count=140 AND entity_id=(SELECT blake3_send(x) FROM unnest(parents) x ORDER BY x LIMIT 1)) THEN
    RAISE EXCEPTION 'page selected before ordering all container IDs';
  END IF;
END $$;

\if :{?roster_cache_check}
\ir ../roster-cache.sql
\else
ROLLBACK;
\endif
SELECT 'read_ops: laplace_response_field, laplace_leaderboard, laplace_browse_entities, laplace_lexical_resolve, laplace_taxonomy_tree, and laplace_chess_player verified';
