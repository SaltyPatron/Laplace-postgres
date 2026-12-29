cmake_minimum_required(VERSION 3.24)
if(POLICY CMP0207)
  cmake_policy(SET CMP0207 NEW)                        # runtime dependencies matched on normalized paths
endif()
project(LaplacePostgres VERSION 1.0.0 LANGUAGES C CXX ASM)
# Some configured ASM toolchains leave the global format Unknown despite the
# C compiler's verified ELF ABI. Ninja needs the actual format for RPATH edits.
if(CMAKE_EXECUTABLE_FORMAT STREQUAL "Unknown" AND CMAKE_C_COMPILER_ABI STREQUAL "ELF")
  set(CMAKE_EXECUTABLE_FORMAT ELF)
endif()
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Laplace-postgres: built with CMake against pg_config's paths, linked with the installed Laplace-Native package
# (CMAKE_PREFIX_PATH or LaplaceNative_DIR; a build that includes Native provides the same package). The package also
# gives the floating-point contract Native was built under (LP_C_FLAGS) and the laplace_path() locations.
find_package(LaplaceNative CONFIG REQUIRED)

if(LAPLACE_PG_CONFIG)
  set(PG_CONFIG "${LAPLACE_PG_CONFIG}")
elseif(NOT DEFINED PG_CONFIG)
  set(PG_CONFIG "${LAPLACE_PG_DIR}/bin/pg_config")
endif()
foreach(v includedir-server pkglibdir sharedir libdir bindir)
  execute_process(COMMAND "${PG_CONFIG}" --${v} OUTPUT_VARIABLE out
                  OUTPUT_STRIP_TRAILING_WHITESPACE COMMAND_ERROR_IS_FATAL ANY)
  string(REPLACE "-" "_" name ${v})
  set(PG_${name} ${out})
endforeach()

# An embedding product installs this same module and SQL into its own declared
# PostgreSQL package. Standalone installation retains pg_config's destinations.
if(NOT DEFINED LAPLACE_PG_INSTALL_LIBDIR)
  set(LAPLACE_PG_INSTALL_LIBDIR "${PG_pkglibdir}")
endif()
if(NOT DEFINED LAPLACE_PG_INSTALL_SHAREDIR)
  set(LAPLACE_PG_INSTALL_SHAREDIR "${PG_sharedir}/extension")
endif()
if(NOT DEFINED LAPLACE_PG_INSTALL_BINDIR)
  set(LAPLACE_PG_INSTALL_BINDIR "${PG_bindir}")
endif()

set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/manifest/function_bindings.tsv")
file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/manifest/function_bindings.tsv" _binding_rows)
set(_bindings "")
foreach(_row IN LISTS _binding_rows)
  if(_row MATCHES "^([A-Za-z_][A-Za-z_0-9]*)[\t ]+(true|false)$")
    string(APPEND _bindings "{\"${CMAKE_MATCH_1}\",${CMAKE_MATCH_2}},\n")
  elseif(NOT _row MATCHES "^#|^[\t ]*$")
    message(FATAL_ERROR "Invalid Native function binding: ${_row}")
  endif()
