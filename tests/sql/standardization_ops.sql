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
  IF cardinality(cps) = 1 THEN
    RETURN cps[1];
  END IF;
  RETURN pg_temp.put_node(cps, carrier);
END $$;

DO $$
DECLARE
  tag text := 'std' || pg_current_xact_id()::text;
  c_mask bigint := laplace_mask_slot('kind', 'claim');
  file_mask bigint := laplace_mask_slot('kind', 'file');
  noun_mask bigint := laplace_mask_slot('upos', 'NOUN');
  verb_mask bigint := laplace_mask_slot('upos', 'VERB');

  -- 1. RLE claim [A, A, B] tested via laplace_claim_testimony_labeled(by_claim => true)
  w_rle_a blake3 := pg_temp.put_text(tag || 'rlea');
  w_rle_b blake3 := pg_temp.put_text(tag || 'rleb');
  cl_rle blake3 := pg_temp.put_node(ARRAY[w_rle_a, w_rle_a, w_rle_b], c_mask);
  w_src1 blake3 := pg_temp.put_text(tag || 'src1');
  w_src2 blake3 := pg_temp.put_text(tag || 'src2');
  rle_rel text;
  rle_peer text;

  -- 2. Entity record & canonical verdict bands + web/induced edges
  w_subj blake3 := pg_temp.put_text(tag || 'subj');
  w_rel blake3 := pg_temp.put_text(tag || 'rel');
  w_obj_ok blake3 := pg_temp.put_text(tag || 'objok');
  w_obj_bad blake3 := pg_temp.put_text(tag || 'objbad');
  cl_ok blake3 := pg_temp.put_node(ARRAY[w_subj, w_rel, w_obj_ok], c_mask);
  cl_bad blake3 := pg_temp.put_node(ARRAY[w_subj, w_rel, w_obj_bad], c_mask);
  rec_confirmed bigint;
  rec_refuted bigint;
  web_cnt integer;
  ind_cnt integer;

  -- 3. GeometryZM (MULTILINESTRING ZM & GEOMETRYCOLLECTION ZM with empty member)
  g_multi geometry;
  g_coll geometry;
  g_a geometry := laplace_path(ARRAY[w_rle_a, w_rle_b]);
  g_b geometry := laplace_path(ARRAY[w_subj, w_rel]);
  p_len integer;

  -- 4. Angular4d & Hilbert4
  c1 geometry := ST_GeomFromEWKB(laplace_cp_coord_ewkb(97));
  c2 geometry := ST_GeomFromEWKB(laplace_cp_coord_ewkb(98));
  ang double precision;
  h1 bigint;

  -- 5. File metadata (direct + packaging-wrapped + non-file)
  k_pathname blake3 := pg_temp.put_text('pathname');
  k_filename blake3 := pg_temp.put_text('filename');
  k_syntax blake3 := pg_temp.put_text('syntax');
  k_packaging blake3 := pg_temp.put_text('packaging');
  v_path blake3 := pg_temp.put_text('src/' || tag || '.c');
  v_dir_a blake3 := pg_temp.put_text('security');
  v_file blake3 := pg_temp.put_text(tag || '.c');
  v_seg_path blake3 := pg_temp.put_node(ARRAY[v_dir_a, v_file]);
  v_syn blake3 := pg_temp.put_text('c');
  v_pkg blake3 := pg_temp.put_text('tar');
  kv_path blake3 := pg_temp.put_node(ARRAY[k_pathname, v_path]);
  kv_seg_path blake3 := pg_temp.put_node(ARRAY[k_pathname, v_seg_path]);
  kv_file blake3 := pg_temp.put_node(ARRAY[k_filename, v_file]);
  kv_syn blake3 := pg_temp.put_node(ARRAY[k_syntax, v_syn]);
  kv_pkg blake3 := pg_temp.put_node(ARRAY[k_packaging, v_pkg]);
  meta_inner blake3 := pg_temp.put_node(ARRAY[kv_path, kv_file, kv_syn]);
  meta_seg blake3 := pg_temp.put_node(ARRAY[kv_seg_path, kv_file, kv_syn]);
  meta_outer blake3 := pg_temp.put_node(ARRAY[meta_inner, kv_pkg]);
  body_node blake3 := pg_temp.put_text(tag || 'body');
  file_direct blake3 := pg_temp.put_node(ARRAY[meta_inner, body_node], file_mask);
  file_seg blake3 := pg_temp.put_node(ARRAY[meta_seg, body_node], file_mask);
  file_wrapped blake3 := pg_temp.put_node(ARRAY[meta_outer, body_node], file_mask);
  fm_path text;
  fm_file text;
  fm_syn text;
  fm_is_file boolean;

  -- 6. Slot variations
  sv_pre blake3 := pg_temp.put_text(tag || 'svpre');
  sv_suf blake3 := pg_temp.put_text(tag || 'svsuf');
  sv_v1 blake3 := pg_temp.put_text(tag || 'sv1');
  sv_v2 blake3 := pg_temp.put_text(tag || 'sv2');
  sv_v3 blake3 := pg_temp.put_text(tag || 'sv3');
  sv_c1 blake3 := pg_temp.put_node(ARRAY[sv_pre, sv_v1, sv_suf]);
  sv_c2 blake3 := pg_temp.put_node(ARRAY[sv_pre, sv_v2, sv_suf]);
  sv_c3 blake3 := pg_temp.put_node(ARRAY[sv_pre, sv_v3, sv_suf]);
  sv_rows integer;
  sv_vcount bigint;

  -- 7. Witness role diff
  rd_shared blake3 := pg_temp.put_text(tag || 'rdshared', noun_mask);
  rd_only_a blake3 := pg_temp.put_text(tag || 'rdonlya', noun_mask);
  rd_only_b blake3 := pg_temp.put_text(tag || 'rdonlyb', verb_mask);
  rd_wa blake3 := pg_temp.put_node(ARRAY[rd_shared, rd_only_a]);
  rd_wb blake3 := pg_temp.put_node(ARRAY[rd_shared, rd_only_b]);
  rd_cnt integer;
  rd_a_only integer;
  rd_b_only integer;
  err_caught boolean := false;

  -- 8. Browse entities case-insensitive prefix
  br_cnt integer;
