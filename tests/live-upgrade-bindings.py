"""Check the exported symbols needed for a populated, in-place upgrade.

The server owns overload resolution. This preflight checks symbol coverage
before deployment. Compare extension-catalog.sql snapshots for full signatures.
"""
import argparse
import json
from pathlib import Path
import re
import subprocess


def declarations(sql):
    return set(re.findall(r"'MODULE_PATHNAME'\s*,\s*'([A-Za-z_0-9]+)'", sql))


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("--build", type=Path, required=True)
    cli.add_argument("-d", "--database", required=True)
    cli.add_argument("--installed", action="store_true")
    args = cli.parse_args()
    folder = args.build / "extension"
    control = (folder / "laplace.control").read_text(encoding="utf8")
    version = re.search(r"default_version\s*=\s*'([^']+)'", control)[1]
    module = re.search(r"module_pathname\s*=\s*'([^']+)'", control)[1]
    fresh = declarations((folder / f"laplace--{version}.sql").read_text(encoding="utf8"))
    update = (folder / "laplace.reconcile.sql").read_text(encoding="utf8")
    before, restore, _ = update.partition("SELECT @extschema@.laplace_restore_function_bindings();")
    if not restore:
        raise ValueError("Binding validation absent from generated upgrade")
    manifest = Path(__file__).resolve().parents[1] / "manifest/function_bindings.tsv"
    required = {line.split("\t")[0] for line in manifest.read_text(encoding="utf8").splitlines()
                if line and not line.startswith("#")}
    sql = """
    BEGIN READ ONLY;
    SET LOCAL statement_timeout='8s';
    SELECT e.extversion,p.probin,p.prosrc,p.oid::regprocedure
    FROM pg_extension e JOIN pg_depend d ON d.refclassid='pg_extension'::regclass
      AND d.refobjid=e.oid AND d.deptype='e' AND d.classid='pg_proc'::regclass
    JOIN pg_proc p ON d.objid=p.oid JOIN pg_language l ON p.prolang=l.oid
    WHERE e.extname='laplace' AND l.lanname='c' ORDER BY p.oid;
    ROLLBACK;
    """
    output = subprocess.check_output(["psql", "-XqAtw", "-v", "ON_ERROR_STOP=1", "-d", args.database],
                                     input=sql.encode()).decode()
    versions, libraries, symbols, signatures = map(set, zip(
        *(row.split("|", 3) for row in output.splitlines()), strict=True))
    missing = required - symbols
    absent = missing - declarations(before)
    print(json.dumps(dict(current=sorted(versions), target=version, modules=sorted(libraries),
                          routines=len(signatures), exports=len(symbols), candidate=len(required),
                          additions=sorted(missing), missing_before_restore=sorted(absent))))
    if len(versions) != 1 or len(libraries) != 1:
        raise ValueError("Existing extension has mixed versions or native modules")
    if fresh != required:
        raise ValueError(f"Install and binding registry disagree: {sorted(fresh ^ required)}")
    if absent:
        raise ValueError(f"Upgrade omits native declarations: {sorted(absent)}")
    if args.installed and (versions != {version} or libraries != {module} or symbols != required):
        raise ValueError("Installed extension differs from candidate")


if __name__ == "__main__":
    main()
