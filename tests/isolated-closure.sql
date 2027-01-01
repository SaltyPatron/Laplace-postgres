-- Run only in the disposable cluster created by isolated-install.py.
-- Introduce two kinds of broken links directly, never through the publisher.
BEGIN;
DO $$ BEGIN
    IF current_setting('laplace_test.cluster',true) IS DISTINCT FROM 'isolated' THEN
        RAISE EXCEPTION 'requires isolated-install.py';
    END IF;
END $$;

CREATE FUNCTION pg_temp.closure_frame(VARIADIC fields bytea[]) RETURNS bytea LANGUAGE sql AS $$
    SELECT int2send(cardinality(fields)::smallint) ||
        string_agg(int4send(coalesce(octet_length(v),-1)) || coalesce(v,''::bytea),''::bytea ORDER BY i)
    FROM unnest(fields) WITH ORDINALITY f(v,i)
$$;
DO $$
DECLARE
    leaf blake3 := laplace_cp_id(41055);
    lhs blake3[] := ARRAY[laplace_cp_id(41056),laplace_cp_id(41057)];
    rhs blake3[] := ARRAY[laplace_cp_id(41058),laplace_cp_id(41059)];
    missing blake3 := laplace_compose(lhs);
    bare blake3 := laplace_compose(rhs);
    members blake3[] := ARRAY[leaf,leaf,missing,missing,bare,leaf,missing];
    root blake3 := laplace_compose(members);
    raw text := chr(41055)||chr(41055)||repeat(chr(41056)||chr(41057),2)||
                chr(41058)||chr(41059)||chr(41055)||chr(41056)||chr(41057);
    roots bytea := pg_temp.closure_frame(blake3_send(root), ST_AsEWKB(laplace_coord(raw)),
        int8send(laplace_hilbert(raw)), int8send(0), boolsend(false));
    paths bytea := pg_temp.closure_frame(blake3_send(root), int2send(2::smallint),
        ST_AsEWKB(laplace_path(members)), mask256_send(0::bigint::mask256), boolsend(false));
    left_text text := chr(41056)||chr(41057);
    left_row bytea := pg_temp.closure_frame(blake3_send(missing),ST_AsEWKB(laplace_coord(left_text)),
        int8send(laplace_hilbert(left_text)),int8send(0),boolsend(false));
    left_path bytea := pg_temp.closure_frame(blake3_send(missing),int2send(1::smallint),
        ST_AsEWKB(laplace_path(lhs)),mask256_send(0::bigint::mask256),boolsend(false));
    right_text text := chr(41058)||chr(41059);
    before_audit jsonb := laplace_audit_admitted('closure');
    report jsonb;
    stats jsonb;
    example jsonb;
