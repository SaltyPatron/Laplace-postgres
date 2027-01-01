-- Current operation definitions, shared by cold install and development update.
CREATE OR REPLACE FUNCTION @extschema@.blake3_from_bytea(bytea) RETURNS @extschema@.blake3
    AS 'MODULE_PATHNAME','blake3_from_bytea' LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;
COMMENT ON FUNCTION @extschema@.blake3_from_bytea(bytea)
    IS 'Convert a 16-byte raw bytea identity directly into a Native blake3 identity without hex encoding.';
DO $blake3_casts$ BEGIN
 IF NOT EXISTS (SELECT 1 FROM pg_catalog.pg_cast WHERE castsource = 'bytea'::regtype AND casttarget = '@extschema@.blake3'::regtype) THEN
  CREATE CAST (bytea AS @extschema@.blake3) WITH FUNCTION @extschema@.blake3_from_bytea(bytea) AS ASSIGNMENT;
 END IF;
 IF NOT EXISTS (SELECT 1 FROM pg_catalog.pg_cast WHERE castsource = '@extschema@.blake3'::regtype AND casttarget = 'bytea'::regtype) THEN
  CREATE CAST (@extschema@.blake3 AS bytea) WITH FUNCTION @extschema@.blake3_send(@extschema@.blake3) AS ASSIGNMENT;
 END IF;
END $blake3_casts$;
COMMENT ON FUNCTION @extschema@.laplace_path_has_roles(@extschema:postgis@.geometry,smallint)
    IS 'Whether a canonical POINT/LINESTRING ZM path has any vertex whose stored said role is selected by the 8-bit mask. Bit 0 selects ordinary content; bits 1/2 select CLAIM/RECORD. Reads actual edge metadata, without expanding RLE runs or consulting child masks.';
CREATE OR REPLACE FUNCTION @extschema@.laplace_parts(@extschema:postgis@.geometry) RETURNS @extschema@.blake3[]
    AS 'MODULE_PATHNAME','laplace_path_parts' LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;
COMMENT ON FUNCTION @extschema@.laplace_parts(@extschema:postgis@.geometry)
    IS 'Ordered logical constituents of an already acquired Native path, including every RLE repetition. No entity or physicality lookup; unlike laplace_vertex_ids, this preserves order and duplicates.';
CREATE OR REPLACE FUNCTION @extschema@.laplace_claims_each(ids @extschema@.blake3[],
    fan bigint, bits smallint[], refuse @extschema@.blake3[], endpoint smallint,
    middle_any @extschema@.blake3[], arity bigint DEFAULT 0, OUT i bigint, OUT entity @extschema@.blake3,
    OUT path @extschema:postgis@.geometry, OUT rating double precision,
    OUT deviation double precision, OUT volatility double precision, OUT matches bigint) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 1024 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE AS 'MODULE_PATHNAME','laplace_claims_each';
COMMENT ON FUNCTION @extschema@.laplace_claims_each(@extschema@.blake3[],bigint,smallint[],@extschema@.blake3[],smallint,@extschema@.blake3[],bigint)
    IS 'The shared Native claim selector with a positive middle-member set: NULL is unconstrained, an empty set selects nothing. GIN intersects endpoint, positive mask and any required member before heap reads; Exact arity is optional (0 or NULL selects every shape); middle/RLE/arity qualification precedes standing fetch and fan. No index rebuild is needed.';
CREATE OR REPLACE FUNCTION @extschema@.laplace_claims_each(ids @extschema@.blake3[],
    fan bigint, bits smallint[], refuse @extschema@.blake3[], endpoint smallint,
    middle_any @extschema@.blake3[], arity bigint, opposite @extschema@.blake3[],
    OUT i bigint, OUT entity @extschema@.blake3, OUT path @extschema:postgis@.geometry,
    OUT rating double precision, OUT deviation double precision, OUT volatility double precision,
    OUT matches bigint) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 1024 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE AS 'MODULE_PATHNAME','laplace_claims_each';
CREATE OR REPLACE FUNCTION @extschema@.laplace_claims_each(ids @extschema@.blake3[],
    fan bigint, bits smallint[], refuse @extschema@.blake3[], endpoint smallint,
    middle_any @extschema@.blake3[], arity bigint, opposite @extschema@.blake3[],
    witnesses @extschema@.blake3[],
    OUT i bigint, OUT entity @extschema@.blake3, OUT path @extschema:postgis@.geometry,
    OUT rating double precision, OUT deviation double precision, OUT volatility double precision,
    OUT matches bigint) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 1024 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE AS 'MODULE_PATHNAME','laplace_claims_each';
CREATE OR REPLACE FUNCTION @extschema@.laplace_claims_each(ids @extschema@.blake3[],
    fan bigint, bits smallint[], refuse @extschema@.blake3[], endpoint smallint,
    middle_any @extschema@.blake3[], arity bigint, opposite @extschema@.blake3[],
    witnesses @extschema@.blake3[], min_tier smallint, max_tier smallint, forbidden_mask smallint[],
    OUT i bigint, OUT entity @extschema@.blake3, OUT path @extschema:postgis@.geometry,
    OUT rating double precision, OUT deviation double precision, OUT volatility double precision,
    OUT matches bigint, OUT tier smallint, OUT mask @extschema@.mask256) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 1024 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE AS 'MODULE_PATHNAME','laplace_claims_each';
CREATE OR REPLACE FUNCTION @extschema@.laplace_claims_each_to_goal(ids @extschema@.blake3[],
    fan bigint, bits smallint[], refuse @extschema@.blake3[], endpoint smallint,
    middle_any @extschema@.blake3[], arity bigint, opposite @extschema@.blake3[],
    witnesses @extschema@.blake3[], min_tier smallint, max_tier smallint, forbidden_mask smallint[],
    OUT i bigint, OUT entity @extschema@.blake3, OUT path @extschema:postgis@.geometry,
    OUT rating double precision, OUT deviation double precision, OUT volatility double precision,
    OUT matches bigint, OUT tier smallint, OUT mask @extschema@.mask256) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 1024 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE AS 'MODULE_PATHNAME','laplace_claims_each_to_goal';
