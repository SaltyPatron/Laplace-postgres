-- Current versioned Native API: one declaration for install, upgrade and repair.
CREATE OR REPLACE FUNCTION @extschema@.laplace_routes_fingerprint() RETURNS text
    LANGUAGE c STABLE PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_routes_fingerprint';

-- Planner support and operator selectivity hooks must come before functions and operators that reference them.
CREATE OR REPLACE FUNCTION @extschema@.laplace_claim_predicate(@extschema:postgis@.geometry)
    RETURNS @extschema@.blake3 LANGUAGE c IMMUTABLE STRICT PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_claim_predicate';

CREATE OR REPLACE FUNCTION @extschema@.laplace_srf_support(internal) RETURNS internal
    LANGUAGE c IMMUTABLE STRICT PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_srf_support';

-- Native readers use handle projections. Keep existing text signatures for
-- SQL consumers which explicitly request the legacy display columns.
CREATE OR REPLACE FUNCTION @extschema@.laplace_response_field(
    seeds @extschema@.blake3[], keep integer, max_rounds integer, nearest integer, preferred_lang text,
    OUT round integer, OUT occ integer, OUT source @extschema@.blake3, OUT target @extschema@.blake3,
    OUT route smallint, OUT claim @extschema@.blake3, OUT relation @extschema@.blake3,
    OUT rating double precision, OUT deviation double precision, OUT volatility double precision,
    OUT matches bigint, OUT witnesses bigint, OUT tier smallint, OUT distance double precision,
    OUT outbound boolean, OUT origins integer[], OUT targets integer[], OUT binding_claims @extschema@.blake3[])
    RETURNS SETOF record LANGUAGE c STABLE ROWS 256 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_response_field';

-- Direct strands with a second origin. Qualification and the per-origin
-- ordering are identical to the first relation round of the full field.
CREATE OR REPLACE FUNCTION @extschema@.laplace_shared_targets(
    seeds @extschema@.blake3[], keep integer, preferred_lang text,
    OUT round integer, OUT occ integer, OUT source @extschema@.blake3, OUT target @extschema@.blake3,
    OUT route smallint, OUT claim @extschema@.blake3, OUT relation @extschema@.blake3,
    OUT rating double precision, OUT deviation double precision, OUT volatility double precision,
    OUT matches bigint, OUT witnesses bigint, OUT tier smallint, OUT distance double precision,
    OUT outbound boolean, OUT origins integer[], OUT targets integer[], OUT binding_claims @extschema@.blake3[])
    RETURNS SETOF record LANGUAGE c STABLE ROWS 256 PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_shared_targets';

CREATE OR REPLACE FUNCTION @extschema@.laplace_code_symbols(
    files @extschema@.blake3[], include_text boolean, declaration @extschema@.blake3,
    OUT file_ord integer, OUT file @extschema@.blake3, OUT decl_ord integer,
    OUT kind_id @extschema@.blake3, OUT name_id @extschema@.blake3, OUT source_id @extschema@.blake3,
    OUT part_ord integer, OUT part_id @extschema@.blake3, OUT runs bigint)
    RETURNS SETOF record LANGUAGE c STABLE ROWS 64 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_code_symbols';

CREATE OR REPLACE FUNCTION @extschema@.laplace_file_handles(
    ids @extschema@.blake3[], OUT entity @extschema@.blake3,
    OUT pathname @extschema@.blake3, OUT filename @extschema@.blake3, OUT syntax @extschema@.blake3,
    OUT is_file boolean, OUT original @extschema@.blake3)
    RETURNS SETOF record LANGUAGE c STABLE ROWS 64 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_file_metadata';

CREATE OR REPLACE FUNCTION @extschema@.laplace_search_code(
    terms @extschema@.blake3[], page_size integer, page_offset integer,
    OUT file @extschema@.blake3, OUT unit @extschema@.blake3, OUT unit_tier smallint,
    OUT matched_keys bigint, OUT total_hits bigint, OUT excerpt @extschema@.blake3)
    RETURNS SETOF record LANGUAGE c STABLE ROWS 20 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_search_code';

CREATE OR REPLACE FUNCTION @extschema@.laplace_path_sel(internal, oid, internal, integer) RETURNS double precision
    LANGUAGE c STABLE STRICT PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_path_sel';

CREATE OR REPLACE FUNCTION @extschema@.laplace_path_joinsel(internal, oid, internal, smallint, internal) RETURNS double precision
    LANGUAGE c STABLE STRICT PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_path_joinsel';

CREATE OR REPLACE FUNCTION @extschema@.laplace_mask_sel(internal, oid, internal, integer) RETURNS double precision
    LANGUAGE c STABLE STRICT PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_mask_sel';

CREATE OR REPLACE FUNCTION @extschema@.laplace_mask_joinsel(internal, oid, internal, smallint, internal) RETURNS double precision
    LANGUAGE c STABLE STRICT PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_mask_joinsel';

CREATE OR REPLACE FUNCTION @extschema@.blake3_from_bytea(bytea) RETURNS @extschema@.blake3
    AS 'MODULE_PATHNAME', 'blake3_from_bytea' LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE OR REPLACE FUNCTION @extschema@.laplace_path_has_roles(path @extschema:postgis@.geometry, roles smallint) RETURNS boolean
    AS 'MODULE_PATHNAME', 'laplace_path_has_roles' LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE OR REPLACE FUNCTION @extschema@.laplace_testimony(claims @extschema@.blake3[], sources @extschema@.blake3[] DEFAULT NULL,
    OUT claim @extschema@.blake3, OUT source @extschema@.blake3, OUT context @extschema@.blake3,
    OUT ordinal bigint, OUT outcome smallint, OUT occurrences bigint, OUT tokens bigint,
    OUT score double precision, OUT "position" integer, OUT trust double precision,
    OUT dependence_root @extschema@.blake3, OUT calculation boolean) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 256 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_testimony';

-- One disposition per ICU sentence. The requested source licenses syntax only.
CREATE OR REPLACE FUNCTION @extschema@.laplace_predications(text, @extschema@.blake3,
    OUT sentence int, OUT passage text, OUT subject text, OUT predicate text, OUT object_text text,
    OUT relation @extschema@.blake3, OUT context @extschema@.blake3, OUT evidence @extschema@.blake3[],
    OUT disposition text) RETURNS SETOF record
    LANGUAGE c STABLE STRICT ROWS 8 PARALLEL RESTRICTED
    AS 'MODULE_PATHNAME', 'laplace_predications';

-- Declared manuscript names stay separate from witnessed grammatical claims.
CREATE OR REPLACE FUNCTION @extschema@.laplace_named_predications(text, @extschema@.blake3, text[],
    OUT sentence int, OUT passage text, OUT subject text, OUT predicate text, OUT object_text text,
    OUT relation @extschema@.blake3, OUT context @extschema@.blake3, OUT evidence @extschema@.blake3[],
    OUT disposition text, OUT declared_names text[]) RETURNS SETOF record
    LANGUAGE c STABLE STRICT ROWS 8 PARALLEL RESTRICTED
    AS 'MODULE_PATHNAME', 'laplace_named_predications';

-- Follow the witnessed edition, chronology and receipts. Resolved is the
-- inferred handle and is never added to testimony by this operation.
CREATE OR REPLACE FUNCTION @extschema@.laplace_aligned_readings(@extschema@.blake3, @extschema@.blake3,
    OUT cut_name @extschema@.blake3, OUT scene_name @extschema@.blake3, OUT beat integer,
    OUT account @extschema@.blake3, OUT person @extschema@.blake3, OUT reader @extschema@.blake3,
    OUT slot integer, OUT mark @extschema@.blake3, OUT term @extschema@.blake3,
    OUT example @extschema@.blake3, OUT lesson @extschema@.blake3, OUT disputed boolean,
    OUT resolved @extschema@.blake3) RETURNS SETOF record
    LANGUAGE c STABLE STRICT ROWS 64 PARALLEL RESTRICTED
    AS 'MODULE_PATHNAME', 'laplace_aligned_readings';

-- Reconstruct what each participant could receive at each occurrence.
CREATE OR REPLACE FUNCTION @extschema@.laplace_perceptions(@extschema@.blake3, @extschema@.blake3,
    OUT cut_name @extschema@.blake3, OUT scene_name @extschema@.blake3, OUT beat integer,
    OUT occurrence @extschema@.blake3, OUT person @extschema@.blake3, OUT reader @extschema@.blake3,
    OUT age bigint, OUT medium text, OUT reception text, OUT words @extschema@.blake3,
    OUT speech_act @extschema@.blake3, OUT relation @extschema@.blake3, OUT life_stage @extschema@.blake3)
    RETURNS SETOF record LANGUAGE c STABLE STRICT ROWS 128 PARALLEL RESTRICTED
    AS 'MODULE_PATHNAME', 'laplace_perceptions';

CREATE OR REPLACE FUNCTION @extschema@.laplace_path_enrich(recorded @extschema:postgis@.geometry, incoming @extschema:postgis@.geometry) RETURNS @extschema:postgis@.geometry
    LANGUAGE c IMMUTABLE STRICT PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_path_enrich';

CREATE OR REPLACE FUNCTION @extschema@.laplace_hilbert_ranges(lo @extschema:postgis@.geometry, hi @extschema:postgis@.geometry, budget integer DEFAULT 64) RETURNS TABLE(lo bigint, hi bigint)
    LANGUAGE c IMMUTABLE STRICT ROWS 64 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_hilbert_ranges';

CREATE OR REPLACE FUNCTION @extschema@.laplace_hilbert_ball_ranges_flat(@extschema:postgis@.geometry, double precision, integer) RETURNS bigint[]
    LANGUAGE c IMMUTABLE STRICT PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_hilbert_ball_ranges_flat';

CREATE OR REPLACE FUNCTION @extschema@.laplace_hilbert_ball_ranges(center @extschema:postgis@.geometry, radius double precision, budget integer DEFAULT 64) RETURNS TABLE(lo bigint, hi bigint)
    LANGUAGE c IMMUTABLE STRICT ROWS 64 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_hilbert_ball_ranges';

-- Staging, pending-list maintenance, series accumulation, merge, diagnostics, and recoordinate.
CREATE OR REPLACE FUNCTION @extschema@.laplace_stage_own(load_token bigint, objects regclass[]) RETURNS void
    LANGUAGE c VOLATILE
    AS 'MODULE_PATHNAME', 'laplace_stage_own';

CREATE OR REPLACE FUNCTION @extschema@.laplace_stage_retire() RETURNS TABLE(load_token bigint, relations bigint, allocated_bytes bigint)
    LANGUAGE c VOLATILE
    AS 'MODULE_PATHNAME', 'laplace_stage_retire';

CREATE OR REPLACE FUNCTION @extschema@.laplace_accumulate_series(pending regclass, delta regclass) RETURNS bigint
    LANGUAGE c VOLATILE
    AS 'MODULE_PATHNAME', 'laplace_accumulate_series';

CREATE OR REPLACE FUNCTION @extschema@.laplace_apply_series(pending regclass, delta regclass) RETURNS bigint
    LANGUAGE c VOLATILE
    AS 'MODULE_PATHNAME', 'laplace_apply_series';

CREATE OR REPLACE FUNCTION @extschema@.laplace_attest_series(pending regclass, changed @extschema@.blake3[] DEFAULT NULL::@extschema@.blake3[]) RETURNS bigint
    LANGUAGE c VOLATILE
    AS 'MODULE_PATHNAME', 'laplace_attest_series';

CREATE OR REPLACE FUNCTION @extschema@.laplace_attest_stage(pending regclass, changed regclass) RETURNS bigint
    LANGUAGE c VOLATILE
    AS 'MODULE_PATHNAME', 'laplace_attest_stage';

