"""Exercise a candidate CMake package on a private, loopback-only PG18 cluster."""
import argparse
import os
from pathlib import Path
import secrets
import shutil
import socket
import subprocess
import sys
import tempfile
import xml.etree.ElementTree as ET
from contextlib import ExitStack

HERE = Path(__file__).resolve().parent


def concurrent_postings(psql, env, sql):
    """Keep xmin pinned while another writer commits below the same xmax."""
    if sql("SHOW laplace_test.cluster;").strip() != "isolated":
        raise RuntimeError("Expected a private installation")

    def ask(process, command):
        process.stdin.write(command + "\n")
        process.stdin.flush()
        response = process.stdout.readline()
        if not response:
            raise RuntimeError("Concurrent snapshot probe failed: " + process.stderr.read()[-1000:])
        return response.strip()

    with ExitStack() as stack:
        def connect():
            process = stack.enter_context(subprocess.Popen(psql, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                                          stderr=subprocess.PIPE, text=True, env=env))
            stack.callback(process.stdin.close)
            return process
        guard, writer, reader = connect(), connect(), connect()
        generation = "SELECT laplace_read_generation();"
        initial = ask(reader, generation)
        ask(guard, "BEGIN ISOLATION LEVEL REPEATABLE READ; SELECT pg_current_xact_id();")
        xid = ask(writer, """
            BEGIN;
            SAVEPOINT child;
            INSERT INTO entity(id,coord,hilbert)
                SELECT laplace_text_id('xy'), laplace_coord('xy'), laplace_hilbert('xy');
            INSERT INTO physicality(entity,tier,path)
                SELECT laplace_text_id('xy'),1,laplace_path(ARRAY[laplace_cp_id(120),laplace_cp_id(121)]);
            RELEASE SAVEPOINT child;
            SELECT pg_current_xact_id();
        """)
        sql("SELECT pg_current_xact_id();")
        probe = """
            SELECT pg_snapshot_xmin(s),pg_snapshot_xmax(s),pg_visible_in_snapshot('%s'::xid8,s),df
            FROM pg_current_snapshot() s,laplace_posting_stats(ARRAY[laplace_cp_id(120)],false,true);
        """ % xid
        before = ask(reader, probe).split("|")
        if ask(reader, generation) != initial:
            raise AssertionError("Uncommitted publication or unrelated XID invalidated the reader")
        if ask(guard, generation) != initial:
            raise AssertionError("Writer leaked across snapshots")
        if before[2] != "f" or int(xid) >= int(before[1]):
            raise AssertionError(f"Writer absent from reader exclusion set: {before}")
        if ask(reader, probe).split("|") != before:
            raise AssertionError("Reader changed without commit")
        ask(writer, "COMMIT; SELECT 'done';")
        after = ask(reader, probe).split("|")
        published = ask(reader, generation)
        if published == initial:
            raise AssertionError("Committed publication did not invalidate the reader")
        if ask(guard, generation) != initial:
            raise AssertionError("Later commit invalidated an older repeatable-read snapshot")
        if ask(writer, "BEGIN; UPDATE entity SET mask=mask WHERE id=laplace_text_id('xy'); ROLLBACK; " + generation) != published:
            raise AssertionError("Aborted write invalidated the reader")
        for relation in ("entity", "consensus", "attestation"):
            column = "mask" if relation == "entity" else "claim"
            changed = ask(writer, f"UPDATE {relation} SET {column}={column} WHERE false; " + generation)
            if changed == published or ask(reader, generation) != changed:
                raise AssertionError(f"Read generation missed the {relation} statement")
            published = changed
        if after[:2] != before[:2] or after[2] != "t" or int(after[3]) != int(before[3]) + 1:
            raise AssertionError(f"Changed visibility at identical bounds: {before} -> {after}")
        sql("DELETE FROM physicality WHERE entity=laplace_text_id('xy'); DELETE FROM entity WHERE id=laplace_text_id('xy');")
        # The existing peer fixture asserts zero heap revisits in the same
        # reader snapshot. Leave the guard active throughout both pages.
        sql((HERE / "isolated-postings.sql").read_text(encoding="utf8"), required_diagnostic="histogram=reused")
    print("Concurrent snapshot reuse and same-bound invalidation passed", flush=True)