endforeach()
file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/laplace_function_bindings.h" CONTENT "static const FunctionBinding bindings[]={\n${_bindings}};\n")
add_library(laplace_pg MODULE
  src/laplace_pg.c
  src/laplace_pg_observe.c
  src/realize.c
  src/realize_code.c
  src/gin_path.c
  src/gin_mask.c
  src/couple.c
  src/couple_forward.c
  src/couple_roles.c
  src/couple_continuations.c
  src/couple_spectral.c
  src/gist4d.c
  src/gist4d_knn.c
  src/gist4d_hilbert.c
  src/gist4d_select.c
  src/projection.c
  src/provenance.c
  src/provenance_audit.c
  src/attribution.c
  src/attribution_witness.c
  src/attribution_stage.c
  src/attribution_publish.c
  src/attribution_series.c
  src/attribution_accumulate.c
  src/attribution_sweep.c
  src/attribution_sweep_full.c
  src/attribution_forget.c
  src/pg_threads.c
  src/frontier_index.c
  src/frontier_index_bitmap.c
  src/frontier_index_stream.c
  src/frontier_index_lookup.c
  src/frontier_index_catalog.c
  src/witness_inventory.c
  src/frontier_gin.c
  src/frontier_gin_entries.c
  src/frontier_gin_pages.c
  src/frontier_gin_pairs.c
  src/frontier_gin_holders.c
  src/frontier_gin_held.c
  src/frontier_gin_claims.c
  src/frontier_scope.c
  src/frontier_predicates.c
  src/frontier_gin_counts.c
  src/frontier_stats.c
  src/posting_population.c
  src/frontier_gin_salience.c
  src/frontier_gin_loss.c
  src/frontier_witness.c
  src/enrichment.c
  src/enrichment_merge.c
  src/publication_batch.c
  src/enrichment_diag.c
  src/walk.c
  src/rated_pull.c
  src/sequences.c
  src/read_ops.c
  src/read_ops_response.c
  src/read_ops_browse.c
  src/read_ops_names.c
  src/read_ops_leaderboard.c
  src/read_ops_leaders.c
  src/read_ops_band_frontier.c
  src/read_ops_band_postings.c
  src/lexical_ops.c
  src/lexical_taxonomy.c
  src/lexical_senses.c
  src/predications.c
  src/aligned_readings.c
  src/chess_read.c
  src/chess_player.c
  src/chess_player_cache.c
  src/chess_roster.c
  src/chess_roster_page.c
  src/chess_roster_query.c
  src/chess_roster_waves.c
  src/chess_roster_cache.c
  src/chess_roster_delta.c
  src/chess_continuations.c
  src/facet_ops.c
  src/facet_records.c
  src/facet_claims.c
  src/facet_subjects.c
  src/explore_ops.c
  src/explore_web.c
  src/explore_curves.c
  src/explore_relations.c
  src/explore_roles.c
  src/explore_graph.c
  src/walk_overlap.c
  src/query_ops.c
  src/query_ops_roster.c
  src/query_ops_converse.c
  src/query_ops_trace.c
  src/inspect_ops.c
  src/preview_labels.c
  src/function_bindings.c
  src/binding.c
)
target_compile_definitions(laplace_pg PRIVATE LP_PG_VERSION_MAJOR=${PROJECT_VERSION_MAJOR} LP_PG_VERSION_MINOR=${PROJECT_VERSION_MINOR})
include(manifest/exploration.cmake)
target_compile_definitions(laplace_pg PRIVATE LP_COOCC_MAX_TIER=${LP_COOCC_MAX_TIER} LP_COOCC_RADIUS=${LP_COOCC_RADIUS} LP_COOCC_PATHS=${LP_COOCC_PATHS})
target_include_directories(laplace_pg PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
target_include_directories(laplace_pg SYSTEM PRIVATE "${LAPLACE_ICU_DIR}/include")
set_target_properties(laplace_pg PROPERTIES OUTPUT_NAME laplace PREFIX "" C_VISIBILITY_PRESET hidden
                                            BUILD_RPATH "${LAPLACE_ICU_DIR}/lib" INSTALL_RPATH "${LAPLACE_ICU_DIR}/lib")
target_link_libraries(laplace_pg PRIVATE Laplace::text Laplace::laplace_static BLAKE3::blake3)
if(TARGET Laplace::linalg)
  target_link_libraries(laplace_pg PRIVATE Laplace::linalg)
endif()
if(WIN32)
  # PostgreSQL's Windows port headers come first, as in its own build; a module takes the server's symbols from the
  # import library postgres.lib, and exports only what PG_FUNCTION_INFO_V1 and PG_MODULE_MAGIC mark PGDLLEXPORT.
  target_include_directories(laplace_pg SYSTEM PRIVATE ${PG_includedir_server}/port/win32_msvc ${PG_includedir_server}/port/win32
                                                ${PG_includedir_server})
  target_compile_definitions(laplace_pg PRIVATE WIN32)
  target_compile_options(laplace_pg PRIVATE ${LP_C_FLAGS} -Wno-unused-function /clang:-fwrapv /clang:-fno-strict-aliasing)
  target_link_libraries(laplace_pg PRIVATE "${PG_libdir}/postgres.lib")
else()
  target_include_directories(laplace_pg SYSTEM PRIVATE ${PG_includedir_server})
  target_compile_options(laplace_pg PRIVATE ${LP_C_FLAGS} -Wno-unused-function -fwrapv -fno-strict-aliasing)   # PostgreSQL requires wrapping arithmetic
  target_link_libraries(laplace_pg PRIVATE m pthread)
  target_link_options(laplace_pg PRIVATE -Wl,--exclude-libs,ALL)
endif()

# One current object definition, shared by cold install and the actual
# populated-development transition. Never replay unreleased migration history.
set(_sql_root "${CMAKE_CURRENT_SOURCE_DIR}/sql")
set(_sql_output "${CMAKE_CURRENT_BINARY_DIR}/extension")
file(MAKE_DIRECTORY "${_sql_output}")
# PostgreSQL caches loaded libraries for the life of each backend. A new module
# therefore needs a new filename, including when an unreleased version is rebuilt.
# Hash the actual linked bytes; the stable laplace alias remains for older installs
# and private-package tooling. The generated control binds new functions to the hash.
set(_module_package "${CMAKE_CURRENT_BINARY_DIR}/package-laplace-module.cmake")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/laplace.control" "${CMAKE_CURRENT_SOURCE_DIR}/cmake/PackageModule.cmake")
file(READ "${_sql_root}/operations.sql" _operations)
file(READ "${_sql_root}/api.sql" _api)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_sql_root}/api.sql")
# The same declarations repair missing extension APIs without replaying table DDL.
string(REPLACE "@extschema:postgis@" "@postgis@" _api_c "${_api}")
string(REPLACE "\\" "\\\\" _api_c "${_api_c}")
string(REPLACE "\"" "\\\"" _api_c "${_api_c}")
string(REPLACE "\r" "" _api_c "${_api_c}")
string(REPLACE "\n" "\\n\"\n\"" _api_c "${_api_c}")
file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/laplace_current_api.h" CONTENT "static const char current_api[]=\n\"${_api_c}\";\n")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_sql_root}/operations.sql")
file(READ "${_sql_root}/path_set_match.sql" _path_set_match)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_sql_root}/path_set_match.sql")
file(READ "${_sql_root}/mask256_reconcile.sql" _mask256_reconcile)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_sql_root}/mask256_reconcile.sql")
# Storage layout versioning: hash only the storage type and persistent partitioned table DDL
# (not function signatures or operators) so adding or fixing SQL/C functions never forces a
# storage-incompatible database recreate.
set(_input "${_sql_root}/laplace.sql.in")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_input}")
file(READ "${_input}" _storage_template)
string(FIND "${_storage_template}" "-- Canonical retained content;" _storage_tbl_begin)
string(FIND "${_storage_template}" "-- @laplace_api@" _storage_tbl_end)
if(_storage_tbl_begin LESS 0 OR _storage_tbl_end LESS _storage_tbl_begin)
  message(FATAL_ERROR "Unable to locate canonical storage DDL section in ${_input}")
