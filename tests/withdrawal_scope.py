"""Real Engine publications on the disposable cluster owned by isolated-install.py."""
import shutil
import subprocess
import sys
from pathlib import Path


def check_withdrawal(engine, root, port, env, sql, psql, treebanks=None, worker=None):
    if sql("SELECT current_setting('laplace_test.cluster',true),inet_server_addr(),inet_server_port()").strip() != (
            f'isolated|127.0.0.1|{port}'):
        raise RuntimeError('Refusing non-test cluster')
    db = 'withdrawal_scope'
    sql(f'CREATE DATABASE {db}')
    target = list(psql)
    target[target.index('-d') + 1] = db
    conn = f'host=127.0.0.1 port={port} user=postgres dbname={db} require_auth=scram-sha-256'
    child = dict(env, PGSSLMODE='disable', LAPLACE_INGEST_JOURNAL='off',
                 LAPLACE_WORK=str(root/'withdrawal-work'), LAPLACE_CONNINFO=conn)

    def query(statement, client=target):
        return subprocess.check_output(client, input=statement, env=child, text=True, encoding='utf8',
                                       timeout=120).strip()

    def cli(operation, *args):
        return subprocess.run([engine, operation, '-d', conn, *args], cwd=root, env=child, text=True,
                              encoding='utf8', capture_output=True, timeout=90)

    tables = ('entity', 'physicality', 'attestation', 'consensus')

    def snapshot(client=target):
        return query('\n'.join(f'SELECT row_to_json(r)::text COLLATE "C" FROM {table} r ORDER BY 1;'
                               for table in tables), client)

    def registered():
        return set(query('SELECT witness FROM attestation WHERE claim=witness;').splitlines())

    def admit(subject, unique):
        before = registered()
        source = root/f'{subject}.statement'
        source.write_text(f'{subject}\tlabel\tRin\n{subject}\tregion\t{unique}\nRin\tlanguage\tEsperanto\n',
                          encoding='utf8')
        run = cli('witness', '--as', 'Directory', '--lineage', subject,
                  '--class', 'UserPromptContent', '-j', '2', source)
        if run.returncode:
            raise RuntimeError(run.stderr[-800:])
        added, = registered() - before
        return added

    query('SET client_min_messages=warning; CREATE EXTENSION laplace CASCADE; SELECT laplace_ensure_stage()')
    other = admit('PersonA', 'North')
    baseline = snapshot()
    selected = admit('PersonB', 'South')
    mixed = snapshot()
    if registered() != {other, selected}:
        raise AssertionError('Both same-name witnesses must be independently registered')
    shared, unique = map(int, query(f"""
        SELECT count(*) FILTER (WHERE retained), count(*) FILTER (WHERE NOT retained)
        FROM (SELECT claim, bool_or(witness='{other}') retained FROM attestation
              WHERE witness<>claim GROUP BY claim HAVING bool_or(witness='{selected}')) s;
    """).split('|'))
    if not shared or not unique:
        raise AssertionError(f'Expected shared and unique claims, got {shared} and {unique}')

    # Test the same composition before and after registering it. Neither
    # makes the unmarked first child of a path into a source name.
    parent = f"""
        WITH pieces AS (
          SELECT ARRAY[laplace_id('Rin'),'{other}'::blake3] ids,
            ST_GeomFromEWKB(laplace_centroid4d_ewkb(coord)) pt
          FROM entity WHERE id IN (laplace_id('Rin'),'{other}'::blake3) HAVING count(*)=2
        ), parent AS (
          INSERT INTO entity(id,coord,hilbert)
          SELECT laplace_compose(ids),pt,laplace_hilbert4(pt) FROM pieces RETURNING id
        )
        INSERT INTO physicality(entity,tier,path)
          SELECT id,1+(SELECT max(tier) FROM physicality WHERE entity='{other}'),laplace_path(ids)
          FROM pieces CROSS JOIN parent RETURNING 1;
    """
    check = """
        SELECT * FROM laplace_forget_witnesses(NULL,ARRAY[laplace_id('Rin')]);
        SELECT count(*) FROM attestation WHERE claim=witness;
        ROLLBACK;
    """
    structural = query('BEGIN;'+parent+check).splitlines()
    unlabelled = query('BEGIN;'+parent+f"""
        INSERT INTO attestation(claim,witness,games,tokens,score,trust)
          SELECT entity,entity,0,0,0,0.85 FROM physicality
          WHERE entity=laplace_compose(ARRAY[laplace_id('Rin'),'{other}'::blake3]);
        SELECT count(*) FROM laplace_present_trunks(ARRAY[laplace_id('Rin')]);
        SELECT count(*) FROM laplace_witnesses_named() WHERE record_id=laplace_id('Rin');
    """+check).splitlines()
    missed = cli('forget-preview', 'PersonB')
    by_name = cli('forget-preview', 'Directory')
    if by_name.returncode or 'witnesses=2 ' not in by_name.stdout:
        raise AssertionError('Same-name preview failed: '+by_name.stdout[-160:]+by_name.stderr[-160:])
    if (structural != ['1', '0|0|0|0', '2'] or unlabelled != ['1', '0', '0', '0|0|0|0', '3']
            or missed.returncode != 1 or 'no registered' not in missed.stderr):
        raise AssertionError(f'Non-source withdrawal: {structural}, registered={unlabelled}, '
                             f'preview={missed.returncode} {missed.stdout[-180:]} {missed.stderr[-180:]}')
    groups = query(f"\\set left_id '{other}'\n\\set right_id '{selected}'\n" +
                   Path(__file__).with_name('withdrawal-groups.sql').read_text(encoding='utf8'))
    if groups != 'groups verified':
        raise AssertionError('Missing witness group checks: '+groups[-320:])
    if snapshot() != mixed:
        raise AssertionError('Unregistered selectors changed the publication')

    statement = f"SELECT * FROM laplace_forget_witnesses(ARRAY['{selected}'::blake3]);"
    preview = query(f'BEGIN; {statement} ROLLBACK;')
    removed, _, recomputed, orphaned = map(int, preview.split('|'))
    if removed != 1 or recomputed < shared or orphaned < unique or snapshot() != mixed:
        raise AssertionError(f'Rollback or coverage mismatch: {preview}')
    # Disconnect the writer after executing the deletion but before COMMIT.
    if query(f'BEGIN; {statement}\n\\q\n') != preview or snapshot() != mixed:
        raise AssertionError('Uncommitted withdrawal survived a lost connection')
    if worker:
        script = Path(__file__).resolve().parents[2]/'Laplace-Engine'/'tests'/'withdrawal-worker.py'
        command = [sys.executable, '-B', '-u', script, worker.resolve(strict=True), target[0], port, selected]
        subprocess.run([*command, 'interrupt'], cwd=root, env=child, check=True, timeout=60)
        if snapshot() != mixed:
            raise AssertionError('Cancelled worker changed publication')
        subprocess.run([*command, 'retry'], cwd=root, env=child, check=True, timeout=60)
    else:
        applied = cli('forget', '--trunk', selected)
        if applied.returncode:
            raise AssertionError(applied.stderr[-240:])
    if snapshot() != baseline or registered() != {other}:
        raise AssertionError('Survivors differ from independent admission')
    if query(statement) != '0|0|0|0' or snapshot() != baseline:
        raise AssertionError('Retry changed survivors')

    # Exercise a logical backup made after withdrawal. Compare all values,
    # including every packed vertex and each survivor's recomputed standing.
    restored = 'withdrawal_restored'
    sql(f'CREATE DATABASE {restored}')
    client = list(target)
    client[client.index('-d') + 1] = restored
    query('SET client_min_messages=warning; CREATE EXTENSION laplace CASCADE;', client)
    dump = root/'withdrawal.dump'
    pg = Path(target[0]).parent
    subprocess.run([pg/'pg_dump', '-w', '-Fc', '--data-only', '-d', conn, '-f', dump,
                    *('--table-and-children=public.'+table for table in tables)],
                   env=child, check=True, timeout=120)
    subprocess.run([pg/'pg_restore', '-w', '--single-transaction', '-d', conn.replace('dbname='+db, 'dbname='+restored),
                    dump], env=child, check=True, timeout=120)
    if snapshot(client) != baseline:
        raise AssertionError('Restored survivor rows differ from independent admission')
    print(f'Same-name withdrawal: shared={shared} unique={unique} removed={preview}, '
          'groups, retry and restored rows verified', flush=True)

    if treebanks:
        # Use the unmodified Universal Dependencies recipe on two local
        # files. Restrict discovery to this test's copy of the data root.
        data = root/'inputs'
        inputs = data/'UD-Treebanks'/'ud-treebanks-scope'
        names = {p.parent.name for p in treebanks}
        if len(names) != 2 or any(p.suffix != '.conllu' for p in treebanks):
            raise ValueError('Pass one CoNLL-U file per treebank in different directories')
        for source in treebanks:
            folder = inputs/source.parent.name
            folder.mkdir(parents=True)
            shutil.copyfile(source, folder/source.name)
        child['LAPLACE_DATA'] = str(data)
        loaded = cli('ingest', '--no-journal', '-j', '2', inputs)
        if loaded.returncode or '2 independent group witnesses' not in loaded.stdout:
            raise AssertionError('Missing treebank publications: '+loaded.stdout[-600:]+loaded.stderr[-540:])
        sources = query(f"SELECT name FROM laplace_witnesses_named() WHERE witness<>'{other}'")
        if not names.issubset(sources.splitlines()) or len(registered()) != 4:
            raise AssertionError('Unexpected witnesses: '+sources)
        preview = cli('forget-preview', 'universal-dependencies')
        if preview.returncode or 'witnesses=3 ' not in preview.stdout or len(registered()) != 4:
            raise AssertionError('Missing group preview: '+preview.stdout[-160:]+preview.stderr[-160:])
        done = cli('forget', 'universal-dependencies')
        if done.returncode or registered() != {other} or snapshot() != baseline:
            raise AssertionError('Incomplete treebank retirement: '+done.stdout[-240:]+done.stderr[-180:])
        print('Real treebank groups', sorted(names), preview.stdout.strip(), flush=True)
