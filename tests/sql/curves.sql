\set ECHO none
\pset format unaligned
\pset tuples_only on
SET client_min_messages = warning;
-- The deployed database is shared: the fixture rows are written inside this
-- transaction and rolled back. A stored row with the same identity has the
-- same constituents and coordinate, so it is kept as it is.
BEGIN;
CREATE TEMP TABLE curve_fixture AS
SELECT laplace_id(word) AS id, laplace_tier(word) AS tier, laplace_coord(word) AS coord,
  laplace_hilbert(word) AS hilbert,
  laplace_path(ARRAY(SELECT laplace_cp_id(ascii(c)) FROM regexp_split_to_table(word,'') WITH ORDINALITY t(c,n) ORDER BY n)) AS path
FROM unnest(ARRAY['dog','cat','act','tac','caaat']) word;
INSERT INTO curve_fixture
SELECT laplace_compose(parts),greatest(laplace_tier('dog'),laplace_tier('cat'))+1,point,
  laplace_hilbert4(point),laplace_path(parts)
FROM (SELECT ARRAY[laplace_id('dog'),laplace_id('dog'),laplace_id('cat')] AS parts,
  ST_GeomFromEWKB((SELECT laplace_centroid4d_ewkb(p) FROM unnest(ARRAY[
    laplace_coord('dog'),laplace_coord('dog'),laplace_coord('cat')]) p)) AS point) composed;
INSERT INTO entity(id,coord,hilbert) SELECT id,coord,hilbert FROM curve_fixture ON CONFLICT DO NOTHING;
-- One repeated ID occupies far fewer packed vertices than positions.
DO $$ DECLARE
  word blake3:=laplace_id('dog');
  parts blake3[]:=array_fill(word,ARRAY[4097]);
  composite blake3:=laplace_compose(parts);
  packed geometry:=laplace_path(parts);
  got bytea;
BEGIN
  IF laplace_follows(packed,ARRAY[word]) IS DISTINCT FROM parts[2:4097]
     OR laplace_precedes(packed,ARRAY[word]) IS DISTINCT FROM parts[1:4096] THEN
    RAISE EXCEPTION 'neighbour counts lost compressed occurrences';
  END IF;
  INSERT INTO entity(id,coord,hilbert) VALUES(composite,laplace_coord('dog'),laplace_hilbert('dog')) ON CONFLICT DO NOTHING;
  INSERT INTO physicality(entity,tier,path) VALUES(composite,laplace_tier('dog')+1,packed) ON CONFLICT DO NOTHING;
  SELECT curve_ewkb INTO got FROM laplace_curves(ARRAY[composite]);
  IF ST_NPoints(ST_GeomFromEWKB(got)) IS DISTINCT FROM cardinality(parts) THEN
    RAISE EXCEPTION 'curve projection lost repeated coordinates';
  END IF;
END $$;
INSERT INTO physicality(entity,tier,path) SELECT id,tier,path FROM curve_fixture ON CONFLICT DO NOTHING;
CREATE FUNCTION pg_temp.cp_point(cp integer) RETURNS geometry LANGUAGE SQL IMMUTABLE
BEGIN ATOMIC SELECT ST_GeomFromEWKB(laplace_cp_coord_ewkb(cp)); END;
DO $$ DECLARE
  dogdogcat blake3:=laplace_compose(ARRAY[laplace_id('dog'),laplace_id('dog'),laplace_id('cat')]);
  dog_line geometry:=ST_MakeLine(ARRAY[pg_temp.cp_point(100),pg_temp.cp_point(111),pg_temp.cp_point(103)]);
  cat_line geometry:=ST_MakeLine(ARRAY[pg_temp.cp_point(99),pg_temp.cp_point(97),pg_temp.cp_point(116)]);
  run_line geometry:=ST_MakeLine(ARRAY[laplace_coord('dog'),laplace_coord('dog'),laplace_coord('cat')]);
  got record; n bigint;