CREATE OR REPLACE FUNCTION @extschema@.laplace_clean_pending_list(index_id regclass) RETURNS bigint
    LANGUAGE c VOLATILE STRICT
    AS 'MODULE_PATHNAME', 'laplace_clean_pending_list';

CREATE OR REPLACE FUNCTION @extschema@.laplace_pending_gin_indexes(partitions oid[], min_pages integer DEFAULT 0,
    OUT indexrelid oid, OUT pending_pages bigint) RETURNS SETOF record
    LANGUAGE c STABLE STRICT ROWS 16 PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_pending_gin_indexes';

CREATE OR REPLACE FUNCTION @extschema@.laplace_publish_batch(entities bytea, paths bytea, witnesses bytea, observations bytea,
    OUT entity_rows bigint, OUT physicality_rows bigint, OUT updated_rows bigint,
    OUT admitted bigint, OUT consensus_rows bigint) RETURNS record
    LANGUAGE c VOLATILE STRICT PARALLEL UNSAFE
    AS 'MODULE_PATHNAME', 'laplace_publish_batch';

CREATE OR REPLACE FUNCTION @extschema@.laplace_publication_epoch() RETURNS bigint
    LANGUAGE c STABLE PARALLEL SAFE AS 'MODULE_PATHNAME', 'laplace_publication_epoch';

CREATE OR REPLACE FUNCTION @extschema@.laplace_read_generation() RETURNS @extschema@.blake3
    LANGUAGE c STABLE PARALLEL SAFE AS 'MODULE_PATHNAME', 'laplace_read_generation';

CREATE OR REPLACE FUNCTION @extschema@.laplace_publish_batch(entities bytea, paths bytea, witnesses bytea, observations bytea, observed_epoch bigint,
    OUT entity_rows bigint, OUT physicality_rows bigint, OUT updated_rows bigint,
    OUT admitted bigint, OUT consensus_rows bigint) RETURNS record
    LANGUAGE c VOLATILE STRICT PARALLEL UNSAFE
    AS 'MODULE_PATHNAME', 'laplace_publish_batch';

CREATE OR REPLACE FUNCTION @extschema@.laplace_merge_stage(entities regclass, paths regclass, defer_index boolean,
    OUT entity_rows bigint, OUT physicality_rows bigint, OUT updated_rows bigint, OUT pending_partitions oid[]) RETURNS record
    LANGUAGE c VOLATILE
    AS 'MODULE_PATHNAME', 'laplace_merge_stage';

CREATE OR REPLACE FUNCTION @extschema@.laplace_merge_stage(entities regclass, paths regclass,
    OUT entity_rows bigint, OUT physicality_rows bigint, OUT updated_rows bigint) RETURNS record
    LANGUAGE sql BEGIN ATOMIC
      SELECT m.entity_rows, m.physicality_rows, m.updated_rows
      FROM @extschema@.laplace_merge_stage(entities, paths, false) m;
    END;

CREATE OR REPLACE FUNCTION @extschema@.laplace_merge_diagnostics(entities regclass, paths regclass,
    OUT reason text, OUT id @extschema@.blake3, OUT detail text, OUT recorded_ewkb bytea) RETURNS SETOF record
    LANGUAGE c STABLE STRICT ROWS 8 PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_merge_diagnostics';

CREATE OR REPLACE FUNCTION @extschema@.laplace_recoordinate(apply boolean DEFAULT false,
    OUT entity_rows bigint, OUT physicality_rows bigint) RETURNS record
    LANGUAGE c VOLATILE
    AS 'MODULE_PATHNAME', 'laplace_recoordinate';

CREATE OR REPLACE FUNCTION @extschema@.laplace_witness_trust(ids @extschema@.blake3[] DEFAULT NULL,
    OUT witness @extschema@.blake3, OUT lineage @extschema@.blake3, OUT trust double precision) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 64 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_witness_trust';

CREATE OR REPLACE FUNCTION @extschema@.laplace_register_witnesses(witnesses regclass) RETURNS bigint
    LANGUAGE c VOLATILE STRICT
    AS 'MODULE_PATHNAME', 'laplace_register_witnesses';

CREATE OR REPLACE FUNCTION @extschema@.laplace_measure_witness(witness @extschema@.blake3) RETURNS bigint
    LANGUAGE c VOLATILE STRICT
    AS 'MODULE_PATHNAME', 'laplace_measure_witness';

CREATE OR REPLACE FUNCTION @extschema@.laplace_measurement_batches(roots @extschema@.blake3[],
    OUT witnesses @extschema@.blake3[], OUT stored_rows bigint) RETURNS SETOF record
    LANGUAGE c STABLE PARALLEL RESTRICTED
    AS 'MODULE_PATHNAME', 'laplace_measurement_batches';

CREATE OR REPLACE FUNCTION @extschema@.laplace_measure_witness_batch(roots @extschema@.blake3[]) RETURNS bigint
    LANGUAGE c VOLATILE STRICT PARALLEL UNSAFE
    AS 'MODULE_PATHNAME', 'laplace_measure_witness_batch';

-- Audit, status, highway, and maintenance endpoints.
CREATE OR REPLACE FUNCTION @extschema@.laplace_audit_admitted(probe text DEFAULT 'mississippi') RETURNS jsonb
    LANGUAGE c STABLE PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_audit_admitted';

CREATE OR REPLACE FUNCTION @extschema@.laplace_estate_summary(exact boolean DEFAULT false) RETURNS jsonb
    LANGUAGE c STABLE PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_estate_summary';

CREATE OR REPLACE FUNCTION @extschema@.laplace_highway_audit(
    OUT list text, OUT cached bigint, OUT attested bigint,
    OUT direct_2w bigint, OUT direct_3w bigint, OUT direct_4w bigint,
    OUT xwalk_2w bigint, OUT xwalk_3w bigint, OUT xwalk_4w bigint, OUT invalid_lineage bigint) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 8 PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_highway_audit';

CREATE OR REPLACE FUNCTION @extschema@.laplace_path_endpoints(ids @extschema@.blake3[],
    OUT i bigint, OUT entity @extschema@.blake3, OUT start_id @extschema@.blake3, OUT end_id @extschema@.blake3, OUT length bigint) RETURNS SETOF record
    LANGUAGE c STABLE STRICT ROWS 64 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_path_endpoints';

CREATE OR REPLACE FUNCTION @extschema@.laplace_forward_suffix(ids @extschema@.blake3[], fan bigint,
    OUT i integer, OUT j integer, OUT paths bigint, OUT runs bigint, OUT next @extschema@.blake3, OUT times bigint) RETURNS SETOF record
    LANGUAGE c STABLE STRICT ROWS 64 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_forward_suffix';

-- A role vote is an aggregate. A finite fan is an assertion that each
-- requested holder class fits, with error 54000 on overflow. NULL reads all.
CREATE OR REPLACE FUNCTION @extschema@.laplace_roles_of(left_ids @extschema@.blake3[], right_ids @extschema@.blake3[], fan bigint DEFAULT NULL,
    OUT ordinal bigint, OUT entity @extschema@.blake3, OUT path @extschema:postgis@.geometry) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 64 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_roles_of';

CREATE OR REPLACE FUNCTION @extschema@.laplace_roles_of(left_ids @extschema@.blake3[], right_ids @extschema@.blake3[], fan bigint, kinds smallint,
    OUT ordinal bigint, OUT entity @extschema@.blake3, OUT path @extschema:postgis@.geometry) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 64 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_roles_of';

CREATE OR REPLACE FUNCTION @extschema@.laplace_fills_closure(seeds @extschema@.blake3[], seed_times bigint[] DEFAULT NULL, max_levels integer DEFAULT 64,
    OUT entity @extschema@.blake3, OUT times bigint, OUT tier smallint, OUT level integer) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 256 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_fills_closure';

CREATE OR REPLACE FUNCTION @extschema@.laplace_holder_counts(ids @extschema@.blake3[], floor smallint DEFAULT -1, kinds smallint DEFAULT 3, bits smallint[] DEFAULT NULL, endpoint smallint DEFAULT 0,
    OUT ordinal bigint, OUT id @extschema@.blake3, OUT claims bigint, OUT observations bigint) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 64 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_holder_counts';

CREATE OR REPLACE FUNCTION @extschema@.laplace_holders_with_standings(parts @extschema@.blake3[], required @extschema@.blake3[] DEFAULT '{}', per_part boolean DEFAULT false,
    floor smallint DEFAULT -1, cap bigint DEFAULT -1, kinds smallint DEFAULT 3, bits smallint[] DEFAULT NULL, endpoint smallint DEFAULT 0,
    OUT ordinal bigint, OUT entity @extschema@.blake3, OUT path @extschema:postgis@.geometry, OUT tier smallint, OUT mask @extschema@.mask256, OUT kind smallint, OUT hub boolean,
    OUT rating double precision, OUT deviation double precision, OUT volatility double precision, OUT matches bigint) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 64 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_holders_with_standings';

CREATE OR REPLACE FUNCTION @extschema@.laplace_held_closure(ids @extschema@.blake3[], mode smallint DEFAULT 0, cap bigint DEFAULT -1, max_levels integer DEFAULT NULL, max_nodes integer DEFAULT NULL,
    OUT node_idx integer, OUT entity @extschema@.blake3, OUT tier smallint, OUT keys_mask bigint, OUT is_file boolean, OUT is_metadata boolean, OUT is_hub boolean, OUT expanded boolean, OUT level integer,
    OUT child_idxs integer[], OUT child_saids smallint[], OUT child_runs integer[], OUT child_ordinals integer[], OUT cut boolean, OUT levels integer) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 256 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_held_closure';
COMMENT ON FUNCTION @extschema@.laplace_held_closure(@extschema@.blake3[],smallint,bigint,integer,integer)
    IS 'One keys_mask bit per input position. Batch more than 64 positions and combine by entity. By default traverse to exhaustion. A true cut means unexpanded levels, excluded nodes or holder overflow. A cut cannot establish absence.';

CREATE OR REPLACE FUNCTION @extschema@.laplace_entity_coords(ids @extschema@.blake3[],
    OUT ordinal bigint, OUT id @extschema@.blake3, OUT tier smallint, OUT x double precision, OUT y double precision, OUT z double precision, OUT m double precision, OUT hilbert bigint) RETURNS SETOF record
    LANGUAGE c STABLE STRICT ROWS 64 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_entity_coords';

CREATE OR REPLACE FUNCTION @extschema@.laplace_entity_points(ids @extschema@.blake3[],
    OUT ordinal bigint, OUT id @extschema@.blake3, OUT x double precision, OUT y double precision, OUT z double precision, OUT m double precision) RETURNS SETOF record
    LANGUAGE c STABLE STRICT ROWS 64 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_entity_points';

CREATE OR REPLACE FUNCTION @extschema@.laplace_present_trunks(ids @extschema@.blake3[],
    OUT ordinal bigint, OUT id @extschema@.blake3) RETURNS SETOF record
    LANGUAGE c STABLE STRICT ROWS 64 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_present_trunks';

CREATE OR REPLACE FUNCTION @extschema@.laplace_library_page(after_id @extschema@.blake3 DEFAULT NULL, page_limit integer DEFAULT 64,
    OUT entity @extschema@.blake3, OUT tier smallint, OUT path @extschema:postgis@.geometry, OUT mask @extschema@.mask256) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 64 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_library_page';