COMMENT ON FUNCTION @extschema@.laplace_claims_each(@extschema@.blake3[],bigint,smallint[],@extschema@.blake3[],smallint,@extschema@.blake3[],bigint,@extschema@.blake3[])
    IS 'For endpoint 1 the opposite set restricts the last constituent. For endpoint 2 it restricts the first. NULL is unconstrained and an empty set selects nothing. The native reader can use masked primary postings alone when their full upper bound is smaller than the opposite key set. Both endpoint sets are checked on the packed carrier before standing lookup and fan, including across GIN windows.';
CREATE OR REPLACE FUNCTION @extschema@.laplace_claims_each(ids @extschema@.blake3[],
    fan bigint, bits smallint[], refuse @extschema@.blake3[], endpoint smallint,
    OUT i bigint, OUT entity @extschema@.blake3, OUT path @extschema:postgis@.geometry,
    OUT rating double precision, OUT deviation double precision, OUT volatility double precision,
    OUT matches bigint) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 1024 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_claims_each';
COMMENT ON FUNCTION @extschema@.laplace_claims_each(@extschema@.blake3[],bigint,smallint[],@extschema@.blake3[],smallint)
    IS 'Native scored claims per input occurrence. endpoint: 0 any position, 1 first, 2 last, 3 either. Directed probes use existing GIN first/last postings with exact lossy rechecks; masks, refusals, tier and standing qualify before fan. No index rebuild is needed.';
CREATE OR REPLACE FUNCTION @extschema@.laplace_source_standings(claims @extschema@.blake3[],
    scope @extschema@.blake3[] DEFAULT '{}', OUT claim @extschema@.blake3,
    OUT rating double precision, OUT deviation double precision, OUT volatility double precision,
    OUT matches bigint) RETURNS SETOF record
    LANGUAGE c STABLE STRICT ROWS 64 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_source_standings';
COMMENT ON FUNCTION @extschema@.laplace_source_standings(@extschema@.blake3[],@extschema@.blake3[])
    IS 'Solve distinct selected claim standings from actual containment testimony and registered/explicit dependence roots. Empty scope selects all sources. A source scope is a typed input applied before solving, without session state or shadow tables.';
CREATE OR REPLACE FUNCTION @extschema@.laplace_source_attribution(claims @extschema@.blake3[],
    scope @extschema@.blake3[] DEFAULT '{}', OUT source_id @extschema@.blake3,
    OUT claims_touched bigint, OUT games bigint, OUT fisher_weight double precision,
    OUT share_bp integer) RETURNS SETOF record
    LANGUAGE c STABLE STRICT ROWS 64 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_source_attribution';
COMMENT ON FUNCTION @extschema@.laplace_source_attribution(@extschema@.blake3[],@extschema@.blake3[])
    IS 'Source royalties across distinct selected claims, from the same rooted posterior as standings. Empty scope selects all witnesses; otherwise scope is applied before solving. Dependence-root information saturates and is distributed by actual root observations. Positive information totals exactly 10000 basis points, with source-ID ties; zero information receives zero shares.';
CREATE OR REPLACE FUNCTION @extschema@.laplace_lexical_holders(
    concepts @extschema@.blake3[], languages @extschema@.blake3[], witnesses @extschema@.blake3[],
    arity bigint, concept_at bigint, language_at bigint,
    OUT language_ordinal bigint, OUT ordinal bigint, OUT entity @extschema@.blake3,
    OUT path @extschema:postgis@.geometry, OUT kind smallint) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 64 PARALLEL SAFE AS 'MODULE_PATHNAME','laplace_lexical_holders';

CREATE OR REPLACE FUNCTION @extschema@.laplace_containers(parts @extschema@.blake3[], bits smallint[], OUT entity @extschema@.blake3, OUT path @extschema:postgis@.geometry, OUT tier smallint, OUT mask @extschema@.mask256) RETURNS SETOF record
    LANGUAGE c STABLE STRICT ROWS 256 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE

    AS 'MODULE_PATHNAME', 'laplace_containers';

CREATE OR REPLACE FUNCTION @extschema@.laplace_holders(parts @extschema@.blake3[],
    required @extschema@.blake3[] DEFAULT '{}', per_part boolean DEFAULT false,
    floor smallint DEFAULT -1, cap bigint DEFAULT -1, kinds smallint DEFAULT 3,
    OUT ordinal bigint, OUT entity @extschema@.blake3, OUT path @extschema:postgis@.geometry,
    OUT tier smallint, OUT mask @extschema@.mask256, OUT kind smallint, OUT hub boolean) RETURNS SETOF record
    LANGUAGE c STABLE STRICT ROWS 64 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_holders';
CREATE OR REPLACE FUNCTION @extschema@.laplace_holders(parts @extschema@.blake3[],
    required @extschema@.blake3[], per_part boolean,
    floor smallint, cap bigint, kinds smallint,
    bits smallint[], endpoint smallint DEFAULT 0,
    OUT ordinal bigint, OUT entity @extschema@.blake3, OUT path @extschema:postgis@.geometry,
    OUT tier smallint, OUT mask @extschema@.mask256, OUT kind smallint, OUT hub boolean) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 64 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_holders';
COMMENT ON FUNCTION @extschema@.laplace_holders(@extschema@.blake3[],@extschema@.blake3[],boolean,smallint,bigint,smallint)
    IS 'Exact direct overlap containment, optionally requiring every required ID. Union mode uses ordinal 0; per-part mode preserves duplicate request ordinals. floor is exclusive; kinds 1=claims, 2=observations, 3=both. cap=-1 returns complete sets. A nonnegative per-part cap classifies each kind separately: overflow returns one hub row (null carrier), never an arbitrary subset. All-key containment is laplace_containers.';
CREATE OR REPLACE FUNCTION @extschema@.laplace_held_files(keys @extschema@.blake3[],
    trunk @extschema@.blake3 DEFAULT NULL, cap bigint DEFAULT -1, max_nodes bigint DEFAULT NULL,
    OUT file @extschema@.blake3, OUT keys bigint, OUT hubs bigint, OUT levels integer, OUT cut boolean,
    OUT unit @extschema@.blake3, OUT unit_length bigint, OUT counts bigint[], OUT unit_tier smallint) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 256 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_held_files';
CREATE OR REPLACE FUNCTION @extschema@.laplace_held_files_scoped(keys @extschema@.blake3[],
    trunks @extschema@.blake3[], cap bigint DEFAULT -1, max_nodes bigint DEFAULT NULL,
    OUT file @extschema@.blake3, OUT keys bigint, OUT hubs bigint, OUT levels integer, OUT cut boolean,
    OUT unit @extschema@.blake3, OUT unit_length bigint, OUT counts bigint[], OUT unit_tier smallint) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 256 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_held_files_scoped';
