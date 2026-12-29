\set ECHO none
\pset format unaligned
\pset tuples_only on
SET client_min_messages=warning;
-- Up the container index from keys to the files that hold them, in one call:
-- through content only, never through a file's record, stopping at files.
-- The deployed database holds real words with many holders. Every key here is
-- a word of two leaves unique to this case, so each walk reaches only its rows.
BEGIN;
CREATE FUNCTION pg_temp.leaf(n integer) RETURNS blake3 LANGUAGE sql IMMUTABLE
RETURN md5('Laplace check regression held_files leaf '||n)::blake3;
CREATE TEMP TABLE held_words AS
SELECT content,laplace_compose(ARRAY[pg_temp.leaf(2*n::integer),pg_temp.leaf(2*n::integer+1)]) AS id,
  laplace_path(ARRAY[pg_temp.leaf(2*n::integer),pg_temp.leaf(2*n::integer+1)]) AS path
FROM unnest(ARRAY['alpha','beta','gamma','delta','one','two','three','source','epsilon']) WITH ORDINALITY w(content,n);
CREATE FUNCTION pg_temp.word(label text) RETURNS blake3 LANGUAGE sql STABLE
RETURN (SELECT id FROM held_words WHERE content=label);
INSERT INTO entity(id,coord,hilbert)
SELECT id,laplace_coord(content),laplace_hilbert(content) FROM held_words;
INSERT INTO physicality(entity,tier,path)
SELECT id,1,path FROM held_words;
CREATE FUNCTION pg_temp.held_node(parts blake3[],metadata bigint[] DEFAULT NULL) RETURNS blake3
LANGUAGE plpgsql AS $$
DECLARE composed blake3:=laplace_compose(parts); point geometry; path geometry:=laplace_path(parts);
        coord geometry; altitude smallint; hilbert bigint;
BEGIN
  SELECT ST_GeomFromEWKB(laplace_centroid4d_ewkb(coalesce(e.coord,ST_GeomFromEWKB(laplace_cp_coord_ewkb(laplace_codepoint(p)))))),
         (max(coalesce(ph.tier,0))+1)::smallint
    INTO coord,altitude FROM unnest(parts) p LEFT JOIN entity e ON e.id=p
    LEFT JOIN LATERAL (SELECT max(tier) AS tier FROM physicality WHERE entity=p) ph ON true;
  hilbert:=laplace_hilbert4(coord);
  IF metadata IS NOT NULL THEN
    FOR i IN 1..cardinality(metadata) LOOP
      point:=ST_PointN(path,i);
      path:=ST_SetPoint(path,i-1,ST_MakePoint(ST_X(point),ST_Y(point),ST_Z(point),ST_M(point)+metadata[i]));
    END LOOP;
  END IF;
  INSERT INTO entity(id,coord,hilbert) VALUES(composed,coord,hilbert) ON CONFLICT DO NOTHING;
  INSERT INTO physicality(entity,tier,path) VALUES(composed,altitude,path) ON CONFLICT DO NOTHING;
  RETURN composed;
END $$;
DO $$
DECLARE alpha blake3:=pg_temp.word('alpha'); beta blake3:=pg_temp.word('beta'); gamma blake3:=pg_temp.word('gamma');
        delta blake3:=pg_temp.word('delta'); one blake3:=pg_temp.word('one');
        meta bigint:=4294967296;  -- LP_SAID_METADATA in a vertex's M
        first_line blake3; second_line blake3; body blake3; a blake3; b blake3; c blake3; d blake3; twice blake3; trunk blake3;