endif()
math(EXPR _storage_tbl_len "${_storage_tbl_end} - ${_storage_tbl_begin}")
string(SUBSTRING "${_storage_template}" ${_storage_tbl_begin} ${_storage_tbl_len} _storage_ddl)
string(REGEX MATCH "CREATE TYPE @extschema@\\.blake3 \\([^;]*\\);" _storage_b3_type "${_storage_template}")
string(SHA256 _storage_version "${_storage_b3_type}\n${_storage_ddl}")
string(SUBSTRING "${_storage_version}" 0 16 _storage_version)
set(_sql "${_storage_template}")
string(REPLACE "-- @laplace_path_set_match@" "${_path_set_match}" _sql "${_sql}")
string(REPLACE "-- @laplace_operations@" "${_operations}" _sql "${_sql}")
string(REPLACE "-- @laplace_api@" "${_api}" _sql "${_sql}")
string(APPEND _sql "\nCOMMENT ON TABLE @extschema@.entity IS 'laplace-storage:${_storage_version}';\n")
string(SHA256 _current_version "${_sql}")
string(SUBSTRING "${_current_version}" 0 16 _current_version)
# Obsolete arities are extension members. Retire them only inside the
# upgrade script, without cascading through any caller-owned object.
set(_reconcile_sql
  "-- Reconcile replaceable Laplace objects without touching storage tables.\n${_mask256_reconcile}\n${_path_set_match}\n${_api}\nDO $migrate_phys_mask256$\nDECLARE\n  ext_ns text;\n  stg_rec record;\nBEGIN\n  SELECT n.nspname INTO ext_ns FROM pg_catalog.pg_extension e JOIN pg_catalog.pg_namespace n ON n.oid = e.extnamespace WHERE e.extname = 'laplace';\n  IF ext_ns IS NULL THEN RETURN; END IF;\n  IF EXISTS (\n    SELECT 1 FROM pg_catalog.pg_attribute a\n    JOIN pg_catalog.pg_class c ON c.oid = a.attrelid\n    JOIN pg_catalog.pg_namespace n ON n.oid = c.relnamespace\n    WHERE n.nspname = ext_ns AND c.relname = 'physicality' AND a.attname = 'mask' AND NOT a.attisdropped\n      AND a.atttypid = 'pg_catalog.int8'::regtype\n  ) AND EXISTS (\n    SELECT 1 FROM pg_catalog.pg_type t\n    JOIN pg_catalog.pg_namespace n ON n.oid = t.typnamespace\n    WHERE n.nspname = ext_ns AND t.typname = 'mask256'\n  ) THEN\n    SET LOCAL maintenance_work_mem = '2GB';\n    FOR stg_rec IN\n      SELECT c.relname FROM pg_catalog.pg_class c\n      JOIN pg_catalog.pg_namespace n ON n.oid = c.relnamespace\n      JOIN pg_catalog.pg_attribute a ON a.attrelid = c.oid\n      WHERE n.nspname = 'stage' AND c.relkind = 'r'\n        AND a.attname = 'mask' AND NOT a.attisdropped\n        AND a.atttypid = 'pg_catalog.int8'::regtype\n        AND (c.relname = 'physicality' OR c.relname LIKE 'lp_p_%')\n    LOOP\n      EXECUTE pg_catalog.format('DROP TABLE IF EXISTS stage.%I', stg_rec.relname);\n    END LOOP;\n    EXECUTE pg_catalog.format('DROP INDEX IF EXISTS %I.physicality_paths', ext_ns);\n    EXECUTE pg_catalog.format('ALTER TABLE %I.physicality DROP CONSTRAINT IF EXISTS physicality_mask_valid', ext_ns);\n    EXECUTE pg_catalog.format('ALTER TABLE %I.physicality ALTER COLUMN mask DROP DEFAULT', ext_ns);\n    EXECUTE pg_catalog.format('ALTER TABLE %I.physicality ALTER COLUMN mask TYPE %I.mask256 USING (mask::%I.mask256)', ext_ns, ext_ns, ext_ns);\n    EXECUTE pg_catalog.format('ALTER TABLE %I.physicality ALTER COLUMN mask SET DEFAULT (0::bigint)::%I.mask256', ext_ns, ext_ns);\n    EXECUTE pg_catalog.format('ALTER TABLE %I.physicality ADD CONSTRAINT physicality_mask_valid CHECK (%I.laplace_mask256_valid(mask))', ext_ns, ext_ns);\n  END IF;\nEND $migrate_phys_mask256$;\n${_operations}\nDO $stamp$\nDECLARE ext_ns text;\nBEGIN\n  SELECT n.nspname INTO ext_ns FROM pg_catalog.pg_extension e JOIN pg_catalog.pg_namespace n ON n.oid = e.extnamespace WHERE e.extname = 'laplace';\n  IF ext_ns IS NOT NULL AND (SELECT p.partstrat::text || ':' || (SELECT count(*) FROM pg_catalog.pg_inherits i WHERE i.inhparent = c.oid) FROM pg_catalog.pg_class c JOIN pg_catalog.pg_partitioned_table p ON p.partrelid = c.oid JOIN pg_catalog.pg_namespace n ON n.oid = c.relnamespace WHERE n.nspname = ext_ns AND c.relname = 'entity') = 'r:16' THEN\n    EXECUTE pg_catalog.format('COMMENT ON TABLE %I.entity IS %L', ext_ns, 'laplace-storage:${_storage_version}');\n  END IF;\nEND $stamp$;\nSELECT @extschema@.laplace_restore_function_bindings();\n")