CREATE OR REPLACE FUNCTION @extschema@.laplace_knn4d(query @extschema:postgis@.geometry, k integer DEFAULT 16, angular boolean DEFAULT false, min_tier smallint DEFAULT 0, max_tier smallint DEFAULT NULL, exclude_id @extschema@.blake3 DEFAULT NULL,
    OUT ordinal bigint, OUT id @extschema@.blake3, OUT tier smallint, OUT coord @extschema:postgis@.geometry, OUT distance double precision) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 16 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_knn4d';

CREATE OR REPLACE FUNCTION @extschema@.laplace_witnesses_named(
    OUT witness @extschema@.blake3, OUT trust double precision, OUT lineage @extschema@.blake3, OUT record_id @extschema@.blake3,
    OUT name text, OUT parts bigint, OUT readings bigint) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 64 PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_witnesses_named';

CREATE OR REPLACE FUNCTION @extschema@.laplace_witness_inventory(p_source text DEFAULT NULL,
    OUT witness @extschema@.blake3, OUT trust double precision, OUT lineage @extschema@.blake3, OUT record_id @extschema@.blake3,
    OUT parent_witness @extschema@.blake3, OUT name text, OUT content_parts bigint, OUT readings bigint, OUT testimony_approx bigint) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 64 PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_witness_inventory';

CREATE OR REPLACE FUNCTION @extschema@.laplace_code_symbols(files @extschema@.blake3[], include_text boolean DEFAULT true,
    OUT file @extschema@.blake3, OUT file_path text, OUT source_text text, OUT decl_ord integer, OUT decl_kind text, OUT decl_name text, OUT decl_source text) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 64 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_code_symbols';

CREATE OR REPLACE FUNCTION @extschema@.laplace_sweep_orphans(ids @extschema@.blake3[] DEFAULT NULL) RETURNS bigint
    LANGUAGE c VOLATILE
    AS 'MODULE_PATHNAME', 'laplace_sweep_orphans';

CREATE OR REPLACE FUNCTION @extschema@.laplace_forget_witnesses(ids @extschema@.blake3[] DEFAULT NULL, records @extschema@.blake3[] DEFAULT NULL, invert boolean DEFAULT false, exclude_trunk @extschema@.blake3 DEFAULT NULL,
    OUT witnesses_removed bigint, OUT entities_removed bigint, OUT standings_recomputed bigint, OUT orphaned_claims bigint) RETURNS record
    LANGUAGE c VOLATILE
    AS 'MODULE_PATHNAME', 'laplace_forget_witnesses';

CREATE OR REPLACE FUNCTION @extschema@.laplace_replay_verify(apply boolean DEFAULT false,
    OUT identical bigint, OUT different bigint, OUT applied boolean) RETURNS record
    LANGUAGE c VOLATILE
    AS 'MODULE_PATHNAME', 'laplace_replay_verify';

CREATE OR REPLACE FUNCTION @extschema@.laplace_stage_flush_claims(pending regclass, delta regclass, changed regclass) RETURNS bigint
    LANGUAGE c VOLATILE
    AS 'MODULE_PATHNAME', 'laplace_stage_flush_claims';

CREATE OR REPLACE FUNCTION @extschema@.laplace_stage_rewrite_witness(pending regclass, witness @extschema@.blake3) RETURNS bigint
    LANGUAGE c VOLATILE
    AS 'MODULE_PATHNAME', 'laplace_stage_rewrite_witness';

CREATE OR REPLACE FUNCTION @extschema@.laplace_stage_restore_pruned(files @extschema@.blake3[], witnesses regclass, delta regclass, single_witness @extschema@.blake3 DEFAULT NULL) RETURNS bigint
    LANGUAGE c VOLATILE
    AS 'MODULE_PATHNAME', 'laplace_stage_restore_pruned';

CREATE OR REPLACE FUNCTION @extschema@.laplace_stage_publish_attestations(pending regclass, affected regclass DEFAULT NULL, witness_ids @extschema@.blake3[] DEFAULT NULL,
    OUT admitted bigint, OUT consensus_rows bigint) RETURNS record
    LANGUAGE c VOLATILE
    AS 'MODULE_PATHNAME', 'laplace_stage_publish_attestations';

CREATE OR REPLACE FUNCTION @extschema@.laplace_stage_publish_attestations(pending regclass, affected regclass, witness_ids @extschema@.blake3[], bucket_mask integer,
    OUT admitted bigint, OUT consensus_rows bigint) RETURNS record
    LANGUAGE c VOLATILE
    AS 'MODULE_PATHNAME', 'laplace_stage_publish_attestations';

CREATE OR REPLACE FUNCTION @extschema@.laplace_stage_publish_attestations(pending regclass, affected regclass, witness_ids @extschema@.blake3[], bucket_mask integer, witness_override @extschema@.blake3,
    OUT admitted bigint, OUT consensus_rows bigint) RETURNS record
    LANGUAGE c VOLATILE
    AS 'MODULE_PATHNAME', 'laplace_stage_publish_attestations';

CREATE OR REPLACE FUNCTION @extschema@.laplace_stage_publish_attestations(pending regclass, affected regclass, witness_ids @extschema@.blake3[], bucket_mask integer, witness_override @extschema@.blake3, sub_mask integer,
    OUT admitted bigint, OUT consensus_rows bigint) RETURNS record
    LANGUAGE c VOLATILE
    AS 'MODULE_PATHNAME', 'laplace_stage_publish_attestations';

CREATE OR REPLACE FUNCTION @extschema@.laplace_stage_publish_attestations(pending regclass, affected regclass, witness_ids @extschema@.blake3[], bucket_mask integer, witness_override @extschema@.blake3, claim_from @extschema@.blake3, claim_until @extschema@.blake3,
    OUT admitted bigint, OUT consensus_rows bigint, OUT staged_rows bigint) RETURNS record
    LANGUAGE c VOLATILE
    AS 'MODULE_PATHNAME', 'laplace_stage_publish_attestations';

CREATE OR REPLACE FUNCTION @extschema@.laplace_rivalry_slots(ids @extschema@.blake3[],
    OUT claim @extschema@.blake3, OUT slot_key bytea, OUT side integer)
    RETURNS SETOF record LANGUAGE c STABLE STRICT PARALLEL SAFE ROWS 256
    AS 'MODULE_PATHNAME', 'laplace_rivalry_slots';

CREATE OR REPLACE FUNCTION @extschema@.laplace_attest_rivalry_stage(pending regclass) RETURNS bigint
    LANGUAGE c VOLATILE
    AS 'MODULE_PATHNAME', 'laplace_attest_rivalry_stage';

CREATE OR REPLACE FUNCTION @extschema@.laplace_present_ids_tier(ids @extschema@.blake3[], target_tier smallint,
    OUT id @extschema@.blake3, OUT ordinal bigint) RETURNS SETOF record
    LANGUAGE c STABLE STRICT SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_present_ids_tier';

CREATE OR REPLACE FUNCTION @extschema@.laplace_present_mask(ids @extschema@.blake3[]) RETURNS boolean[]
    LANGUAGE c STABLE STRICT PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_present_mask';

CREATE OR REPLACE FUNCTION @extschema@.laplace_known_files(ids @extschema@.blake3[],
    OUT ordinal bigint, OUT id @extschema@.blake3) RETURNS SETOF record
    LANGUAGE c STABLE STRICT ROWS 64 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_known_files';

CREATE OR REPLACE FUNCTION @extschema@.laplace_attestation_games(ids @extschema@.blake3[],
    OUT ordinal bigint, OUT games bigint) RETURNS SETOF record
    LANGUAGE c STABLE STRICT ROWS 64 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_attestation_games';

CREATE OR REPLACE FUNCTION @extschema@.laplace_standing_counts(ids @extschema@.blake3[],
    OUT matched bigint, OUT orphaned bigint) RETURNS record
    LANGUAGE c STABLE STRICT PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_standing_counts';

CREATE OR REPLACE FUNCTION @extschema@.laplace_attestation_count(target_witness @extschema@.blake3 DEFAULT NULL) RETURNS bigint
    LANGUAGE c STABLE PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_attestation_count';

CREATE OR REPLACE FUNCTION @extschema@.laplace_nonempty(
    OUT has_entities boolean, OUT has_standings boolean) RETURNS record
    LANGUAGE c STABLE PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_nonempty';

CREATE OR REPLACE FUNCTION @extschema@.laplace_consensus_stats(
    OUT attestations bigint, OUT consensus bigint, OUT dedup_ratio double precision,
    OUT avg_matches double precision, OUT max_matches bigint,
    OUT multi_match_claims bigint) RETURNS record
    LANGUAGE c STABLE PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_consensus_stats';

CREATE OR REPLACE FUNCTION @extschema@.laplace_highway_ready(
    OUT registry_ready boolean, OUT has_matching_mask boolean) RETURNS record
    LANGUAGE c STABLE PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_highway_ready';

CREATE OR REPLACE FUNCTION @extschema@.laplace_entity_tier_sample(
    OUT tier smallint, OUT estimated bigint) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 16 PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_entity_tier_sample';

CREATE OR REPLACE FUNCTION @extschema@.laplace_entity_tier_count(target_tier smallint) RETURNS bigint
    LANGUAGE c STABLE STRICT PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_entity_tier_count';

CREATE OR REPLACE FUNCTION @extschema@.laplace_replay_export(include_files boolean DEFAULT false,
    OUT claim @extschema@.blake3, OUT trunk @extschema@.blake3,
    OUT games double precision, OUT tokens double precision,
    OUT score double precision, OUT "position" integer) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 10000 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_replay_export';

CREATE OR REPLACE FUNCTION @extschema@.laplace_label_text(id bytea, null_if_hex boolean DEFAULT false) RETURNS text
    LANGUAGE c STABLE PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_label_text';

CREATE OR REPLACE FUNCTION @extschema@.laplace_label_array(ids bytea[], null_if_hex boolean DEFAULT false) RETURNS text[]
    LANGUAGE c STABLE PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_label_array';

CREATE OR REPLACE FUNCTION @extschema@.laplace_preview_labels(ids bytea[], max_chars integer DEFAULT 128) RETURNS text[]
    LANGUAGE c STABLE PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_preview_labels';

CREATE OR REPLACE FUNCTION @extschema@.laplace_is_atom_id(id @extschema@.blake3) RETURNS boolean
    LANGUAGE c IMMUTABLE STRICT PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_is_atom_id';

CREATE OR REPLACE FUNCTION @extschema@.laplace_hilbert_neighbors(anchor @extschema:postgis@.geometry,
    exclude_id @extschema@.blake3 DEFAULT NULL, k integer DEFAULT 16, target_tier smallint DEFAULT 0,
    OUT id @extschema@.blake3, OUT hilbert bigint, OUT anchor_hilbert bigint) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 32 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_hilbert_neighbors';

CREATE OR REPLACE FUNCTION @extschema@.laplace_hilbert_neighbors(anchor @extschema:postgis@.geometry,
    exclude_id @extschema@.blake3, k integer, target_tier smallint,
    required_mask smallint[], forbidden_mask smallint[],
    OUT id @extschema@.blake3, OUT hilbert bigint, OUT anchor_hilbert bigint) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 32 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_hilbert_neighbors';

CREATE OR REPLACE FUNCTION @extschema@.laplace_constellation_sample(buckets integer DEFAULT 64,
    OUT ord integer, OUT id @extschema@.blake3,
    OUT x double precision, OUT y double precision, OUT z double precision, OUT m double precision,
    OUT radius double precision, OUT path_len integer, OUT hilbert bigint) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 64 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_constellation_sample';

