-- Idempotent mask256 bootstrap for in-place ALTER EXTENSION laplace UPDATE
-- from pre-mask256 installations. Runs before api.sql and physicality.mask migration.
DO $mask256_type$
DECLARE
  ext_ns text;
  has_type boolean;
  has_defined boolean;
BEGIN
  SELECT n.nspname INTO ext_ns
  FROM pg_catalog.pg_extension e
  JOIN pg_catalog.pg_namespace n ON n.oid = e.extnamespace
  WHERE e.extname = 'laplace';
  IF ext_ns IS NULL THEN RETURN; END IF;

  SELECT EXISTS (
    SELECT 1 FROM pg_catalog.pg_type t
    JOIN pg_catalog.pg_namespace n ON n.oid = t.typnamespace
    WHERE n.nspname = ext_ns AND t.typname = 'mask256'
  ) INTO has_type;
  SELECT EXISTS (
    SELECT 1 FROM pg_catalog.pg_type t
    JOIN pg_catalog.pg_namespace n ON n.oid = t.typnamespace
    WHERE n.nspname = ext_ns AND t.typname = 'mask256' AND t.typisdefined
  ) INTO has_defined;

  IF NOT has_defined THEN
    IF NOT has_type THEN
      EXECUTE pg_catalog.format('CREATE TYPE %I.mask256', ext_ns);
    END IF;
    EXECUTE pg_catalog.format(
      'CREATE OR REPLACE FUNCTION %I.mask256_in(cstring) RETURNS %I.mask256 LANGUAGE c IMMUTABLE STRICT PARALLEL SAFE AS %L, %L',
      ext_ns, ext_ns, 'MODULE_PATHNAME', 'mask256_in');
    EXECUTE pg_catalog.format(
      'CREATE OR REPLACE FUNCTION %I.mask256_out(%I.mask256) RETURNS cstring LANGUAGE c IMMUTABLE STRICT PARALLEL SAFE AS %L, %L',
      ext_ns, ext_ns, 'MODULE_PATHNAME', 'mask256_out');
    EXECUTE pg_catalog.format(
      'CREATE OR REPLACE FUNCTION %I.mask256_recv(internal) RETURNS %I.mask256 LANGUAGE c IMMUTABLE STRICT PARALLEL SAFE AS %L, %L',
      ext_ns, ext_ns, 'MODULE_PATHNAME', 'mask256_recv');
    EXECUTE pg_catalog.format(
      'CREATE OR REPLACE FUNCTION %I.mask256_send(%I.mask256) RETURNS bytea LANGUAGE c IMMUTABLE STRICT PARALLEL SAFE AS %L, %L',
      ext_ns, ext_ns, 'MODULE_PATHNAME', 'mask256_send');
    EXECUTE pg_catalog.format(
      'CREATE TYPE %I.mask256 (INTERNALLENGTH = 32, INPUT = %I.mask256_in, OUTPUT = %I.mask256_out, RECEIVE = %I.mask256_recv, SEND = %I.mask256_send, ALIGNMENT = double, STORAGE = plain)',
      ext_ns, ext_ns, ext_ns, ext_ns, ext_ns);
  END IF;
END $mask256_type$;

CREATE OR REPLACE FUNCTION @extschema@.mask256_from_int8(bigint) RETURNS @extschema@.mask256
    LANGUAGE c IMMUTABLE STRICT PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'mask256_from_int8';

CREATE OR REPLACE FUNCTION @extschema@.mask256_to_int8(@extschema@.mask256) RETURNS bigint
    LANGUAGE c IMMUTABLE STRICT PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'mask256_to_int8';

CREATE OR REPLACE FUNCTION @extschema@.mask256_eq(@extschema@.mask256, @extschema@.mask256) RETURNS boolean
    LANGUAGE c IMMUTABLE STRICT PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'mask256_eq';

CREATE OR REPLACE FUNCTION @extschema@.mask256_ne(@extschema@.mask256, @extschema@.mask256) RETURNS boolean
    LANGUAGE c IMMUTABLE STRICT PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'mask256_ne';

CREATE OR REPLACE FUNCTION @extschema@.laplace_mask256_has(@extschema@.mask256, smallint) RETURNS boolean
    LANGUAGE c IMMUTABLE STRICT PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_mask256_has';