BEGIN
  -- A word realizes through its atoms' Tier-0 coordinates, in path order.
  SELECT * INTO got FROM laplace_curves(ARRAY[laplace_id('dog')]);
  IF got.i<>1 OR got.entity<>laplace_id('dog') OR ST_AsEWKB(ST_GeomFromEWKB(got.curve_ewkb))<>ST_AsEWKB(dog_line) THEN
    RAISE EXCEPTION 'a word did not realize its atoms'' floor coordinates in order';
  END IF;
  -- A composition realizes through its children's entity coordinates, every
  -- repetition of a run written out; the packed carrier is not the curve.
  SELECT * INTO got FROM laplace_curves(ARRAY[dogdogcat]);
  IF ST_AsEWKB(ST_GeomFromEWKB(got.curve_ewkb))<>ST_AsEWKB(run_line) THEN
    RAISE EXCEPTION 'a run-compressed composition did not realize every repetition at its children''s coordinates';
  END IF;
  IF got.curve_ewkb=(SELECT ST_AsEWKB(path) FROM curve_fixture WHERE id=dogdogcat) THEN
    RAISE EXCEPTION 'the packed identity carrier was returned as shape';
  END IF;
  -- One row an input occurrence, in input order; an atom and an absent
  -- entity have no curve.
  SELECT count(*) INTO n FROM laplace_curves(ARRAY[laplace_id('dog'),laplace_cp_id(65),
      laplace_id('unrecorded curve probe'),laplace_id('dog')]) c
    WHERE (c.i IN (1,4) AND c.entity=laplace_id('dog') AND c.curve_ewkb IS NOT NULL)
       OR (c.i=2 AND c.entity=laplace_cp_id(65) AND c.curve_ewkb IS NULL)
       OR (c.i=3 AND c.curve_ewkb IS NULL);
  IF n<>4 THEN
    RAISE EXCEPTION 'occurrences, atoms or absent entities were not answered one row each';
  END IF;
  -- The measures are given realized curves: identical shapes are 0 apart, and
  -- the distance is the measure of the two realized curves.
  IF laplace_frechet4d((SELECT ST_GeomFromEWKB(curve_ewkb) FROM laplace_curves(ARRAY[laplace_id('dog')])),dog_line)<>0
     OR laplace_frechet4d((SELECT ST_GeomFromEWKB(curve_ewkb) FROM laplace_curves(ARRAY[laplace_id('cat')])),
                          (SELECT ST_GeomFromEWKB(curve_ewkb) FROM laplace_curves(ARRAY[laplace_id('dog')])))
        <>laplace_frechet4d(cat_line,dog_line) THEN
    RAISE EXCEPTION 'shape measures disagree with the realized curves';
  END IF;
  -- Permutations share one deterministic 4D centroid while ordered shapes diverge monotonically forward.
  DECLARE
    cat_c geometry := ST_GeomFromEWKB((SELECT curve_ewkb FROM laplace_curves(ARRAY[laplace_id('cat')])));
    act_c geometry := ST_GeomFromEWKB((SELECT curve_ewkb FROM laplace_curves(ARRAY[laplace_id('act')])));
    tac_c geometry := ST_GeomFromEWKB((SELECT curve_ewkb FROM laplace_curves(ARRAY[laplace_id('tac')])));
    caaat_c geometry := ST_GeomFromEWKB((SELECT curve_ewkb FROM laplace_curves(ARRAY[laplace_id('caaat')])));
  BEGIN
    IF ST_AsEWKB(laplace_coord('cat'))<>ST_AsEWKB(laplace_coord('act'))
       OR ST_AsEWKB(laplace_coord('cat'))<>ST_AsEWKB(laplace_coord('tac'))
       OR ST_AsEWKB(laplace_coord('cat'))=ST_AsEWKB(laplace_coord('caaat')) THEN
      RAISE EXCEPTION 'centroid invariance vs multiplicity check failed on cat/act/tac/caaat';
    END IF;
    IF laplace_hausdorff4d(cat_c,tac_c)<>0 THEN
      RAISE EXCEPTION 'unordered hausdorff4d(cat,tac) should be 0, got %', laplace_hausdorff4d(cat_c,tac_c);
    END IF;
    IF laplace_frechet4d(cat_c,tac_c)<=0 OR laplace_dtw4d(cat_c,tac_c)<=0 OR laplace_edr4d(cat_c,tac_c,0.0001)<=0 THEN
      RAISE EXCEPTION 'directed curve distances between cat and reversed tac must be > 0';
    END IF;
    IF laplace_frechet4d(cat_c,act_c)<=0 OR laplace_dtw4d(cat_c,act_c)<=0 OR laplace_edr4d(cat_c,act_c,0.0001)<=0 THEN
      RAISE EXCEPTION 'directed curve distances between cat and permuted act must be > 0';
    END IF;
    IF laplace_frechet4d(cat_c,caaat_c)<>0 THEN
      RAISE EXCEPTION 'frechet4d(cat,caaat) should absorb continuous repeat runs to 0, got %', laplace_frechet4d(cat_c,caaat_c);
    END IF;
    -- Sub-trajectory 4D Frechet aligns [dog, cat] onto [dog, dog, cat] at window [2..3] with distance 0.
    DECLARE
      sub_q geometry := ST_MakeLine(ARRAY[laplace_coord('dog'), laplace_coord('cat')]);
      sub_r record;
      gs_n integer;
    BEGIN
      SELECT * INTO sub_r FROM laplace_subtrajectory_frechet4d(sub_q, run_line);
      IF sub_r.distance <> 0 OR sub_r.match_start <> 2 OR sub_r.match_end <> 3 THEN
        RAISE EXCEPTION 'laplace_subtrajectory_frechet4d mismatch: dist=%, start=%, end=%',
          sub_r.distance, sub_r.match_start, sub_r.match_end;
      END IF;
      -- Gram-Schmidt novelty: [1,0,0], [2,0,0] (collinear -> residual 0), [0,3,0] (orthogonal -> residual 3).
      SELECT count(*) INTO gs_n FROM laplace_gram_schmidt_novelty(
        ARRAY[1.0,0.0,0.0, 2.0,0.0,0.0, 0.0,3.0,0.0]::float8[], 3) g
      WHERE (g.ordinal = 1 AND abs(g.residual_norm - 1.0) < 1e-12)
         OR (g.ordinal = 2 AND g.residual_norm = 0.0)
         OR (g.ordinal = 3 AND abs(g.residual_norm - 3.0) < 1e-12);
      IF gs_n <> 3 THEN
        RAISE EXCEPTION 'laplace_gram_schmidt_novelty failed collinearity/orthogonality test';
      END IF;
    END;
  END;
END $$;
ROLLBACK;
SELECT 'curves: words and runs realize at their constituents'' real coordinates; atoms, absent ids and carriers are not shape';