-- Witness-allowlist scoped standings and observation/claim read overloads (zero SPI, preserve storage DDL).
-- Resolve exact trajectory membership before counting observations as
-- corroboration. Only an explicit witness set can provide this proof.
CREATE OR REPLACE FUNCTION @extschema@.laplace_testified_entities(ids @extschema@.blake3[],
    witnesses @extschema@.blake3[], OUT ordinal bigint, OUT entity @extschema@.blake3)
    RETURNS SETOF record LANGUAGE c STABLE STRICT ROWS 64
    SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_testified_entities';

CREATE OR REPLACE FUNCTION @extschema@.laplace_standings_scoped(ids @extschema@.blake3[],
    witnesses @extschema@.blake3[] DEFAULT NULL,
    OUT ordinal bigint, OUT claim @extschema@.blake3,
    OUT rating double precision, OUT deviation double precision, OUT volatility double precision,
    OUT matches bigint) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 64 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_standings_scoped';

CREATE OR REPLACE FUNCTION @extschema@.laplace_holders_with_standings(parts @extschema@.blake3[],
    required @extschema@.blake3[], per_part boolean, floor smallint, cap bigint, kinds smallint,
    bits smallint[], endpoint smallint, witnesses @extschema@.blake3[],
    OUT ordinal bigint, OUT entity @extschema@.blake3, OUT path @extschema:postgis@.geometry,
    OUT tier smallint, OUT mask @extschema@.mask256, OUT kind smallint, OUT hub boolean,
    OUT rating double precision, OUT deviation double precision, OUT volatility double precision,
    OUT matches bigint) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 64 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_holders_with_standings';

-- Bounded per-part prefetch with the full physical form predicate.
CREATE OR REPLACE FUNCTION @extschema@.laplace_holders_with_standings(parts @extschema@.blake3[],
    required @extschema@.blake3[], per_part boolean, floor smallint, cap bigint, kinds smallint,
    bits smallint[], endpoint smallint, witnesses @extschema@.blake3[], ceiling smallint, forbid_bits smallint[],
    OUT ordinal bigint, OUT entity @extschema@.blake3, OUT path @extschema:postgis@.geometry,
    OUT tier smallint, OUT mask @extschema@.mask256, OUT kind smallint, OUT hub boolean,
    OUT rating double precision, OUT deviation double precision, OUT volatility double precision,
    OUT matches bigint) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 64 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_holders_with_standings';

-- Project each qualifying trajectory once, independent of duplicate
-- requested parts, repeated vertices and the number of matching pairs.
CREATE OR REPLACE FUNCTION @extschema@.laplace_holders_with_standings(parts @extschema@.blake3[],
    required @extschema@.blake3[], per_part boolean, floor smallint, cap bigint, kinds smallint,
    bits smallint[], endpoint smallint, witnesses @extschema@.blake3[], min_distinct integer,
    OUT ordinal bigint, OUT entity @extschema@.blake3, OUT path @extschema:postgis@.geometry,
    OUT tier smallint, OUT mask @extschema@.mask256, OUT kind smallint, OUT hub boolean,
    OUT rating double precision, OUT deviation double precision, OUT volatility double precision,
    OUT matches bigint) RETURNS SETOF record
    LANGUAGE c STABLE SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_holders_with_standings';

CREATE OR REPLACE FUNCTION @extschema@.laplace_forward_holders(parts @extschema@.blake3[],
    obs_fan bigint, witnesses @extschema@.blake3[] DEFAULT NULL,
    OUT ordinal bigint, OUT entity @extschema@.blake3, OUT path @extschema:postgis@.geometry,
    OUT tier smallint, OUT mask @extschema@.mask256, OUT kind smallint, OUT hub boolean,
    OUT rating double precision, OUT deviation double precision, OUT volatility double precision,
    OUT matches bigint) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 64 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_forward_holders';

CREATE OR REPLACE FUNCTION @extschema@.laplace_forward_holders(parts @extschema@.blake3[],
    obs_fan bigint, witnesses @extschema@.blake3[],
    min_tier smallint, max_tier smallint, required_mask smallint[], forbidden_mask smallint[], kinds smallint,
    OUT ordinal bigint, OUT entity @extschema@.blake3, OUT path @extschema:postgis@.geometry,
    OUT tier smallint, OUT mask @extschema@.mask256, OUT kind smallint, OUT hub boolean,
    OUT rating double precision, OUT deviation double precision, OUT volatility double precision,
    OUT matches bigint) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 64 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_forward_holders';

-- One coupling contract. Set k explicitly and pass NULL for unrestricted
-- witness, target, tier and mask filters. Raw containment returns every
-- scoped holder. Shape nominations retain layout in the curve, while
-- layout alone does not nominate content. GiST and GIN supply candidates
-- for distance ranking, without proving global curve optimality.

CREATE OR REPLACE FUNCTION @extschema@.laplace_couple(occ @extschema@.blake3[], fan bigint,
    refuse @extschema@.blake3[], shape smallint, shape_n double precision, keep integer,
    witnesses @extschema@.blake3[], k double precision, exclude_target @extschema@.blake3,
    min_tier smallint, max_tier smallint,
    required_mask smallint[], forbidden_mask smallint[],
    OUT entity @extschema@.blake3, OUT occ integer, OUT route smallint,
    OUT rating double precision, OUT deviation double precision, OUT volatility double precision,
    OUT via @extschema@.blake3, OUT rel @extschema@.blake3, OUT tier smallint,
    OUT distance double precision, OUT vertices @extschema@.blake3[]) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 4096 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_couple';

-- Project the same ranked strands onto distinct endpoints per occurrence.
-- No containment or shape output is requested by this reader.
CREATE OR REPLACE FUNCTION @extschema@.laplace_strand_peers(occ @extschema@.blake3[], fan bigint,
    refuse @extschema@.blake3[], witnesses @extschema@.blake3[], k double precision,
    exclude_target @extschema@.blake3, min_tier smallint, max_tier smallint,
    required_mask smallint[], forbidden_mask smallint[],
    OUT entity @extschema@.blake3, OUT occ integer, OUT confidence double precision,
    OUT claim @extschema@.blake3) RETURNS SETOF record
    LANGUAGE c STABLE SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_strand_peers';

CREATE OR REPLACE FUNCTION @extschema@.laplace_forward(ids @extschema@.blake3[], fan bigint,
    witnesses @extschema@.blake3[],
    OUT i integer, OUT j integer, OUT paths bigint, OUT runs bigint,
    OUT next @extschema@.blake3, OUT times bigint) RETURNS SETOF record
    LANGUAGE c STABLE SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_forward';

CREATE OR REPLACE FUNCTION @extschema@.laplace_forward_suffix(ids @extschema@.blake3[], fan bigint,
    witnesses @extschema@.blake3[],
    OUT i integer, OUT j integer, OUT paths bigint, OUT runs bigint,
    OUT next @extschema@.blake3, OUT times bigint) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 64 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_forward_suffix';

CREATE OR REPLACE FUNCTION @extschema@.laplace_forward_batch(
    ids @extschema@.blake3[], fan bigint, witnesses @extschema@.blake3[],
    OUT ordinal integer, OUT separator @extschema@.blake3,
    OUT next @extschema@.blake3, OUT times bigint)
    RETURNS SETOF record LANGUAGE c STABLE PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_forward_batch';

-- A closed alphabet asks only for non-reflexive transitions to its members.
CREATE OR REPLACE FUNCTION @extschema@.laplace_forward_batch(
    ids @extschema@.blake3[], fan bigint, witnesses @extschema@.blake3[], targets @extschema@.blake3[],
    OUT ordinal integer, OUT separator @extschema@.blake3,
    OUT next @extschema@.blake3, OUT times bigint)
    RETURNS SETOF record LANGUAGE c STABLE PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_forward_batch';

CREATE OR REPLACE FUNCTION @extschema@.laplace_forward_suffix_sources(ids @extschema@.blake3[], fan bigint,
    witnesses @extschema@.blake3[] DEFAULT NULL,
    OUT i integer, OUT j integer, OUT paths bigint, OUT runs bigint,
    OUT next @extschema@.blake3, OUT times bigint, OUT trajectory @extschema@.blake3) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 64 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_forward_suffix_sources';

-- Ordered observations with at least one successor. The pivot is a
-- one-based access hint within the original, unmodified occurrence array.
CREATE OR REPLACE FUNCTION @extschema@.laplace_ordered_holders(
    ids @extschema@.blake3[], pivot integer, floor_tier smallint, witnesses @extschema@.blake3[],
    OUT path @extschema:postgis@.geometry, OUT tier smallint, OUT entity @extschema@.blake3)
    RETURNS SETOF record
    LANGUAGE c STABLE ROWS 64 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_ordered_holders';

CREATE OR REPLACE FUNCTION @extschema@.laplace_salience(occ @extschema@.blake3[],
    scope @extschema@.blake3[] DEFAULT NULL,
    OUT ord integer, OUT id @extschema@.blake3, OUT tier smallint,
    OUT df bigint, OUT total bigint,
    OUT info_bits double precision, OUT span_lift double precision,
    OUT loss_contrast double precision, OUT salience double precision) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 64 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_salience';

-- The original nine-column projections remain stable for existing callers.
-- Presence is derived from the same authorized reduction as the contrast.
CREATE OR REPLACE FUNCTION @extschema@.laplace_salience_evidence(
    occ @extschema@.blake3[], scope @extschema@.blake3[],
    exclude_predicates @extschema@.blake3[] DEFAULT '{}', claim_endpoints boolean DEFAULT false,
    sentences integer[] DEFAULT NULL, inline_windows boolean DEFAULT false,
    OUT ord integer, OUT id @extschema@.blake3, OUT tier smallint,
    OUT df bigint, OUT total bigint,
    OUT info_bits double precision, OUT span_lift double precision,
    OUT loss_contrast double precision, OUT salience double precision,
    OUT loss_present boolean) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 64 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_salience';

-- The raw operator also serves OODA and unrestricted evidence inspection.
-- Both entries use the same occurrence, visibility and outcome reduction.
CREATE OR REPLACE FUNCTION @extschema@.laplace_prompt_salience(occ @extschema@.blake3[],
    scope @extschema@.blake3[], exclude_predicates @extschema@.blake3[],
    OUT ord integer, OUT id @extschema@.blake3, OUT tier smallint,
    OUT df bigint, OUT total bigint,
    OUT info_bits double precision, OUT span_lift double precision,
    OUT loss_contrast double precision, OUT salience double precision) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 64 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_salience';

-- Only the loss recipients change. Frequency and adjacent-position
-- statistics still use the complete trajectory. The original operator
-- remains the unrestricted view for raw evidence inspection.
CREATE OR REPLACE FUNCTION @extschema@.laplace_prompt_salience(occ @extschema@.blake3[],
    scope @extschema@.blake3[], exclude_predicates @extschema@.blake3[], claim_endpoints boolean,
    OUT ord integer, OUT id @extschema@.blake3, OUT tier smallint,
    OUT df bigint, OUT total bigint,
    OUT info_bits double precision, OUT span_lift double precision,
    OUT loss_contrast double precision, OUT salience double precision) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 64 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_salience';

-- Sentence ordinals opt into loss on exact adjacent prompt windows. Unbound
-- occurrences retain individual evidence. Raw and endpoint views above
-- remain available independently of this firmware policy.
CREATE OR REPLACE FUNCTION @extschema@.laplace_prompt_salience(occ @extschema@.blake3[],
    scope @extschema@.blake3[], exclude_predicates @extschema@.blake3[], claim_endpoints boolean,
    sentences integer[],
    OUT ord integer, OUT id @extschema@.blake3, OUT tier smallint,
    OUT df bigint, OUT total bigint,
    OUT info_bits double precision, OUT span_lift double precision,
    OUT loss_contrast double precision, OUT salience double precision) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 64 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_salience';