CREATE OR REPLACE FUNCTION @extschema@.laplace_mask256_has_all(@extschema@.mask256, smallint[]) RETURNS boolean
    LANGUAGE c IMMUTABLE STRICT PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_mask256_has_all';

CREATE OR REPLACE FUNCTION @extschema@.laplace_mask256_has_any(@extschema@.mask256, smallint[]) RETURNS boolean
    LANGUAGE c IMMUTABLE STRICT PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_mask256_has_any';

CREATE OR REPLACE FUNCTION @extschema@.laplace_mask256_extract_value(@extschema@.mask256, internal, internal) RETURNS internal
    LANGUAGE c IMMUTABLE STRICT PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_mask256_extract_value';

DO $mask256_casts_ops$
DECLARE
  ext_ns text;
  ext_oid oid;
  mask_oid oid;
  gin_am oid;
BEGIN
  SELECT n.nspname, n.oid INTO ext_ns, ext_oid
  FROM pg_catalog.pg_extension e
  JOIN pg_catalog.pg_namespace n ON n.oid = e.extnamespace
  WHERE e.extname = 'laplace';
  IF ext_ns IS NULL THEN RETURN; END IF;

  SELECT t.oid INTO mask_oid
  FROM pg_catalog.pg_type t
  WHERE t.typnamespace = ext_oid AND t.typname = 'mask256' AND t.typisdefined;
  IF mask_oid IS NULL THEN RETURN; END IF;

  IF NOT EXISTS (
    SELECT 1 FROM pg_catalog.pg_cast
    WHERE castsource = 'pg_catalog.int8'::regtype AND casttarget = mask_oid
  ) THEN
    EXECUTE pg_catalog.format(
      'CREATE CAST (bigint AS %I.mask256) WITH FUNCTION %I.mask256_from_int8(bigint) AS ASSIGNMENT',
      ext_ns, ext_ns);
  END IF;

  IF NOT EXISTS (
    SELECT 1 FROM pg_catalog.pg_cast
    WHERE castsource = mask_oid AND casttarget = 'pg_catalog.int8'::regtype
  ) THEN
    EXECUTE pg_catalog.format(
      'CREATE CAST (%I.mask256 AS bigint) WITH FUNCTION %I.mask256_to_int8(%I.mask256) AS ASSIGNMENT',
      ext_ns, ext_ns, ext_ns);
  END IF;

  IF NOT EXISTS (
    SELECT 1 FROM pg_catalog.pg_operator
    WHERE oprnamespace = ext_oid AND oprname = '=' AND oprleft = mask_oid AND oprright = mask_oid
  ) THEN
    EXECUTE pg_catalog.format(
      'CREATE OPERATOR %I.= (LEFTARG = %I.mask256, RIGHTARG = %I.mask256, FUNCTION = %I.mask256_eq, COMMUTATOR = OPERATOR(%I.=), NEGATOR = OPERATOR(%I.<>), RESTRICT = eqsel, JOIN = eqjoinsel)',
      ext_ns, ext_ns, ext_ns, ext_ns, ext_ns, ext_ns);
  END IF;

  IF NOT EXISTS (
    SELECT 1 FROM pg_catalog.pg_operator
    WHERE oprnamespace = ext_oid AND oprname = '<>' AND oprleft = mask_oid AND oprright = mask_oid
  ) THEN
    EXECUTE pg_catalog.format(
      'CREATE OPERATOR %I.<> (LEFTARG = %I.mask256, RIGHTARG = %I.mask256, FUNCTION = %I.mask256_ne, COMMUTATOR = OPERATOR(%I.<>), NEGATOR = OPERATOR(%I.=), RESTRICT = neqsel, JOIN = neqjoinsel)',
      ext_ns, ext_ns, ext_ns, ext_ns, ext_ns, ext_ns);
  END IF;

  IF NOT EXISTS (
    SELECT 1 FROM pg_catalog.pg_operator
    WHERE oprnamespace = ext_oid AND oprname = '?' AND oprleft = mask_oid AND oprright = 'pg_catalog.int2'::regtype
  ) THEN
    EXECUTE pg_catalog.format(
      'CREATE OPERATOR %I.? (LEFTARG = %I.mask256, RIGHTARG = smallint, FUNCTION = %I.laplace_mask256_has, RESTRICT = %I.laplace_mask_sel, JOIN = %I.laplace_mask_joinsel)',
      ext_ns, ext_ns, ext_ns, ext_ns, ext_ns);
  END IF;

  IF NOT EXISTS (
    SELECT 1 FROM pg_catalog.pg_operator
    WHERE oprnamespace = ext_oid AND oprname = '?&' AND oprleft = mask_oid AND oprright = 'pg_catalog._int2'::regtype
  ) THEN
    EXECUTE pg_catalog.format(
      'CREATE OPERATOR %I.?& (LEFTARG = %I.mask256, RIGHTARG = smallint[], FUNCTION = %I.laplace_mask256_has_all, RESTRICT = %I.laplace_mask_sel, JOIN = %I.laplace_mask_joinsel)',
      ext_ns, ext_ns, ext_ns, ext_ns, ext_ns);
  END IF;

  IF NOT EXISTS (
    SELECT 1 FROM pg_catalog.pg_operator
    WHERE oprnamespace = ext_oid AND oprname = '?|' AND oprleft = mask_oid AND oprright = 'pg_catalog._int2'::regtype
  ) THEN
    EXECUTE pg_catalog.format(
      'CREATE OPERATOR %I.?| (LEFTARG = %I.mask256, RIGHTARG = smallint[], FUNCTION = %I.laplace_mask256_has_any, RESTRICT = %I.laplace_mask_sel, JOIN = %I.laplace_mask_joinsel)',
      ext_ns, ext_ns, ext_ns, ext_ns, ext_ns);
  END IF;

  SELECT oid INTO gin_am FROM pg_catalog.pg_am WHERE amname = 'gin';

  IF NOT EXISTS (
    SELECT 1 FROM pg_catalog.pg_opfamily
    WHERE opfnamespace = ext_oid AND opfname = 'laplace_mask256_ops' AND opfmethod = gin_am
  ) THEN
    EXECUTE pg_catalog.format('CREATE OPERATOR FAMILY %I.laplace_mask256_ops USING gin', ext_ns);
  END IF;

  IF NOT EXISTS (
    SELECT 1 FROM pg_catalog.pg_amproc ap
    JOIN pg_catalog.pg_opfamily ofm ON ofm.oid = ap.amprocfamily
    WHERE ofm.opfnamespace = ext_oid AND ofm.opfname = 'laplace_mask256_ops' AND ofm.opfmethod = gin_am
      AND ap.amproclefttype = mask_oid AND ap.amprocnum = 4
  ) THEN
    EXECUTE pg_catalog.format(
      'ALTER OPERATOR FAMILY %I.laplace_mask256_ops USING gin ADD '
      'OPERATOR 1 %I.?(%I.mask256, smallint), '
      'OPERATOR 2 %I.?&(%I.mask256, smallint[]), '
      'OPERATOR 3 %I.?|(%I.mask256, smallint[]), '
      'FUNCTION 1 (%I.mask256, %I.mask256) pg_catalog.btint2cmp(smallint, smallint), '
      'FUNCTION 4 (%I.mask256, %I.mask256) %I.laplace_mask_consistent(internal, smallint, internal, integer, internal, internal, internal, internal), '
      'FUNCTION 6 (%I.mask256, %I.mask256) %I.laplace_mask_triconsistent(internal, smallint, internal, integer, internal, internal, internal)',
      ext_ns,
      ext_ns, ext_ns,
      ext_ns, ext_ns,
      ext_ns, ext_ns,
      ext_ns, ext_ns,
      ext_ns, ext_ns, ext_ns,
      ext_ns, ext_ns, ext_ns);
  END IF;

  IF NOT EXISTS (
    SELECT 1 FROM pg_catalog.pg_opclass
    WHERE opcnamespace = ext_oid AND opcname = 'laplace_mask256_ops' AND opcmethod = gin_am
  ) THEN
    EXECUTE pg_catalog.format(
      'CREATE OPERATOR CLASS %I.laplace_mask256_ops FOR TYPE %I.mask256 USING gin FAMILY %I.laplace_mask256_ops AS '
      'STORAGE smallint, '
      'FUNCTION 2 (%I.mask256, %I.mask256) %I.laplace_mask256_extract_value(%I.mask256, internal, internal), '
      'FUNCTION 3 (%I.mask256, %I.mask256) %I.laplace_mask_extract_query(internal, internal, smallint, internal, internal, internal, internal)',
      ext_ns, ext_ns, ext_ns,
      ext_ns, ext_ns, ext_ns, ext_ns,
      ext_ns, ext_ns, ext_ns);
  END IF;