def check_publication(engine, extension, roms, port, env, sql):
    """Exercise a real ALTER EXTENSION, including failure after UPDATE."""
    version = sql("SELECT extversion FROM pg_extension WHERE extname='laplace';").strip()
    if not version.isalnum() or sql("SHOW laplace_test.cluster;").strip() != "isolated":
        raise RuntimeError("Expected a private installation")
    endpoint = f"host=127.0.0.1 port={port} user=postgres dbname=postgres"
    runtime = dict(env, LAPLACE_CONNINFO=endpoint)
    for name, path in roms.items():
        runtime["LAPLACE_" + name.upper()] = str(path.resolve(strict=True))

    def deploy(failure=False):
        run = subprocess.run([engine.resolve(strict=True), "deploy", "--prepare", "-d", endpoint],
                             env=runtime, text=True, capture_output=True, timeout=180)
        if failure:
            if run.returncode == 0 or "isolated index failure" not in run.stderr:
                raise AssertionError(f"Expected failure during index verification: {run.stderr[-1200:]}")
        elif run.returncode or "publish verified extension" not in run.stdout:
            raise AssertionError(f"Deployment failed: {run.stdout[-700:]} {run.stderr[-1200:]}")

    # Both transitions are confined to the private copy of the package.
    # Introduce an older version label without changing the storage schema.
    older = extension / f"laplace--{version}--prior.sql"
    older.write_text("""
        DROP TABLE @extschema@.laplace_posting_population;
        DROP FUNCTION @extschema@.laplace_track_posting_population() CASCADE;
        DROP FUNCTION @extschema@.laplace_physicalities(@extschema@.blake3[]);
        CREATE FUNCTION @extschema@.laplace_physicalities(ids @extschema@.blake3[],
            OUT ordinal bigint, OUT entity @extschema@.blake3, OUT tier smallint,
            OUT path @extschema:postgis@.geometry, OUT mask bigint) RETURNS SETOF record
            LANGUAGE plpgsql STABLE STRICT AS $obsolete$ BEGIN
              RAISE EXCEPTION 'obsolete physicality projection executed';
            END $obsolete$;
        ALTER INDEX @extschema@.attestation_testimony_by_witness RENAME TO isolated_install_cover;
        CREATE INDEX attestation_testimony_by_witness ON @extschema@.attestation(witness)
            WHERE games > 0;
    """, encoding="utf8")
    sql("ALTER EXTENSION laplace UPDATE TO 'prior';")
    older.unlink()
    shape = """SELECT i.indnkeyatts, count(*) FROM pg_index i
        JOIN pg_inherits p ON p.inhparent=i.indexrelid
        JOIN pg_index leaf ON leaf.indexrelid=p.inhrelid
        WHERE i.indexrelid='attestation_testimony_by_witness'::regclass
          AND i.indisvalid AND leaf.indisvalid AND leaf.indisready
          AND leaf.indnkeyatts=i.indnkeyatts AND leaf.indkey=i.indkey
          AND pg_get_expr(leaf.indpred,leaf.indrelid)='(games > 0)'
        GROUP BY i.indnkeyatts;"""
    if sql(shape).strip() != "1|16":
        raise AssertionError("Expected a one-column witness index on every partition")
    state = """SELECT e.extversion, 'attestation_testimony_by_witness'::regclass::oid,
                      pg_get_indexdef('attestation_testimony_by_witness'::regclass),
                      pg_get_functiondef('laplace_schema_indexes()'::regprocedure),
                      pg_get_functiondef('laplace_restore_function_bindings()'::regprocedure)
               FROM pg_extension e WHERE e.extname='laplace';"""
    result_width = """SELECT proallargtypes[6]::regtype
                      FROM pg_proc WHERE oid='laplace_physicalities(blake3[])'::regprocedure"""
    if sql(result_width).strip() != 'bigint':
        raise AssertionError("Prior path projection not installed")
    original = sql(state)
    failing = extension / f"laplace--prior--{version}.sql"
    failing.write_text("""SELECT @extschema@.laplace_schema_indexes();
        CREATE OR REPLACE FUNCTION @extschema@.laplace_schema_indexes() RETURNS void
        LANGUAGE plpgsql AS $$ BEGIN RAISE EXCEPTION 'isolated index failure'; END $$;""", encoding="utf8")
    deploy(failure=True)
    if sql(state) != original or sql(shape).strip() != "1|16" or sql(result_width).strip() != 'bigint':
        raise AssertionError("Late deployment failure published a partial extension")
    failing.unlink()
    deploy()
    if sql("SELECT extversion FROM pg_extension WHERE extname='laplace';").strip() != version:
        raise AssertionError("Deployment did not migrate the installed version")
    if sql(shape).strip() != "2|16":
        raise AssertionError("Deployment did not migrate all testimony indexes")
    if sql(result_width).strip() != 'mask256':
        raise AssertionError("Deployment left a narrow path projection")
    restored = sql(state)
    deploy()
    if restored != sql(state) or sql(shape).strip() != "2|16":
        raise AssertionError("Repeat deployment changed the restored definitions")
    print("Atomic deployment rollback, in-place migration and repeat deployment passed", flush=True)
    if sql("SELECT to_regprocedure('laplace_publish_batch(bytea,bytea,bytea,bytea)') IS NOT NULL;").strip() != "t":
        raise AssertionError("Migration did not publish the interactive writer")
    sql("""
        CREATE FUNCTION reject_interactive_ddl() RETURNS event_trigger LANGUAGE plpgsql AS $$
        BEGIN RAISE EXCEPTION 'unexpected interactive DDL: %',tg_tag; END $$;
        CREATE EVENT TRIGGER interactive_ddl ON ddl_command_start
            WHEN TAG IN ('CREATE TABLE','CREATE TABLE AS','DROP TABLE','ALTER TABLE','CREATE SCHEMA')
            EXECUTE FUNCTION reject_interactive_ddl();
    """)
    def publish(command, *args):
        run = subprocess.run([engine, command, "-d", endpoint, "--session", "isolated publication", *args],
                             env=runtime, text=True, capture_output=True, timeout=120)
        if run.returncode:
            raise AssertionError(f"{command}: {run.stdout[-500:]} {run.stderr[-900:]}")
        return run.stdout

    counts = "SELECT count(*),count(*) FILTER (WHERE claim<>witness) FROM attestation;"
    def check_population():
        if sql("""SELECT (SELECT count(*) FROM physicality) =
                         (SELECT sum(delta) FROM laplace_posting_population);""").strip() != "t":
            raise AssertionError("Inconsistent posting population after extension migration or publication")
    check_population()
    initial = sql(counts)
    publish("said", "first observation", "first reply")
    after = sql(counts)
    if after == initial or "held by the session" not in publish("said", "first observation", "first reply") or sql(counts) != after:
        raise AssertionError("Session replay missing or duplicated testimony")
    publish("turn", "--write", "second observation")
    if int(sql(counts).split("|")[1]) <= int(after.split("|")[1]) + 1:
        raise AssertionError("Incomplete turn or missing decision")
    check_population()
    print("Interactive publication, session replay and decision passed with DDL rejected", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=Path)
    parser.add_argument("--prepared", type=Path, help="Complete prepared tier0 ROM directory")
    parser.add_argument("--routes", type=Path, help="Pull image compiled for the selected ROMs")
    parser.add_argument("--highway-slots", type=Path, nargs=2, metavar=("ENGINE", "PRIOR_HIGHWAY"),
                        help="Check every mask slot and reject a pre-relation registry on either writer side")
    parser.add_argument("--content", type=Path, nargs=2, metavar=("TEST_ASSEMBLY", "APP_SCHEMA"),
                        help="Run authenticated HTTP content admission checks in an isolated database")
    parser.add_argument("--aligned", type=Path, nargs=2, metavar=("ENGINE", "LOCAL_DATA"),
                        help="Check real aligned fields, roles and replay in two private databases")
    parser.add_argument("--chess-concurrent", type=Path, nargs=3, metavar=("ENGINE", "LOCAL_DATA", "PGN"),
                        help="Compare cold and warm UCI searches with concurrent unrelated admission")
    parser.add_argument("--pgn-analysis", type=Path, nargs=2, metavar=("ENGINE", "PGN"),
                        help="Compare original PGN outcomes with annotated replay and export")
    parser.add_argument("--repair", type=Path, nargs=2, metavar=("ENGINE", "ICX"),
                        help="Check real compiler outcomes and scoped transfer on a disposable database")
    parser.add_argument("--quarantine-twic", type=Path, nargs=3, metavar=("ENGINE", "TWIC_DIR", "APP_SCHEMA"),
                        help="Compare original PGN quarantine with exact played-game controls in private databases")
    parser.add_argument("--quarantine-social", type=Path, nargs=3, metavar=("ENGINE", "SOCIAL_TSV", "APP_SCHEMA"),
                        help="Compare affected Social Chemistry records with independently cleared reference fields")
    parser.add_argument("--quarantine-integrity", type=Path, nargs=3, metavar=("TEST_ENGINE", "SOCIAL_TSV", "APP_SCHEMA"),
                        help="Exercise fatal reader errors with the Linux quarantine_integrity target in private databases")
    parser.add_argument("--quarantine", type=Path, nargs=3, metavar=("ENGINE", "SOCIAL_TSV", "APP_SCHEMA"),
                        help="Compare recovery and journal summaries against real input in two private databases")
    parser.add_argument("--engine-contracts", nargs=2, metavar=("CLANG", "APP_SCHEMA"),
                        help="Describe all Engine requests on their actual PostgreSQL schemas")
    parser.add_argument("--capture-engine-contracts", type=Path,
                        help="Write candidate Engine wire descriptors to a new file for review")
    parser.add_argument("--reader-probe", type=Path,
                        help="Verify the compiled pg_plan_lifecycle reader on the private installation")
    parser.add_argument("--model-pairs", type=Path, nargs=2, metavar=("ENGINE", "GGUF"),
                        help="Compare model calibration pairs to the full set around holder saturation")
    parser.add_argument("--withdrawal-scope", type=Path, metavar="ENGINE",
                        help="Check same-name withdrawals and unrelated structural parents in a private database")
    parser.add_argument("--withdrawal-treebanks", type=Path, nargs=2, metavar=("LEFT_CONLLU", "RIGHT_CONLLU"),
                        help="Exercise a real grouped source during --withdrawal-scope")
    parser.add_argument("--withdrawal-worker", type=Path, metavar="ENGINE_ABI",
                        help="Interrupt and restart the native writer during --withdrawal-scope")
    parser.add_argument("--admission-history", type=Path, nargs=2, metavar=("ENGINE", "APP_SCHEMA"),
                        help="Verify admission readback history and recovery against paired private databases")
    parser.add_argument("--admission-mcp", type=Path, metavar="LPM",
                        help="Read the same admission events through the native MCP process")
    parser.add_argument("--engine", type=Path, help="Verify rollback, migration and replay with this Engine CLI")
    parser.add_argument("--managed-readiness", action="store_true",
                        help="Check the built API and MCP before seeding and after --engine publication")
    parser.add_argument("--rank-upgrade", type=Path, nargs=3, metavar=("OLD_SQL", "OLD_MODULE", "PG_PLAN_LIFECYCLE"),
                        help="Replay the pre-ranked-index upgrade with an actual earlier extension and module")
    parser.add_argument("--writer-build", type=Path, help="Test Engine reconnect and withdrawal against the same module")
    parser.add_argument("--writer-installed", type=Path,
                        help="Use --writer-build's test caller with this installed Engine and its own inputs")
    parser.add_argument("--catalog", type=Path, help="Write a clean extension snapshot before any repair or test")
    parser.add_argument("--compare-catalog", type=Path,
                        help="Fail on differences from a read-only extension-catalog.sql snapshot (psql -XAtq)")
    parser.add_argument("--probe", type=Path, action="append", default=[],
                        help="Additional SQL regression to run in the private cluster")
    cases = parser.add_mutually_exclusive_group()
    cases.add_argument("--case", action="append", default=[])
    cases.add_argument("--all", action="store_true", help="Run every registered SQL regression")
    args = parser.parse_args()
    if args.capture_engine_contracts and not args.engine_contracts:
        parser.error("--capture-engine-contracts requires --engine-contracts")
    if (args.withdrawal_treebanks or args.withdrawal_worker) and not args.withdrawal_scope:
        parser.error("The withdrawal treebank and worker checks require --withdrawal-scope")
    if args.admission_mcp and not args.admission_history:
        parser.error("--admission-mcp requires --admission-history")
    quarantine = [(inputs, mode) for inputs, mode in (
        (args.quarantine, []), (args.quarantine_twic, ["--twic"]),
        (args.quarantine_integrity, ["--integrity"]), (args.quarantine_social, ["--social"])) if inputs]
    if len(quarantine) > 1:
        parser.error("Run each quarantine check in its own private cluster")
    if args.managed_readiness and not args.engine:
        parser.error("--managed-readiness requires --engine for real publication")
    if args.writer_installed and not args.writer_build:
        parser.error("--writer-installed requires --writer-build for the test caller")
    build = args.build.resolve(strict=True)
    pg = Path(os.environ["LAPLACE_PG_DIR"]).resolve(strict=True) / "bin"
    floor = args.prepared / "tier0.bin" if args.prepared else Path(os.environ["LAPLACE_TIER0"])
    roms = dict(tier0=floor, flags=floor.with_suffix(".flags"), chess=floor.with_suffix(".chess"),
                highway=floor.with_suffix(".highway") if args.prepared else Path(os.environ["LAPLACE_HIGHWAY"]),
                routes=args.routes or build / "laplace.routes")
    env = {k: v for k, v in os.environ.items() if not k.startswith("PG")}
    env["PGPASSWORD"] = secrets.token_urlsafe(32)
    env["PGCLIENTENCODING"] = "UTF8"
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        port = str(sock.getsockname()[1])

    with tempfile.TemporaryDirectory(prefix="laplace-ddl-") as scratch:
        root = Path(scratch)
        data, log = root / "cluster", root / "postmaster.log"
        password = root / "password"
        password.write_text(env["PGPASSWORD"] + "\n", encoding="ascii")
        subprocess.run([pg / "initdb", "-D", data, "-A", "scram-sha-256", "-U", "postgres",
                        "--no-sync", "--no-locale", "-E", "UTF8", "--pwfile", password],
                       check=True, env=env, stdout=subprocess.DEVNULL)
        password.unlink()
        package = root / "package"
        extension = package / "extension"
        shutil.copytree(build / "extension", extension)
        name = (extension / "laplace_module.txt").read_text().strip()
        dll = (build / (name + (".dll" if os.name == "nt" else ".so"))).resolve(strict=True)
        if dll.parent != build or dll.read_bytes() != (build / ("laplace" + dll.suffix)).read_bytes():
            raise ValueError("Candidate generation differs from linked module")
        control = extension / "laplace.control"
        source = control.read_text()
        control.write_text(source.replace("$libdir/" + name, dll.with_suffix("").as_posix()))
        print("Candidate", name, flush=True)
        with (data / "postgresql.conf").open("a", encoding="utf8") as conf:
            conf.write("\nlisten_addresses = '127.0.0.1'\nport = " + port + "\n")
            conf.write("laplace_test.cluster = 'isolated'\n")
            conf.write("extension_control_path = '" + package.as_posix().replace("'", "''")
                       + os.pathsep + "$system'\n")
            for key, path in roms.items():
                value = path.resolve(strict=True).as_posix().replace("'", "''")
                conf.write(f"laplace.{key} = '{value}'\n")
        pg_ctl = [pg / "pg_ctl", "-D", data, "-w"]
        psql = [pg / "psql", "-XwAtq", "-h", "127.0.0.1", "-p", port, "-U", "postgres",
                "-d", "postgres", "-v", "ON_ERROR_STOP=1", "-f", "-"]

        def sql(script, expected_error=None, required_diagnostic=None):
            run = subprocess.run(psql, cwd=HERE / 'sql', input=script, env=env, text=True, encoding="utf8",
                                 capture_output=True, timeout=180)
            if expected_error is not None:
                if run.returncode != 3 or expected_error not in run.stderr:
                    raise AssertionError(f"Expected {expected_error}: {run.stderr[-1500:]}")
            elif run.returncode:
                raise RuntimeError(run.stderr[-2000:])
            if required_diagnostic and required_diagnostic not in run.stderr:
                raise AssertionError(f"Missing {required_diagnostic!r}: {run.stderr[-1200:]}")
            return run.stdout

        def managed_readiness(phase):
            project = HERE.parents[1] / "Laplace/app/Laplace.Endpoints.OpenAICompat.Tests"
            target = (f"Host=127.0.0.1;Port={port};Username=postgres;Database=postgres;"
                      "SSL Mode=Disable;Options=-c default_transaction_read_only=on")
            child = dict(env, LAPLACE_DB=target, LAPLACE_APP_DB=target,
                         LAPLACE_AUTH_MODE="header", LAPLACE_BILLING_STORE="memory",
                         LAPLACE_TEST_READINESS=phase, LAPLACE_TEST_READINESS_DIRECTORY=str(data.resolve()))
            result = subprocess.run(["dotnet", "test", project, "--no-build", "-c", "Release",
                                     "-p:Platform=AnyCPU", "--filter", "FullyQualifiedName~ManagedReadinessDatabaseTests",
                                     "--results-directory", root, "--logger", f"trx;LogFileName={phase}.trx"],
                                    env=child, text=True,
                                    stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=120)
            print(result.stdout, flush=True)
            result.check_returncode()
            report = ET.parse(root / f"{phase}.trx")
            case, = report.findall(".//{*}UnitTestResult")
            if case.get("outcome") != "Passed" or "InstalledNativeContractAcrossApiAndStandaloneMcp" not in case.get("testName", ""):
                raise AssertionError(f"Missing managed readiness result for {phase}")
            print("Managed readiness passed:", phase, flush=True)
            if phase == "published":
                # The two live rerank consumers must execute against this same pair.
                mcp = project.parent / "Laplace.Endpoints.Mcp.Tests"
                subprocess.run(["dotnet", "test", mcp, "--no-build", "-c", "Release", "-p:Platform=AnyCPU",
                                "--filter", "FullyQualifiedName~HttpTransportTests",
                                "--results-directory", root, "--logger", "trx;LogFileName=mcp.trx"],
                               env=child, timeout=120, check=True)
                results = ET.parse(root / "mcp.trx").findall(".//{*}UnitTestResult")
                methods = {case.get("testName", "").split(".")[-1] for case in results if case.get("outcome") == "Passed"}
                if not {"RerankTrajectory_SeparatesForwardOrderAndConstituentOverlap",
                        "SubstrateTools_AdvertisesAndExecutesEmbeddingsAndRerankInProcess"} <= methods:
                    raise AssertionError("The installed MCP consumers were not both exercised")

        try:
            subprocess.run([*pg_ctl, "-l", log, "start"], check=True, env=env)
            try:
                if Path(sql("SHOW data_directory;").strip()).resolve() != data:
                    raise RuntimeError("Private test cluster mismatch")
                sql("CREATE EXTENSION postgis; CREATE EXTENSION laplace; SELECT laplace_ensure_stage();")
                active = sql("SELECT DISTINCT probin FROM pg_proc WHERE proname='laplace_restore_function_bindings';")
                active = active.strip()
                if active != dll.with_suffix("").as_posix():
                    raise RuntimeError("Wrong module " + active)
                print("Cold install", active, flush=True)
                if args.engine_contracts:
                    script = HERE.parents[1] / "Laplace-Engine" / "tests" / "describe-contracts.py"
                    capture = [args.capture_engine_contracts] if args.capture_engine_contracts else []
                    subprocess.run([sys.executable, "-B", script, *args.engine_contracts, port, pg, *capture],
                                   check=True, env=env)
                if args.reader_probe:
                    connection = f"host=127.0.0.1 port={port} user=postgres dbname=postgres require_auth=scram-sha-256"
                    subprocess.run([args.reader_probe.resolve(strict=True), connection], check=True,
                                   env={**env, "LAPLACE_TIER0": str(floor.resolve(strict=True))})
                if args.highway_slots:
                    from highway_contract import check_highway
                    check_highway(*args.highway_slots, roms, port, pg, env, sql)
                if args.managed_readiness:
                    managed_readiness("empty")
                if args.catalog or args.compare_catalog:
                    snapshot = sql((HERE / "extension-catalog.sql").read_text(encoding="utf8"))
                    if not snapshot.strip():
                        raise AssertionError("No extension members in candidate database")
                    if args.catalog:
                        args.catalog.write_text(snapshot, encoding="utf8")
                    if args.compare_catalog:
                        import difflib
                        actual = args.compare_catalog.read_text(encoding="utf-8-sig")
                        if snapshot.splitlines() != actual.splitlines():
                            delta = difflib.unified_diff(snapshot.splitlines(), actual.splitlines(),
                                                        "clean", "installed", n=0, lineterm="")
                            raise AssertionError("Extension catalogs differ\n" + "\n".join(delta))
                        print("Catalog matches clean install:", len(actual.splitlines()), "entries", flush=True)
                sql((HERE / "isolated-rebind.sql").read_text(encoding="utf8"))
                print("Module drift and missing API repair passed", flush=True)
                misses = HERE / "isolated-entry-misses.sql"
                if args.all or misses in {probe.resolve() for probe in args.probe}:
                    # Run before other fixtures leave dead entries in GIN.
                    # The second read in the same snapshot must probe the two
                    # present entries again and skip all 147 proven misses.
                    sql("SET client_min_messages=debug1;\n" +
                        misses.read_text(encoding="utf8"),
                        required_diagnostic=": 2/149 member keys to scan")
                    print("Member miss reuse and invalidation passed", flush=True)
                selected = (HERE / "regression_cases.txt").read_text().splitlines() if args.all else [
                    "function_bindings", *args.case]
                for case in selected:
                    script = (HERE / "sql" / (case + ".sql")).read_text(encoding="utf8")
                    result = sql(script, required_diagnostic="Laplace witness reuse:" if case == "attestation" else None)
                    expected = (HERE / "expected" / (case + ".out")).read_text(encoding="utf8")
                    if result.splitlines() != expected.splitlines()[1:]:
                        raise AssertionError(f"{case} regression output differs: {result[:450]}")
                    print(case, "passed", flush=True)
                probes = dict.fromkeys(probe.resolve() for probe in args.probe)
                if args.all:
                    concurrent_postings(psql, env, sql)
                    sql((HERE / "isolated-proof.sql").read_text(encoding="utf8"),
                        required_diagnostic="78 covered, 1 heap checks")
                    print("Covering testimony proof and heap recheck passed", flush=True)
                    probes[HERE / "isolated-postings.sql"] = None
                    probes[HERE / "isolated-publication.sql"] = None
                    probes[HERE / "isolated-closure.sql"] = None
                    probes[HERE / "isolated-rank-indexes.sql"] = None
                for probe in probes:
                    if probe.resolve() == misses:
                        continue
                    print(sql(probe.read_text(encoding="utf8")), end="")
                    print(probe, "passed", flush=True)
                setup, verify = (HERE / "isolated-measurement.sql").read_text(encoding="utf8").split("-- Retry")
                sql(setup)
                sql("CALL laplace_measure_attestations();", "root has no stored path")
                sql(verify)
                print("Committed recovery and retry passed", flush=True)
                if args.model_pairs:
                    test = HERE.parents[1] / "Laplace-Engine" / "tests" / "calibration-pairs.py"
                    subprocess.run([sys.executable, "-B", "-u", test, *args.model_pairs, port, pg],
                                   check=True, env=env)
                if args.withdrawal_scope:
                    from withdrawal_scope import check_withdrawal
                    check_withdrawal(args.withdrawal_scope.resolve(strict=True), root, port, env, sql, psql,
                                     args.withdrawal_treebanks, args.withdrawal_worker)
                if args.admission_history:
                    test = HERE.parents[1] / "Laplace-Operations" / "tests" / "admission-history.py"
                    lpm = [args.admission_mcp.resolve(strict=True)] if args.admission_mcp else []
                    subprocess.run([sys.executable, "-B", "-u", test, *args.admission_history, port, pg, *lpm],
                                   check=True, env=env)
                if args.content:
                    from content_admission import check_content
                    check_content(*args.content, root, port, env, sql, psql)
                if args.aligned:
                    test = HERE.parents[1] / "Laplace-Engine" / "tests" / "aligned-publication.py"
                    subprocess.run([sys.executable, "-B", "-u", test, *args.aligned, port, pg],
                                   check=True, env=env)
                if args.chess_concurrent:
                    test = HERE.parents[1] / "Laplace-Engine" / "tests" / "chess-concurrent.py"
                    subprocess.run([sys.executable, "-B", "-u", test, *args.chess_concurrent, port, pg],
                                   check=True, env=env)
                if args.pgn_analysis:
                    test = HERE.parents[1] / "Laplace-Engine" / "tests" / "pgn-analysis.py"
                    subprocess.run([sys.executable, "-B", "-u", test, *args.pgn_analysis, port, pg],
                                   check=True, env=env)
                if args.repair:
                    test = HERE.parents[1] / "Laplace-Engine" / "tests" / "repair-evidence.py"
                    subprocess.run([sys.executable, "-B", "-u", test, *args.repair, port, pg, log],
                                   check=True, env=env)
                if quarantine:
                    test = HERE.parents[1] / "Laplace-Engine" / "tests" / "quarantine-journal.py"
                    inputs, mode = quarantine[0]
                    subprocess.run([sys.executable, "-B", "-u", test, *inputs, port, pg, *mode],
                                   check=True, env=env)
                if args.rank_upgrade:
                    from rank_upgrade import check_rank_upgrade
                    check_rank_upgrade(psql, env, extension, sql, *args.rank_upgrade)
                    # Verify imported snapshots and rollback on the original private DB too.
                    subprocess.run([args.rank_upgrade[2].resolve(strict=True),
                                    f"host=127.0.0.1 port={port} user=postgres dbname=postgres"],
                                   env=dict(env, LAPLACE_TIER0=str(floor.resolve(strict=True))),
                                   timeout=90, check=True)
                if args.engine:
                    check_publication(args.engine, extension, roms, port, env, sql)
                    if args.managed_readiness:
                        managed_readiness("published")
            finally:
                subprocess.run([*pg_ctl, "-m", "fast", "stop"], check=True, env=env)
            if args.writer_build:
                test = HERE.parents[1] / "Laplace-Engine" / "tests" / "publication-reconnect.py"
                writer = [sys.executable, "-B", "-u", test, args.writer_build, "--candidate", package, dll]
                if args.writer_installed:
                    writer.extend(["--installed", args.writer_installed.resolve(strict=True)])
                subprocess.run(writer, check=True, env=env)
        except Exception:
            if log.exists():
                print(log.read_text(encoding="utf8", errors="replace")[-2000:])
            raise


if __name__ == "__main__":
    main()