CREATE OR REPLACE FUNCTION @extschema@.laplace_prompt_salience(occ @extschema@.blake3[],
    scope @extschema@.blake3[], exclude_predicates @extschema@.blake3[], claim_endpoints boolean,
    sentences integer[], inline_windows boolean,
    OUT ord integer, OUT id @extschema@.blake3, OUT tier smallint,
    OUT df bigint, OUT total bigint,
    OUT info_bits double precision, OUT span_lift double precision,
    OUT loss_contrast double precision, OUT salience double precision) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 64 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_salience';

CREATE OR REPLACE FUNCTION @extschema@.laplace_posting_stats(occ @extschema@.blake3[],
    with_masks boolean, with_counts boolean, OUT ord integer, OUT mask bigint,
    OUT df bigint, OUT total bigint, OUT info_bits double precision) RETURNS SETOF record
    LANGUAGE c STABLE STRICT ROWS 64 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_posting_stats';
COMMENT ON FUNCTION @extschema@.laplace_posting_stats(@extschema@.blake3[], boolean, boolean)
    IS 'One row per input occurrence. Unrequested fields and absent entity masks are NULL. Counts and information use the same population as laplace_salience_df.';
CREATE OR REPLACE FUNCTION @extschema@.laplace_salience_df(occ @extschema@.blake3[],
    OUT ord integer, OUT id @extschema@.blake3, OUT tier smallint,
    OUT df bigint, OUT total bigint,
    OUT info_bits double precision, OUT span_lift double precision,
    OUT loss_contrast double precision, OUT salience double precision) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 64 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_salience_df';

COMMENT ON FUNCTION @extschema@.laplace_salience(@extschema@.blake3[],@extschema@.blake3[])
    IS 'Visible trajectory membership df and pair intersections across physicality partitions. Scope applies to outcome evidence. Total is a population estimate used for normalization and can change with planner statistics.';
COMMENT ON FUNCTION @extschema@.laplace_salience_df(@extschema@.blake3[])
    IS 'Visible trajectory membership df per input, including duplicate positions. Total is the same estimated population used by laplace_salience. No span or outcome calculation.';

-- NULL keep traverses all eligible bindings within the requested rounds.
-- A positive keep explicitly requests a bounded field, not an exhaustive one.
-- The two-round field consists of root evidence and its immediate continuations.
CREATE OR REPLACE FUNCTION @extschema@.laplace_response_field(
    seeds bytea[],
    keep integer DEFAULT NULL,
    max_rounds integer DEFAULT 2,
    nearest integer DEFAULT 0,
    max_text integer DEFAULT 0,
    OUT round integer,
    OUT occ integer,
    OUT source bytea,
    OUT source_label text,
    OUT target bytea,
    OUT target_label text,
    OUT route smallint,
    OUT claim bytea,
    OUT relation bytea,
    OUT relation_label text,
    OUT rating double precision,
    OUT deviation double precision,
    OUT volatility double precision,
    OUT matches bigint,
    OUT witnesses bigint,
    OUT tier smallint,
    OUT distance double precision,
    OUT outbound boolean,
    OUT origins integer[],
    OUT targets integer[],
    OUT binding_claims bytea[]) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 256 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_response_field';

CREATE OR REPLACE FUNCTION @extschema@.laplace_response_field(
    seeds bytea[],
    keep integer,
    max_rounds integer,
    nearest integer,
    max_text integer,
    preferred_lang text,
    OUT round integer,
    OUT occ integer,
    OUT source bytea,
    OUT source_label text,
    OUT target bytea,
    OUT target_label text,
    OUT route smallint,
    OUT claim bytea,
    OUT relation bytea,
    OUT relation_label text,
    OUT rating double precision,
    OUT deviation double precision,
    OUT volatility double precision,
    OUT matches bigint,
    OUT witnesses bigint,
    OUT tier smallint,
    OUT distance double precision,
    OUT outbound boolean,
    OUT origins integer[],
    OUT targets integer[],
    OUT binding_claims bytea[]) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 256 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_response_field';

CREATE OR REPLACE FUNCTION @extschema@.laplace_leaderboard(
    predicates @extschema@.blake3[], required_bits @extschema@.mask256, target_tier smallint,
    min_matches bigint, lim integer, off integer, sort_by_matches boolean,
    OUT claim_id @extschema@.blake3, OUT predicate_id @extschema@.blake3,
    OUT subject_id @extschema@.blake3, OUT object_id @extschema@.blake3,
    OUT rating double precision, OUT deviation double precision, OUT volatility double precision,
    OUT matches bigint, OUT confidence double precision, OUT tier smallint, OUT mask @extschema@.mask256)
    RETURNS SETOF record LANGUAGE c STABLE ROWS 50 PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_leader_handles';

CREATE OR REPLACE FUNCTION @extschema@.laplace_leaderboard(
    bands integer[] DEFAULT NULL,
    lim integer DEFAULT 50,
    off integer DEFAULT 0,
    min_matches bigint DEFAULT 1,
    max_text integer DEFAULT 160,
    OUT id bytea,
    OUT tier smallint,
    OUT mask @extschema@.mask256,
    OUT rating double precision,
    OUT deviation double precision,
    OUT matches bigint,
    OUT label text,
    OUT band integer,
    OUT band_name text,
    OUT confidence double precision,
    OUT parts_json text) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 50 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_leaderboard';

CREATE OR REPLACE FUNCTION @extschema@.laplace_leaderboard(
    bands integer[],
    lim integer,
    off integer,
    min_matches bigint,
    max_text integer,
    preferred_lang text,
    OUT id bytea,
    OUT tier smallint,
    OUT mask @extschema@.mask256,
    OUT rating double precision,
    OUT deviation double precision,
    OUT matches bigint,
    OUT label text,
    OUT band integer,
    OUT band_name text,
    OUT confidence double precision,
    OUT parts_json text,
    OUT witnesses bigint) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 50 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_leaderboard';

-- Named and browse readers share one eligibility and ranking pipeline.
-- With no seed the inclusive Hilbert interval nominates candidates directly.
-- With seeds it restricts the exact, variant, constituent and holder stream.
CREATE OR REPLACE FUNCTION @extschema@.laplace_browse_entities(
    tiers smallint[], mask_bits integer[], exact_root @extschema@.blake3,
    lim integer, off integer, cap integer, variants @extschema@.blake3[],
    members @extschema@.blake3[], discover boolean, required @extschema@.mask256,
    hilbert_lo bigint, hilbert_hi bigint,
    OUT id @extschema@.blake3, OUT matched_id @extschema@.blake3, OUT tier smallint,
    OUT entity_mask bigint, OUT path_mask @extschema@.mask256, OUT match_kind smallint,
    OUT rating double precision, OUT deviation double precision, OUT volatility double precision,
    OUT confidence double precision, OUT matches bigint, OUT total_count bigint, OUT truncated boolean)
    RETURNS SETOF record LANGUAGE c STABLE ROWS 50 PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_name_handles';

CREATE OR REPLACE FUNCTION @extschema@.laplace_named_entities(
    tiers smallint[], mask_bits integer[], exact_root @extschema@.blake3,
    lim integer, off integer, cap integer, variants @extschema@.blake3[],
    members @extschema@.blake3[], discover boolean, required @extschema@.mask256,
    hilbert_lo bigint, hilbert_hi bigint,
    OUT id @extschema@.blake3, OUT matched_id @extschema@.blake3, OUT tier smallint,
    OUT entity_mask bigint, OUT path_mask @extschema@.mask256, OUT match_kind smallint,
    OUT rating double precision, OUT deviation double precision, OUT volatility double precision,
    OUT confidence double precision, OUT matches bigint, OUT total_count bigint, OUT truncated boolean)
    RETURNS SETOF record LANGUAGE c STABLE ROWS 50 PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_name_handles';

CREATE OR REPLACE FUNCTION @extschema@.laplace_browse_entities(
    tiers smallint[] DEFAULT NULL,
    mask_bits integer[] DEFAULT NULL,
    prefix text DEFAULT NULL,
    lim integer DEFAULT 50,
    off integer DEFAULT 0,
    max_text integer DEFAULT 160,
    OUT id bytea,
    OUT tier smallint,
    OUT mask @extschema@.mask256,
    OUT rating double precision,
    OUT deviation double precision,
    OUT confidence double precision,
    OUT matches bigint,
    OUT label text,
    OUT match_kind text,
    OUT total_count bigint, OUT entity_mask bigint) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 50 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_browse_entities';

CREATE OR REPLACE FUNCTION @extschema@.laplace_lexical_resolve(
    term bytea,
    relation_names text[],
    lim integer DEFAULT NULL,
    max_text integer DEFAULT 0,
    OUT hop integer,
    OUT subject bytea,
    OUT subject_label text,
    OUT relation bytea,
    OUT relation_label text,
    OUT target bytea,
    OUT target_label text,
    OUT claim bytea,
    OUT via_claim bytea,
    OUT rating double precision,
    OUT deviation double precision,
    OUT confidence double precision,
    OUT matches bigint,
    OUT witnesses bigint) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 20 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_lexical_resolve';

-- Resolve distinct roots together, then replay each occurrence (one-based).
-- NULL requests the full relation-filtered set. An explicit count limits
-- presentation per root only after direct and mediated claims are combined.
CREATE OR REPLACE FUNCTION @extschema@.laplace_lexical_resolve_many(
    terms bytea[],
    relation_names text[],
    lim integer DEFAULT NULL,
    max_text integer DEFAULT 0,
    OUT hop integer,
    OUT subject bytea,
    OUT subject_label text,
    OUT relation bytea,
    OUT relation_label text,
    OUT target bytea,
    OUT target_label text,
    OUT claim bytea,
    OUT via_claim bytea,
    OUT rating double precision,
    OUT deviation double precision,
    OUT confidence double precision,
    OUT matches bigint,
    OUT witnesses bigint,
    OUT ordinal integer) RETURNS SETOF record
    LANGUAGE c STABLE SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_lexical_resolve';

-- Explicit language scope for callers projecting a language-qualified field.
CREATE OR REPLACE FUNCTION @extschema@.laplace_lexical_resolve_many(
    terms bytea[],
    relation_names text[],
    lim integer,
    max_text integer,
    preferred_lang text,
    OUT hop integer,
    OUT subject bytea,
    OUT subject_label text,
    OUT relation bytea,
    OUT relation_label text,
    OUT target bytea,
    OUT target_label text,
    OUT claim bytea,
    OUT via_claim bytea,
    OUT rating double precision,
    OUT deviation double precision,
    OUT confidence double precision,
    OUT matches bigint,
    OUT witnesses bigint,
    OUT ordinal integer) RETURNS SETOF record
    LANGUAGE c STABLE SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_lexical_resolve';

CREATE OR REPLACE FUNCTION @extschema@.laplace_lexical_readings(
    terms bytea[],
    relation_names text[],
    lim integer,
    max_text integer,
    preferred_lang text,
    OUT hop integer,
    OUT subject bytea,
    OUT subject_label text,
    OUT relation bytea,
    OUT relation_label text,
    OUT target bytea,
    OUT target_label text,
    OUT claim bytea,
    OUT via_claim bytea,
    OUT rating double precision,
    OUT deviation double precision,
    OUT confidence double precision,
    OUT matches bigint,
    OUT witnesses bigint,
    OUT ordinal integer,
    OUT subject_upos text[]) RETURNS SETOF record
    LANGUAGE c STABLE SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_lexical_resolve';

