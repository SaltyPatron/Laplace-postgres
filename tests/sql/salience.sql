\set ECHO none
\pset format unaligned
\pset tuples_only on
SET client_min_messages = warning;
BEGIN;

CREATE FUNCTION pg_temp.put_node(parts blake3[], metadata bigint[] DEFAULT NULL, carrier bigint DEFAULT 0) RETURNS blake3
LANGUAGE plpgsql AS $$
DECLARE
  composed blake3 := laplace_compose(parts);
  path geometry := laplace_path(parts);
  point geometry;
  coord geometry;
  altitude smallint;
  hilbert bigint;
  i integer;
BEGIN
  SELECT ST_GeomFromEWKB(laplace_centroid4d_ewkb(
           coalesce(e.coord, ST_GeomFromEWKB(laplace_cp_coord_ewkb(laplace_codepoint(p)))))),
         (max(coalesce(ph.tier, 0)) + 1)::smallint
    INTO coord, altitude
    FROM unnest(parts) p LEFT JOIN entity e ON e.id = p
    LEFT JOIN LATERAL (SELECT max(tier) AS tier FROM physicality WHERE entity = p) ph ON true;
  hilbert := laplace_hilbert4(coord);
  IF metadata IS NOT NULL THEN
    IF cardinality(metadata) <> ST_NPoints(path) THEN
      RAISE EXCEPTION 'metadata length mismatch';
    END IF;
    FOR i IN 1..cardinality(metadata) LOOP
      point := ST_PointN(path, i);
      path := ST_SetPoint(path, i - 1, ST_MakePoint(ST_X(point), ST_Y(point), ST_Z(point), metadata[i]::double precision));
    END LOOP;
  END IF;
  INSERT INTO entity (id, coord, hilbert, mask)
    VALUES (composed, coord, hilbert, carrier) ON CONFLICT DO NOTHING;
  INSERT INTO physicality (entity, tier, path, mask)
    VALUES (composed, altitude, path, carrier) ON CONFLICT DO NOTHING;
  RETURN composed;
END $$;

CREATE FUNCTION pg_temp.make_word(txt text) RETURNS blake3
LANGUAGE plpgsql AS $$
DECLARE
  cps blake3[];
  g1 blake3;
  g2 blake3;
BEGIN
  txt := txt || '_' || pg_current_xact_id()::text;
  SELECT array_agg(laplace_cp_id(ascii(c)) ORDER BY n) INTO cps
    FROM regexp_split_to_table(txt, '') WITH ORDINALITY t(c, n);
  -- Compose via two Tier-1 halves so every word sits canonically at Tier 2.
  g1 := pg_temp.put_node(cps[1:greatest(2, cardinality(cps) / 2)]);
  g2 := pg_temp.put_node(cps[(greatest(2, cardinality(cps) / 2) + 1):cardinality(cps)]);
  RETURN pg_temp.put_node(ARRAY[g1, g2]);
END $$;

DO $$
DECLARE
  sp blake3 := laplace_cp_id(32);
  qm blake3 := laplace_cp_id(63);
  w_how blake3 := pg_temp.make_word('salhowphaseone');
  w_does blake3 := pg_temp.make_word('saldoesphaseone');
  w_work blake3 := pg_temp.make_word('salworkphaseone');
  w_light blake3 := pg_temp.make_word(repeat(chr(9889), 12) || 'sallight' || repeat(chr(9889), 12));
  w_sherlock blake3 := pg_temp.make_word('salsherlockphaseone');
  w_holmes blake3 := pg_temp.make_word('salholmesphaseone');
  w_sh_span blake3;
  w_other_v blake3 := pg_temp.make_word('salotherverbp1');
  w_other_s blake3 := pg_temp.make_word('salothersubjp1');
  w_f blake3;
  w_fn_y blake3 := pg_temp.make_word('salfnyphaseone');
  w_bad blake3 := pg_temp.make_word('salbadtypephaseone');
  w_good blake3 := pg_temp.make_word('salgoodtypephaseone');
  w_tc blake3 := pg_temp.make_word('salwitnesstc');
  w_other blake3 := pg_temp.make_word('salwitnessother');
  w_empty blake3 := pg_temp.make_word('salwitnessempty');
  q_full blake3[];
  q_sh blake3[];
  q_hd blake3[];
  seq_before bigint;
  seq_after bigint;
  r record;
  tot_sal double precision;
  s_how double precision;
  s_does double precision;
  s_work double precision;
  s_light double precision;
  sl_how double precision;
  sl_does double precision;
  sl_light double precision;
  sl_sh double precision;
  sl_hm double precision;
  lc_bad double precision;
  lc_fny double precision;
  lc_good double precision;
  lc_iso double precision;
  claim_id blake3;
  c_mask bigint := laplace_mask_slot('kind', 'claim');
  m_loss bigint := (2::bigint << 33) | (2::bigint << 30) | 1;
  t_a blake3;
  t_b blake3;
  d_a blake3;
  d_b blake3;
  target_t3 blake3;
  distract_t3 blake3;
  picked blake3;
  picked_route smallint;
