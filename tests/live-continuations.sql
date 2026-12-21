-- psql -v candidate=/absolute/path/to/the/built/module -f this-file
-- Requires the populated substrate. No public objects are replaced.
\set ON_ERROR_STOP on
BEGIN ISOLATION LEVEL REPEATABLE READ;
SET LOCAL statement_timeout='6s';
SET LOCAL lock_timeout='500ms';
SET LOCAL max_parallel_workers_per_gather=0;
CREATE FUNCTION pg_temp.intent(text,bytea DEFAULT NULL,bytea DEFAULT NULL,text DEFAULT NULL,integer[] DEFAULT NULL,text DEFAULT NULL,bytea[] DEFAULT NULL,integer DEFAULT 3,integer DEFAULT 8,integer DEFAULT 40,boolean DEFAULT false,boolean DEFAULT false,text DEFAULT NULL,OUT reply text,OUT eff_mu float8,OUT witnesses bigint) RETURNS SETOF record AS :'candidate','laplace_converse_intent' LANGUAGE C STABLE;
CREATE FUNCTION pg_temp.completions(text,integer,OUT id bytea,OUT label text,OUT best_span integer,OUT total_times bigint,OUT total_paths bigint) RETURNS SETOF record AS :'candidate','laplace_completions' LANGUAGE C STABLE;
CREATE FUNCTION pg_temp.walk(bytea,integer,integer,float8,integer,bigint,OUT reply text,OUT times float8,OUT paths bigint) RETURNS SETOF record AS :'candidate','laplace_walk_continuations' LANGUAGE C STABLE;
-- Independent reference: unpack complete paths via SQL. For each occurrence
-- select the next non-space ID or, at a boundary, the next sibling in its parent.
-- These are the Unicode White_Space scalars used by the local ROM.
CREATE TEMP TABLE ws ON COMMIT DROP AS
SELECT array_agg(laplace_text_id(chr(cp))) ids FROM unnest(ARRAY[
9,10,11,12,13,32,133,160,5760,8192,8193,8194,8195,8196,8197,8198,8199,8200,8201,8202,
8232,8233,8239,8287,12288]) cp;
-- A previously absent spelling may occur in newly witnessed text.
-- Compare its full evidence against the same reference in either case.
CREATE TEMP TABLE keys ON COMMIT DROP AS
 SELECT s, laplace_text_id(s) k FROM unnest(ARRAY['dog','god','otter','whozqulqqa']) s;
CREATE TEMP VIEW reference AS
WITH paths AS MATERIALIZED (
 SELECT k.s,k.k,h.entity, array_agg(u.id ORDER BY u.ord)
     FILTER (WHERE u.id<>ALL(ws.ids)) ids
 FROM keys k CROSS JOIN ws CROSS JOIN LATERAL laplace_holders(ARRAY[k.k],'{}',false,
       1::smallint,-1::bigint,2::smallint) h
 CROSS JOIN LATERAL unnest(laplace_parts(h.path)) WITH ORDINALITY u(id,ord)
 GROUP BY k.s,k.k,h.entity
), boundary AS (
 SELECT s, array_agg(entity) members FROM paths WHERE ids[cardinality(ids)]=k GROUP BY s
), parents AS (
 SELECT b.s,b.members,h.entity, array_agg(u.id ORDER BY u.ord)
     FILTER (WHERE u.id<>ALL(ws.ids)) ids
 FROM boundary b CROSS JOIN ws CROSS JOIN LATERAL laplace_holders(b.members,'{}',false,
       (-1)::smallint,-1::bigint,2::smallint) h
 CROSS JOIN LATERAL unnest(laplace_parts(h.path)) WITH ORDINALITY u(id,ord)
 GROUP BY b.s,b.members,h.entity
), observed AS (
 SELECT s,entity,ids[i+1] id,0 span FROM paths, lateral generate_subscripts(ids,1) i WHERE ids[i]=k
 UNION ALL
 SELECT s,entity,ids[i+1] id,1 span FROM parents,lateral generate_subscripts(ids,1) i WHERE ids[i]=ANY(members)
)
SELECT s,id,max(span) span,count(*) times,count(DISTINCT entity) paths
FROM observed WHERE id IS NOT NULL GROUP BY s,id;