COMMENT ON FUNCTION @extschema@.laplace_held_files(@extschema@.blake3[],@extschema@.blake3,bigint,bigint)
    IS 'Up the container index from keys to the files that hold them, in one call: level zero is the capped laplace_holders nomination (a key past cap holders of a kind is a hub and is not walked), each later level one direct-container frontier, never through a file record. Each bigint mask has one bit per supplied key. More than 64 inputs raise an error. The default walks all reachable files. A nonzero hubs mask or true cut means the explicit request excluded work. trunk keeps the files under that trunk. Each file has its unit (the keys'' lowest common ancestor in its content), the unit''s path length and tier, and each key''s occurrences below it. One row a file; none reached gives one row with a null file.';
CREATE OR REPLACE FUNCTION @extschema@.laplace_standings(ids @extschema@.blake3[],
    OUT ordinal bigint, OUT claim @extschema@.blake3, OUT rating double precision,
    OUT deviation double precision, OUT volatility double precision, OUT matches bigint) RETURNS SETOF record
    LANGUAGE c STABLE STRICT ROWS 64 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_standings';

CREATE OR REPLACE FUNCTION @extschema@.laplace_entities(ids @extschema@.blake3[],
    OUT ordinal bigint, OUT id @extschema@.blake3, OUT tier smallint,
    OUT coord @extschema:postgis@.geometry, OUT hilbert bigint, OUT mask bigint) RETURNS SETOF record
    LANGUAGE c STABLE STRICT ROWS 64 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_entities';
CREATE OR REPLACE FUNCTION @extschema@.laplace_physicalities(ids @extschema@.blake3[],
    OUT ordinal bigint, OUT entity @extschema@.blake3, OUT tier smallint,
    OUT path @extschema:postgis@.geometry, OUT mask @extschema@.mask256) RETURNS SETOF record
    LANGUAGE c STABLE STRICT ROWS 64 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_physicalities';

CREATE OR REPLACE FUNCTION @extschema@.laplace_physicalities(ids @extschema@.blake3[], min_tier smallint, max_tier smallint,
    OUT ordinal bigint, OUT entity @extschema@.blake3, OUT tier smallint,
    OUT path @extschema:postgis@.geometry, OUT mask @extschema@.mask256) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 64 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_physicalities';

CREATE OR REPLACE FUNCTION @extschema@.laplace_path_masks(ids @extschema@.blake3[], tiers smallint[],
    OUT ordinal bigint, OUT tier smallint, OUT mask @extschema@.mask256) RETURNS SETOF record
    LANGUAGE c STABLE STRICT ROWS 64 PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_path_masks';

CREATE OR REPLACE FUNCTION @extschema@.laplace_constituents(ids @extschema@.blake3[],
    OUT entity @extschema@.blake3, OUT ordinal integer, OUT child @extschema@.blake3,
    OUT run_length integer, OUT flags bigint) RETURNS SETOF record
    LANGUAGE c STABLE STRICT ROWS 64 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_constituents';

-- Walks over the stored DAG and the rated claims: each one Native frontier, one set read a level.
CREATE OR REPLACE FUNCTION @extschema@.laplace_precedes(@extschema:postgis@.geometry, @extschema@.blake3[]) RETURNS @extschema@.blake3[]
    AS 'MODULE_PATHNAME', 'laplace_precedes' LANGUAGE C IMMUTABLE STRICT COST 1000 PARALLEL SAFE;
COMMENT ON FUNCTION @extschema@.laplace_precedes(@extschema:postgis@.geometry, @extschema@.blake3[])
    IS 'Antecedents: the ID of the constituent before every run of the phrase inside the path (within a run its own constituent), the mirror of laplace_follows; NULL when nothing precedes. Packed vertices are compared as identities, never as geometry.';
CREATE OR REPLACE FUNCTION @extschema@.laplace_below(ids @extschema@.blake3[], depth integer DEFAULT 1,
    OUT parent @extschema@.blake3, OUT ordinal integer, OUT child @extschema@.blake3,
    OUT run_length integer, OUT flags bigint, OUT depth integer) RETURNS SETOF record
    LANGUAGE c STABLE STRICT ROWS 256 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_below';
COMMENT ON FUNCTION @extschema@.laplace_below(@extschema@.blake3[], integer)
    IS 'Downward closure of laplace_constituents: depth 1 is each input''s constituents (vertex ordinal, run and flags as laplace_constituents gives them), each later depth the constituents of the children not yet expanded. Every parent is expanded once; one path read a depth.';
CREATE OR REPLACE FUNCTION @extschema@.laplace_above(ids @extschema@.blake3[], hops integer DEFAULT 1, cap bigint DEFAULT 1000,
    OUT entity @extschema@.blake3, OUT tier smallint, OUT hops integer) RETURNS SETOF record
    LANGUAGE c STABLE STRICT ROWS 256 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_above';
COMMENT ON FUNCTION @extschema@.laplace_above(@extschema@.blake3[], integer, bigint)
    IS 'Upward containment closure: hop 1 every direct container of the IDs through the container index (no mask), each later hop the direct containers of the previous hop''s new entities. Every entity once, at the first hop it is met; inputs excluded. At most cap rows, in hop order then ID order; one container read a hop and one tier read a call.';
CREATE OR REPLACE FUNCTION @extschema@.laplace_pull(seeds @extschema@.blake3[], goals @extschema@.blake3[] DEFAULT NULL,
    hops integer DEFAULT 4, fan bigint DEFAULT 64, nodes bigint DEFAULT 4096,
    middle @extschema@.blake3[] DEFAULT NULL, refuse @extschema@.blake3[] DEFAULT '{}',
    k double precision DEFAULT 2, per_hop double precision DEFAULT 0.05,
    OUT ordinal bigint, OUT id @extschema@.blake3, OUT seed @extschema@.blake3, OUT via @extschema@.blake3,
    OUT claim @extschema@.blake3, OUT relation @extschema@.blake3, OUT rating double precision,
    OUT deviation double precision, OUT cost double precision, OUT hops integer, OUT hub boolean,
    OUT goal boolean, OUT chain @extschema@.blake3[], OUT claims @extschema@.blake3[]) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 256 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_pull';