BEGIN
  -- Seed attestations & consensus
  INSERT INTO attestation (claim, witness, lineage, games, tokens, score, position, trust) VALUES
    (w_src1, w_src1, w_src1, 0, 0, 0.0, NULL, 1.0),
    (w_src2, w_src2, w_src2, 0, 0, 0.0, NULL, 1.0),
    (cl_rle, w_src1, w_src1, 1, 3, 1.0, 0, 1.0),
    (cl_ok,  w_src1, w_src1, 2, 6, 1.0, 0, 1.0),
    (cl_ok,  w_src2, w_src2, 2, 6, 1.0, 0, 1.0),
    (cl_bad, w_src1, w_src1, 2, 6, 0.0, 0, 1.0),
    (cl_bad, w_src2, w_src2, 2, 6, 0.0, 0, 1.0),
    (rd_wa,  rd_wa,  rd_wa,  0, 0, 0.0, NULL, 1.0),
    (rd_wb,  rd_wb,  rd_wb,  0, 0, 0.0, NULL, 1.0);

  INSERT INTO consensus (claim, rating, deviation, volatility, matches) VALUES
    (cl_rle, 1650.0, 120.0, 0.06, 2),
    (cl_ok,  1720.0, 110.0, 0.06, 4),
    (cl_bad, 1250.0, 110.0, 0.06, 4);

  -- 1. Check RLE claim decode in laplace_claim_testimony_labeled(by_claim => true)
  SELECT relation_label, peer_label INTO rle_rel, rle_peer
    FROM laplace_claim_testimony_labeled(ARRAY[cl_rle::bytea], 1::smallint, 16, true, 160)
    LIMIT 1;
  IF rle_rel IS DISTINCT FROM (tag || 'rlea') OR rle_peer IS DISTINCT FROM (tag || 'rleb') THEN
    RAISE EXCEPTION 'RLE claim decode failed: rel=%, peer=%', rle_rel, rle_peer;
  END IF;

  -- 2. Check entity_record, entity_web, induced_edges
  SELECT confirmed, refuted INTO rec_confirmed, rec_refuted
    FROM laplace_entity_record(w_subj::bytea);
  IF rec_confirmed < 1 OR rec_refuted < 1 THEN
    RAISE EXCEPTION 'laplace_entity_record failed: confirmed=%, refuted=%', rec_confirmed, rec_refuted;
  END IF;

  SELECT count(*) INTO web_cnt
    FROM laplace_entity_web(w_subj::bytea, 1, 16, 32);
  IF web_cnt < 2 THEN
    RAISE EXCEPTION 'laplace_entity_web returned too few rows: %', web_cnt;
  END IF;

  SELECT count(*) INTO ind_cnt
    FROM laplace_induced_edges(ARRAY[w_subj::bytea, w_obj_ok::bytea, w_obj_bad::bytea], 16);
  IF ind_cnt < 2 THEN
    RAISE EXCEPTION 'laplace_induced_edges returned too few rows: %', ind_cnt;
  END IF;

  -- 3. Check general GeometryZM path length & parts on MULTILINESTRING ZM & GEOMETRYCOLLECTION ZM
  g_multi := ST_Collect(g_a, g_b);
  g_coll := ST_Collect(ARRAY[g_a, ST_GeomFromText('LINESTRING ZM EMPTY'), g_b]);
  p_len := laplace_path_length(g_multi);
  IF p_len <> 4 OR cardinality(laplace_parts(g_multi)) <> 4 THEN
    RAISE EXCEPTION 'MULTILINESTRING ZM length/parts failed: len=%', p_len;
  END IF;
  p_len := laplace_path_length(g_coll);
  IF p_len <> 4 OR cardinality(laplace_parts(g_coll)) <> 4 THEN
    RAISE EXCEPTION 'GEOMETRYCOLLECTION ZM with empty member failed: len=%', p_len;
  END IF;

  -- 4. Check angular4d & hilbert4 delegation
  ang := laplace_angular4d(c1, c2);
  h1 := laplace_hilbert4(c1);
  IF ang <= 0 OR ang > 3.14159265359 OR laplace_angular4d(c1, c1) <> 0 OR h1 IS NULL THEN
    RAISE EXCEPTION 'angular4d/hilbert4 failed: ang=%, h1=%', ang, h1;
  END IF;

  -- 5. Check laplace_file_metadata (direct, packaging-wrapped, and non-file)
  SELECT pathname, filename, syntax, is_file INTO fm_path, fm_file, fm_syn, fm_is_file
    FROM laplace_file_metadata(ARRAY[file_direct]);
  IF fm_path IS DISTINCT FROM ('src/' || tag || '.c')
     OR fm_file IS DISTINCT FROM (tag || '.c')
     OR fm_syn IS DISTINCT FROM 'c'
     OR fm_is_file IS DISTINCT FROM true THEN
    RAISE EXCEPTION 'laplace_file_metadata direct failed: %, %, %, %', fm_path, fm_file, fm_syn, fm_is_file;
  END IF;

  SELECT pathname, filename, syntax, is_file INTO fm_path, fm_file, fm_syn, fm_is_file
    FROM laplace_file_metadata(ARRAY[file_seg]);
  IF fm_path IS DISTINCT FROM ('security/' || tag || '.c')
     OR fm_file IS DISTINCT FROM (tag || '.c')
     OR fm_syn IS DISTINCT FROM 'c'
     OR fm_is_file IS DISTINCT FROM true THEN
    RAISE EXCEPTION 'laplace_file_metadata segmented failed: %, %, %, %', fm_path, fm_file, fm_syn, fm_is_file;
  END IF;

  SELECT pathname, filename, syntax, is_file INTO fm_path, fm_file, fm_syn, fm_is_file
    FROM laplace_file_metadata(ARRAY[file_wrapped]);
  IF fm_path IS DISTINCT FROM ('src/' || tag || '.c')
     OR fm_file IS DISTINCT FROM (tag || '.c')
     OR fm_syn IS DISTINCT FROM 'c'
     OR fm_is_file IS DISTINCT FROM true THEN
    RAISE EXCEPTION 'laplace_file_metadata wrapped failed: %, %, %, %', fm_path, fm_file, fm_syn, fm_is_file;
  END IF;

  SELECT is_file INTO fm_is_file
    FROM laplace_file_metadata(ARRAY[body_node]);
  IF fm_is_file IS DISTINCT FROM false THEN
    RAISE EXCEPTION 'laplace_file_metadata non-file reported is_file=%', fm_is_file;
  END IF;

  -- 6. Check laplace_slot_variations
  SELECT count(*), sum(variant_count) INTO sv_rows, sv_vcount
    FROM laplace_slot_variations(ARRAY[sv_pre, sv_suf], 32)
    WHERE slot_index = 1 AND variant IN (sv_v1, sv_v2, sv_v3);
  IF sv_rows <> 3 OR sv_vcount <> 3 THEN
    RAISE EXCEPTION 'laplace_slot_variations failed: rows=%, sum_count=%', sv_rows, sv_vcount;
  END IF;

  -- 7. Check laplace_witness_role_diff
  SELECT count(*),
         count(*) FILTER (WHERE in_a AND NOT in_b),
         count(*) FILTER (WHERE in_b AND NOT in_a)
    INTO rd_cnt, rd_a_only, rd_b_only
    FROM laplace_witness_role_diff(rd_wa, rd_wb, 64)
    WHERE entity IN (rd_only_a, rd_only_b);
  IF rd_cnt <> 2 OR rd_a_only <> 1 OR rd_b_only <> 1 THEN
    RAISE EXCEPTION 'laplace_witness_role_diff failed: cnt=%, a_only=%, b_only=%', rd_cnt, rd_a_only, rd_b_only;
  END IF;

  BEGIN
    PERFORM * FROM laplace_witness_role_diff(body_node, rd_wb, 16);
  EXCEPTION WHEN invalid_parameter_value THEN
    err_caught := true;
  END;
  IF NOT err_caught THEN
    RAISE EXCEPTION 'laplace_witness_role_diff did not reject non-witness ID';
  END IF;

  -- 8. Check case-insensitive prefix match in laplace_browse_entities
  SELECT count(*) INTO br_cnt
    FROM laplace_browse_entities(NULL, NULL, upper(tag || 'objok'), 16, 0, 160)
    WHERE id = w_obj_ok::bytea;
  IF br_cnt < 1 THEN
    RAISE EXCEPTION 'laplace_browse_entities case-insensitive prefix failed';
  END IF;
END $$;

ROLLBACK;
SELECT 'standardization_ops: RLE claims, verdicts, GeometryZM, file_metadata, slot_variations, witness_role_diff passed';