BEGIN
  -- 19 "How does <filler>" sentences (with question mark)
  FOR i IN 1..19 LOOP
    w_f := pg_temp.make_word('salfillhd' || i::text);
    PERFORM pg_temp.put_node(ARRAY[w_how, sp, w_does, sp, w_f, qm]);
  END LOOP;
  -- 1 target question: "How does lightning work?" -> co(how,does)=20
  q_full := ARRAY[w_how, sp, w_does, sp, w_light, sp, w_work, qm];
  PERFORM pg_temp.put_node(q_full);
  -- 1 additional sentence with lightning -> df(lightning)=2
  w_f := pg_temp.make_word('salfilllight2');
  PERFORM pg_temp.put_node(ARRAY[w_light, sp, w_f]);
  -- 40 additional sentences with how (not does) -> df(how)=60
  FOR i IN 1..40 LOOP
    w_f := pg_temp.make_word('salfillh' || i::text);
    PERFORM pg_temp.put_node(ARRAY[w_how, sp, w_other_v, sp, w_f]);
  END LOOP;
  -- 40 additional sentences with does (not how) -> df(does)=60
  FOR i IN 1..40 LOOP
    w_f := pg_temp.make_word('salfilld' || i::text);
    PERFORM pg_temp.put_node(ARRAY[w_other_s, sp, w_does, sp, w_f]);
  END LOOP;
  -- 14 additional sentences with work -> df(work)=15
  FOR i IN 1..14 LOOP
    w_f := pg_temp.make_word('salfillw' || i::text);
    PERFORM pg_temp.put_node(ARRAY[w_work, sp, w_f]);
  END LOOP;

  -- "Sherlock Holmes" collocation (df=3, df=4, co=3) + stored higher-tier concept
  FOR i IN 1..3 LOOP
    w_f := pg_temp.make_word('salfillsh' || i::text);
    PERFORM pg_temp.put_node(ARRAY[w_sherlock, sp, w_holmes, sp, w_f]);
  END LOOP;
  w_f := pg_temp.make_word('salfillhm4');
  PERFORM pg_temp.put_node(ARRAY[w_holmes, sp, w_f]);
  w_sh_span := pg_temp.put_node(ARRAY[w_sherlock, sp, w_holmes]);

  -- Zero seq_scan on physicality%
  SELECT coalesce(sum(seq_scan), 0) INTO seq_before
    FROM pg_stat_xact_all_tables WHERE relname LIKE 'physicality%';

  -- Verify exact df, info_bits, glue=0, sum=1.0, lightning > 4 * how/does
  tot_sal := 0.0;
  FOR r IN SELECT * FROM laplace_salience(q_full) ORDER BY ord LOOP
    tot_sal := tot_sal + r.salience;
    IF abs(r.info_bits - (-ln((r.df + 1.0) / (r.total + 1.0)) / ln(2.0))) > 1e-12 THEN
      RAISE EXCEPTION 'info_bits formula mismatch on ord %: got % (df=%, total=%)', r.ord, r.info_bits, r.df, r.total;
    END IF;
    IF r.id IN (sp, qm) THEN
      IF r.salience <> 0.0 THEN
        RAISE EXCEPTION 'glue token ord % must have salience=0, got %', r.ord, r.salience;
      END IF;
    ELSIF r.id = w_how THEN
      IF r.df <> 60 THEN RAISE EXCEPTION 'expected df(how)=60, got %', r.df; END IF;
      s_how := r.salience; sl_how := r.span_lift;
    ELSIF r.id = w_does THEN
      IF r.df <> 60 THEN RAISE EXCEPTION 'expected df(does)=60, got %', r.df; END IF;
      s_does := r.salience; sl_does := r.span_lift;
    ELSIF r.id = w_work THEN
      IF r.df <> 15 THEN RAISE EXCEPTION 'expected df(work)=15, got %', r.df; END IF;
      s_work := r.salience;
    ELSIF r.id = w_light THEN
      IF r.df <> 2 THEN RAISE EXCEPTION 'expected df(lightning)=2, got %', r.df; END IF;
      s_light := r.salience; sl_light := r.span_lift;
    END IF;
  END LOOP;

  IF abs(tot_sal - 1.0) > 1e-9 THEN
    RAISE EXCEPTION 'salience sum must be 1.0, got %', tot_sal;
  END IF;
  IF s_light <= 4.0 * s_how OR s_light <= 4.0 * s_does THEN
    RAISE EXCEPTION 'anchor salience (%) did not exceed 4x frame salience (how=%, does=%)', s_light, s_how, s_does;
  END IF;
  IF sl_how >= 0.0 OR sl_does >= 0.0 OR sl_light <= 0.0 THEN
    RAISE EXCEPTION 'unexpected full-question span_lift (how=%, does=%, light=%)', sl_how, sl_does, sl_light;
  END IF;

  -- Standalone frame vs specific span
  q_hd := ARRAY[w_how, sp, w_does];
  SELECT span_lift INTO sl_how FROM laplace_salience(q_hd) WHERE id = w_how;
  SELECT span_lift INTO sl_does FROM laplace_salience(q_hd) WHERE id = w_does;
  IF sl_how >= 0.0 OR sl_does >= 0.0 THEN
    RAISE EXCEPTION 'standalone frame "How does" span_lift should be < 0, got how=%, does=%', sl_how, sl_does;
  END IF;

  q_sh := ARRAY[w_sherlock, sp, w_holmes];
  SELECT span_lift INTO sl_sh FROM laplace_salience(q_sh) WHERE id = w_sherlock;
  SELECT span_lift INTO sl_hm FROM laplace_salience(q_sh) WHERE id = w_holmes;
  IF sl_sh <= 0.0 OR sl_hm <= 0.0 THEN
    RAISE EXCEPTION 'specific span "Sherlock Holmes" span_lift should be > 0, got sh=%, hm=%', sl_sh, sl_hm;
  END IF;

  -- Causal loss_contrast: M-outcome LOSS + attestation WIN/LOSS + shared bystander cancellation + scope isolation
  FOR i IN 1..3 LOOP
    w_f := pg_temp.make_word('salloss' || i::text);
    claim_id := pg_temp.put_node(ARRAY[w_fn_y, w_bad, w_f], ARRAY[1, m_loss, 1], c_mask);
    INSERT INTO attestation(claim, witness, lineage, games, tokens, score, "position", trust)
      VALUES (claim_id, w_tc, NULL, 1, 1, 0.0, i, 0.90);
    w_f := pg_temp.make_word('salwin' || i::text);
    claim_id := pg_temp.put_node(ARRAY[w_fn_y, w_good, w_f], NULL, c_mask);
    INSERT INTO attestation(claim, witness, lineage, games, tokens, score, "position", trust)
      VALUES (claim_id, w_tc, NULL, 1, 1, 1.0, i, 0.90);
  END LOOP;
  -- Opposing witness w_other says w_bad won (must NOT affect w_tc scope!)
  w_f := pg_temp.make_word('salotherw');
  claim_id := pg_temp.put_node(ARRAY[w_bad, w_f], NULL, c_mask);
  INSERT INTO attestation(claim, witness, lineage, games, tokens, score, "position", trust)
    VALUES (claim_id, w_other, NULL, 10, 10, 1.0, 1, 0.95);

  SELECT loss_contrast INTO lc_bad FROM laplace_salience(ARRAY[w_fn_y, w_bad, w_good], ARRAY[w_tc]) WHERE id = w_bad;
  SELECT loss_contrast INTO lc_fny FROM laplace_salience(ARRAY[w_fn_y, w_bad, w_good], ARRAY[w_tc]) WHERE id = w_fn_y;
  SELECT loss_contrast INTO lc_good FROM laplace_salience(ARRAY[w_fn_y, w_bad, w_good], ARRAY[w_tc]) WHERE id = w_good;
  IF lc_bad <= 0.5 OR abs(lc_fny) > 1e-9 OR lc_good >= -0.5 THEN
    RAISE EXCEPTION 'causal loss_contrast failed (bad=%, fny=%, good=%)', lc_bad, lc_fny, lc_good;
  END IF;

  -- No policy is exactly the raw projection, including positional duplicates.
  IF EXISTS (
    SELECT * FROM laplace_salience(ARRAY[w_fn_y,w_bad,w_good,w_bad], ARRAY[w_tc])
    EXCEPT ALL
    SELECT * FROM laplace_prompt_salience(ARRAY[w_fn_y,w_bad,w_good,w_bad], ARRAY[w_tc], '{}'::blake3[])
  ) THEN RAISE EXCEPTION 'empty predicate set changed scoped salience'; END IF;
  -- Refusing an ordinary predicate leaves its posting counts intact.
  -- Explicit outcomes on the other predicate still count.
  IF NOT EXISTS (
    SELECT 1 FROM laplace_prompt_salience(ARRAY[w_bad,w_good], ARRAY[w_tc], ARRAY[w_bad,w_good])
    HAVING count(*) = 2 AND max(loss_contrast) FILTER (WHERE id=w_bad) = lc_bad
      AND max(loss_contrast) FILTER (WHERE id=w_good) = 0 AND min(df)>0
  ) THEN RAISE EXCEPTION 'predicate filtering lost an explicit outcome or included refused testimony'; END IF;
  IF EXISTS (
    SELECT 1 FROM laplace_prompt_salience(ARRAY[w_bad,w_good], '{}'::blake3[], ARRAY[w_good])
    WHERE loss_contrast <> 0
  ) THEN RAISE EXCEPTION 'prompt policy leaked testimony across an empty scope'; END IF;
  IF EXISTS (
    SELECT 1 FROM laplace_prompt_salience(ARRAY[w_bad,w_good], NULL, ARRAY[w_fn_y])
    WHERE id = w_good AND loss_contrast >= 0
  ) THEN RAISE EXCEPTION 'subject matched as a predicate'; END IF;

  -- The outcome is on the last child, outside the prompt. Its said field
  -- is zero. A predicate-only shortcut or a role-only check would lose it.
  DECLARE
    anchor blake3 := pg_temp.make_word('sallatemark');
    predicate_id blake3 := pg_temp.make_word('sallaterel');
    tail blake3 := pg_temp.make_word('sallatetail');
  BEGIN
    claim_id := pg_temp.put_node(ARRAY[anchor, predicate_id, tail], ARRAY[1,1,(2::bigint << 33) | 1], c_mask);
    INSERT INTO attestation(claim, witness, lineage, games, tokens, score, "position", trust)
      VALUES (claim_id, w_tc, NULL, 1, 1, 1.0, 0, 0.90);
    IF NOT EXISTS (
      SELECT 1 FROM laplace_prompt_salience(ARRAY[anchor,anchor], NULL, ARRAY[predicate_id])
      HAVING count(*) = 2 AND min(loss_contrast) > 0 AND min(loss_contrast) = max(loss_contrast)
    ) THEN RAISE EXCEPTION 'predicate filtering lost an outcome on a different vertex'; END IF;
    -- A claim can score its endpoint arguments without voting on the
    -- predicate itself. A mark on the opposite end still scores the subject.
    IF EXISTS (
      SELECT 1 FROM laplace_prompt_salience(ARRAY[anchor,predicate_id,tail,anchor],NULL,'{}'::blake3[],true) p
      FULL JOIN laplace_prompt_salience(ARRAY[anchor,predicate_id,tail,anchor],NULL,'{}'::blake3[],false) raw_view USING(ord)
      WHERE p.id IS DISTINCT FROM raw_view.id OR p.df IS DISTINCT FROM raw_view.df
         OR p.info_bits IS DISTINCT FROM raw_view.info_bits OR p.span_lift IS DISTINCT FROM raw_view.span_lift
         OR (p.id=predicate_id AND (p.loss_contrast<>0 OR raw_view.loss_contrast<=0))
         OR (p.id<>predicate_id AND (p.loss_contrast<=0 OR p.loss_contrast<>raw_view.loss_contrast))
    ) THEN RAISE EXCEPTION 'endpoint evidence changed a position, an eligible outcome or a structural statistic'; END IF;
    IF EXISTS (
      SELECT 1 FROM laplace_prompt_salience(ARRAY[predicate_id,tail],ARRAY[w_tc],'{}'::blake3[],true)
      WHERE (id=predicate_id AND loss_contrast<>0) OR (id=tail AND loss_contrast<=0)
    ) THEN RAISE EXCEPTION 'scoped endpoint evidence changed role policy'; END IF;
  END;

  -- A claim bearing an interior loss appears in both the claim and
  -- assertion indexes. Count it once and keep a separate non-claim
  -- assertion. A scoped call can see only the first of these two.
  DECLARE
    anchor blake3 := pg_temp.make_word('saloverlapanchor');
    relation_id blake3 := pg_temp.make_word('saloverlaprelation');
    tail blake3 := pg_temp.make_word('saloverlaptail');
    evidence double precision[];
  BEGIN
    claim_id := pg_temp.put_node(ARRAY[anchor,relation_id,tail],ARRAY[1,m_loss,1],c_mask);
    INSERT INTO attestation(claim,witness,lineage,games,tokens,score,"position",trust)
      VALUES (claim_id,w_tc,NULL,1,1,1.0,0,1.0);
    PERFORM pg_temp.put_node(ARRAY[tail,anchor],ARRAY[m_loss,1]);
    SELECT array_agg(loss_contrast ORDER BY ord) INTO evidence
      FROM laplace_prompt_salience(ARRAY[anchor,relation_id,anchor],NULL,'{}'::blake3[],true);
    IF evidence IS DISTINCT FROM ARRAY[2.0::float8/3,0,2.0::float8/3] THEN
      RAISE EXCEPTION 'duplicate or missing endpoint outcome (%)',evidence;
    END IF;
    SELECT array_agg(loss_contrast ORDER BY ord) INTO evidence
      FROM laplace_prompt_salience(ARRAY[anchor,relation_id,anchor],NULL,'{}'::blake3[],false);
    IF evidence IS DISTINCT FROM ARRAY[2.0::float8/3,0.5,2.0::float8/3] THEN
      RAISE EXCEPTION 'duplicate or missing full-path outcome (%)',evidence;
    END IF;
    SELECT array_agg(loss_contrast ORDER BY ord) INTO evidence
      FROM laplace_prompt_salience(ARRAY[anchor,relation_id,anchor],ARRAY[w_tc],'{}'::blake3[],true);
    IF evidence IS DISTINCT FROM ARRAY[0.5,0,0.5]::float8[] THEN
      RAISE EXCEPTION 'scope or interior mark lost in endpoint projection (%)',evidence;
    END IF;
  END;

  SELECT loss_contrast INTO lc_iso FROM laplace_salience(ARRAY[w_fn_y, w_bad], ARRAY[w_empty]) WHERE id = w_bad;
  IF lc_iso <> 0.0 THEN
    RAISE EXCEPTION 'empty witness scope leaked loss_contrast=%', lc_iso;
  END IF;

  -- Default 1-arg call (scope DEFAULT NULL) must compute unscoped loss_contrast; explicit '{}' must stay fail-closed (0.0).
  SELECT loss_contrast INTO lc_good FROM laplace_salience(ARRAY[w_fn_y, w_bad, w_good]) WHERE id = w_good;
  IF lc_good >= -0.5 THEN
    RAISE EXCEPTION 'default unscoped laplace_salience dropped loss_contrast (good=%)', lc_good;
  END IF;
  SELECT loss_contrast INTO lc_iso FROM laplace_salience(ARRAY[w_fn_y, w_bad, w_good], '{}'::blake3[]) WHERE id = w_good;
  IF lc_iso <> 0.0 THEN
    RAISE EXCEPTION 'explicit empty scope leaked loss_contrast=%', lc_iso;
  END IF;

  -- An indirectly attested loss above a deep chain. The witness also
  -- has an unrelated spelling path, which cannot prove a negative.
  w_f := pg_temp.make_word('saldeep');
  claim_id := pg_temp.put_node(ARRAY[w_f,w_good],ARRAY[m_loss,1],c_mask);
  FOR i IN 1..7 LOOP
    claim_id := pg_temp.put_node(ARRAY[claim_id,sp]);
  END LOOP;
  INSERT INTO attestation(claim,witness,lineage,games,tokens,score,"position",trust)
    VALUES (claim_id,w_tc,NULL,1,1,0,1,1);
  SELECT loss_contrast INTO lc_bad FROM laplace_salience(ARRAY[w_f],ARRAY[w_tc]);
  SELECT loss_contrast INTO lc_iso FROM laplace_salience(ARRAY[w_f],ARRAY[w_empty]);
  IF lc_bad IS DISTINCT FROM 0.5 OR lc_iso IS DISTINCT FROM 0.0 THEN
    RAISE EXCEPTION 'deep witness provenance lost or leaked (%, %)', lc_bad, lc_iso;
  END IF;

  -- There are two distinct selections. The stored prompt is an exact
  -- distance-zero GIN curve. GiST nominates one *centroid* neighbor, which
  -- need not win the directed curve ranking. Wrap each target constituent
  -- twice so it has the same centroid but no member shared with q_full.
  -- Only the GiST can supply that target. Keep the overlapping distractor.
  t_b := pg_temp.make_word(repeat(chr(9889), 12) || 'asllight' || repeat(chr(9889), 12));
  t_a := pg_temp.put_node(
      array_fill(t_b, ARRAY[greatest(1, round(1000.0 * s_light)::int)]) ||
      array_fill(pg_temp.put_node(ARRAY[w_work,w_work]), ARRAY[greatest(1, round(1000.0 * s_work)::int)]) ||
      array_fill(pg_temp.put_node(ARRAY[w_how,w_how]), ARRAY[greatest(1, round(1000.0 * s_how)::int)]) ||
      array_fill(pg_temp.put_node(ARRAY[w_does,w_does]), ARRAY[greatest(1, round(1000.0 * s_does)::int)]));
  target_t3 := t_a;
  d_a := pg_temp.put_node(ARRAY[sp, sp, qm]);
  d_b := pg_temp.put_node(ARRAY[qm, sp, qm]);
  distract_t3 := pg_temp.put_node(ARRAY[d_a, w_how, d_b, w_does]);

  SELECT c.entity, c.route INTO STRICT picked, picked_route
    FROM laplace_couple(q_full, 1::bigint, '{}'::blake3[], 0::smallint, 0.0::double precision, 1,NULL,2.0,NULL,NULL,NULL,NULL,NULL) c
   WHERE c.route = 2 AND c.distance=0;
  IF picked IS DISTINCT FROM laplace_compose(q_full) THEN
    RAISE EXCEPTION 'COUPLE lost the exact directed curve at fan=1';
  END IF;

  -- Enumerate the union to inspect the single GiST-only nomination.
  -- Independent of the final keep, every layout occurrence in the stored
  -- prompt must project back to its original ordinal, including repeats.
  CREATE TEMP TABLE sal_field ON COMMIT DROP AS
    SELECT * FROM laplace_couple(q_full,1,'{}',0::smallint,0,2147483647,NULL,2.0,NULL,NULL,NULL,NULL,NULL);
  IF (SELECT array_agg(occ ORDER BY occ) FROM sal_field WHERE route=1 AND entity=laplace_compose(q_full))
      IS DISTINCT FROM ARRAY[1,2,3,4,5,6,7,8]
     OR NOT EXISTS(SELECT FROM sal_field WHERE route=2 AND entity=distract_t3)
     OR EXISTS(SELECT FROM sal_field WHERE route=1 AND entity=target_t3) THEN
    RAISE EXCEPTION 'COUPLE occurrence projection or nomination provenance is wrong';
  END IF;
  SELECT c.entity,c.route INTO STRICT picked,picked_route FROM sal_field c
    WHERE c.route=2 AND NOT EXISTS(SELECT FROM sal_field h WHERE h.route=1 AND h.entity=c.entity);
  IF picked IS DISTINCT FROM target_t3 THEN
    RAISE EXCEPTION 'laplace_couple did not nominate salience-anchored curve (got % route %, expected % vs distractor %)',
      picked, picked_route, target_t3, distract_t3;
  END IF;

  -- Large posting trees and separators on the populated corpus.
  DECLARE
    t0 timestamptz := clock_timestamp();
    elapsed double precision;
  BEGIN
    PERFORM * FROM laplace_salience(ARRAY[sp, qm, laplace_id('the'), w_light]);
    elapsed := extract(epoch FROM (clock_timestamp() - t0));
    IF elapsed >= 0.5 THEN
      RAISE EXCEPTION 'high-df salience exceeded 0.5s budget: %s', elapsed;
    END IF;
  END;

  SELECT coalesce(sum(seq_scan), 0) INTO seq_after
    FROM pg_stat_xact_all_tables WHERE relname LIKE 'physicality%';
  IF seq_after <> seq_before THEN
    RAISE EXCEPTION 'laplace_salience triggered physicality seq_scan (% -> %)', seq_before, seq_after;
  END IF;