CREATE OR REPLACE FUNCTION @extschema@.laplace_pull(seeds @extschema@.blake3[], goals @extschema@.blake3[],
    hops integer, fan bigint, nodes bigint,
    middle @extschema@.blake3[], refuse @extschema@.blake3[],
    k double precision, per_hop double precision, witnesses @extschema@.blake3[],
    OUT ordinal bigint, OUT id @extschema@.blake3, OUT seed @extschema@.blake3, OUT via @extschema@.blake3,
    OUT claim @extschema@.blake3, OUT relation @extschema@.blake3, OUT rating double precision,
    OUT deviation double precision, OUT cost double precision, OUT hops integer, OUT hub boolean,
    OUT goal boolean, OUT chain @extschema@.blake3[], OUT claims @extschema@.blake3[]) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 256 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_pull';
COMMENT ON FUNCTION @extschema@.laplace_pull(@extschema@.blake3[], @extschema@.blake3[], integer, bigint, bigint, @extschema@.blake3[], @extschema@.blake3[], double precision, double precision)
    IS 'Best-first search over rated triples. After qualification, admit the lowest-cost strands per origin across both directions, breaking ties by claim ID. Positive fan limits the admitted graph. NULL fan admits every eligible strand. Zero returns only seeds. Hub reports overflow at an expanded origin. Hops limits path length. Nodes counts distinct results including seeds. Unresolved goals with pending work at the node bound raise an error.';
COMMENT ON FUNCTION @extschema@.laplace_pull(@extschema@.blake3[], @extschema@.blake3[], integer, bigint, bigint, @extschema@.blake3[], @extschema@.blake3[], double precision, double precision, @extschema@.blake3[])
    IS 'Best-first search over rated triples. After qualification, admit the lowest-cost strands per origin across both directions, breaking ties by claim ID. Positive fan limits the admitted graph. NULL fan admits every eligible strand. Zero returns only seeds. Hub reports overflow at an expanded origin. Hops limits path length. Nodes counts distinct results including seeds. Unresolved goals with pending work at the node bound raise an error. Witness scope applies before ranking.';
CREATE OR REPLACE FUNCTION @extschema@.laplace_chains(roots @extschema@.blake3[], steps @extschema@.blake3[],
    programs integer[], depths integer[], inverse boolean[], cap bigint DEFAULT 4096,
    OUT root integer, OUT program integer, OUT path bigint, OUT depth integer, OUT claim @extschema@.blake3,
    OUT entity @extschema@.blake3, OUT relation @extschema@.blake3, OUT rating double precision,
    OUT deviation double precision, OUT matches bigint) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 256 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_chains';
COMMENT ON FUNCTION @extschema@.laplace_chains(@extschema@.blake3[], @extschema@.blake3[], integer[], integer[], boolean[], bigint)
    IS 'Declared paths over rated claims: every root walks every program, one claim of three constituents a depth. Step i allows middle steps[i] at 0-based depth depths[i] of 1-based program programs[i], read from the subject (the path starts with the node) or, inverse, from the object. One set read a depth for the whole frontier; only complete paths are returned, one row a step with a per-call path index. A frontier or a depth''s reading larger than cap is an error and returns nothing partial.';

-- Stage admission, series accumulation, pending-list maintenance and merge live in api.sql (Native C).

CREATE OR REPLACE FUNCTION @extschema@.laplace_ensure_stage() RETURNS void
    LANGUAGE plpgsql
    AS $$
BEGIN
  IF pg_catalog.to_regclass('stage.entity') IS NOT NULL
     AND pg_catalog.to_regclass('stage.physicality') IS NOT NULL
     AND pg_catalog.to_regclass('stage.attestation') IS NOT NULL
     AND EXISTS (SELECT FROM pg_catalog.pg_index
                 WHERE indexrelid = pg_catalog.to_regclass('stage.attestation_claim_idx')
                   AND indrelid = pg_catalog.to_regclass('stage.attestation')
                   AND indisvalid AND indisready AND indislive)
     AND EXISTS (SELECT FROM pg_catalog.pg_attribute WHERE attrelid = pg_catalog.to_regclass('stage.attestation') AND attname = 'tokens' AND NOT attisdropped)
     AND (SELECT atttypid FROM pg_catalog.pg_attribute WHERE attrelid = pg_catalog.to_regclass('stage.physicality') AND attname = 'mask' AND NOT attisdropped)
       = (SELECT atttypid FROM pg_catalog.pg_attribute WHERE attrelid = '@extschema@.physicality'::regclass AND attname = 'mask' AND NOT attisdropped) THEN RETURN; END IF;
  PERFORM pg_catalog.pg_advisory_xact_lock(1279348803, -1);
  CREATE SCHEMA IF NOT EXISTS stage;
  IF pg_catalog.to_regclass('stage.physicality') IS NOT NULL
     AND (SELECT atttypid FROM pg_catalog.pg_attribute WHERE attrelid = pg_catalog.to_regclass('stage.physicality') AND attname = 'mask' AND NOT attisdropped)
       IS DISTINCT FROM (SELECT atttypid FROM pg_catalog.pg_attribute WHERE attrelid = '@extschema@.physicality'::regclass AND attname = 'mask' AND NOT attisdropped) THEN
    DROP TABLE stage.physicality;
  END IF;
  CREATE UNLOGGED TABLE IF NOT EXISTS stage.entity (LIKE @extschema@.entity INCLUDING DEFAULTS);
  CREATE UNLOGGED TABLE IF NOT EXISTS stage.physicality (LIKE @extschema@.physicality INCLUDING DEFAULTS);
  CREATE UNLOGGED TABLE IF NOT EXISTS stage.attestation (
    claim @extschema@.blake3 NOT NULL, witness @extschema@.blake3 NOT NULL, lineage @extschema@.blake3,
    games bigint NOT NULL CHECK (games > 0),
    tokens bigint NOT NULL DEFAULT 1 CHECK (tokens >= games),
    score double precision NOT NULL CHECK (score BETWEEN 0 AND 1),
    "position" integer,
    trust double precision NOT NULL CHECK (trust BETWEEN -1 AND 1)
  );
  -- Only pending observation leaves inherit this non-unique range index.
  IF NOT EXISTS (
    SELECT FROM pg_catalog.pg_index
    WHERE indexrelid = pg_catalog.to_regclass('stage.attestation_claim_idx')
      AND indrelid = 'stage.attestation'::regclass AND indisvalid AND indisready AND indislive
  ) THEN
    CREATE INDEX attestation_claim_idx ON stage.attestation (claim);
  END IF;