BEGIN
    IF (before_audit #>> '{closure,unresolved_references}')::bigint <> 0 OR
       EXISTS (SELECT FROM entity WHERE id IN (leaf,missing,bare,root)) THEN
        RAISE EXCEPTION 'expected a clean test population';
    END IF;
    BEGIN
        PERFORM laplace_publish_batch(roots,paths,'','',laplace_publication_epoch());
        RAISE EXCEPTION 'published a parent with absent children';
    EXCEPTION WHEN foreign_key_violation THEN NULL;
    END;
    INSERT INTO entity(id,coord,hilbert) VALUES
      (bare,laplace_coord(right_text),laplace_hilbert(right_text));
    BEGIN
        PERFORM laplace_publish_batch(roots || left_row,paths || left_path,'','');
        RAISE EXCEPTION 'published a parent with a pathless child';
    EXCEPTION WHEN foreign_key_violation THEN NULL;
    END;
    IF EXISTS (SELECT FROM entity WHERE id IN (root,missing)) OR
       EXISTS (SELECT FROM physicality WHERE entity IN (root,missing)) THEN
        RAISE EXCEPTION 'rejected batch left rows';
    END IF;
    INSERT INTO entity(id,coord,hilbert) VALUES (root,laplace_coord(raw),laplace_hilbert(raw));
    INSERT INTO physicality(entity,tier,path) VALUES (root,2,laplace_path(members));
    report := laplace_audit_admitted('closure');
    stats := report->'closure';
    IF NOT (stats @> '{"unresolved_references":2,"unresolved_occurrences":4,
                       "absent_children":1,"absent_occurrences":3,"pathless_children":1,
                       "pathless_occurrences":1,"sample_read_disagreements":0}') OR
       (stats->>'virtual_occurrences')::bigint IS DISTINCT FROM
          (before_audit #>> '{closure,virtual_occurrences}')::bigint + 3 OR
       report->>'snapshot' IS NULL OR report->>'module' IS NULL OR
       report->>'database_oid' IS NULL THEN
        RAISE EXCEPTION 'bad closure or snapshot accounting %',stats;
    END IF;
    SELECT value INTO STRICT example FROM jsonb_array_elements(stats->'samples')
      WHERE value->>'state'='absent';
    IF NOT (example @> '{"tier":2,"ordinal":3,"vertex":2,"run":2,"flags":0,"parent_paths":1,"occurrences":3}')
       OR example->>'child' IS DISTINCT FROM encode(blake3_send(missing),'hex')
       OR example->>'parent' IS DISTINCT FROM encode(blake3_send(root),'hex') THEN
        RAISE EXCEPTION 'wrong absent vertex %',example;
    END IF;
    SELECT value INTO STRICT example FROM jsonb_array_elements(stats->'samples')
      WHERE value->>'state'='pathless';
    IF NOT (example @> '{"ordinal":5,"vertex":3,"run":1,"occurrences":1}')
       OR example->>'child' IS DISTINCT FROM encode(blake3_send(bare),'hex') THEN
        RAISE EXCEPTION 'wrong pathless vertex %',example;
    END IF;
    DELETE FROM physicality WHERE entity=root;
    DELETE FROM entity WHERE id=root;
    INSERT INTO physicality(entity,tier,path) VALUES (bare,1,laplace_path(rhs));
    BEGIN
        PERFORM laplace_publish_batch(roots || left_row ||
             pg_temp.closure_frame(blake3_send(bare),NULL,NULL,int8send(0),boolsend(true)),
             paths || left_path || pg_temp.closure_frame(blake3_send(bare),int2send(2::smallint),
             NULL,mask256_send(0::bigint::mask256),boolsend(true)),'','');
        RAISE EXCEPTION 'wrong tier accepted';
    EXCEPTION WHEN serialization_failure THEN NULL;
    END;
    -- Parent arrives before its left child. Its right child is stored and
    -- the repeated virtual leaf needs no entity or physicality row.
    PERFORM laplace_publish_batch(roots || left_row, paths || left_path, '', '', laplace_publication_epoch());
    IF NOT EXISTS (SELECT FROM physicality WHERE entity=root AND tier=2)
       OR NOT EXISTS (SELECT FROM physicality WHERE entity=missing AND tier=1)
       OR (laplace_audit_admitted('closure') #>> '{closure,unresolved_references}')::bigint IS DISTINCT FROM 0 THEN
        RAISE EXCEPTION 'closed out-of-order publication failed';
    END IF;
END $$;
-- More distinct faults than sample slots. Reverse input order forces
-- eviction. Every retained child also appears in a second packed path.
DO $$
DECLARE
    cap integer := (laplace_audit_admitted('closure') #>> '{closure,sample_limit}')::integer;
    ids blake3[];
    forward_id blake3;
    reverse_id blake3;
    stats jsonb;
    expected text[];
    actual text[];
BEGIN
    SELECT array_agg(k ORDER BY k) INTO ids FROM (
      SELECT laplace_compose(ARRAY[laplace_cp_id(42100), laplace_cp_id(42100+i)]) AS k
      FROM generate_series(1,cap+5) i
    ) keys;
    forward_id := laplace_compose(ids);
    reverse_id := laplace_compose(ARRAY(SELECT k FROM unnest(ids) k ORDER BY k DESC));
    INSERT INTO entity(id,coord,hilbert) VALUES
      (forward_id,laplace_coord('forward'::text),laplace_hilbert('forward'::text)),
      (reverse_id,laplace_coord('reverse'::text),laplace_hilbert('reverse'::text));
    INSERT INTO physicality(entity,tier,path) VALUES
      (reverse_id,2,laplace_path(ARRAY(SELECT k FROM unnest(ids) k ORDER BY k DESC))),
      (forward_id,2,laplace_path(ids));
    stats := laplace_audit_admitted('closure')->'closure';
    SELECT array_agg(encode(blake3_send(k),'hex') ORDER BY k) INTO expected FROM unnest(ids[1:cap]) k;
    SELECT array_agg(v->>'child' ORDER BY n) INTO actual
      FROM jsonb_array_elements(stats->'samples') WITH ORDINALITY AS s(v,n)
      WHERE v @> '{"parent_paths":2,"occurrences":2}' AND
            v->>'parent' = encode(blake3_send(least(forward_id,reverse_id)),'hex');
    IF actual IS DISTINCT FROM expected OR cap <= 0 OR
       jsonb_array_length(stats->'samples') IS DISTINCT FROM cap OR
       (stats->>'unresolved_references')::integer IS DISTINCT FROM cap+5 OR
       (stats->>'unresolved_occurrences')::integer IS DISTINCT FROM 2*(cap+5) OR
       stats IS DISTINCT FROM laplace_audit_admitted('closure')->'closure' THEN
        RAISE EXCEPTION 'sampling changed closure counts, order or deterministic parent choice';
    END IF;
END $$;
ROLLBACK;