END $mask256_casts_ops$;

-- PostgreSQL cannot replace an OUT type in place. Retire only the
-- extension-owned legacy projections redefined by this same upgrade.
-- A dependent user view aborts the upgrade without losing the view.
DO $wide_path_results$
DECLARE proc_id oid;
BEGIN
  FOR proc_id IN
    WITH upgraded AS (
      SELECT pg_catalog.to_regprocedure(pg_catalog.format(contract.sig,n.nspname)) AS oid
      FROM pg_catalog.pg_extension x
      JOIN pg_catalog.pg_namespace n ON n.oid=x.extnamespace
      CROSS JOIN (VALUES
        ('%1$I.laplace_containers(%1$I.blake3[],smallint[])'),
        ('%1$I.laplace_holders(%1$I.blake3[],%1$I.blake3[],boolean,smallint,bigint,smallint)'),
        ('%1$I.laplace_holders(%1$I.blake3[],%1$I.blake3[],boolean,smallint,bigint,smallint,smallint[],smallint)'),
        ('%1$I.laplace_holders_with_standings(%1$I.blake3[],%1$I.blake3[],boolean,smallint,bigint,smallint,smallint[],smallint)'),
        ('%1$I.laplace_holders_with_standings(%1$I.blake3[],%1$I.blake3[],boolean,smallint,bigint,smallint,smallint[],smallint,%1$I.blake3[])'),
        ('%1$I.laplace_holders_with_standings(%1$I.blake3[],%1$I.blake3[],boolean,smallint,bigint,smallint,smallint[],smallint,%1$I.blake3[],integer)'),
        ('%1$I.laplace_forward_holders(%1$I.blake3[],bigint,%1$I.blake3[])'),
        ('%1$I.laplace_library_page(%1$I.blake3,integer)'),
        ('%1$I.laplace_physicalities(%1$I.blake3[])'),
        ('%1$I.laplace_entity_facets(bytea[],integer)'),
        ('%1$I.laplace_leaderboard(integer[],integer,integer,bigint,integer)'),
        ('%1$I.laplace_leaderboard(integer[],integer,integer,bigint,integer,text)'),
        ('%1$I.laplace_leaderboard(integer[],integer,integer,bigint,integer,text,smallint,boolean)'),
        ('%1$I.laplace_witness_role_diff(%1$I.blake3,%1$I.blake3,integer)'),
        ('%1$I.laplace_browse_entities(smallint[],integer[],text,integer,integer,integer)')
      ) AS contract(sig)
      WHERE x.extname='laplace'
    )
    SELECT p.oid
    FROM upgraded u
    JOIN pg_catalog.pg_proc p ON p.oid=u.oid
    JOIN pg_catalog.pg_depend d ON d.classid='pg_catalog.pg_proc'::regclass
      AND d.objid=p.oid AND d.deptype='e'
      AND d.refclassid='pg_catalog.pg_extension'::regclass
    JOIN pg_catalog.pg_extension e ON e.oid=d.refobjid
       AND e.extname='laplace' AND e.extnamespace=p.pronamespace
    WHERE EXISTS (SELECT 1 FROM pg_catalog.generate_subscripts(p.proallargtypes,1) i
        WHERE p.proargmodes[i]='o' AND p.proallargtypes[i]='bigint'::regtype
          AND p.proargnames[i] IN ('mask','path_mask','mask_a','mask_b'))
    ORDER BY p.oid
  LOOP
    EXECUTE pg_catalog.format('DROP FUNCTION %s RESTRICT',proc_id::regprocedure);
  END LOOP;
END $wide_path_results$;