END $$;

CREATE OR REPLACE FUNCTION @extschema@.laplace_stage_partitions(paths regclass) RETURNS oid[]
    AS 'MODULE_PATHNAME','laplace_stage_partitions' LANGUAGE C STABLE STRICT PARALLEL SAFE;
CREATE OR REPLACE FUNCTION @extschema@.laplace_clean_partitions(partitions oid[]) RETURNS bigint
    AS 'MODULE_PATHNAME','laplace_clean_partitions' LANGUAGE C STRICT;

-- laplace_merge_stage and laplace_recoordinate live in api.sql (Native C).

-- Validate the actual tree that the ranked readers open. A valid parent name
-- alone also matches a different key, a partial match stream or a weaker
-- predicate. Keep deparsing independent of the installer's search_path.
CREATE OR REPLACE FUNCTION @extschema@.laplace_verify_rank_indexes() RETURNS void
    LANGUAGE plpgsql STABLE
    SET search_path = pg_catalog, @extschema@, pg_temp
    AS $verify$
DECLARE
  family record;
  broken regclass;
BEGIN
  FOR family IN
    SELECT * FROM (VALUES
      ('@extschema@.consensus'::regclass, 'consensus_matches', 16),
      ('@extschema@.physicality'::regclass, 'physicality_predicates', 9)
    ) AS required(parent, index_name, leaves)
  LOOP
    -- Drive from the tables, so a missing or detached child cannot vanish
    -- from the verification set. Check each leaf against its own attributes.
    WITH members AS (
      SELECT tree.relid, tree.isleaf, i.indrelid, i.indislive, i.indisready, i.indisvalid,
             i.indnkeyatts, i.indoption, i.indpred, i.indclass, c.relam
        FROM pg_partition_tree(to_regclass('@extschema@.' || family.index_name)) tree
        JOIN pg_index i ON i.indexrelid = tree.relid
        JOIN pg_class c ON c.oid = tree.relid
    )
    SELECT t.relid INTO broken
      FROM pg_partition_tree(family.parent) t
      LEFT JOIN members m ON m.indrelid = t.relid AND m.isleaf = t.isleaf
     WHERE (m.indislive AND m.indisready AND m.indisvalid
       AND m.relam = (SELECT oid FROM pg_am WHERE amname = 'btree')
       AND NOT EXISTS (SELECT FROM pg_opclass WHERE oid = ANY(m.indclass) AND NOT opcdefault)
       AND CASE WHEN family.index_name = 'consensus_matches' THEN
             m.indnkeyatts = 1 AND pg_index_column_has_property(m.relid, 1, 'desc') AND m.indpred IS NULL
             AND pg_get_indexdef(m.relid, 1, false) = 'matches'
           ELSE
             m.indnkeyatts = 3 AND m.indoption = '0 0 0'::int2vector
             AND pg_get_indexdef(m.relid, 1, false) = 'laplace_claim_predicate(path)'
             AND pg_get_indexdef(m.relid, 2, false) = 'entity'
             AND pg_get_indexdef(m.relid, 3, false) = 'tier'
             AND pg_get_expr(m.indpred, m.indrelid) =
               '(laplace_mask256_has(mask, (0)::smallint) AND (laplace_path_length(path) >= 3))'
           END) IS NOT TRUE
     LIMIT 1;
    IF broken IS NOT NULL OR
       (SELECT count(*) FROM pg_partition_tree(family.parent) WHERE isleaf) <> family.leaves THEN
      RAISE EXCEPTION 'Unusable ranked reader index % on %', family.index_name, coalesce(broken, family.parent)
        USING ERRCODE = '55000';
    END IF;
  END LOOP;
END $verify$;

CREATE OR REPLACE FUNCTION @extschema@.laplace_schema_indexes() RETURNS void
    LANGUAGE plpgsql
    AS $$
DECLARE
  path_index regclass;
  part_name text;
