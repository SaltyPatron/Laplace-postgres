"""Run the pre-index extension, interrupt UPDATE and observe a retained reader."""
from contextlib import ExitStack
import hashlib
import re
import subprocess
import time


# One independently identifiable relation from the part/whole band. Both
# the confidence page and the by-matches page must retain the same claim.
SEED = """
CREATE TABLE expected AS
 SELECT laplace_compose(ids) AS claim, laplace_path(ids) AS path
 FROM (SELECT ARRAY[laplace_cp_id(97),laplace_text_id('meronym'),laplace_cp_id(98)] ids) q;
INSERT INTO entity(id,coord,hilbert)
 SELECT laplace_text_id('meronym'),laplace_coord('meronym'),laplace_hilbert('meronym');
INSERT INTO physicality(entity,tier,path)
 SELECT laplace_text_id('meronym'),1,laplace_path(array(
   SELECT laplace_cp_id(ascii(c)) FROM regexp_split_to_table('meronym','') c));
INSERT INTO entity(id,coord,hilbert)
 SELECT claim,point,laplace_hilbert4(point) FROM expected CROSS JOIN
 (SELECT ST_GeomFromEWKB(laplace_centroid4d_ewkb(coord)) point FROM
   (VALUES(laplace_coord('a')),(laplace_coord('meronym')),(laplace_coord('b'))) v(coord)) c;
INSERT INTO physicality(entity,tier,path,mask)
 SELECT claim,2,path,laplace_mask_slot('kind','claim') FROM expected;
INSERT INTO consensus SELECT claim,1500,350,0.06,7 FROM expected;
"""

READ = """
 SELECT e.extversion, pg_backend_pid(),
        split_part(replace(p.probin,chr(92),'/'), '/', -1),
        (SELECT count(*) FROM pg_partition_tree(to_regclass('consensus_matches')) t
          JOIN pg_index i ON t.relid=i.indexrelid WHERE indisvalid AND indislive AND indisready),
        (SELECT count(*) FROM pg_partition_tree(to_regclass('physicality_predicates')) t
          JOIN pg_index i ON t.relid=i.indexrelid WHERE indisvalid AND indislive AND indisready),
        (SELECT string_agg(band::text || '=' || matches::text,',' ORDER BY band)
           FROM laplace_leaderboard(ARRAY[1,2,3,4],20,0,1,160,NULL,NULL,false)
          WHERE id=blake3_send((SELECT claim FROM expected)) AND tier=2),
        (SELECT string_agg(band::text || '=' || matches::text,',' ORDER BY band)
           FROM laplace_leaderboard(ARRAY[0],20,0,1,160,NULL,NULL,true)
          WHERE id=blake3_send((SELECT claim FROM expected)) AND tier=2)
 FROM pg_extension e,pg_proc p
 WHERE e.extname='laplace' AND
 p.oid='laplace_leaderboard(integer[],integer,integer,bigint,integer,text,smallint,boolean)'::regprocedure;
"""