END $$;

-- Neither a high posting count nor earlier out-of-scope testimony can
-- erase the only admissible negative. Vary work_mem across a sort spill.
DO $$
DECLARE
  common blake3 := pg_temp.make_word('salcommon');
  rare blake3 := pg_temp.make_word('salrare');
  other blake3 := pg_temp.make_word('saloutside');
  target blake3 := pg_temp.make_word('salinside');
  bits bigint := laplace_mask_slot('kind','claim');
  initial_mem text := current_setting('work_mem');
  before_seq bigint;
  measured bigint[];
  losses double precision[];
  resident double precision[];
BEGIN
  CREATE TEMP TABLE sal_claims ON COMMIT DROP AS
    SELECT i, parts, laplace_compose(parts) AS claim,
           ST_GeomFromEWKB((SELECT laplace_centroid4d_ewkb(
             coalesce(e.coord, ST_GeomFromEWKB(laplace_cp_coord_ewkb(laplace_codepoint(x)))))
             FROM unnest(parts) x LEFT JOIN entity e ON e.id=x)) AS point
    FROM (SELECT i, ARRAY[common,laplace_cp_id(20000+i)] ||
            CASE WHEN i>4032 THEN ARRAY[rare] ELSE '{}'::blake3[] END AS parts
          FROM generate_series(1,4097) i) input;
  INSERT INTO entity(id,coord,hilbert,mask)
    SELECT claim,point,laplace_hilbert4(point),bits FROM sal_claims;
  INSERT INTO physicality(entity,tier,path,mask)
    SELECT claim,3::smallint,laplace_path(parts),bits FROM sal_claims ORDER BY i;
  INSERT INTO attestation(claim,witness,lineage,games,tokens,score,"position",trust)
    SELECT claim,CASE WHEN i=4097 THEN target ELSE other END,NULL,1,1,
           CASE WHEN i=4097 THEN 0.0 ELSE 1.0 END,i,1.0 FROM sal_claims;
  SELECT coalesce(sum(seq_scan),0) INTO before_seq FROM pg_stat_xact_all_tables WHERE relname LIKE 'physicality%';
  PERFORM set_config('work_mem','64kB',true);
  SELECT array_agg(df ORDER BY ord) INTO measured
    FROM laplace_salience(ARRAY[common,rare,common],ARRAY[target]);
  IF measured IS DISTINCT FROM ARRAY[4097,65,4097]::bigint[] THEN
    RAISE EXCEPTION 'incorrect trajectory counts in a small workspace (%)', measured;
  END IF;
  SELECT array_agg(loss_contrast ORDER BY id) INTO losses
    FROM laplace_salience(ARRAY[common,rare], ARRAY[target]);
  -- Each preceding claim contributes one win. The last claim is a
  -- loss for both keys. A prefix limit or DF retirement changes these
  -- rational contrasts even if the scoped access path still passes.
  SELECT array_agg(loss_contrast ORDER BY ord) INTO resident
    FROM laplace_prompt_salience(ARRAY[common,rare,common],NULL,'{}'::blake3[],true);
  IF resident IS DISTINCT FROM ARRAY[-4095::float8/4098,-63::float8/66,-4095::float8/4098] THEN
    RAISE EXCEPTION 'high DF or spill lost signed testimony (%)',resident;
  END IF;
  PERFORM set_config('work_mem','16MB',true);
  IF (SELECT array_agg(df ORDER BY ord) FROM laplace_salience_df(ARRAY[common,rare,common]))
      IS DISTINCT FROM measured THEN
    RAISE EXCEPTION 'candidate and sequence readers disagree on visible posting counts';
  END IF;
  SELECT array_agg(loss_contrast ORDER BY id) INTO resident
    FROM laplace_salience(ARRAY[common,rare], ARRAY[target]);
  PERFORM set_config('work_mem',initial_mem,true);
  IF losses IS DISTINCT FROM ARRAY[0.5,0.5]::double precision[] OR resident IS DISTINCT FROM losses THEN
    RAISE EXCEPTION 'late loss evidence changed by degree or memory (%, %)', losses, resident;
  END IF;
  IF (SELECT coalesce(sum(seq_scan),0) FROM pg_stat_xact_all_tables WHERE relname LIKE 'physicality%') <> before_seq THEN
    RAISE EXCEPTION 'wide loss probe used a sequential physicality scan';
  END IF;
  -- A pending GIN posting can outlive a deleted row until vacuum.
  DELETE FROM physicality WHERE entity=(SELECT claim FROM sal_claims WHERE i=1);
  IF (SELECT df FROM laplace_salience_df(ARRAY[common])) IS DISTINCT FROM 4096::bigint THEN
    RAISE EXCEPTION 'deleted observation counted from stale index TID';
  END IF;