BEGIN
  IF NOT EXISTS (
    SELECT 1
    FROM pg_catalog.pg_amop ao
    JOIN pg_catalog.pg_opfamily ofm ON ofm.oid = ao.amopfamily
    JOIN pg_catalog.pg_namespace n ON n.oid = ofm.opfnamespace
    WHERE n.nspname = '@extschema@'
      AND ofm.opfname = 'laplace_point4d_ops'
      AND ao.amopstrategy = 17
  ) THEN
    ALTER OPERATOR FAMILY @extschema@.laplace_point4d_ops USING gist ADD
      OPERATOR 17 @extschema@.<=>(@extschema:postgis@.geometry, @extschema:postgis@.geometry) FOR ORDER BY pg_catalog.float_ops;
  END IF;
  IF NOT EXISTS (
    SELECT 1
    FROM pg_catalog.pg_amop ao
    JOIN pg_catalog.pg_opfamily ofm ON ofm.oid = ao.amopfamily
    JOIN pg_catalog.pg_namespace n ON n.oid = ofm.opfnamespace
    WHERE n.nspname = '@extschema@'
      AND ofm.opfname = 'laplace_coord_ops'
      AND ao.amopstrategy = 17
  ) THEN
    ALTER OPERATOR FAMILY @extschema@.laplace_coord_ops USING gist ADD
      OPERATOR 17 @extschema@.<=>(@extschema:postgis@.geometry, @extschema:postgis@.geometry) FOR ORDER BY pg_catalog.float_ops;
  END IF;
  -- Even CREATE INDEX IF NOT EXISTS requests a table lock conflicting
  -- with active ingest. Check the owning relation and usability first.
  -- An invalid index or a name collision must fail reconciliation.
  IF NOT EXISTS (
    SELECT 1 FROM pg_catalog.pg_index
    WHERE indexrelid = pg_catalog.to_regclass('@extschema@.entity_hilbert')
      AND indrelid = '@extschema@.entity'::regclass AND indisvalid AND indisready AND indislive
  ) THEN
    CREATE INDEX entity_hilbert ON @extschema@.entity (hilbert, id);
  END IF;
  IF NOT EXISTS (
    SELECT 1 FROM pg_catalog.pg_index
    WHERE indexrelid = pg_catalog.to_regclass('@extschema@.entity_atom_hilbert')
      AND indrelid = '@extschema@.entity'::regclass AND indisvalid AND indisready AND indislive
  ) THEN
    CREATE INDEX entity_atom_hilbert ON @extschema@.entity (hilbert, id)
      WHERE @extschema@.laplace_is_atom_id(id);
  END IF;
  IF NOT EXISTS (
    SELECT 1 FROM pg_catalog.pg_index
    WHERE indexrelid = pg_catalog.to_regclass('@extschema@.entity_coord')
      AND indrelid = '@extschema@.entity'::regclass AND indisvalid AND indisready AND indislive
  ) THEN
    CREATE INDEX entity_coord ON @extschema@.entity USING gist (coord @extschema@.laplace_point4d_ops);
  END IF;
  IF NOT EXISTS (
    SELECT 1 FROM pg_catalog.pg_index
    WHERE indexrelid = pg_catalog.to_regclass('@extschema@.entity_mask')
      AND indrelid = '@extschema@.entity'::regclass AND indisvalid AND indisready AND indislive
  ) THEN
    CREATE INDEX entity_mask ON @extschema@.entity USING gin (mask @extschema@.laplace_mask_ops);
  END IF;
  IF EXISTS (
    SELECT 1
    FROM pg_catalog.pg_index ix
    JOIN pg_catalog.pg_class ic ON ic.oid = ix.indexrelid
    JOIN pg_catalog.pg_namespace n ON n.oid = ic.relnamespace
    JOIN pg_catalog.pg_opclass oc ON oc.oid = ix.indclass[1]
    WHERE n.nspname = '@extschema@'
      AND ic.relname = 'physicality_paths'
      AND oc.opcname = 'laplace_mask_ops'
  ) THEN
    DROP INDEX @extschema@.physicality_paths;
  END IF;
  -- Serving and ingest sessions inherit the same server policy. The Engine
  -- drains pending postings across indexes after each publication wave.
  IF NOT EXISTS (
    SELECT 1 FROM pg_catalog.pg_index
    WHERE indexrelid = pg_catalog.to_regclass('@extschema@.physicality_paths')
      AND indrelid = '@extschema@.physicality'::regclass AND indisvalid AND indisready AND indislive
  ) THEN
    CREATE INDEX physicality_paths ON @extschema@.physicality USING gin (path @extschema@.laplace_path_ops, mask @extschema@.laplace_mask256_ops);
  END IF;
  -- Partial assertion indexes belong only on low tiers (t1..t4) where asserted
  -- paths are sparse (<5-25%). Tiers t5..t8plus are 75-98% asserted records,
  -- files, and trunks, so a second GIN index there duplicates physicality_paths
  -- (~17 GB / 2x GIN WAL) for zero selectivity gain; frontier_gin.c uses
  -- physicality_paths + lp_pg_path_has_roles(path, 6) qualification there.
  IF pg_catalog.to_regclass('@extschema@.physicality_assertions') IS NOT NULL THEN
    IF EXISTS (
      SELECT 1 FROM pg_catalog.pg_depend d
      JOIN pg_catalog.pg_extension e ON e.oid = d.refobjid
      WHERE d.classid = 'pg_catalog.pg_class'::regclass
        AND d.objid = '@extschema@.physicality_assertions'::regclass
        AND d.refclassid = 'pg_catalog.pg_extension'::regclass
        AND d.deptype = 'e' AND e.extname = 'laplace'
    ) THEN
      ALTER EXTENSION laplace DROP INDEX @extschema@.physicality_assertions;
    END IF;
    DROP INDEX @extschema@.physicality_assertions;
  END IF;
  FOR part_name IN
    SELECT unnest(ARRAY['physicality_t1', 'physicality_t2', 'physicality_t3', 'physicality_t4'])
  LOOP
    IF pg_catalog.to_regclass('@extschema@.' || part_name) IS NOT NULL
       AND NOT EXISTS (
         SELECT 1 FROM pg_catalog.pg_index
         WHERE indexrelid = pg_catalog.to_regclass('@extschema@.' || part_name || '_assertions')
           AND indrelid = ('@extschema@.' || part_name)::regclass
           AND indisvalid AND indisready AND indislive
       ) THEN
      EXECUTE pg_catalog.format(
        'CREATE INDEX %I ON %I.%I USING gin (path @extschema@.laplace_path_ops) WHERE @extschema@.laplace_path_has_roles(path, 6::smallint)',
        part_name || '_assertions', '@extschema@', part_name);
    END IF;
  END LOOP;
  -- Only leaf indexes store postings and support ALTER INDEX RESET.
  -- Reconcile the setting by name regardless of the value a prior installation used.
  FOR path_index IN
    SELECT ix.indexrelid
    FROM pg_catalog.pg_inherits h
    JOIN pg_catalog.pg_index ix ON ix.indrelid = h.inhrelid
    JOIN pg_catalog.pg_class c ON c.oid = ix.indexrelid
    JOIN pg_catalog.pg_am am ON am.oid = c.relam
    WHERE h.inhparent IN ('@extschema@.entity'::regclass, '@extschema@.physicality'::regclass)
      AND am.amname = 'gin'
      AND EXISTS (SELECT 1 FROM pg_catalog.pg_options_to_table(c.reloptions) opt
                  WHERE opt.option_name = 'gin_pending_list_limit')
    ORDER BY ix.indexrelid
  LOOP
    EXECUTE pg_catalog.format('ALTER INDEX %s RESET (gin_pending_list_limit)', path_index);
  END LOOP;
  -- kind.file is bit 3 in manifest/slots/kind.tsv. Page in ID order without
  -- expanding every file posting or inspecting unrelated structure rows.
  IF NOT EXISTS (
    SELECT 1 FROM pg_catalog.pg_index
    WHERE indexrelid = pg_catalog.to_regclass('@extschema@.physicality_files')
      AND indrelid = '@extschema@.physicality'::regclass AND indisvalid AND indisready AND indislive
  ) THEN
    CREATE INDEX physicality_files ON @extschema@.physicality (entity, tier)
      WHERE @extschema@.laplace_mask256_has(mask, 3::smallint);
  END IF;
  IF NOT EXISTS (
    SELECT 1 FROM pg_catalog.pg_index
    WHERE indexrelid = pg_catalog.to_regclass('@extschema@.attestation_witness_reg')
      AND indrelid = '@extschema@.attestation'::regclass AND indisvalid AND indisready AND indislive
  ) THEN
    CREATE UNIQUE INDEX attestation_witness_reg
      ON @extschema@.attestation (claim) INCLUDE (lineage, trust)
      WHERE claim OPERATOR(@extschema@.=) witness;
  END IF;
  -- Build and validate both reader trees while the old witness index still
  -- serves. Its replacement needs AccessExclusiveLock until commit.
  -- Duplicate match counts can share B-tree posting lists. The operator
  -- resolves the full boundary tie by confidence and canonical claim ID.
  IF NOT EXISTS (
    SELECT FROM pg_catalog.pg_index
    WHERE indexrelid = pg_catalog.to_regclass('@extschema@.consensus_matches')
      AND indrelid = '@extschema@.consensus'::regclass AND indisvalid AND indisready AND indislive
  ) THEN
    CREATE INDEX consensus_matches ON @extschema@.consensus (matches DESC);
  END IF;
  -- The second logical child is the predicate only for claims of arity >= 3.
  -- Keep the containing ID and tier in the same index for MVCC index-only reads.
  IF NOT EXISTS (
    SELECT FROM pg_catalog.pg_index
    WHERE indexrelid = pg_catalog.to_regclass('@extschema@.physicality_predicates')
      AND indrelid = '@extschema@.physicality'::regclass AND indisvalid AND indisready AND indislive
  ) THEN
    CREATE INDEX physicality_predicates ON @extschema@.physicality
      (@extschema@.laplace_claim_predicate(path), entity, tier)
      WHERE @extschema@.laplace_mask256_has(mask, 0::smallint)
        AND @extschema@.laplace_path_length(path) >= 3;
  END IF;
  PERFORM @extschema@.laplace_verify_rank_indexes();
  -- Build the replacement before retiring the old projection. A failed
  -- build or later migration error leaves the original tree intact.
  IF EXISTS (
    SELECT 1 FROM pg_catalog.pg_index
    WHERE indexrelid = pg_catalog.to_regclass('@extschema@.attestation_testimony_by_witness')
      AND indrelid = '@extschema@.attestation'::regclass AND indnkeyatts = 1
      AND indkey[0] = (SELECT attnum FROM pg_catalog.pg_attribute
                      WHERE attrelid = '@extschema@.attestation'::regclass AND attname = 'witness')
      AND pg_catalog.pg_get_expr(indpred, indrelid) = '(games > 0)'
  ) THEN
    CREATE INDEX attestation_testimony_cover
      ON @extschema@.attestation (witness, claim) WHERE games > 0;
    DROP INDEX @extschema@.attestation_testimony_by_witness;
    ALTER INDEX @extschema@.attestation_testimony_cover RENAME TO attestation_testimony_by_witness;
  END IF;
  IF NOT EXISTS (
    SELECT 1 FROM pg_catalog.pg_index
    WHERE indexrelid = pg_catalog.to_regclass('@extschema@.attestation_testimony_by_witness')
      AND indrelid = '@extschema@.attestation'::regclass AND indisvalid AND indisready AND indislive
      AND indnkeyatts = 2 AND pg_catalog.pg_get_expr(indpred, indrelid) = '(games > 0)'
      AND indkey[0] = (SELECT attnum FROM pg_catalog.pg_attribute
                      WHERE attrelid = '@extschema@.attestation'::regclass AND attname = 'witness')
      AND indkey[1] = (SELECT attnum FROM pg_catalog.pg_attribute
                      WHERE attrelid = '@extschema@.attestation'::regclass AND attname = 'claim')
  ) THEN
    CREATE INDEX attestation_testimony_by_witness
      ON @extschema@.attestation (witness, claim) WHERE games > 0;
  END IF;
  -- Cover all five fixed-width consensus columns on the primary key so
  -- standing lookups stream index-only in ascending claim order on all-visible
  -- pages instead of fetching random heap blocks.
  IF EXISTS (
    SELECT 1
    FROM pg_catalog.pg_index ix
    WHERE ix.indrelid = '@extschema@.consensus'::regclass
      AND ix.indisprimary
      AND ix.indnatts < 5
  ) THEN
    DECLARE pk_name text;
    BEGIN
      SELECT conname INTO pk_name
      FROM pg_catalog.pg_constraint
      WHERE conrelid = '@extschema@.consensus'::regclass AND contype = 'p';
      IF pk_name IS NOT NULL THEN
        EXECUTE pg_catalog.format('ALTER TABLE @extschema@.consensus DROP CONSTRAINT %I', pk_name);
      END IF;
    END;
    ALTER TABLE @extschema@.consensus
      ADD CONSTRAINT consensus_pkey PRIMARY KEY (claim) INCLUDE (rating, deviation, volatility, matches);
  END IF;
  IF NOT EXISTS (
    SELECT 1 FROM pg_catalog.pg_index
    WHERE indexrelid = pg_catalog.to_regclass('@extschema@.consensus_standing')
      AND indrelid = '@extschema@.consensus'::regclass AND indisvalid AND indisready AND indislive
  ) THEN
    CREATE INDEX consensus_standing ON @extschema@.consensus
      (@extschema@.laplace_confidence(rating, deviation, 2::double precision) DESC, matches DESC, claim)
      WHERE matches > 0;
  END IF;
  IF EXISTS (SELECT 1 FROM pg_catalog.pg_roles WHERE rolname = 'laplace_modular_web') THEN
    EXECUTE pg_catalog.format('GRANT CONNECT ON DATABASE %I TO laplace_modular_web', pg_catalog.current_database());
    GRANT USAGE ON SCHEMA @extschema@ TO laplace_modular_web;
    GRANT SELECT ON ALL TABLES IN SCHEMA @extschema@ TO laplace_modular_web;
    ALTER DEFAULT PRIVILEGES IN SCHEMA @extschema@ GRANT SELECT ON TABLES TO laplace_modular_web;
  END IF;