CREATE OR REPLACE FUNCTION @extschema@.laplace_taxonomy_tree(
    root bytea,
    up_relations text[],
    down_relations text[],
    max_depth integer DEFAULT 3,
    max_nodes integer DEFAULT 64,
    max_text integer DEFAULT 160,
    OUT direction text,
    OUT depth integer,
    OUT parent bytea,
    OUT child bytea,
    OUT child_label text,
    OUT relation bytea,
    OUT relation_label text,
    OUT claim bytea,
    OUT rating double precision,
    OUT deviation double precision,
    OUT confidence double precision,
    OUT matches bigint) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 64 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_taxonomy_tree';

CREATE OR REPLACE FUNCTION @extschema@.laplace_chess_player(
    name_ids bytea[],
    fide_node bytea DEFAULT NULL,
    lim integer DEFAULT 25,
    off integer DEFAULT 0,
    opp_lim integer DEFAULT 25) RETURNS text
    LANGUAGE c STABLE PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_chess_player';

CREATE OR REPLACE FUNCTION @extschema@.laplace_lexical_senses(
    term bytea,
    def_relations text[],
    lim integer DEFAULT 12,
    OUT sense bytea,
    OUT synset bytea,
    OUT synset_label text,
    OUT confidence double precision,
    OUT witnesses bigint) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 12 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_lexical_senses';

CREATE OR REPLACE FUNCTION @extschema@.laplace_lexical_senses(
    term @extschema@.blake3, predicate @extschema@.blake3,
    def_relations @extschema@.blake3[], lim integer,
    OUT sense @extschema@.blake3, OUT lemma @extschema@.blake3,
    OUT language_id @extschema@.blake3, OUT synset @extschema@.blake3,
    OUT gloss @extschema@.blake3, OUT confidence double precision,
    OUT witnesses bigint, OUT arity bigint) RETURNS SETOF record
    LANGUAGE c STRICT STABLE ROWS 12 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_lexical_senses';

CREATE OR REPLACE FUNCTION @extschema@.laplace_lexical_translations(
    term text,
    lim integer DEFAULT 24,
    OUT translation text,
    OUT language text,
    OUT confidence double precision,
    OUT witnesses bigint) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 24 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_lexical_translations';

-- Completion counts are observed ordered occurrences and distinct supporting
-- paths for each handle. The shortest matching lexical suffix supplies the
-- occurrence, longer matches refine its span. At a container boundary the
-- sibling is returned at its own structural level. Form and claim evidence
-- have separate operators and supply no synthetic occurrence counts.
CREATE OR REPLACE FUNCTION @extschema@.laplace_completions(
    prompt text,
    lim integer DEFAULT 16,
    OUT id bytea,
    OUT label text,
    OUT best_span integer,
    OUT total_times bigint,
    OUT total_paths bigint) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 16 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_completions';

-- breadth is a label batch size. It cannot discard a holder or a successor.
-- steps limits emitted rows, spread selects from aggregated counts, and a
-- positive max_stride explicitly restricts the ordered input suffix.
CREATE OR REPLACE FUNCTION @extschema@.laplace_walk_continuations(
    topic bytea,
    steps integer DEFAULT 8,
    max_stride integer DEFAULT 0,
    spread double precision DEFAULT 0.25,
    breadth integer DEFAULT 32,
    seed bigint DEFAULT NULL,
    OUT reply text,
    OUT times double precision,
    OUT paths bigint) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 16 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_walk_continuations';

CREATE OR REPLACE FUNCTION @extschema@.laplace_search_code(
    terms bytea[],
    path_filter text DEFAULT NULL,
    lim integer DEFAULT NULL,
    off integer DEFAULT 0,
    OUT file bytea,
    OUT file_path text,
    OUT unit bytea,
    OUT unit_tier smallint,
    OUT matched_keys bigint,
    OUT snippet text) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 20 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_search_code';

CREATE OR REPLACE FUNCTION @extschema@.laplace_subtrajectory_frechet4d(
    query @extschema:postgis@.geometry,
    container @extschema:postgis@.geometry,
    OUT distance double precision,
    OUT match_start integer,
    OUT match_end integer) RETURNS record
    LANGUAGE c IMMUTABLE STRICT PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_subtrajectory_frechet4d';

CREATE OR REPLACE FUNCTION @extschema@.laplace_spectral_anchors(
    ids @extschema@.blake3[],
    dims integer DEFAULT 4,
    fan bigint DEFAULT 512,
    OUT ordinal integer,
    OUT id @extschema@.blake3,
    OUT fiedler_gap double precision,
    OUT coords double precision[],
    OUT procrustes_shift double precision) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 64 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_spectral_anchors';

CREATE OR REPLACE FUNCTION @extschema@.laplace_gram_schmidt_novelty(
    vectors double precision[],
    dim integer,
    OUT ordinal integer,
    OUT residual_norm double precision,
    OUT basis double precision[]) RETURNS SETOF record
    LANGUAGE c IMMUTABLE STRICT ROWS 64 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_gram_schmidt_novelty';

CREATE OR REPLACE FUNCTION @extschema@.laplace_leaderboard(
    bands integer[],
    lim integer,
    off integer,
    min_matches bigint,
    max_text integer,
    preferred_lang text,
    target_tier smallint,
    sort_by_matches boolean,
    OUT id bytea,
    OUT tier smallint,
    OUT mask @extschema@.mask256,
    OUT rating double precision,
    OUT deviation double precision,
    OUT matches bigint,
    OUT label text,
    OUT band integer,
    OUT band_name text,
    OUT confidence double precision,
    OUT parts_json text,
    OUT witnesses bigint) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 50 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_leaderboard';

-- A NULL set requests the played roster. A non-NULL set supplies exact
-- token and name handles. Registration links are returned only if unique.
CREATE OR REPLACE FUNCTION @extschema@.laplace_chess_players(
    tiers smallint[], mask_bits integer[], names @extschema@.blake3[],
    lim integer, off integer, cap integer, fide_node @extschema@.blake3,
    required @extschema@.mask256, hilbert_lo bigint, hilbert_hi bigint,
    OUT name_id @extschema@.blake3, OUT games bigint, OUT registered boolean,
    OUT fide_id @extschema@.blake3, OUT digits_id @extschema@.blake3, OUT title_id @extschema@.blake3,
    OUT total_count bigint, OUT truncated boolean)
    RETURNS SETOF record LANGUAGE c STABLE ROWS 25 PARALLEL RESTRICTED
    AS 'MODULE_PATHNAME', 'laplace_chess_player_handles';

CREATE OR REPLACE FUNCTION @extschema@.laplace_chess_players(
    search text DEFAULT '',
    lim integer DEFAULT 25,
    off integer DEFAULT 0) RETURNS text
    LANGUAGE c STABLE PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_chess_players';

CREATE OR REPLACE FUNCTION @extschema@.laplace_chess_continuations(
    parent_pos bytea,
    child_positions bytea[],
    cap integer DEFAULT NULL,
    OUT ordinal integer,
    OUT child_pos bytea,
    OUT games bigint,
    OUT rating double precision,
    OUT deviation double precision,
    OUT confidence double precision) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 32 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_chess_continuations';

CREATE OR REPLACE FUNCTION @extschema@.laplace_chess_continuations(
    parent_pos bytea,
    child_positions bytea[],
    cap integer, excluded_prefixes @extschema@.blake3[], required_prefix @extschema@.blake3,
    OUT ordinal integer,
    OUT child_pos bytea,
    OUT games bigint,
    OUT rating double precision,
    OUT deviation double precision,
    OUT confidence double precision) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 32 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_chess_continuations';
COMMENT ON FUNCTION @extschema@.laplace_chess_continuations(bytea,bytea[],integer)
    IS 'Match-weighted standings over distinct rated game trajectories containing the adjacent position pair. Results retain input ordinals. A mandatory positive cap is a checked per-child bound on contributing trajectories. Overflow raises 54000 and never returns a sample.';

CREATE OR REPLACE FUNCTION @extschema@.laplace_chess_continuation_curves(
    parent_pos bytea, child_positions bytea[], cap integer, curve_fan integer, excluded_prefixes @extschema@.blake3[],
    OUT ordinal integer, OUT child_pos bytea, OUT games bigint, OUT rating double precision,
    OUT deviation double precision, OUT confidence double precision,
    OUT trajectory @extschema@.blake3, OUT path @extschema:postgis@.geometry,
    OUT game_rating double precision, OUT game_deviation double precision,
    OUT game_volatility double precision, OUT game_matches bigint) RETURNS SETOF record
    LANGUAGE c STABLE PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_chess_continuation_curves';

CREATE OR REPLACE FUNCTION @extschema@.laplace_chess_continuation_curves(
    parent_pos bytea, child_positions bytea[], cap integer, curve_fan integer, excluded_prefixes @extschema@.blake3[],
    required_prefix @extschema@.blake3,
    OUT ordinal integer, OUT child_pos bytea, OUT games bigint, OUT rating double precision,
    OUT deviation double precision, OUT confidence double precision,
    OUT trajectory @extschema@.blake3, OUT path @extschema:postgis@.geometry,
    OUT game_rating double precision, OUT game_deviation double precision,
    OUT game_volatility double precision, OUT game_matches bigint) RETURNS SETOF record
    LANGUAGE c STABLE PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_chess_continuation_curves';
COMMENT ON FUNCTION @extschema@.laplace_chess_continuation_curves(bytea,bytea[],integer,integer,@extschema@.blake3[])
    IS 'Per ordinal, repeat the full match-weighted aggregate on each ranked curve, including boundary ties. Exclude specified variant tags before aggregation and ranking. Overflow of the per-child rated trajectory cap raises 54000.';

CREATE OR REPLACE FUNCTION @extschema@.laplace_entity_facets(
    ids bytea[],
    max_text integer DEFAULT 160,
    OUT ordinal bigint,
    OUT id bytea,
    OUT present boolean,
    OUT tier smallint,
    OUT entity_mask bigint,
    OUT path_mask @extschema@.mask256,
    OUT category text,
    OUT highway_list text,
    OUT highway_say text,
    OUT banks_json text,
    OUT label text,
    OUT hilbert bigint,
    OUT x double precision,
    OUT y double precision,
    OUT z double precision,
    OUT m double precision,
    OUT radius double precision,
    OUT path_len integer,
    OUT rating double precision,
    OUT deviation double precision,
    OUT confidence double precision,
    OUT matches bigint,
    OUT witnesses bigint,
    OUT parts_json text) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 64 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_entity_facets';

CREATE OR REPLACE FUNCTION @extschema@.laplace_named_entities(
    member_ids bytea[],
    exact_id bytea,
    variant_ids bytea[] DEFAULT '{}',
    discover boolean DEFAULT true,
    off integer DEFAULT 0,
    lim integer DEFAULT 25,
    cap integer DEFAULT 2048,
    max_text integer DEFAULT 160,
    OUT id bytea,
    OUT label text,
    OUT tier smallint,
    OUT category text,
    OUT matched_id bytea,
    OUT match_kind text,
    OUT rating double precision,
    OUT deviation double precision,
    OUT confidence double precision,
    OUT matches bigint,
    OUT total_count bigint,
    OUT truncated boolean) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 25 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_named_entities';

CREATE OR REPLACE FUNCTION @extschema@.laplace_trajectory_vertices(
    id bytea,
    max_text integer DEFAULT 160,
    OUT ordinal integer,
    OUT child_id bytea,
    OUT child_label text,
    OUT run_length integer,
    OUT flags bigint,
    OUT carrier_x double precision,
    OUT carrier_y double precision,
    OUT carrier_z double precision,
    OUT carrier_m double precision,
    OUT coord_x double precision,
    OUT coord_y double precision,
    OUT coord_z double precision,
    OUT coord_m double precision,
    OUT radius double precision) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 64 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_trajectory_vertices';