string(CONCAT _verify_storage_sql
  "SELECT CASE\n"
  "  WHEN ext.ns IS NULL THEN 'missing'\n"
  "  WHEN pg_catalog.obj_description(pg_catalog.to_regclass(ext.ns || '.entity'), 'pg_class') = 'laplace-storage:${_storage_version}' THEN 'ok'\n"
  "  WHEN pg_catalog.to_regclass(ext.ns || '.entity') IS NOT NULL\n"
  "    AND (pg_catalog.obj_description(pg_catalog.to_regclass(ext.ns || '.entity'), 'pg_class') IS NULL\n"
  "         OR pg_catalog.obj_description(pg_catalog.to_regclass(ext.ns || '.entity'), 'pg_class') LIKE 'laplace-storage:%')\n"
  "    AND EXISTS (SELECT 1 FROM pg_catalog.pg_type t WHERE t.typnamespace = ext.nsoid AND t.typname = 'blake3' AND t.typlen = 16)\n"
  "    AND (SELECT p.partstrat::text || ':' || (SELECT count(*) FROM pg_catalog.pg_inherits i WHERE i.inhparent = c.oid)\n"
  "         FROM pg_catalog.pg_class c JOIN pg_catalog.pg_partitioned_table p ON p.partrelid = c.oid\n"
  "         WHERE c.relnamespace = ext.nsoid AND c.relname = 'entity') = 'r:16'\n"
  "    AND (SELECT pg_catalog.string_agg(a.attname, ',' ORDER BY a.attnum)\n"
  "         FROM pg_catalog.pg_attribute a JOIN pg_catalog.pg_class c ON c.oid = a.attrelid\n"
  "         WHERE c.relnamespace = ext.nsoid AND c.relname = 'entity' AND a.attnum > 0 AND NOT a.attisdropped) = 'id,coord,hilbert,mask'\n"
  "    AND (SELECT p.partstrat::text || ':' || (SELECT count(*) FROM pg_catalog.pg_inherits i WHERE i.inhparent = c.oid)\n"
  "         FROM pg_catalog.pg_class c JOIN pg_catalog.pg_partitioned_table p ON p.partrelid = c.oid\n"
  "         WHERE c.relnamespace = ext.nsoid AND c.relname = 'physicality') = 'r:9'\n"
  "    AND (SELECT pg_catalog.string_agg(a.attname, ',' ORDER BY a.attnum)\n"
  "         FROM pg_catalog.pg_attribute a JOIN pg_catalog.pg_class c ON c.oid = a.attrelid\n"
  "         WHERE c.relnamespace = ext.nsoid AND c.relname = 'physicality' AND a.attnum > 0 AND NOT a.attisdropped) = 'entity,tier,path,mask'\n"
  "    AND (SELECT p.partstrat::text || ':' || (SELECT count(*) FROM pg_catalog.pg_inherits i WHERE i.inhparent = c.oid)\n"
  "         FROM pg_catalog.pg_class c JOIN pg_catalog.pg_partitioned_table p ON p.partrelid = c.oid\n"
  "         WHERE c.relnamespace = ext.nsoid AND c.relname = 'attestation') = 'r:16'\n"
  "    AND (SELECT pg_catalog.string_agg(a.attname, ',' ORDER BY a.attnum)\n"
  "         FROM pg_catalog.pg_attribute a JOIN pg_catalog.pg_class c ON c.oid = a.attrelid\n"
  "         WHERE c.relnamespace = ext.nsoid AND c.relname = 'attestation' AND a.attnum > 0 AND NOT a.attisdropped) = 'claim,witness,lineage,games,tokens,score,position,trust'\n"
  "    AND (SELECT p.partstrat::text || ':' || (SELECT count(*) FROM pg_catalog.pg_inherits i WHERE i.inhparent = c.oid)\n"
  "         FROM pg_catalog.pg_class c JOIN pg_catalog.pg_partitioned_table p ON p.partrelid = c.oid\n"
  "         WHERE c.relnamespace = ext.nsoid AND c.relname = 'consensus') = 'r:16'\n"
  "    AND (SELECT pg_catalog.string_agg(a.attname, ',' ORDER BY a.attnum)\n"
  "         FROM pg_catalog.pg_attribute a JOIN pg_catalog.pg_class c ON c.oid = a.attrelid\n"
  "         WHERE c.relnamespace = ext.nsoid AND c.relname = 'consensus' AND a.attnum > 0 AND NOT a.attisdropped) = 'claim,rating,deviation,volatility,matches'\n"
  "  THEN 'ok'\n"
  "  ELSE 'incompatible'\n"
  "END\n"
  "FROM (VALUES (1)) AS _v(dummy)\n"
  "LEFT JOIN LATERAL (\n"
  "  SELECT e.extnamespace AS nsoid, n.nspname AS ns\n"
  "  FROM pg_catalog.pg_extension e\n"
  "  JOIN pg_catalog.pg_namespace n ON n.oid = e.extnamespace\n"
  "  WHERE e.extname = 'laplace'\n"
  ") ext ON true;\n")