END $$;
SELECT @extschema@.laplace_schema_indexes();

CREATE OR REPLACE FUNCTION @extschema@.laplace_restore_function_bindings() RETURNS void
AS 'MODULE_PATHNAME','laplace_restore_function_bindings' LANGUAGE C VOLATILE PARALLEL UNSAFE;

-- Identity-space reference preparation shared by every API adapter.
CREATE OR REPLACE FUNCTION @extschema@.laplace_resolve_refs(ids bytea[],labels text[],OUT ordinal bigint,OUT id bytea,OUT label text,OUT present boolean)
RETURNS SETOF record AS 'MODULE_PATHNAME','laplace_resolve_refs' LANGUAGE C STABLE ROWS 64 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE;
CREATE OR REPLACE FUNCTION @extschema@.laplace_resolve_ref(reference text) RETURNS bytea
AS 'MODULE_PATHNAME','laplace_resolve_ref' LANGUAGE C STABLE STRICT PARALLEL SAFE;

CREATE OR REPLACE FUNCTION @extschema@.laplace_claim_preview(ids @extschema@.blake3[],OUT i bigint,OUT entity @extschema@.blake3,
 OUT predicate @extschema@.blake3,OUT object @extschema@.blake3,OUT type_label text,OUT fact text)
RETURNS SETOF record AS 'MODULE_PATHNAME','laplace_claim_preview' LANGUAGE C STABLE STRICT ROWS 64 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE;