END $$;

-- Contradictory evidence on an exact phrase and one of its constituents.
-- All four occurrences use their original ordinal and global degree.
DO $$
DECLARE
  a blake3:=pg_temp.make_word('salwindowa');
  b blake3:=pg_temp.make_word('salwindowb');
  c blake3:=pg_temp.make_word('salwindowc');
  sp blake3:=laplace_cp_id(32);
  phrase blake3:=pg_temp.put_node(ARRAY[a,sp,b]);
  positive bigint:=(2::bigint << 30) | 1;
  negative bigint:=(2::bigint << 33) | (2::bigint << 30) | 1;
  words blake3[]:=ARRAY[a,sp,b,a];
  evidence double precision[];
BEGIN
  PERFORM pg_temp.put_node(ARRAY[phrase,c],ARRAY[negative,1]);
  PERFORM pg_temp.put_node(ARRAY[a,c],ARRAY[positive,1]);
  SELECT array_agg(loss_contrast ORDER BY ord) INTO evidence
    FROM laplace_prompt_salience(words,NULL,'{}'::blake3[],true,ARRAY[1,1,1,2]);
  IF evidence IS DISTINCT FROM ARRAY[0.5,0,0.5,-0.5]::double precision[] THEN
    RAISE EXCEPTION 'ordered window testimony lost, repeated or leaked: %',evidence;
  END IF;
  IF EXISTS (SELECT FROM laplace_prompt_salience(words,NULL,'{}'::blake3[],true,ARRAY[1,1,2,2])
             WHERE loss_contrast IS DISTINCT FROM CASE WHEN id=a THEN -0.5 ELSE 0 END)
  OR EXISTS (SELECT FROM laplace_prompt_salience(ARRAY[b,sp,a],NULL,'{}'::blake3[],true,ARRAY[1,1,1])
             WHERE loss_contrast IS DISTINCT FROM CASE WHEN id=a THEN -0.5 ELSE 0 END)
  OR EXISTS (SELECT FROM laplace_prompt_salience(words,'{}'::blake3[],'{}'::blake3[],true,ARRAY[1,1,1,2])
             WHERE loss_contrast<>0)
  OR EXISTS (SELECT FROM laplace_prompt_salience(words,NULL,'{}'::blake3[],true) raw
             JOIN laplace_prompt_salience(words,NULL,'{}'::blake3[],true,ARRAY[1,1,1,2]) loc USING(ord)
             JOIN laplace_prompt_salience(words,NULL,'{}'::blake3[],true,ARRAY[1,1,1,1]) same_sentence USING(ord)
             WHERE (raw.id=a AND raw.loss_contrast<>-0.5)
                OR (raw.id,raw.df,raw.total,raw.info_bits)
                IS DISTINCT FROM (loc.id,loc.df,loc.total,loc.info_bits)
                OR raw.span_lift IS DISTINCT FROM same_sentence.span_lift
                OR (loc.ord=4 AND loc.span_lift IS DISTINCT FROM 0::float8)
                OR (loc.ord=1 AND loc.span_lift IS DISTINCT FROM raw.span_lift)) THEN
    RAISE EXCEPTION 'window policy crossed a sentence, reversed direction, bypassed scope or altered DF';
  END IF;
  BEGIN
    PERFORM * FROM laplace_prompt_salience(words,NULL,'{}'::blake3[],true,ARRAY[1,1]);
    RAISE EXCEPTION 'partial sentence ordinals accepted';
  EXCEPTION WHEN invalid_parameter_value THEN NULL; END;
END $$;
ROLLBACK;
SELECT 'salience: GIN df above hub cap, info_bits, glue zeroing, span_lift, causal loss_contrast, witness scope, and couple centroid weighting verified with zero seq_scan';
