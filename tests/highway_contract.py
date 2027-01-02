"""Exercise the actual CLI, its Native dependency and the private backend together."""
import json
import os
from pathlib import Path
import subprocess


def check_highway(engine, prior, roms, port, pg, env, sql):
    if sql("SHOW laplace_test.cluster;").strip() != "isolated":
        raise RuntimeError("Highway publication controls require an isolated cluster")
    root = Path(__file__).resolve().parents[2]
    audit = root / "Laplace-Operations/audit/highway-slots.ps1"
    engine = engine.resolve(strict=True)
    prior = prior.resolve(strict=True)
    selected = roms["highway"].resolve(strict=True)
    manifest = Path(env["LAPLACE_MANIFEST"]).resolve(strict=True)
    endpoint = f"host=127.0.0.1 port={port} user=postgres dbname=postgres"
    local = dict(env, LAPLACE_CONNINFO=endpoint, PATH=str(pg) + os.pathsep + env["PATH"])
    for name, path in roms.items():
        local["LAPLACE_" + name.upper()] = str(path.resolve(strict=True))

    def run(cmd, settings=local, reject=None):
        result = subprocess.run(cmd, env=settings, capture_output=True, text=True, timeout=90)
        if reject is None and not result.returncode:
            return result.stdout
        if reject and result.returncode and reject in result.stderr:
            return
        raise AssertionError(f"Unexpected {cmd[1]} outcome {result.returncode}: {result.stderr[-900:]}")

    mapped = json.loads(run(["pwsh", "-NoProfile", "-NonInteractive", "-File", audit,
                             "-Engine", engine, "-Highway", selected, "-Manifest", manifest,
                             "-Database", endpoint]))
    if not mapped["engine_compared"] or not mapped["slots"] or mapped["errors"]:
        raise AssertionError("Missing three-way slot verification")
    print("Matched Native, Engine and database:", mapped["banks"], "banks,", mapped["slots"], "slots",
          mapped["fingerprint"], flush=True)
    run([engine, "highway", "--slots", "-o", prior], reject="requires relation")
    old = run([engine, "highway", "--fingerprint", "-o", prior]).strip()
    if not old.startswith("fingerprint ") or old == "fingerprint " + mapped["fingerprint"]:
        raise AssertionError("Expected a readable, different prior registry")
    test = engine.with_name("forward_ooda_test" + engine.suffix)
    print(run([test, "--publication-scope", endpoint]).strip(), flush=True)
    counts = "SELECT " + ",".join(f"(SELECT count(*) FROM {t})"
                                  for t in ("entity", "physicality", "attestation", "consensus")) + ";"
    before = sql(counts)
    publish = [engine, "said", "-d", endpoint, "--session", "incompatible highway",
               "first observation", "first reply"]
    run(publish, dict(local, LAPLACE_HIGHWAY=str(prior)), "requires relation")
    # Override just the loopback test connection. No change to the cluster defaults.
    alternate = prior.as_posix().replace(" ", "\\ ")
    run(publish, dict(local, PGOPTIONS="-c laplace.highway=" + alternate),
        "requires matching Engine and PostgreSQL highway fingerprints")
    if sql(counts) != before:
        raise AssertionError("Rejected highway settings changed publication counts")
    print("Both incompatible publications rejected with unchanged four-table counts", flush=True)