file(GENERATE OUTPUT "${_module_package}" CONTENT
  "set(MODULE [==[$<TARGET_FILE:laplace_pg>]==])\nset(CONTROL [==[${CMAKE_CURRENT_SOURCE_DIR}/laplace.control]==])\nset(VERSION [==[${_current_version}]==])\nset(OUTPUT [==[${_sql_output}]==])\nset(OVERRIDE [==[${LAPLACE_PG_MODULE_PATHNAME}]==])\ninclude([==[${CMAKE_CURRENT_SOURCE_DIR}/cmake/PackageModule.cmake]==])\n")
add_custom_command(TARGET laplace_pg POST_BUILD COMMAND ${CMAKE_COMMAND} -P "${_module_package}" VERBATIM)
function(_laplace_write_if_changed path content)
  set(_existing "")
  if(EXISTS "${path}")
    file(READ "${path}" _existing)
  endif()
  if(NOT EXISTS "${path}" OR NOT "${_existing}" STREQUAL "${content}")
    file(WRITE "${path}" "${content}")
  endif()
endfunction()
set(LAPLACE_EXTENSION_SQL "${_sql_output}/laplace--${_current_version}.sql")
string(APPEND _reconcile_sql [=[
DO $retire_couple$
DECLARE
  member regprocedure;
BEGIN
  FOR member IN
    SELECT p.oid::regprocedure
    FROM pg_catalog.pg_proc p
    JOIN pg_catalog.pg_depend d ON d.classid = 'pg_proc'::regclass AND d.objid = p.oid
    JOIN pg_catalog.pg_extension e ON d.refclassid = 'pg_extension'::regclass AND d.refobjid = e.oid
    WHERE d.deptype = 'e' AND e.extname = 'laplace' AND p.pronamespace = e.extnamespace
      AND p.proname = 'laplace_couple' AND p.pronargs IN (6,7,9)
  LOOP
    EXECUTE format('DROP FUNCTION %s RESTRICT', member);
  END LOOP;
END $retire_couple$;
]=])
set(LAPLACE_RECONCILE_SQL "${_sql_output}/laplace.reconcile.sql")
set(LAPLACE_VERIFY_STORAGE_SQL "${_sql_output}/laplace.verify-storage.sql")
_laplace_write_if_changed("${LAPLACE_EXTENSION_SQL}" "${_sql}")
_laplace_write_if_changed("${LAPLACE_RECONCILE_SQL}" "${_reconcile_sql}")
_laplace_write_if_changed("${LAPLACE_VERIFY_STORAGE_SQL}" "${_verify_storage_sql}")
if(EXISTS "${_sql_output}/laplace.control")
  file(READ "${_sql_output}/laplace.control" _existing_control)
  string(REGEX REPLACE "default_version = '[^']*'" "default_version = '${_current_version}'" _updated_control "${_existing_control}")
  _laplace_write_if_changed("${_sql_output}/laplace.control" "${_updated_control}")