-- Get the labels in one positional batch. A composed UAX whitespace
-- segment is still one ID. Repeat until no previously unseen segment
-- separates the requested key from the following nonblank occurrence.
CREATE TEMP TABLE raw_observed ON COMMIT DROP AS TABLE reference;
CREATE TEMP VIEW labeled AS
WITH keys AS (SELECT array_agg(DISTINCT id ORDER BY id) a FROM raw_observed)
SELECT a[i] id,content FROM keys CROSS JOIN LATERAL laplace_labels(a);
DO $$
DECLARE blanks blake3[];
BEGIN
  LOOP
    SELECT array_agg(id) INTO blanks FROM labeled,ws
    WHERE content<>'' AND translate(content,
       (SELECT string_agg(chr(laplace_codepoint(x)),'') FROM unnest(ws.ids) x
        WHERE laplace_is_atom_id(x)), '')='' AND id<>ALL(ws.ids);
    EXIT WHEN blanks IS NULL;
    UPDATE ws SET ids=ids||blanks;
    DELETE FROM raw_observed;
    INSERT INTO raw_observed TABLE reference;
  END LOOP;
END $$;
CREATE TEMP TABLE expected ON COMMIT DROP AS
 SELECT s,blake3_send(r.id) id,span,times,paths,content
 FROM raw_observed r JOIN labeled USING(id)
 WHERE content<>r.id::text AND content<>'';
CREATE TEMP TABLE actual ON COMMIT DROP AS
 SELECT s,id,best_span span,total_times times,total_paths paths,label content
 FROM keys CROSS JOIN LATERAL pg_temp.completions(s,2147483647);

-- The text API omits opaque handles. Inspect them separately.
SELECT s,count(*) AS handles,sum(times) AS occurrences,sum(paths) AS supporting_paths
FROM expected GROUP BY s ORDER BY s;
DO $$
BEGIN
 IF (SELECT count(DISTINCT s) FROM expected WHERE s IN ('dog','god','otter'))<>3 OR EXISTS (
    (TABLE expected EXCEPT ALL TABLE actual) UNION ALL
    (TABLE actual EXCEPT ALL TABLE expected)
 ) THEN RAISE EXCEPTION 'direct and parent successors differ from the expanded trajectory reference'; END IF;
END $$;

-- Ranks are determined after aggregating complete evidence. A thinned label
-- page, an unresolved label or a tie must not change the requested prefix.
CREATE TEMP TABLE wanted ON COMMIT DROP AS
 SELECT s,content,times::float8,paths,row_number() OVER
 (PARTITION BY s ORDER BY paths DESC,times DESC,content COLLATE "C") ord
 FROM (SELECT DISTINCT ON (s,content) * FROM expected
       ORDER BY s,content,paths DESC,times DESC) u;
DO $$
DECLARE requested integer; absent blake3 := laplace_text_id('whozqulqqa');
BEGIN
 FOREACH requested IN ARRAY ARRAY[1,8,40,2147483647] LOOP
   IF EXISTS (
    WITH got AS MATERIALIZED (
      SELECT s,reply,eff_mu,witnesses,ordinality FROM keys
      CROSS JOIN LATERAL pg_temp.intent('complete',blake3_send(laplace_text_id(s)),
        NULL,NULL,NULL,NULL,NULL,3,8,requested) WITH ORDINALITY
    ), want AS (SELECT * FROM wanted WHERE ord<=requested)
    (TABLE got EXCEPT ALL TABLE want) UNION ALL (TABLE want EXCEPT ALL TABLE got)
   ) THEN RAISE EXCEPTION 'intent replies differ at requested count %',requested; END IF;
 END LOOP;
 IF EXISTS (
    WITH page AS MATERIALIZED (
     SELECT * FROM pg_temp.walk(blake3_send(laplace_text_id('dog')),2147483647,0,1,1,42) WITH ORDINALITY
    ), wide AS MATERIALIZED (
     SELECT * FROM pg_temp.walk(blake3_send(laplace_text_id('dog')),2147483647,0,1,4096,42) WITH ORDINALITY
    )
    (TABLE page EXCEPT ALL TABLE wide) UNION ALL (TABLE wide EXCEPT ALL TABLE page)
    UNION ALL SELECT x.*,0::bigint FROM
     ((SELECT content,times::float8,paths FROM expected WHERE s='dog' EXCEPT ALL SELECT reply,times,paths FROM page)
      UNION ALL
      (SELECT reply,times,paths FROM page EXCEPT ALL SELECT content,times::float8,paths FROM expected WHERE s='dog')) x
 ) THEN RAISE EXCEPTION 'walk breadth changed the evidence'; END IF;
 WHILE EXISTS (SELECT FROM entity WHERE id=absent) LOOP
   absent := laplace_compose(ARRAY[absent,absent]);
 END LOOP;
 IF EXISTS (SELECT FROM pg_temp.intent('complete',blake3_send(absent)))
 THEN RAISE EXCEPTION 'unsupported handle acquired a continuation'; END IF;
END $$;
EXPLAIN (ANALYZE,BUFFERS,TIMING OFF)
 SELECT * FROM pg_temp.intent('complete',blake3_send(laplace_text_id('dog')));
ROLLBACK;
