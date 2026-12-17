-- The two multi-lines visit a,b,c,d,e in the same order. Their break
-- falls on opposite sides of c. Concatenating vertices loses that fact.
DO $$
DECLARE
  ids blake3[] := ARRAY(SELECT laplace_cp_id(i) FROM generate_series(97,101) i);
  line geometry := laplace_path(ids[1:2]);
  pt geometry := ST_PointN(line,1);
  marked geometry := ST_SetPoint(line,0,ST_MakePoint(ST_X(pt),ST_Y(pt),ST_Z(pt),1073741825));
  a geometry := ST_Collect(line,laplace_path(ids[3:5]));
  b geometry := ST_Collect(laplace_path(ids[1:3]),laplace_path(ids[4:5]));
  target geometry := ST_Collect(marked,laplace_path(ids[3:5]));
  nested geometry := ST_SetSRID(ST_Collect(pt,a),4326);
  tagged geometry := ST_SetSRID(ST_Collect(pt,target),4326);
BEGIN
  IF ST_AsEWKB(a) IS NOT DISTINCT FROM ST_AsEWKB(b)
     OR laplace_path_enrich(a,b) IS NOT NULL
     OR laplace_path_enrich_ewkb(a,b) IS NOT NULL
     OR laplace_path_enrich(a,ST_SetSRID(a,4326)) IS NOT NULL THEN
    RAISE EXCEPTION 'multipart identity lost a member boundary or SRID';
  END IF;
  BEGIN
    PERFORM laplace_stage_compatible(ids[1],ids[1],a,b,NULL,NULL,true);
    RAISE EXCEPTION 'stage compatibility accepted changed member boundaries';
  EXCEPTION WHEN check_violation THEN NULL;
  END;
  IF ST_AsEWKB(laplace_path_enrich(a,a)) IS DISTINCT FROM ST_AsEWKB(a)
     OR laplace_path_enrich_ewkb(ST_SetSRID(line,4326),ST_SetSRID(marked,4326))
          IS DISTINCT FROM ST_AsEWKB(ST_SetSRID(marked,4326))
     OR ST_AsEWKB(laplace_path_enrich(a,target)) IS DISTINCT FROM ST_AsEWKB(target)
     OR ST_AsEWKB(laplace_path_enrich(target,a)) IS DISTINCT FROM ST_AsEWKB(target)
     OR ST_AsEWKB(laplace_path_enrich(nested,tagged)) IS DISTINCT FROM ST_AsEWKB(tagged)
     OR laplace_path_enrich_ewkb(nested,tagged) IS DISTINCT FROM ST_AsEWKB(tagged)
     OR NOT laplace_stage_compatible(ids[1],ids[1],nested,tagged,NULL,NULL,true) THEN
    RAISE EXCEPTION 'annotation enrichment lost a member, role, SRID or collection';
  END IF;
END $$;
