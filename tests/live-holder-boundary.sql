\set ON_ERROR_STOP on
-- Exercise the installed extension against populated lexical and opening data.
-- Cap boundaries track visible cardinalities, including after more ingestion.
BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY;
SET LOCAL statement_timeout = '45s';
SELECT current_database(), current_setting('server_version'), extversion
FROM pg_extension WHERE extname='laplace';

DO $test$
DECLARE
    q blake3 := laplace_text_id('quokka');
    e blake3 := laplace_text_id('echidna');
    p0 blake3 := 'ba7daa3d44d91cbb3405ebf4efe40294';
    p1 blake3 := '7b3de03361031b59bd56a8789f72bd21';
    line blake3 := '5c7bcfe71968340e44b623e4001be5e0';
    keys blake3[];
    needed blake3[];
    ep smallint;
    mem text;
    mismatch record;
    sizes bigint[];
    caps bigint[];
    trial int;
BEGIN
    FOR trial IN 1..5 LOOP
        keys := CASE trial WHEN 1 THEN ARRAY[q] WHEN 2 THEN ARRAY[q,e]
                           WHEN 3 THEN ARRAY[e,q] WHEN 4 THEN ARRAY[q,e,q]
                           ELSE ARRAY[p1,p1] END;
        ep := CASE WHEN trial=5 THEN 2 ELSE 0 END;
        needed := CASE WHEN trial=5 THEN ARRAY[p0] ELSE '{}'::blake3[] END;
        -- No batch, cutoff or census estimate in the reference read.
        SELECT array_agg(DISTINCT n ORDER BY n) INTO sizes
        FROM (SELECT k.ord,h.kind,count(*) n
              FROM unnest(keys) WITH ORDINALITY k(id,ord)
              CROSS JOIN LATERAL laplace_holders_with_standings(
                  ARRAY[k.id],needed,true,(-1)::smallint,-1,3::smallint,NULL,ep) h
              WHERE NOT hub GROUP BY k.ord,h.kind) g;
        IF sizes IS NULL OR sizes[array_length(sizes,1)] < 2 THEN
            RAISE EXCEPTION 'missing populated boundary data for %',keys;
        END IF;
        IF trial=5 AND NOT EXISTS (
            SELECT 1 FROM laplace_holders_with_standings(
                ARRAY[p1],needed,true,(-1)::smallint,-1,3::smallint,NULL,ep)
            WHERE entity=line AND NOT hub AND laplace_parts(path)=ARRAY[p0,p1]
        ) THEN RAISE EXCEPTION 'missing recorded 1.e4 line'; END IF;
        SELECT array_agg(DISTINCT n ORDER BY n) INTO caps
        FROM (SELECT unnest(ARRAY[-1,1]::bigint[]) n UNION ALL
              SELECT s+delta FROM unnest(sizes) s,generate_series(-1,1) delta) a;
        RAISE NOTICE 'trial %, group sizes %, caps %',trial,sizes,caps;
        FOREACH mem IN ARRAY ARRAY['64kB','4MB'] LOOP
            PERFORM set_config('work_mem',mem,true);
            WITH complete AS MATERIALIZED (
                SELECT k.ord,h.kind,h.hub,h.entity::text AS id,ST_AsEWKB(h.path) AS bytes,
                       h.tier,h.mask::text AS mask,h.rating,h.deviation,h.volatility,h.matches,
                       count(*) OVER (PARTITION BY k.ord,h.kind) AS total
                FROM unnest(keys) WITH ORDINALITY k(id,ord)
                CROSS JOIN LATERAL laplace_holders_with_standings(
                    ARRAY[k.id],needed,true,(-1)::smallint,-1,3::smallint,NULL,ep) h
            ), expected AS (
                SELECT c,ord,kind,false,id,bytes,tier,mask,rating,deviation,volatility,matches
                FROM complete,unnest(caps) c WHERE NOT hub AND (c<0 OR total<=c)
                UNION ALL
                SELECT DISTINCT c,ord,kind,true,NULL,NULL::bytea,NULL::smallint,NULL,
                       NULL::float8,NULL::float8,NULL::float8,NULL::bigint
                FROM complete,unnest(caps) c WHERE NOT hub AND c>=0 AND total>c
            ), actual AS MATERIALIZED (
                SELECT c,h.ordinal,h.kind,h.hub,h.entity::text,ST_AsEWKB(h.path),
                       h.tier,h.mask::text,h.rating,h.deviation,h.volatility,h.matches
                FROM unnest(caps) c CROSS JOIN LATERAL laplace_holders_with_standings(
                    keys,needed,true,(-1)::smallint,c,3::smallint,NULL,ep) h
            )
            SELECT c,ord,kind INTO mismatch FROM (
                (SELECT * FROM expected EXCEPT ALL SELECT * FROM actual)
                UNION ALL
                (SELECT * FROM actual EXCEPT ALL SELECT * FROM expected)
            ) diff LIMIT 1;
            IF FOUND THEN
                RAISE EXCEPTION 'trial %, work_mem %, cap %, ordinal %, kind % failed parity',
                    trial,mem,mismatch.c,mismatch.ord,mismatch.kind;
            END IF;
            IF EXISTS (SELECT FROM laplace_holders_with_standings(
                keys,needed,true,(-1)::smallint,1,3::smallint,NULL,ep,'{}'::blake3[],NULL,NULL)
            ) THEN RAISE EXCEPTION 'empty witness scope returned evidence or a marker'; END IF;
        END LOOP;
    END LOOP;
END
$test$;
ROLLBACK;