endif()
file(GLOB _previous_sql "${_sql_output}/laplace--*.sql")
foreach(_previous IN LISTS _previous_sql)
  if(NOT _previous IN_LIST LAPLACE_EXTENSION_SQL)
    file(REMOVE "${_previous}")
  endif()
endforeach()
install(SCRIPT "${_module_package}")
install(CODE "set(MODULE_INDEX [==[${_sql_output}/laplace_module.txt]==])\nset(MODULE_BUILD [==[${CMAKE_CURRENT_BINARY_DIR}]==])\nset(MODULE_SUFFIX [==[${CMAKE_SHARED_MODULE_SUFFIX}]==])\nset(MODULE_LIBDIR [==[${LAPLACE_PG_INSTALL_LIBDIR}]==])\ninclude([==[${CMAKE_CURRENT_SOURCE_DIR}/cmake/InstallModule.cmake]==])\n")
if(WIN32)
  # LoadLibrary does not search PATH: the DLLs laplace.dll loads (ICU's, and libmmd from the compiler) go next to
  # postgres.exe, as PostGIS's do. The list comes from the built module's imports at install time; the system's and
  # the UCRT's stay where they are.
  # oneAPI's bin holds symlinks into compiler/<version>/bin; the real directory, so the DLL itself is copied.
  file(REAL_PATH "${CMAKE_C_COMPILER}" LP_COMPILER)
  get_filename_component(LP_COMPILER_BIN "${LP_COMPILER}" DIRECTORY)
  install(TARGETS laplace_pg
          RUNTIME_DEPENDENCIES DIRECTORIES "${LAPLACE_ICU_DIR}/bin64" "${LAPLACE_ICU_DIR}/bin" "${LP_COMPILER_BIN}"
                               PRE_EXCLUDE_REGEXES "^api-ms-" "^ext-ms-" POST_EXCLUDE_REGEXES "[Ss]ystem32"
          LIBRARY DESTINATION ${LAPLACE_PG_INSTALL_LIBDIR} RUNTIME DESTINATION ${LAPLACE_PG_INSTALL_BINDIR})
else()
  install(TARGETS laplace_pg LIBRARY DESTINATION ${LAPLACE_PG_INSTALL_LIBDIR})
endif()
install(FILES "${_sql_output}/laplace.control" ${LAPLACE_EXTENSION_SQL} "${LAPLACE_RECONCILE_SQL}" "${LAPLACE_VERIFY_STORAGE_SQL}" DESTINATION ${LAPLACE_PG_INSTALL_SHAREDIR})

if(PROJECT_IS_TOP_LEVEL)
  enable_testing()
  add_test(NAME module_install COMMAND ${CMAKE_COMMAND}
    "-DSOURCE=${CMAKE_CURRENT_SOURCE_DIR}" "-DBUILD=${CMAKE_CURRENT_BINARY_DIR}"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/module-install.cmake")
  add_test(NAME configure_incremental COMMAND ${CMAKE_COMMAND}
    "-DSOURCE=${CMAKE_CURRENT_SOURCE_DIR}" "-DBUILD=${CMAKE_CURRENT_BINARY_DIR}"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/configure-incremental.cmake")
  set_tests_properties(configure_incremental PROPERTIES RUN_SERIAL TRUE TIMEOUT 60)
  # Database regressions run against the deployed extension: tests/deployed.sh.
endif()