CREATE OR REPLACE FUNCTION @extschema@.laplace_entity_record(
    id bytea,
    OUT confirmed bigint,
    OUT contested bigint,
    OUT refuted bigint,
    OUT thin bigint) RETURNS record
    LANGUAGE c STABLE PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_entity_record';

CREATE OR REPLACE FUNCTION @extschema@.laplace_claim_subjects(
    members @extschema@.blake3[], relations @extschema@.blake3[], excluded_objects @extschema@.blake3[],
    lim integer, off integer,
    OUT subject_id @extschema@.blake3, OUT tier smallint, OUT claim_id @extschema@.blake3,
    OUT relation_id @extschema@.blake3, OUT object_id @extschema@.blake3,
    OUT confidence double precision, OUT matches bigint)
    RETURNS SETOF record LANGUAGE c STABLE ROWS 50 PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_claim_subjects';

CREATE OR REPLACE FUNCTION @extschema@.laplace_entity_claims(
    ids bytea[],
    direction smallint DEFAULT 0,
    lim integer DEFAULT 64,
    filter_meta boolean DEFAULT false,
    with_sources boolean DEFAULT false,
    max_text integer DEFAULT 160,
    OUT ordinal bigint,
    OUT claim_id bytea,
    OUT subject_id bytea,
    OUT subject_label text,
    OUT relation_id bytea,
    OUT relation_label text,
    OUT object_id bytea,
    OUT object_label text,
    OUT confidence double precision,
    OUT rating double precision,
    OUT deviation double precision,
    OUT matches bigint,
    OUT witnesses bigint,
    OUT sources_csv text) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 64 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_entity_claims';

-- Both forms share one collector. NULL relations admits every predicate,
-- an empty array admits none. Exclusions are exact object identities.
CREATE OR REPLACE FUNCTION @extschema@.laplace_entity_claims(
    ids bytea[], direction smallint, lim integer, filter_meta boolean,
    with_sources boolean, max_text integer, relations bytea[], excluded_objects bytea[],
    OUT ordinal bigint, OUT claim_id bytea, OUT subject_id bytea, OUT subject_label text,
    OUT relation_id bytea, OUT relation_label text, OUT object_id bytea, OUT object_label text,
    OUT confidence double precision, OUT rating double precision, OUT deviation double precision,
    OUT matches bigint, OUT witnesses bigint, OUT sources_csv text) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 64 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_entity_claims';

CREATE OR REPLACE FUNCTION @extschema@.laplace_claim_testimony_count(ids bytea[])
    RETURNS bigint LANGUAGE c STABLE STRICT PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_claim_testimony_count';

CREATE OR REPLACE FUNCTION @extschema@.laplace_claim_testimony_labeled(
    ids bytea[],
    direction smallint DEFAULT 1,
    lim integer DEFAULT 64,
    by_claim boolean DEFAULT false,
    max_text integer DEFAULT 160,
    OUT ordinal bigint,
    OUT claim_id bytea,
    OUT relation_id bytea,
    OUT relation_label text,
    OUT peer_id bytea,
    OUT peer_label text,
    OUT confidence double precision,
    OUT source_id bytea,
    OUT source_label text,
    OUT outcome smallint,
    OUT games double precision,
    OUT tokens double precision,
    OUT score double precision,
    OUT trust double precision,
    OUT dependence_root bytea,
    OUT position_val integer) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 64 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_claim_testimony_labeled';

CREATE OR REPLACE FUNCTION @extschema@.laplace_highway_divisions(
    list_name text DEFAULT NULL,
    lim integer DEFAULT 50,
    off integer DEFAULT 0,
    max_text integer DEFAULT 160,
    OUT division text,
    OUT description text,
    OUT bank_name text,
    OUT slot_count bigint,
    OUT entity_id bytea,
    OUT entity_label text,
    OUT present boolean,
    OUT claim_count bigint) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 50 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_highway_divisions';

CREATE OR REPLACE FUNCTION @extschema@.laplace_entity_mesh(
    id bytea,
    out_lim integer DEFAULT 32,
    in_lim integer DEFAULT 32,
    max_text integer DEFAULT 160,
    OUT dir text,
    OUT id_raw bytea,
    OUT label text,
    OUT relation text,
    OUT hub_type text,
    OUT confidence double precision,
    OUT witnesses bigint) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 64 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_entity_mesh';

CREATE OR REPLACE FUNCTION @extschema@.laplace_entity_containers(
    id bytea,
    hops integer DEFAULT 2,
    lim integer DEFAULT 32,
    off integer DEFAULT 0,
    max_text integer DEFAULT 160,
    OUT entity_id bytea,
    OUT tier smallint,
    OUT category text,
    OUT hop_count integer,
    OUT label text,
    OUT total_count bigint,
    OUT source_id bytea,
    OUT source_label text) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 32 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_entity_containers';

CREATE OR REPLACE FUNCTION @extschema@.laplace_witness_overlap(
    first_roots @extschema@.blake3[], second_roots @extschema@.blake3[],
    comparison_roots @extschema@.blake3[],
    OUT in_first boolean, OUT in_second boolean, OUT in_comparison boolean,
    OUT compositions bigint, OUT leaves bigint) RETURNS SETOF record
    LANGUAGE c STABLE STRICT ROWS 7 PARALLEL RESTRICTED
    AS 'MODULE_PATHNAME', 'laplace_witness_overlap';

CREATE OR REPLACE FUNCTION @extschema@.laplace_witness_intersections(
    first_roots @extschema@.blake3[], second_roots @extschema@.blake3[],
    comparison_roots @extschema@.blake3[],
    OUT id @extschema@.blake3, OUT in_first boolean, OUT in_second boolean,
    OUT in_comparison boolean, OUT has_path boolean) RETURNS SETOF record
    LANGUAGE c STABLE STRICT PARALLEL RESTRICTED
    AS 'MODULE_PATHNAME', 'laplace_witness_intersections';

CREATE OR REPLACE FUNCTION @extschema@.laplace_graph_walk(
    seed @extschema@.blake3, hops integer, fanout integer, max_nodes integer,
    OUT source_id @extschema@.blake3, OUT target_id @extschema@.blake3,
    OUT source_hop integer, OUT target_hop integer, OUT kind text,
    OUT ordinal bigint, OUT run_length bigint, OUT said integer,
    OUT claim_id @extschema@.blake3, OUT predicate_id @extschema@.blake3,
    OUT rating double precision, OUT deviation double precision,
    OUT volatility double precision, OUT matches bigint, OUT witnesses bigint,
    OUT confidence double precision, OUT complete_weight double precision,
    OUT refuted boolean, OUT truncated boolean) RETURNS SETOF record
    LANGUAGE c STABLE STRICT ROWS 256 PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_graph_walk';

CREATE OR REPLACE FUNCTION @extschema@.laplace_graph_walk(
    seed @extschema@.blake3, hops integer, fanout integer, max_nodes integer,
    families text[], min_tier smallint, max_tier smallint, min_witnesses bigint,
    OUT source_id @extschema@.blake3, OUT target_id @extschema@.blake3,
    OUT source_hop integer, OUT target_hop integer, OUT kind text,
    OUT ordinal bigint, OUT run_length bigint, OUT said integer,
    OUT claim_id @extschema@.blake3, OUT predicate_id @extschema@.blake3,
    OUT rating double precision, OUT deviation double precision,
    OUT volatility double precision, OUT matches bigint, OUT witnesses bigint,
    OUT confidence double precision, OUT complete_weight double precision,
    OUT refuted boolean, OUT truncated boolean) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 256 PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_graph_walk';

CREATE OR REPLACE FUNCTION @extschema@.laplace_entity_web(
    seed @extschema@.blake3, hops integer, fanout integer, max_nodes integer,
    member_relation @extschema@.blake3, trajectory_relation @extschema@.blake3, hop_tax double precision,
    OUT source_id @extschema@.blake3, OUT type_id @extschema@.blake3, OUT object_id @extschema@.blake3,
    OUT hop smallint, OUT confidence double precision, OUT witnesses bigint,
    OUT complete_weight double precision, OUT refuted boolean, OUT claim_id @extschema@.blake3,
    OUT rating double precision, OUT deviation double precision, OUT volatility double precision, OUT matches bigint,
    OUT path @extschema:postgis@.geometry, OUT mask @extschema@.mask256, OUT cost double precision, OUT truncated boolean)
    RETURNS SETOF record LANGUAGE c STABLE STRICT ROWS 128 PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_entity_web';

CREATE OR REPLACE FUNCTION @extschema@.laplace_entity_web(
    seed bytea,
    hops integer DEFAULT 2,
    fanout integer DEFAULT 16,
    max_nodes integer DEFAULT 128,
    OUT source_id bytea,
    OUT type_id bytea,
    OUT object_id bytea,
    OUT hop smallint,
    OUT confidence double precision,
    OUT witnesses bigint,
    OUT complete_weight double precision,
    OUT refuted boolean) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 128 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_entity_web';

CREATE OR REPLACE FUNCTION @extschema@.laplace_induced_edges(
    nodes bytea[],
    fanout integer DEFAULT 32,
    OUT source_id bytea,
    OUT type_id bytea,
    OUT object_id bytea,
    OUT rating double precision,
    OUT deviation double precision,
    OUT volatility double precision,
    OUT confidence double precision,
    OUT witnesses bigint,
    OUT complete_weight double precision,
    OUT refuted boolean) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 128 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_induced_edges';

CREATE OR REPLACE FUNCTION @extschema@.laplace_neighbors4d(
    anchor_id bytea DEFAULT NULL,
    cx double precision DEFAULT NULL,
    cy double precision DEFAULT NULL,
    cz double precision DEFAULT NULL,
    cm double precision DEFAULT NULL,
    traj_coords double precision[] DEFAULT NULL,
    geo_k integer DEFAULT 16,
    frechet_k integer DEFAULT 16,
    frechet_max double precision DEFAULT 1e9,
    max_text integer DEFAULT 160,
    OUT axis text,
    OUT neighbor_id bytea,
    OUT label text,
    OUT tier smallint,
    OUT geodesic double precision,
    OUT frechet double precision,
    OUT x double precision,
    OUT y double precision,
    OUT z double precision,
    OUT m double precision,
    OUT radius double precision) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 32 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_neighbors4d';

CREATE OR REPLACE FUNCTION @extschema@.laplace_compare_curves4d(
    x_id bytea,
    y_id bytea,
    OUT side integer,
    OUT ordinal integer,
    OUT x double precision,
    OUT y double precision,
    OUT z double precision,
    OUT m double precision,
    OUT frechet double precision,
    OUT dtw double precision,
    OUT hausdorff double precision) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 64 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_compare_curves4d';

-- Labeled vertices use the same expanded path as the distance operators.
CREATE OR REPLACE FUNCTION @extschema@.laplace_compare_curves4d(
    x_id bytea, y_id bytea, max_text integer,
    OUT side integer, OUT ordinal integer,
    OUT x double precision, OUT y double precision,
    OUT z double precision, OUT m double precision,
    OUT frechet double precision, OUT dtw double precision, OUT hausdorff double precision,
    OUT child bytea, OUT child_label text) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 64 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_compare_curves4d';

CREATE OR REPLACE FUNCTION @extschema@.laplace_matchup_contrast(
    x_id bytea,
    y_id bytea,
    lim integer DEFAULT 32,
    max_text integer DEFAULT 160,
    OUT holder text,
    OUT relation_label text,
    OUT fact_label text,
    OUT confidence double precision) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 32 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_matchup_contrast';