BEGIN
  first_line:=pg_temp.held_node(ARRAY[alpha,beta]);
  second_line:=pg_temp.held_node(ARRAY[gamma,delta]);
  body:=pg_temp.held_node(ARRAY[first_line,second_line]);
  -- each file's record names it with words of its own; file a's record also holds alpha
  a:=pg_temp.held_node(ARRAY[pg_temp.held_node(ARRAY[one,alpha]),body],ARRAY[meta,0]);
  b:=pg_temp.held_node(ARRAY[pg_temp.held_node(ARRAY[pg_temp.word('two'),one]),second_line],ARRAY[meta,0]);
  c:=pg_temp.held_node(ARRAY[pg_temp.held_node(ARRAY[pg_temp.word('three'),one]),first_line],ARRAY[meta,0]);
  -- a source trunk has its record first, said as a file has its OS record
  trunk:=pg_temp.held_node(ARRAY[pg_temp.word('source'),pg_temp.held_node(ARRAY[a,b])],ARRAY[meta,0]);
  IF (SELECT array_agg(file::text||':'||keys ORDER BY file::text) FROM laplace_held_files(ARRAY[alpha,gamma]))
       IS DISTINCT FROM (SELECT array_agg(f ORDER BY f) FROM unnest(ARRAY[a::text||':3',b::text||':2',c::text||':1']) f)
  OR EXISTS(SELECT FROM laplace_held_files(ARRAY[alpha,gamma]) WHERE hubs<>0 OR cut OR levels<3) THEN
    RAISE EXCEPTION 'Native held files: content walk changed';
  END IF;
  -- each file's unit: the lowest node of its content holding every key the file holds, its path length, and how
  -- many times each key stands below it
  IF (SELECT array_agg(file::text||':'||unit::text||':'||unit_length||':'||counts::text||':'||unit_tier ORDER BY file::text) FROM laplace_held_files(ARRAY[alpha,gamma]))
       IS DISTINCT FROM (SELECT array_agg(f ORDER BY f) FROM unnest(ARRAY[a::text||':'||body::text||':2:{1,1}:3',
         b::text||':'||second_line::text||':2:{0,1}:2',c::text||':'||first_line::text||':2:{1,0}:2']) f) THEN
    RAISE EXCEPTION 'Native held files: units changed';
  END IF;
  -- a key said twice in a run stands twice below its unit, and the run counts in the unit's length
  twice:=pg_temp.held_node(ARRAY[pg_temp.word('epsilon'),pg_temp.word('epsilon'),delta]);
  d:=pg_temp.held_node(ARRAY[pg_temp.held_node(ARRAY[pg_temp.word('two'),pg_temp.word('three')]),twice],ARRAY[meta,0]);
  IF (SELECT array_agg(file::text||':'||unit::text||':'||unit_length||':'||counts::text) FROM laplace_held_files(ARRAY[pg_temp.word('epsilon')]))
       IS DISTINCT FROM ARRAY[d::text||':'||twice::text||':3:{2}'] THEN
    RAISE EXCEPTION 'Native held files: occurrence counts changed';
  END IF;
  -- a trunk keeps the files under its spine
  IF (SELECT array_agg(file::text ORDER BY file::text) FROM laplace_held_files(ARRAY[alpha,gamma],trunk))
       IS DISTINCT FROM (SELECT array_agg(f ORDER BY f) FROM unnest(ARRAY[a::text,b::text]) f) THEN
    RAISE EXCEPTION 'Native held files: trunk scope changed';
  END IF;
  IF (SELECT array_agg(file::text ORDER BY file::text)
        FROM laplace_held_files_scoped(ARRAY[alpha,gamma],ARRAY[trunk,trunk]))
       IS DISTINCT FROM (SELECT array_agg(f ORDER BY f) FROM unnest(ARRAY[a::text,b::text]) f)
     OR EXISTS (SELECT FROM laplace_held_files_scoped(ARRAY[alpha,gamma],'{}')) THEN
    RAISE EXCEPTION 'Native held scope must not duplicate files or widen empty authorization';
  END IF;
  -- a name held only by files' records is no occurrence; an absent key reaches nothing
  IF (SELECT count(*) FROM laplace_held_files(ARRAY[one]) WHERE file IS NULL AND keys=0)<>1
  OR (SELECT count(*) FROM laplace_held_files(ARRAY[one]))<>1
  OR (SELECT count(*) FROM laplace_held_files(ARRAY['00000000000000000000000000000000'::blake3]) WHERE file IS NULL)<>1 THEN
    RAISE EXCEPTION 'Native held files: a record or an absent key reached a file';
  END IF;
  -- a key with more direct holders than the cap is a hub and is not walked
  IF (SELECT array_agg(file::text||':'||keys||'/'||hubs ORDER BY file::text) FROM laplace_held_files(ARRAY[alpha,gamma],NULL,1))
       IS DISTINCT FROM (SELECT array_agg(f ORDER BY f) FROM unnest(ARRAY[a::text||':2/1',b::text||':2/1']) f)
  OR (SELECT array_agg(file::text||':'||keys||'/'||hubs ORDER BY file::text) FROM laplace_held_files(ARRAY[beta],NULL,1))
       IS DISTINCT FROM (SELECT array_agg(f ORDER BY f) FROM unnest(ARRAY[a::text||':1/0',c::text||':1/0']) f) THEN
    RAISE EXCEPTION 'Native held files: hub cap changed';
  END IF;
  -- Two distinct AST branches attest the same term. Reversing their order
  -- must preserve both occurrences and their nearest shared parent.
  FOR i IN 1..2 LOOP
    first_line:=pg_temp.held_node(ARRAY[beta,delta]);
    second_line:=pg_temp.held_node(ARRAY[gamma,beta]);
    body:=pg_temp.held_node(CASE WHEN i=1 THEN ARRAY[first_line,second_line] ELSE ARRAY[second_line,first_line] END);
    d:=pg_temp.held_node(ARRAY[pg_temp.word('source'),body],ARRAY[meta,0]);
    IF NOT EXISTS(SELECT FROM laplace_held_files(ARRAY[beta])
                  WHERE file=d AND unit=body AND counts=ARRAY[2]::bigint[] AND NOT cut) THEN
      RAISE EXCEPTION 'Native held files: lost sibling occurrence in permutation %',i;
    END IF;
  END LOOP;
  -- Follow an unbranched path to its actual lowest unit, then force a
  -- count from above two occurrences of that same deep subtree. The
  -- second case also checks a shared child without expanding it twice.
  body:=twice;
  FOR i IN 1..270 LOOP
    body:=pg_temp.held_node(ARRAY[body,one]);
  END LOOP;
  a:=pg_temp.held_node(ARRAY[pg_temp.word('source'),body],ARRAY[meta,0]);
  b:=pg_temp.held_node(ARRAY[body,delta,body]);
  c:=pg_temp.held_node(ARRAY[pg_temp.word('source'),b],ARRAY[meta,0]);
  IF NOT EXISTS(SELECT FROM laplace_held_files(ARRAY[pg_temp.word('epsilon')])
                WHERE file=a AND unit=twice AND counts=ARRAY[2]::bigint[] AND levels>270 AND NOT cut) THEN
    RAISE EXCEPTION 'Native held files: deep unique path missed its lowest unit';
  END IF;
  IF NOT EXISTS(SELECT FROM laplace_held_files(ARRAY[pg_temp.word('epsilon')])
                WHERE file=c AND unit=b AND counts=ARRAY[4]::bigint[] AND levels>270 AND NOT cut) THEN
    RAISE EXCEPTION 'Native held files: lost occurrences in a deep shared subtree';
  END IF;
  -- One query term can itself contain the other. Treating that ancestor
  -- as a leaf would claim both matched but return a zero count for one.
  IF NOT EXISTS(SELECT FROM laplace_held_files(ARRAY[twice,pg_temp.word('epsilon')])
                WHERE file=c AND keys=3 AND counts=ARRAY[2,4]::bigint[] AND NOT cut) THEN
    RAISE EXCEPTION 'Native held files: nested query keys lost their child counts';
  END IF;
  -- An expression preview follows the first match in source order. The
  -- returned unit stays the shared parent of both occurrences.
  first_line:=pg_temp.held_node(ARRAY[laplace_text_id('L'),laplace_text_id('p'),laplace_text_id('9'),
                                     laplace_text_id('x'),laplace_text_id('7'),laplace_text_id('v')]);
  FOR i IN 1..2 LOOP
    second_line:=pg_temp.held_node(ARRAY[first_line,laplace_text_id(i::text)]);
    body:=pg_temp.held_node(ARRAY[pg_temp.held_node(ARRAY[second_line,one]),
                                pg_temp.held_node(ARRAY[first_line,laplace_text_id('!')])]);
    d:=pg_temp.held_node(ARRAY[pg_temp.word('source'),body],ARRAY[meta,0]);
    IF NOT EXISTS(SELECT FROM laplace_search_code(ARRAY[blake3_send(first_line)],NULL,10,0)
                  WHERE file=blake3_send(d) AND unit=blake3_send(body) AND matched_keys=1
                    AND snippet='Lp9x7v'||i) THEN
      RAISE EXCEPTION 'Search lost source order or shared unit in expression %',i;
    END IF;
  END LOOP;
  body:=pg_temp.held_node(array_fill(laplace_text_id(U&'\72AC'),ARRAY[800])||ARRAY[first_line]);
  d:=pg_temp.held_node(ARRAY[pg_temp.word('source'),body],ARRAY[meta,0]);
  IF NOT EXISTS(SELECT FROM laplace_search_code(ARRAY[blake3_send(first_line)],NULL,10,0)
                WHERE file=blake3_send(d) AND unit=blake3_send(body)
                  AND octet_length(snippet)<=2048 AND right(snippet,6)='Lp9x7v') THEN
    RAISE EXCEPTION 'Search clipped the matching term after a long Unicode prefix';
  END IF;
  BEGIN
    PERFORM * FROM laplace_search_code(ARRAY(SELECT blake3_send(pg_temp.leaf(n)) FROM generate_series(1,65) n));
    RAISE EXCEPTION 'File search silently discarded a distinct key';
  EXCEPTION WHEN invalid_parameter_value THEN NULL;
  END;
  -- the walk is bounded: past max_nodes it stops and says so
  IF NOT (SELECT bool_and(cut) FROM laplace_held_files(ARRAY[alpha,gamma],NULL,-1,3)) THEN
    RAISE EXCEPTION 'Native held files: max_nodes did not bound the walk';
  END IF;
END $$;
ROLLBACK;