-- Ordered structure is projected from the canonical registered DAG at every tier.
CREATE OR REPLACE FUNCTION @extschema@.laplace_separator_ids() RETURNS @extschema@.blake3[]
AS 'MODULE_PATHNAME','laplace_separator_ids' LANGUAGE C IMMUTABLE PARALLEL SAFE;
CREATE OR REPLACE FUNCTION @extschema@.laplace_ordered_pair_counts(vocab @extschema@.blake3[],lo integer,hi integer,
 roots @extschema@.blake3[] DEFAULT NULL,separators @extschema@.blake3[] DEFAULT @extschema@.laplace_separator_ids(),
 OUT container @extschema@.blake3,OUT gap integer,OUT subject @extschema@.blake3,OUT object @extschema@.blake3,OUT occurrences bigint)
RETURNS SETOF record AS 'MODULE_PATHNAME','laplace_ordered_pair_counts' LANGUAGE C STABLE ROWS 256 SUPPORT @extschema@.laplace_srf_support PARALLEL RESTRICTED;

-- Recover missing operational measurements from stored testimony. This never
-- registers another witness, changes a claim, or runs the standing solver.
CREATE OR REPLACE PROCEDURE @extschema@.laplace_measure_attestations(roots @extschema@.blake3[] DEFAULT NULL)
LANGUAGE plpgsql AS $$
-- Only transaction control lives here. Each batch reconstructs complete
-- witness roots from one shared traversal and is safe to replay on restart.
DECLARE batch record;
BEGIN
  FOR batch IN SELECT witnesses FROM @extschema@.laplace_measurement_batches(roots)
  LOOP
    PERFORM @extschema@.laplace_measure_witness_batch(batch.witnesses);
    COMMIT;
  END LOOP;
END $$;

-- Extension bookkeeping for exact self-information. Only the first upgrade
-- counts existing paths. Hold the write barrier from that snapshot through
-- trigger installation so concurrent publication cannot escape accounting.
REVOKE ALL ON FUNCTION @extschema@.laplace_track_posting_population() FROM PUBLIC;

DO $population$
DECLARE
  root regclass := '@extschema@.physicality'::regclass;
  part regclass;
  source regclass;
BEGIN
  IF pg_catalog.to_regclass('@extschema@.laplace_posting_population') IS NULL THEN
    LOCK TABLE @extschema@.physicality IN SHARE ROW EXCLUSIVE MODE;
    CREATE TABLE @extschema@.laplace_posting_population (
      writer integer PRIMARY KEY, delta bigint NOT NULL, revision bigint NOT NULL DEFAULT 0
    );
    REVOKE ALL ON TABLE @extschema@.laplace_posting_population FROM PUBLIC;
    INSERT INTO @extschema@.laplace_posting_population(writer,delta)
      SELECT -1, count(*) FROM @extschema@.physicality;
  ELSE
    ALTER TABLE @extschema@.laplace_posting_population
      ADD COLUMN IF NOT EXISTS revision bigint NOT NULL DEFAULT 0;
  END IF;
  -- Capture direct statements addressed to either the partitioned table or
  -- a leaf. Physicality already advances the same counter with its deltas.
  FOREACH source IN ARRAY ARRAY['@extschema@.entity'::regclass, '@extschema@.attestation'::regclass,
                                '@extschema@.consensus'::regclass] LOOP
    FOR part IN SELECT relid FROM pg_catalog.pg_partition_tree(source) ORDER BY level,relid LOOP
      EXECUTE pg_catalog.format(
        'CREATE OR REPLACE TRIGGER laplace_read_change AFTER INSERT OR UPDATE OR DELETE OR TRUNCATE ON %s
         FOR EACH STATEMENT EXECUTE FUNCTION @extschema@.laplace_track_posting_population()',part);
    END LOOP;
  END LOOP;
  FOR part IN SELECT relid FROM pg_catalog.pg_partition_tree(root) ORDER BY level, relid LOOP
    EXECUTE pg_catalog.format(
      'CREATE OR REPLACE TRIGGER laplace_population_insert AFTER INSERT ON %s
       REFERENCING NEW TABLE AS added FOR EACH STATEMENT
       EXECUTE FUNCTION @extschema@.laplace_track_posting_population()',part);
    EXECUTE pg_catalog.format(
      'CREATE OR REPLACE TRIGGER laplace_population_delete AFTER DELETE ON %s
       REFERENCING OLD TABLE AS removed FOR EACH STATEMENT
       EXECUTE FUNCTION @extschema@.laplace_track_posting_population()',part);
    EXECUTE pg_catalog.format(
      'CREATE OR REPLACE TRIGGER laplace_population_update AFTER UPDATE ON %s
       REFERENCING OLD TABLE AS changed FOR EACH STATEMENT
       EXECUTE FUNCTION @extschema@.laplace_track_posting_population()',part);
    IF part<>root THEN
      EXECUTE pg_catalog.format(
        'CREATE OR REPLACE TRIGGER laplace_population_truncate BEFORE TRUNCATE ON %s
         FOR EACH STATEMENT EXECUTE FUNCTION @extschema@.laplace_track_posting_population()',part);
    END IF;
  END LOOP;
END $population$;