CREATE OR REPLACE FUNCTION @extschema@.laplace_relation_summary(
    x_id bytea,
    y_id bytea,
    max_text integer DEFAULT 160,
    OUT relation text,
    OUT plane text,
    OUT confidence double precision,
    OUT matches bigint,
    OUT geodesic double precision,
    OUT verdict text) RETURNS record
    LANGUAGE c STABLE PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_relation_summary';

CREATE OR REPLACE FUNCTION @extschema@.laplace_entity_adjacency(
    id bytea,
    lim integer DEFAULT 24,
    max_text integer DEFAULT 160,
    OUT direction text,
    OUT peer_id bytea,
    OUT peer_label text,
    OUT occurrences bigint,
    OUT paths bigint) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 48 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_entity_adjacency';

CREATE OR REPLACE FUNCTION @extschema@.laplace_entity_cooccurrence(
    id bytea,
    lim integer DEFAULT 24,
    max_text integer DEFAULT 160,
    OUT peer_id bytea,
    OUT peer_label text,
    OUT co_paths bigint,
    OUT salience double precision) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 24 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_entity_cooccurrence';

CREATE OR REPLACE FUNCTION @extschema@.laplace_entity_cooccurrence(
    id bytea, lim integer, max_text integer, max_tier smallint, radius integer,
    OUT peer_id bytea, OUT peer_label text, OUT co_paths bigint, OUT salience double precision)
    RETURNS SETOF record
    LANGUAGE c STABLE ROWS 24 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_entity_cooccurrence';

-- This reader always reports the evidence scope. A page with no peers
-- carries a single metadata row with NULL peer fields.
CREATE OR REPLACE FUNCTION @extschema@.laplace_cooccurrence_handles(
    id @extschema@.blake3, lim integer, path_budget integer DEFAULT NULL,
    OUT peer_id @extschema@.blake3, OUT co_paths bigint, OUT salience double precision,
    OUT paths_examined bigint, OUT paths_total bigint, OUT radius_clipped bigint, OUT truncated boolean)
    RETURNS SETOF record
    LANGUAGE c STABLE ROWS 24 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_entity_cooccurrence';

CREATE OR REPLACE FUNCTION @extschema@.laplace_entity_cooccurrence_page(
    id bytea, lim integer, max_text integer, path_budget integer DEFAULT NULL,
    OUT peer_id bytea, OUT peer_label text, OUT co_paths bigint, OUT salience double precision,
    OUT paths_examined bigint, OUT paths_total bigint, OUT radius_clipped bigint, OUT truncated boolean)
    RETURNS SETOF record
    LANGUAGE c STABLE ROWS 24 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_entity_cooccurrence';

CREATE OR REPLACE FUNCTION @extschema@.laplace_relation_bands(
    OUT band integer,
    OUT name text,
    OUT rank integer,
    OUT relation_types bigint,
    OUT consensus_rows bigint) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 5 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_relation_bands';

CREATE OR REPLACE FUNCTION @extschema@.laplace_converse_intent(
    shape text,
    topic bytea DEFAULT NULL,
    topic2 bytea DEFAULT NULL,
    rel_type text DEFAULT NULL,
    bands integer[] DEFAULT NULL,
    lang text DEFAULT NULL,
    context_ids bytea[] DEFAULT NULL,
    depth integer DEFAULT 3,
    breadth integer DEFAULT 8,
    lim integer DEFAULT 40,
    directed boolean DEFAULT false,
    use_geometry boolean DEFAULT false,
    prompt text DEFAULT NULL,
    OUT reply text,
    OUT eff_mu double precision,
    OUT witnesses bigint) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 40 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_converse_intent';

-- The predecessor of each settled row is the seed or an earlier row.
-- Read the original direction from the path even on a reverse traversal.
CREATE OR REPLACE FUNCTION @extschema@.laplace_walk_trace(
    seed @extschema@.blake3, relations @extschema@.blake3[], depth integer,
    breadth integer, lim integer, directed boolean, hop_tax double precision,
    OUT hops integer, OUT entity_id @extschema@.blake3, OUT predecessor @extschema@.blake3,
    OUT claim_id @extschema@.blake3, OUT relation_id @extschema@.blake3, OUT forward_edge boolean,
    OUT confidence double precision, OUT cost double precision, OUT witnesses bigint,
    OUT rating double precision, OUT deviation double precision, OUT volatility double precision,
    OUT matches bigint, OUT path @extschema:postgis@.geometry, OUT mask @extschema@.mask256,
    OUT truncated boolean) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 64 PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_walk_trace';

CREATE OR REPLACE FUNCTION @extschema@.laplace_walk_trace(
    prompt text DEFAULT NULL,
    entity_hex text DEFAULT NULL,
    rel_type text DEFAULT NULL,
    depth integer DEFAULT 3,
    breadth integer DEFAULT 8,
    lim integer DEFAULT 100,
    OUT hops integer,
    OUT path_hex text[],
    OUT claim_hex text[],
    OUT chain_text text,
    OUT entity_id bytea,
    OUT entity_label text,
    OUT confidence double precision,
    OUT cost double precision,
    OUT witnesses bigint) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 64 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_walk_trace';

CREATE OR REPLACE FUNCTION @extschema@.laplace_forward_trace(
    prompt text,
    steps integer DEFAULT 8,
    max_stride integer DEFAULT 8,
    spread double precision DEFAULT 0.25,
    top_k integer DEFAULT 8,
    hops integer DEFAULT 2,
    fanout integer DEFAULT 16,
    OUT step integer,
    OUT entity_id_hex text,
    OUT entity_label text,
    OUT stride_used integer,
    OUT root_id_hex text,
    OUT candidate_count integer,
    OUT ordered_context_count integer,
    OUT proposal_channel_count integer,
    OUT exact_channel_count integer,
    OUT sequence_occurrences bigint,
    OUT covered_occurrences integer,
    OUT relation_families integer,
    OUT opposed_occurrences integer,
    OUT support_anchor_id_hex text,
    OUT support_anchor_label text,
    OUT support_relation_id_hex text,
    OUT support_relation_label text,
    OUT support_outbound boolean,
    OUT support_rating bigint,
    OUT support_rd bigint,
    OUT support_witnesses bigint,
    OUT support_sources integer,
    OUT support_contexts integer,
    OUT declared_result boolean,
    OUT event text,
    OUT routing_round integer) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 32 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_forward_trace';

CREATE OR REPLACE FUNCTION @extschema@.laplace_source_roster_handles(
    source_id @extschema@.blake3, lim integer,
    OUT claim_id @extschema@.blake3, OUT subject_id @extschema@.blake3,
    OUT relation_id @extschema@.blake3, OUT object_id @extschema@.blake3,
    OUT observations bigint) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 25 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_source_roster_handles';

CREATE OR REPLACE FUNCTION @extschema@.laplace_source_roster(
    source_id bytea,
    lim integer DEFAULT 25,
    OUT subject_id bytea,
    OUT subject_label text,
    OUT relation_label text,
    OUT object_id bytea,
    OUT object_label text,
    OUT observations bigint) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 25 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_source_roster';

CREATE OR REPLACE FUNCTION @extschema@.laplace_prompt_languages(
    prompt text,
    lim integer DEFAULT 10,
    OUT language text,
    OUT score integer) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 10 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_prompt_languages';

-- Fixed-width 256-bit inline multi-bank carrier mask256 functions (type/casts/opclass live in laplace.sql.in).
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

CREATE OR REPLACE FUNCTION @extschema@.laplace_mask256_slot(bank text, value text) RETURNS @extschema@.mask256
    LANGUAGE c STABLE STRICT PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_mask256_slot';

CREATE OR REPLACE FUNCTION @extschema@.laplace_mask256_field(bank text) RETURNS @extschema@.mask256
    LANGUAGE c STABLE STRICT PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_mask256_field';

CREATE OR REPLACE FUNCTION @extschema@.laplace_mask256_value(mask @extschema@.mask256, bank text) RETURNS smallint
    LANGUAGE c STABLE STRICT PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_mask256_value';

CREATE OR REPLACE FUNCTION @extschema@.laplace_mask256_has_value(mask @extschema@.mask256, bank text, value text) RETURNS boolean
    LANGUAGE c STABLE STRICT PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_mask256_has_value';

CREATE OR REPLACE FUNCTION @extschema@.laplace_mask256_valid(mask @extschema@.mask256) RETURNS boolean
    LANGUAGE c STABLE STRICT PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_mask256_valid';

CREATE OR REPLACE FUNCTION @extschema@.laplace_mask256_merge(a @extschema@.mask256, b @extschema@.mask256) RETURNS @extschema@.mask256
    LANGUAGE c STABLE STRICT PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_mask256_merge';

CREATE OR REPLACE FUNCTION @extschema@.laplace_mask256_and(a @extschema@.mask256, b @extschema@.mask256) RETURNS @extschema@.mask256
    LANGUAGE c IMMUTABLE STRICT PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_mask256_and';

CREATE OR REPLACE FUNCTION @extschema@.laplace_mask256_or(a @extschema@.mask256, b @extschema@.mask256) RETURNS @extschema@.mask256
    LANGUAGE c IMMUTABLE STRICT PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_mask256_or';

CREATE OR REPLACE FUNCTION @extschema@.laplace_knn4d_masked(
    query @extschema:postgis@.geometry,
    k integer DEFAULT 16,
    angular boolean DEFAULT false,
    min_tier smallint DEFAULT 1,
    max_tier smallint DEFAULT NULL,
    req_bits smallint[] DEFAULT NULL,
    forbid_bits smallint[] DEFAULT NULL,
    OUT ordinal bigint,
    OUT id @extschema@.blake3,
    OUT tier smallint,
    OUT coord @extschema:postgis@.geometry,
    OUT distance double precision) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 64 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_knn4d_masked';

CREATE OR REPLACE FUNCTION @extschema@.laplace_file_metadata(
    ids @extschema@.blake3[],
    OUT entity @extschema@.blake3,
    OUT pathname text,
    OUT filename text,
    OUT syntax text,
    OUT is_file boolean) RETURNS SETOF record
    LANGUAGE c STABLE STRICT ROWS 64 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_file_metadata';

CREATE OR REPLACE FUNCTION @extschema@.laplace_slot_variations(
    anchors @extschema@.blake3[],
    max_results integer DEFAULT 64,
    OUT anchor @extschema@.blake3,
    OUT container @extschema@.blake3,
    OUT slot_index integer,
    OUT variant @extschema@.blake3,
    OUT variant_count bigint) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 64 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_slot_variations';

CREATE OR REPLACE FUNCTION @extschema@.laplace_witness_role_diff(
    witness_a @extschema@.blake3,
    witness_b @extschema@.blake3,
    max_rows integer DEFAULT 256,
    OUT entity @extschema@.blake3,
    OUT in_a boolean,
    OUT in_b boolean,
    OUT mask_a @extschema@.mask256,
    OUT mask_b @extschema@.mask256) RETURNS SETOF record
    LANGUAGE c STABLE ROWS 256 SUPPORT @extschema@.laplace_srf_support PARALLEL SAFE
    AS 'MODULE_PATHNAME', 'laplace_witness_role_diff';

CREATE OR REPLACE FUNCTION @extschema@.laplace_scan_counters(
    reset boolean DEFAULT false,
    OUT gin_scans bigint,
    OUT postings_nominated bigint,
    OUT heap_visited bigint,
    OUT exact_pages bigint,
    OUT lossy_pages bigint) RETURNS record
    LANGUAGE c VOLATILE PARALLEL UNSAFE
    AS 'MODULE_PATHNAME', 'laplace_scan_counters';

CREATE OR REPLACE FUNCTION @extschema@.laplace_track_posting_population()
RETURNS trigger AS 'MODULE_PATHNAME','laplace_track_posting_population' LANGUAGE C;