def check_rank_upgrade(psql, env, extension, sql, prior_sql, prior_module, lifecycle):
    if sql("SHOW laplace_test.cluster;").strip() != "isolated":
        raise RuntimeError("Expected a private installation")
    old = re.fullmatch(r"laplace--([0-9a-f]+)\.sql", prior_sql.name)
    if not old or not re.fullmatch(r"laplace_[0-9a-f]{20}", prior_module.stem):
        raise ValueError("Use an installed versioned SQL file and its content-addressed library")
    before = old[1]
    after = sql("SELECT extversion FROM pg_extension WHERE extname='laplace';").strip()
    if before == after or not after.isalnum():
        raise ValueError("Expected a different candidate version")
    with prior_module.open("rb") as source:
        digest = hashlib.file_digest(source, "sha256").hexdigest()
    if prior_module.stem != "laplace_" + digest[:20]:
        raise ValueError("Historical module digest mismatch")
    old_library = prior_module.resolve().with_suffix("").as_posix().replace("'", "''")
    original = prior_sql.read_text(encoding="utf8")
    if "physicality_predicates" in original or "consensus_matches" in original:
        raise ValueError("The historical SQL already has the ranked indexes")
    (extension / prior_sql.name).write_text(original.replace("MODULE_PATHNAME", old_library), encoding="utf8")
    update = extension / f"laplace--{before}--{after}.sql"
    update.write_bytes((extension / "laplace.reconcile.sql").read_bytes())
    target = (extension / "laplace_module.txt").read_text().strip()
    sql("CREATE DATABASE rank_upgrade;")
    db = list(psql)
    db[db.index("-d")+1] = "rank_upgrade"
    with ExitStack() as stack:
        def connect(command=None):
            p = stack.enter_context(subprocess.Popen(command or db, env=env, stdin=subprocess.PIPE,
                                    stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, encoding="utf8"))
            stack.callback(p.stdin.close)
            return p

        def send(p, query):
            p.stdin.write(query + "\n")
            p.stdin.flush()

        def receive(p):
            line = p.stdout.readline()
            if not line:
                raise RuntimeError("Rank migration failed: " + p.stderr.read()[-1400:])
            return line.rstrip()

        def ask(p, query):
            send(p, query)
            return receive(p)

        def check(p, phase, current=False):
            start = time.perf_counter()
            row = ask(p, READ).split("|")
            elapsed = (time.perf_counter() - start) * 1000
            print("Rank", phase, "|".join(row), f"{elapsed:.2f}ms", flush=True)
            version, module, counts = (after, target, ["17", "10"]) if current else (
                before, prior_module.stem, ["0", "0"])
            if row[:1] != [version] or row[2:] != [module, *counts, "4=7", "0=7"]:
                raise AssertionError("Index state or returned claim differs from the selected reader")

        admin, reader, writer = connect(), connect(), connect()
        send(admin, f"CREATE EXTENSION postgis; CREATE EXTENSION laplace VERSION '{before}';")
        if ask(admin, (extension / "laplace.verify-storage.sql").read_text(encoding="utf8")) != "ok":
            raise AssertionError("Historical storage isn't supported by this installation")
        if ask(admin, SEED + "SELECT count(*) FROM expected;") != "1":
            raise AssertionError("Missing relation")
        send(reader, "SET statement_timeout='5s';")
        check(reader, "before")
        port = db[db.index("-p")+1]
        native = connect([lifecycle.resolve(strict=True),
                          f"host=127.0.0.1 port={port} user=postgres dbname=rank_upgrade", "--rank"])
        expected = "4=" + ask(admin, "SELECT encode(blake3_send(claim),'hex') FROM expected;") + "/7"

        def page(phase, unavailable=False):
            start = time.perf_counter()
            result = ask(native, "read")
            print(f"Native {phase} {result} {(time.perf_counter()-start)*1000:.2f}ms", flush=True)
            if result != ("snapshot unavailable" if unavailable else expected):
                raise AssertionError("Incorrect native page or migration disposition")

        page("before")
        # Hold each new parent at the end of its real DDL. No changes
        # to the shipped transition script or to the production database.
        send(admin, """
          CREATE FUNCTION pause_index() RETURNS event_trigger LANGUAGE plpgsql AS $$
          BEGIN
            IF EXISTS (SELECT FROM pg_event_trigger_ddl_commands()
                      WHERE object_identity = 'public.consensus_matches') THEN
              PERFORM pg_advisory_xact_lock(197,196);
            ELSIF EXISTS (SELECT FROM pg_event_trigger_ddl_commands()
                      WHERE object_identity = 'public.physicality_predicates') THEN
              PERFORM pg_advisory_xact_lock(197,197);
            END IF;
          END $$;
          CREATE EVENT TRIGGER pause_index ON ddl_command_end WHEN TAG IN ('CREATE INDEX')
            EXECUTE FUNCTION pause_index();
        """)
        pid = int(ask(writer, "SET statement_timeout='25s'; SELECT pg_backend_pid();"))
        for commit in (False, True):
            for key in (196,197):
                if ask(admin, f"SELECT pg_try_advisory_lock(197,{key});") != "t":
                    raise AssertionError("Could not acquire the test barrier")
            send(writer, f"BEGIN; ALTER EXTENSION laplace UPDATE TO '{after}'; SELECT 'ready';")
            try:
                for key, name in ((196, "matches"), (197, "predicates")):
                    start = time.perf_counter()
                    while True:
                        state = ask(admin, f"""
                           SELECT count(*) FILTER (WHERE NOT granted AND locktype='advisory' AND objid={key}),
                                  count(*) FILTER (WHERE NOT granted AND locktype<>'advisory')
                             FROM pg_locks WHERE pid={pid};""")
                        if state == "1|0":
                            break
                        if writer.poll() is not None:
                            raise AssertionError("Migration exited before barrier: " + receive(writer))
                        if time.perf_counter()-start > 15:
                            raise AssertionError(f"Expected {name} barrier, got {state}")
                        time.sleep(0.02)
                    elapsed = time.perf_counter() - start
                    print(f"{name} barrier {elapsed*1000:.1f}ms, queued test/other locks {state}", flush=True)
                    fresh = connect()
                    send(fresh, "SET statement_timeout='5s';")
                    check(reader, name)
                    check(fresh, name+"-fresh")
                    page(name)
                    if ask(admin, f"SELECT pg_advisory_unlock(197,{key});") != "t":
                        raise AssertionError("Failed to release migration")
            finally:
                ask(admin, "SELECT pg_advisory_unlock_all();")
            if receive(writer) != "ready":
                raise AssertionError("Migration didn't reach its final checks")
            check(writer, "unpublished", True)
            if ask(admin, f"""SELECT count(*) FROM pg_locks WHERE pid={pid} AND granted
                          AND mode='AccessExclusiveLock' AND relation='attestation'::regclass;""") != "1":
                raise AssertionError("Expected the witness index swap")
            page("exclusive swap", unavailable=True)
            if ask(writer, ("COMMIT;" if commit else "ROLLBACK;") + " SELECT 1;") != "1":
                raise AssertionError("Failed to end migration")
            ask(writer, "SELECT pg_stat_force_next_flush();")
            io = ask(admin, f"""SELECT sum(read_bytes),sum(write_bytes),sum(extend_bytes),sum(hits)
                                  FROM pg_stat_get_backend_io({pid}) WHERE object='relation';""")
            print("Rank writer cumulative relation bytes read/written/extended and hits", io, flush=True)
            check(reader, "retained" if commit else "rollback", commit)
            check(connect(), "recycled" if commit else "rollback-fresh", commit)
            page("committed" if commit else "rollback")
